/*
 * PipeWire screen capture consumer.
 *
 *   control thread  opens the remote desktop stream (tr_rd), runs the
 *                   PipeWire loop, and reopens it when the compositor closes
 *                   the session, the cursor mode changes or the virtual
 *                   display is resized.
 *   pipewire loop   GPU buffers (DMA-BUF, zero-copy): keeps the newest buffer
 *                   dequeued ("held") and returns the previous one.
 *                   Shared memory: copies the newest buffer into a free slot.
 *   encode worker   hands frames to the encoder through on_frame, and re-sends
 *                   the last frame as "settle" frames for a static screen,
 *                   since compositors only send frames on damage. A held
 *                   DMA-BUF is encoded with the PipeWire loop locked, so the
 *                   loop cannot return it to the compositor mid-encode.
 *
 * Lock order: emit_mu -> PipeWire loop lock -> mu.
 */
#include "capture/tr_capture_pw.h"
#include "rd/tr_rd.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/buffer/meta.h>

#define PW_SLOTS 3
#define SETTLE_STEPS 6
static const int k_settle_ms[SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};
#define KEEPALIVE_MS 1000

#define TR_DRM_FORMAT_MOD_LINEAR 0ULL

#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

typedef struct {
    uint8_t *data;
    size_t cap;
    size_t size;
    uint32_t width, height, stride, drm_format;
    int64_t pts_us;
} slot_t;

struct tr_pw_capture {
    char display_id[64];
    int fps;
    tr_frame_cb on_frame;
    void *userdata;

    pthread_t ctl_thread;
    pthread_t worker_thread;
    bool started;
    atomic_bool stop_req;
    atomic_bool show_cursor;
    atomic_bool restart_req;
    atomic_bool pw_failed;
    atomic_bool dmabuf_disabled;
    int wake_fd;
    uint64_t gen;             /* bumped per stream setup; DMA-BUF import cache key */

    /* PipeWire objects (control thread, pw loop locked) */
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_hook core_listener;
    uint32_t fmt_width, fmt_height, fmt_drm;
    bool fmt_dmabuf;
    uint64_t fmt_modifier;

    /* Serializes encodes of the held DMA-BUF against stream teardown. */
    pthread_mutex_t emit_mu;
    bool loop_valid;          /* emit_mu */

    /* mailbox */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    slot_t slots[PW_SLOTS];
    int pending_idx;  /* newest unencoded slot, -1 = none */
    int last_idx;     /* slot most recently handed to the encoder */
    struct pw_buffer *held;   /* newest DMA-BUF frame, dequeued from the stream */
    bool dmabuf_new;          /* held has not been encoded yet */
    bool worker_stop;
    int settle_remaining;
    int64_t last_emit_us;
};

static pthread_once_t g_pw_once = PTHREAD_ONCE_INIT;
/* Set once an encoder failed to import a GPU buffer, so later captures in this
 * process go straight to shared memory instead of renegotiating each time. */
static atomic_bool g_dmabuf_unsupported = false;
static void pw_init_once(void) { pw_init(NULL, NULL); }

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static void wake_ctl(tr_pw_capture_t *cap) {
    uint64_t one = 1;
    ssize_t ign = write(cap->wake_fd, &one, sizeof(one));
    (void)ign;
}

static uint32_t spa_to_drm(uint32_t spa_fmt) {
    switch (spa_fmt) {
        case SPA_VIDEO_FORMAT_BGRx: return FOURCC('X', 'R', '2', '4');
        case SPA_VIDEO_FORMAT_BGRA: return FOURCC('A', 'R', '2', '4');
        case SPA_VIDEO_FORMAT_RGBx: return FOURCC('X', 'B', '2', '4');
        case SPA_VIDEO_FORMAT_RGBA: return FOURCC('A', 'B', '2', '4');
        default: return 0;
    }
}

/* ---------- encode worker ---------- */

static void emit_locked(tr_pw_capture_t *cap, int idx, bool settle) {
    slot_t *s = &cap->slots[idx];
    if (!s->data || !s->size) return;
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = s->width;
    f.height = s->height;
    f.stride = s->stride;
    f.drm_format = s->drm_format;
    f.dmabuf_fd = -1;
    f.shm_data = s->data;
    f.shm_size = s->size;
    f.pts_us = settle ? mono_us() : s->pts_us;
    f.is_settle = settle;
    /* The slot is excluded from writes while it is last_idx, so encode unlocked. */
    pthread_mutex_unlock(&cap->mu);
    cap->on_frame(&f, cap->userdata);
    pthread_mutex_lock(&cap->mu);
    cap->last_emit_us = mono_us();
}

