#!/usr/bin/env bash
# Install TailRemote for the current user only (no root), into ~/.local.
#
# Meant for immutable desktops such as Bazzite / Fedora Atomic, where /usr is
# read-only, but works on any distro:
#
#   linux/packaging/install-user.sh [BUILD_DIR] [--enable]
#
# BUILD_DIR defaults to ./build-linux and must contain a built `tailremote`.
# --enable also enables and starts the systemd user service.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_dir="${repo_root}/build-linux"
enable=0
for arg in "$@"; do
    case "$arg" in
        --enable) enable=1 ;;
        -h|--help)
            sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) build_dir="$(cd "$arg" && pwd)" ;;
    esac
done

bin_src="${build_dir}/tailremote"
if [[ ! -x "$bin_src" ]]; then
    echo "error: ${bin_src} not found; build first:" >&2
    echo "  cmake -S linux -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-linux" >&2
    exit 1
fi

prefix="${HOME}/.local"
data="${XDG_DATA_HOME:-${prefix}/share}"
unit_dir="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"

install -Dm755 "$bin_src" "${prefix}/bin/tailremote"
rm -rf "${data}/tailremote/web"
install -dm755 "${data}/tailremote/web"
cp -a "${repo_root}/web/." "${data}/tailremote/web/"
install -Dm644 "${repo_root}/web/icon.svg" "${data}/icons/hicolor/scalable/apps/tailremote.svg"

install -dm755 "${data}/applications"
sed "s|^Exec=/usr/bin/tailremote|Exec=${prefix}/bin/tailremote|" \
    "${repo_root}/linux/packaging/tailremote.desktop" > "${data}/applications/tailremote.desktop"

install -dm755 "$unit_dir"
sed "s|^ExecStart=/usr/bin/tailremote up|ExecStart=%h/.local/bin/tailremote up --web-dir ${data}/tailremote/web|" \
    "${repo_root}/linux/packaging/tailremote-host.service" > "${unit_dir}/tailremote-host.service"

systemctl --user daemon-reload || true
if [[ $enable -eq 1 ]]; then
    systemctl --user enable --now tailremote-host.service
    systemctl --user restart tailremote-host.service
fi

echo "Installed TailRemote to ${prefix}/bin/tailremote"
if [[ $enable -eq 0 ]]; then
    echo "Start it with: systemctl --user enable --now tailremote-host.service"
fi
echo "Open the control panel from your app menu (TailRemote) or run: ${prefix}/bin/tailremote panel"
