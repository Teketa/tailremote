# TailRemote on Linux desktops

The Linux host picks how it captures the screen and injects input when it starts:

| Desktop | Backend | First-run prompt | Virtual displays |
| --- | --- | --- | --- |
| GNOME (Linux Mint GNOME, Ubuntu, Fedora, bazzite-gnome) | Mutter RemoteDesktop + ScreenCast D-Bus API | None, works unattended | Yes |
| KDE Plasma (Bazzite default) | KWin screencast + fake input, granted by the installed `tailremote.desktop` | None | Yes |
| Other desktops, or KDE without that grant | xdg-desktop-portal RemoteDesktop + ScreenCast | Once: approve "share screen" + "remote control" on the host; the choice is remembered | No |
| Hyprland / Omarchy, sway, river, wayfire, labwc | wlr-screencopy, virtual pointer/keyboard, `hyprctl` | None | Hyprland only |

Video goes over PipeWire on GNOME and KDE. The host asks the compositor for GPU buffers
(DMA-BUF) and hands them straight to the VA-API encoder (AMD, Intel), so frames never pass
through the CPU; scaling to the viewer's size also happens on the GPU. NVENC (NVIDIA), and
VA-API drivers without video processing, automatically fall back to shared memory.
`TAILREMOTE_NO_DMABUF=1` forces shared memory. Session stats in `/api/status` show
`capture` (`dmabuf` or `shm`) and the compositor's `captureWidth` / `captureHeight`.

Set `TAILREMOTE_BACKEND=gnome|portal|wlr` in the service environment to override the
detection, and `TAILREMOTE_NO_KWIN=1` to force the portal on KDE. `tailremote status`
prints the backend in use.

GNOME shows its usual "screen is being shared" indicator while a viewer is connected.

### Intel graphics on Ubuntu / Mint

Ubuntu's default `intel-media-va-driver` leaves out HEVC encoding and the video
processing that zero-copy capture needs (`tailremote status` then lists only `H264`).
Install the full driver from multiverse:

```bash
sudo apt install intel-media-va-driver-non-free
```

### Tailscale managed by tailmix

If the tailnet is run by tailmix rather than the system `tailscaled`, the host talks to
it through `tailmix ts --profile default`. Set `TAILREMOTE_TAILMIX_PROFILE` to use another
profile, or `TAILREMOTE_TAILSCALE` to the full command. Do not run the system
`tailscaled` next to tailmix. For `tailscale serve`, make your user the profile's
operator once: `sudo tailmix ts --profile default set --operator=$USER`.

GNOME shows its usual "screen is being shared" indicator while a viewer is connected.

## Linux Mint / Ubuntu / Debian (.deb)

Build dependencies:

```bash
sudo apt install build-essential cmake ninja-build pkg-config libwayland-dev wayland-protocols plasma-wayland-protocols libpipewire-0.3-dev libspa-0.2-dev libsystemd-dev libssl-dev
```

Build, package and install:

```bash
cmake -S linux -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-linux
```

```bash
linux/packaging/deb/build-deb.sh build-linux
```

```bash
sudo apt install ./build-linux/tailremote_*_amd64.deb
```

```bash
systemctl --user enable --now tailremote-host.service
```

Tailscale must be installed and logged in (`sudo tailscale up`), and your user must be
its operator so the host can publish its HTTPS address: `sudo tailscale set --operator=$USER`. If `ufw` is enabled, allow
WebRTC on the Tailscale interface: `sudo ufw allow in on tailscale0`.

## Bazzite / Fedora Atomic (no root, installs to ~/.local)

`/usr` is read-only on Bazzite, so build inside a Distrobox container (Bazzite ships
Distrobox, not Toolbx) and install into your home directory. The container uses the
same Fedora release as the host, so the binary links against the same libraries the
host has. Distrobox shares your home directory, so run these from the repository
checkout and the build lands in it.

```bash
distrobox create -n tailremote-build -i registry.fedoraproject.org/fedora-toolbox:$(rpm -E %fedora)
```

```bash
distrobox enter tailremote-build -- sudo dnf install -y gcc cmake ninja-build pkgconf-pkg-config wayland-devel wayland-protocols-devel plasma-wayland-protocols-devel pipewire-devel systemd-devel openssl-devel python3
```

```bash
distrobox enter tailremote-build -- bash -c 'cmake -S linux -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-linux'
```

If `rpm` is not available, use the `VERSION_ID` from `/etc/os-release` in place of
`$(rpm -E %fedora)`.

Then, on the host (not in the container):

```bash
linux/packaging/install-user.sh build-linux --enable
```

This installs `~/.local/bin/tailremote`, the web viewer under
`~/.local/share/tailremote/web`, an app-menu entry, and the
`tailremote-host.service` user unit.

On KDE Plasma, KWin grants screen capture and input to TailRemote through the
`X-KDE-Wayland-Interfaces` line of the installed `tailremote.desktop`, matched by the
path in its `Exec` line, so no dialog appears. The log shows `[kwin] using KWin
screencast` when this works. If it shows the portal instead, refresh KDE's app cache
and restart the host:

```bash
kbuildsycoca6 && systemctl --user restart tailremote-host.service
```

Without that grant, TailRemote uses the screen-sharing portal: the first viewer
connection opens a dialog on the Bazzite PC (select all screens, allow remote control,
confirm). That approval is stored in `~/.config/tailremote/portal-restore-token`; delete
the file to ask again.

Bazzite ships Tailscale; log in with `sudo tailscale up` and make your user its operator
with `sudo tailscale set --operator=$USER`. Bazzite's firewalld blocks
WebRTC on the Tailscale interface by default; trust it with:

```bash
sudo firewall-cmd --permanent --zone=trusted --add-interface=tailscale0 && sudo firewall-cmd --reload
```

## Updating

The panel's one-click update runs `pacman`, so it only applies to Arch. On other
distros, pull the repository, rebuild, and run the same install step again; then
`systemctl --user restart tailremote-host.service`.

## Known limitations outside Hyprland

- File drops land on the clipboard and are pasted with Ctrl+V instead of being dropped
  on the window under the pointer (window probing uses `hyprctl`).
- KDE through the portal (without the KWin grant): the cursor is always drawn into the
  video, and there are no virtual displays.
- Clipboard: GNOME uses its remote desktop session's own clipboard while a viewer is
  connected; other desktops use `wl-copy` / `wl-paste`.