/* Called with cap->mu held; encodes the held DMA-BUF with the PipeWire loop locked. */
static void emit_dmabuf_locked(tr_pw_capture_t *cap, bool settle) {
    pthread_mutex_unlock(&cap->mu);
    pthread_mutex_lock(&cap->emit_mu);
    if (cap->loop_valid && cap->loop) {
        pw_thread_loop_lock(cap->loop);
        pthread_mutex_lock(&cap->mu);
        struct pw_buffer *b = cap->held;
        tr_frame_t f;
        memset(&f, 0, sizeof(f));
        if (b) {
            struct spa_data *d = &b->buffer->datas[0];
            f.width = cap->fmt_width;
            f.height = cap->fmt_height;
            f.stride = d->chunk->stride > 0 ? (uint32_t)d->chunk->stride : cap->fmt_width * 4u;
            f.drm_format = cap->fmt_drm;
            f.drm_modifier = cap->fmt_modifier;
            f.dmabuf_id = cap->gen;
            f.dmabuf_fd = (int)d->fd;
            f.is_dmabuf = true;
            f.pts_us = mono_us();
            f.is_settle = settle;
        }
        pthread_mutex_unlock(&cap->mu);
        if (b) cap->on_frame(&f, cap->userdata);
        pw_thread_loop_unlock(cap->loop);
    }
    pthread_mutex_unlock(&cap->emit_mu);
    pthread_mutex_lock(&cap->mu);
    cap->last_emit_us = mono_us();
}

static void *worker_main(void *arg) {
    tr_pw_capture_t *cap = (tr_pw_capture_t *)arg;
    pthread_mutex_lock(&cap->mu);
    while (!cap->worker_stop) {
        if (cap->dmabuf_new) {
            cap->dmabuf_new = false;
            emit_dmabuf_locked(cap, false);
            continue;
        }
        if (cap->pending_idx >= 0) {
            cap->last_idx = cap->pending_idx;
            cap->pending_idx = -1;
            emit_locked(cap, cap->last_idx, false);
            continue;
        }
        int64_t now = mono_us();
        int64_t due = now + 250000;
        bool can_resend = cap->held != NULL || cap->last_idx >= 0;
        if (can_resend && cap->settle_remaining > 0) {
            int step = SETTLE_STEPS - cap->settle_remaining;
            if (step < 0) step = 0;
            if (step >= SETTLE_STEPS) step = SETTLE_STEPS - 1;
            due = cap->last_emit_us + (int64_t)k_settle_ms[step] * 1000;
        } else if (can_resend) {
            due = cap->last_emit_us + (int64_t)KEEPALIVE_MS * 1000;
        }
        if (can_resend && due <= now) {
            if (cap->settle_remaining > 0) cap->settle_remaining--;
            if (cap->held) emit_dmabuf_locked(cap, true);
            else emit_locked(cap, cap->last_idx, true);
            continue;
        }
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t wait_us = due - now;
        if (wait_us > 250000) wait_us = 250000;
        ts.tv_sec += wait_us / 1000000;
        ts.tv_nsec += (long)(wait_us % 1000000) * 1000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&cap->cv, &cap->mu, &ts);
    }
    pthread_mutex_unlock(&cap->mu);
    return NULL;
}

/* ---------- PipeWire stream ---------- */

