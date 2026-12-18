#!/usr/bin/env bash
# Build a .deb for Debian / Ubuntu / Linux Mint from a built host binary.
#
#   linux/packaging/deb/build-deb.sh [BUILD_DIR] [OUT_DIR]
#
# BUILD_DIR defaults to ./build-linux, OUT_DIR to BUILD_DIR. The version comes
# from the newest "## vX.Y.Z" section of CHANGELOG.md, plus the git commit.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
build_dir="$(cd "${1:-${repo_root}/build-linux}" && pwd)"
out_dir="${2:-${build_dir}}"
mkdir -p "$out_dir"
out_dir="$(cd "$out_dir" && pwd)"

version="$(sed -n 's/^## v\([0-9][0-9.]*\).*/\1/p' "${repo_root}/CHANGELOG.md" | head -n1)"
[[ -n "$version" ]] || { echo "error: no version in CHANGELOG.md" >&2; exit 1; }
# Mark builds with the commit (and uncommitted changes) so apt treats each new
# build as an upgrade: 2.2.0 < 2.2.0+git20261217.3d358bb < ...+git20261217.4a1b2c3
if commit="$(git -C "$repo_root" log -1 --format=%cd.%h --date=format:%Y%m%d%H%M 2>/dev/null)"; then
    version="${version}+git${commit}"
    if ! git -C "$repo_root" diff --quiet HEAD -- linux tailrtc shared web 2>/dev/null; then
        version="${version}.dirty$(date +%Y%m%d%H%M%S)"
    fi
fi
arch="$(dpkg --print-architecture)"

[[ -x "${build_dir}/tailremote" ]] || { echo "error: ${build_dir}/tailremote not built" >&2; exit 1; }

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
pkg="${stage}/tailremote"

install -Dm755 "${build_dir}/tailremote" "${pkg}/usr/bin/tailremote"
strip --strip-unneeded "${pkg}/usr/bin/tailremote" 2>/dev/null || true
install -Dm644 "${repo_root}/linux/packaging/tailremote-host.service" \
    "${pkg}/usr/lib/systemd/user/tailremote-host.service"
install -Dm644 "${repo_root}/linux/packaging/tailremote.desktop" \
    "${pkg}/usr/share/applications/tailremote.desktop"
install -dm755 "${pkg}/usr/share/tailremote/web"
cp -a "${repo_root}/web/." "${pkg}/usr/share/tailremote/web/"
install -Dm644 "${repo_root}/web/icon.svg" "${pkg}/usr/share/icons/hicolor/scalable/apps/tailremote.svg"
install -Dm644 "${repo_root}/LICENSE" "${pkg}/usr/share/doc/tailremote/copyright"

installed_kb="$(du -sk "${pkg}/usr" | cut -f1)"
install -dm755 "${pkg}/DEBIAN"
cat > "${pkg}/DEBIAN/control" <<EOF
Package: tailremote
Version: ${version}
Architecture: ${arch}
Maintainer: TailRemote <https://github.com/LewisOrton/tailremote>
Installed-Size: ${installed_kb}
Depends: libc6, libssl3t64 | libssl3, libsystemd0, libwayland-client0, libpipewire-0.3-0t64 | libpipewire-0.3-0
Recommends: libva2, libva-drm2, libcurl4t64 | libcurl4, libcairo2, libpangocairo-1.0-0, wl-clipboard, tailscale
Suggests: xdg-desktop-portal, libnotify-bin
Section: net
Priority: optional
Homepage: https://github.com/LewisOrton/tailremote
Description: Native remote desktop host streaming to any browser over Tailscale
 Hardware HEVC/H.264 (VA-API, NVENC) over peer-to-peer WebRTC. Works on GNOME
 (Mutter remote desktop API, unattended), KDE Plasma and other desktops
 (xdg-desktop-portal), and Hyprland / wlroots.
EOF

cat > "${pkg}/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "configure" ]; then
    echo "TailRemote: enable the host for your user with:"
    echo "  systemctl --user enable --now tailremote-host.service"
    echo "If ufw is active, allow WebRTC on Tailscale with: sudo ufw allow in on tailscale0"
fi
exit 0
EOF
chmod 755 "${pkg}/DEBIAN/postinst"

deb="${out_dir}/tailremote_${version}_${arch}.deb"
dpkg-deb --root-owner-group --build "$pkg" "$deb" >/dev/null
echo "$deb"