static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error) {
    (void)old;
    tr_pw_capture_t *cap = (tr_pw_capture_t *)data;
    if (state == PW_STREAM_STATE_ERROR || (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_CONNECTING)) {
        fprintf(stderr, "[pw-capture] stream %s%s%s\n", pw_stream_state_as_string(state),
                error ? ": " : "", error ? error : "");
        atomic_store(&cap->pw_failed, true);
        wake_ctl(cap);
    }
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
    tr_pw_capture_t *cap = (tr_pw_capture_t *)data;
    if (id != SPA_PARAM_Format || !param) return;

    uint32_t media_type = 0, media_subtype = 0;
    if (spa_format_parse(param, &media_type, &media_subtype) < 0 ||
        media_type != SPA_MEDIA_TYPE_video || media_subtype != SPA_MEDIA_SUBTYPE_raw) {
        return;
    }
    struct spa_video_info_raw info;
    memset(&info, 0, sizeof(info));
    if (spa_format_video_raw_parse(param, &info) < 0) return;
    cap->fmt_width = info.size.width;
    cap->fmt_height = info.size.height;
    cap->fmt_drm = spa_to_drm(info.format);
    cap->fmt_dmabuf = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier) != NULL;
    cap->fmt_modifier = cap->fmt_dmabuf ? info.modifier : 0;
    fprintf(stderr, "[pw-capture] negotiated %ux%u format %u, %s\n", info.size.width, info.size.height,
            info.format, cap->fmt_dmabuf ? "DMA-BUF (zero-copy)" : "shared memory");

    uint8_t buffer[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[2];
    params[0] = (const struct spa_pod *)spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(
            cap->fmt_dmabuf ? (1 << SPA_DATA_DmaBuf) : ((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr))));
    params[1] = (const struct spa_pod *)spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    pw_stream_update_params(cap->stream, params, 2);
}

static void on_process(void *data) {
    tr_pw_capture_t *cap = (tr_pw_capture_t *)data;
    struct pw_buffer *b = NULL, *last = NULL;
    while ((b = pw_stream_dequeue_buffer(cap->stream)) != NULL) {
        if (last) pw_stream_queue_buffer(cap->stream, last);
        last = b;
    }
    if (!last) return;

    struct spa_buffer *buf = last->buffer;
    struct spa_data *d = &buf->datas[0];
    struct spa_meta_header *h = (struct spa_meta_header *)spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*h));

    if (cap->fmt_dmabuf) {
        if ((h && (h->flags & SPA_META_HEADER_FLAG_CORRUPTED)) || buf->n_datas != 1 ||
            d->type != SPA_DATA_DmaBuf || d->fd < 0 || !d->chunk || d->chunk->size == 0 ||
            d->chunk->offset != 0 || (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) ||
            cap->fmt_width == 0 || cap->fmt_height == 0 || cap->fmt_drm == 0) {
            pw_stream_queue_buffer(cap->stream, last);
            return;
        }
        pthread_mutex_lock(&cap->mu);
        struct pw_buffer *old = cap->held;
        cap->held = last;
        cap->dmabuf_new = true;
        pthread_cond_signal(&cap->cv);
        pthread_mutex_unlock(&cap->mu);
        if (old) pw_stream_queue_buffer(cap->stream, old);
        return;
    }
    if ((h && (h->flags & SPA_META_HEADER_FLAG_CORRUPTED)) || !d->data || !d->chunk ||
        d->chunk->size == 0 || (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) ||
        cap->fmt_width == 0 || cap->fmt_height == 0 || cap->fmt_drm == 0) {
        pw_stream_queue_buffer(cap->stream, last);
        return;
    }
    uint32_t stride = d->chunk->stride > 0 ? (uint32_t)d->chunk->stride : cap->fmt_width * 4u;
    size_t need = (size_t)stride * cap->fmt_height;
    if ((size_t)d->chunk->offset + need > d->maxsize) {
        pw_stream_queue_buffer(cap->stream, last);
        return;
    }

    pthread_mutex_lock(&cap->mu);
    int w = -1;
    for (int i = 0; i < PW_SLOTS; ++i) {
        if (i != cap->pending_idx && i != cap->last_idx) {
            w = i;
            break;
        }
    }
    pthread_mutex_unlock(&cap->mu);
    if (w < 0) {
        pw_stream_queue_buffer(cap->stream, last);
        return;
    }

    /* Slot w is neither pending nor held by the encoder, so it is ours to fill. */
    slot_t *s = &cap->slots[w];
    if (s->cap < need) {
        uint8_t *nd = (uint8_t *)realloc(s->data, need);
        if (!nd) {
            pw_stream_queue_buffer(cap->stream, last);
            return;
        }
        s->data = nd;
        s->cap = need;
    }
    memcpy(s->data, (const uint8_t *)d->data + d->chunk->offset, need);
    s->size = need;
    s->width = cap->fmt_width;
    s->height = cap->fmt_height;
    s->stride = stride;
    s->drm_format = cap->fmt_drm;
    s->pts_us = mono_us();
    pw_stream_queue_buffer(cap->stream, last);

    pthread_mutex_lock(&cap->mu);
    cap->pending_idx = w;
    pthread_cond_signal(&cap->cv);
    pthread_mutex_unlock(&cap->mu);
}

static void on_remove_buffer(void *data, struct pw_buffer *b) {
    tr_pw_capture_t *cap = (tr_pw_capture_t *)data;
    pthread_mutex_lock(&cap->mu);
    if (cap->held == b) {
        cap->held = NULL;
        cap->dmabuf_new = false;
    }
    pthread_mutex_unlock(&cap->mu);
}

static const struct pw_stream_events k_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .remove_buffer = on_remove_buffer,
    .process = on_process,
};

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message) {
    (void)seq;
    tr_pw_capture_t *cap = (tr_pw_capture_t *)data;
    fprintf(stderr, "[pw-capture] core error on %u: %s (%d)\n", id, message ? message : "", res);
    if (id == PW_ID_CORE) {
        atomic_store(&cap->pw_failed, true);
        wake_ctl(cap);
    }
}

static const struct pw_core_events k_core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

static void pw_teardown(tr_pw_capture_t *cap) {
    pthread_mutex_lock(&cap->emit_mu);
    if (cap->loop && cap->loop_valid) pw_thread_loop_lock(cap->loop);
    pthread_mutex_lock(&cap->mu);
    cap->held = NULL; /* destroyed with the stream */
    cap->dmabuf_new = false;
    pthread_mutex_unlock(&cap->mu);
    if (cap->loop && cap->loop_valid) pw_thread_loop_unlock(cap->loop);
    cap->loop_valid = false;
    pthread_mutex_unlock(&cap->emit_mu);

    if (cap->loop) pw_thread_loop_stop(cap->loop);
    if (cap->stream) {
        pw_stream_destroy(cap->stream);
        cap->stream = NULL;
    }
    if (cap->core) {
        pw_core_disconnect(cap->core);
        cap->core = NULL;
    }
    if (cap->context) {
        pw_context_destroy(cap->context);
        cap->context = NULL;
    }
    if (cap->loop) {
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
    }
}

/*
 * EnumFormat for 32-bit RGB. With dmabuf, the format carries a mandatory
 * linear modifier: every compositor can render into linear buffers and every
 * VA-API driver can import them.
 */
static const struct spa_pod *build_format(struct spa_pod_builder *b, const tr_rd_stream_t *st,
                                          int fps, bool dmabuf) {
    struct spa_rectangle min_size = SPA_RECTANGLE(1, 1);
    struct spa_rectangle max_size = SPA_RECTANGLE(8192, 8192);
    /* Prefer the output's native pixel size; the portal reports logical sizes. */
    uint32_t dw = (uint32_t)(st->pixel_width > 0 ? st->pixel_width : (st->width > 0 ? st->width : 1920));
    uint32_t dh = (uint32_t)(st->pixel_height > 0 ? st->pixel_height : (st->height > 0 ? st->height : 1080));
    struct spa_rectangle def_size = SPA_RECTANGLE(dw, dh);
    struct spa_rectangle vsize = SPA_RECTANGLE((uint32_t)st->virt_width, (uint32_t)st->virt_height);
    struct spa_fraction zero_rate = SPA_FRACTION(0, 1);
    struct spa_fraction def_rate = SPA_FRACTION((uint32_t)fps, 1);
    struct spa_fraction min_rate = SPA_FRACTION(1, 1);

    struct spa_pod_frame f;
    spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
                                                        SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx,
                                                        SPA_VIDEO_FORMAT_RGBA),
        0);
    if (st->is_virtual) {
        /* Mutter sizes a virtual monitor from the consumer's format. */
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&vsize), 0);
    } else {
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size,
                            SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size), 0);
    }
    spa_pod_builder_add(b,
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&zero_rate),
        SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&def_rate, &min_rate, &def_rate),
        0);
    if (dmabuf) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(b, (int64_t)TR_DRM_FORMAT_MOD_LINEAR);
    }
    return (const struct spa_pod *)spa_pod_builder_pop(b, &f);
}

static int pw_setup(tr_pw_capture_t *cap, const tr_rd_stream_t *st) {
    cap->fmt_width = cap->fmt_height = cap->fmt_drm = 0;
    atomic_store(&cap->pw_failed, false);
    cap->loop = pw_thread_loop_new("tailremote-capture", NULL);
    if (!cap->loop) return -1;
    cap->context = pw_context_new(pw_thread_loop_get_loop(cap->loop), NULL, 0);
    if (!cap->context) goto fail;
    if (pw_thread_loop_start(cap->loop) < 0) goto fail;

    pw_thread_loop_lock(cap->loop);
    if (st->pw_fd >= 0) {
        int fd = fcntl(st->pw_fd, F_DUPFD_CLOEXEC, 3);
        cap->core = fd >= 0 ? pw_context_connect_fd(cap->context, fd, NULL, 0) : NULL;
    } else {
        cap->core = pw_context_connect(cap->context, NULL, 0);
    }
    if (!cap->core) {
        pw_thread_loop_unlock(cap->loop);
        fprintf(stderr, "[pw-capture] cannot connect to PipeWire\n");
        goto fail;
    }
    pw_core_add_listener(cap->core, &cap->core_listener, &k_core_events, cap);

    cap->stream = pw_stream_new(cap->core, "tailremote-capture",
                                pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                                                  PW_KEY_MEDIA_CATEGORY, "Capture",
                                                  PW_KEY_MEDIA_ROLE, "Screen", NULL));
    if (!cap->stream) {
        pw_thread_loop_unlock(cap->loop);
        goto fail;
    }
    pw_stream_add_listener(cap->stream, &cap->stream_listener, &k_stream_events, cap);

    int fps = st->is_virtual && st->virt_fps > 0 ? st->virt_fps : cap->fps;
    uint8_t buffer[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[2];
    uint32_t nparams = 0;
    /* GPU buffers first (zero-copy into the encoder), shared memory as fallback. */
    if (!atomic_load(&cap->dmabuf_disabled)) params[nparams++] = build_format(&b, st, fps, true);
    params[nparams++] = build_format(&b, st, fps, false);
    cap->gen++;

    int r = pw_stream_connect(cap->stream, PW_DIRECTION_INPUT, st->node_id,
                              (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
                              params, nparams);
    pw_thread_loop_unlock(cap->loop);
    if (r < 0) {
        fprintf(stderr, "[pw-capture] pw_stream_connect failed: %s\n", strerror(-r));
        goto fail;
    }
    pthread_mutex_lock(&cap->emit_mu);
    cap->loop_valid = true;
    pthread_mutex_unlock(&cap->emit_mu);
    return 0;

fail:
    pw_teardown(cap);
    return -1;
}

/* ---------- control thread ---------- */

static bool wait_ctl(tr_pw_capture_t *cap, int timeout_ms) {
    struct pollfd p = {.fd = cap->wake_fd, .events = POLLIN, .revents = 0};
    int r = poll(&p, 1, timeout_ms);
    if (r > 0) {
        uint64_t v;
        ssize_t ign = read(cap->wake_fd, &v, sizeof(v));
        (void)ign;
        return true;
    }
    return false;
}

static void *ctl_main(void *arg) {
    tr_pw_capture_t *cap = (tr_pw_capture_t *)arg;
    int backoff_ms = 500;
    while (!atomic_load(&cap->stop_req)) {
        atomic_store(&cap->restart_req, false);
        tr_rd_stream_t *st = tr_rd_stream_open(cap->display_id, atomic_load(&cap->show_cursor));
        if (!st) {
            wait_ctl(cap, backoff_ms);
            if (backoff_ms < 5000) backoff_ms *= 2;
            continue;
        }
        if (pw_setup(cap, st) != 0) {
            tr_rd_stream_close(st);
            wait_ctl(cap, backoff_ms);
            if (backoff_ms < 5000) backoff_ms *= 2;
            continue;
        }
        backoff_ms = 500;
        uint32_t vgen = st->is_virtual ? st->virt_generation : 0;

        while (!atomic_load(&cap->stop_req)) {
            wait_ctl(cap, 200);
            if (atomic_load(&cap->restart_req) || atomic_load(&cap->pw_failed) ||
                atomic_load(&st->closed) || atomic_load(&st->retire)) {
                break;
            }
            if (st->is_virtual && tr_rd_virtual_generation() != vgen) break;
        }
        pw_teardown(cap);
        tr_rd_stream_close(st);
    }
    return NULL;
}

/* ---------- public ---------- */

tr_pw_capture_t *tr_pw_capture_create(const char *display_id, int target_fps,
                                      tr_frame_cb on_frame, void *userdata) {
    if (!on_frame) return NULL;
    pthread_once(&g_pw_once, pw_init_once);
    tr_pw_capture_t *cap = (tr_pw_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) return NULL;
    cap->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cap->wake_fd < 0) {
        free(cap);
        return NULL;
    }
    if (display_id && display_id[0]) snprintf(cap->display_id, sizeof(cap->display_id), "%s", display_id);
    cap->fps = target_fps > 0 ? target_fps : 60;
    cap->on_frame = on_frame;
    cap->userdata = userdata;
    cap->pending_idx = -1;
    cap->last_idx = -1;
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->show_cursor, false);
    atomic_init(&cap->restart_req, false);
    atomic_init(&cap->pw_failed, false);
    atomic_init(&cap->dmabuf_disabled,
                getenv("TAILREMOTE_NO_DMABUF") != NULL || atomic_load(&g_dmabuf_unsupported));
    pthread_mutex_init(&cap->mu, NULL);
    pthread_mutex_init(&cap->emit_mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&cap->cv, &ca);
    pthread_condattr_destroy(&ca);
    return cap;
}

int tr_pw_capture_start(tr_pw_capture_t *cap) {
    if (!cap || cap->started) return -1;
    atomic_store(&cap->stop_req, false);
    pthread_mutex_lock(&cap->mu);
    cap->worker_stop = false;
    pthread_mutex_unlock(&cap->mu);
    if (pthread_create(&cap->worker_thread, NULL, worker_main, cap) != 0) return -1;
    if (pthread_create(&cap->ctl_thread, NULL, ctl_main, cap) != 0) {
        pthread_mutex_lock(&cap->mu);
        cap->worker_stop = true;
        pthread_cond_broadcast(&cap->cv);
        pthread_mutex_unlock(&cap->mu);
        pthread_join(cap->worker_thread, NULL);
        return -1;
    }
    cap->started = true;
    return 0;
}

void tr_pw_capture_stop(tr_pw_capture_t *cap) {
    if (!cap || !cap->started) return;
    atomic_store(&cap->stop_req, true);
    wake_ctl(cap);
    pthread_join(cap->ctl_thread, NULL);
    pthread_mutex_lock(&cap->mu);
    cap->worker_stop = true;
    pthread_cond_broadcast(&cap->cv);
    pthread_mutex_unlock(&cap->mu);
    pthread_join(cap->worker_thread, NULL);
    cap->started = false;
}

void tr_pw_capture_set_show_cursor(tr_pw_capture_t *cap, bool show) {
    if (!cap) return;
    if (atomic_exchange(&cap->show_cursor, show) != show && cap->started) {
        atomic_store(&cap->restart_req, true);
        wake_ctl(cap);
    }
}

void tr_pw_capture_disable_dmabuf(tr_pw_capture_t *cap) {
    if (!cap) return;
    atomic_store(&g_dmabuf_unsupported, true);
    if (!atomic_exchange(&cap->dmabuf_disabled, true)) {
        fprintf(stderr, "[pw-capture] encoder cannot import GPU buffers; using shared memory\n");
        atomic_store(&cap->restart_req, true);
        wake_ctl(cap);
    }
}

void tr_pw_capture_request_settle(tr_pw_capture_t *cap) {
    if (!cap) return;
    pthread_mutex_lock(&cap->mu);
    cap->settle_remaining = SETTLE_STEPS;
    pthread_cond_signal(&cap->cv);
    pthread_mutex_unlock(&cap->mu);
}

void tr_pw_capture_destroy(tr_pw_capture_t *cap) {
    if (!cap) return;
    tr_pw_capture_stop(cap);
    for (int i = 0; i < PW_SLOTS; ++i) free(cap->slots[i].data);
    close(cap->wake_fd);
    pthread_cond_destroy(&cap->cv);
    pthread_mutex_destroy(&cap->emit_mu);
    pthread_mutex_destroy(&cap->mu);
    free(cap);
}
