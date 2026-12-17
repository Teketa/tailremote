# TailRemote on Linux desktops

The Linux host picks how it captures the screen and injects input when it starts:

| Desktop | Backend | First-run prompt | Virtual displays |
| --- | --- | --- | --- |
| GNOME (Linux Mint GNOME, Ubuntu, Fedora, bazzite-gnome) | Mutter RemoteDesktop + ScreenCast D-Bus API | None, works unattended | Yes |
| KDE Plasma (Bazzite default) and other desktops | xdg-desktop-portal RemoteDesktop + ScreenCast | Once: approve "share screen" + "remote control" on the host; the choice is remembered | Not yet |
| Hyprland / Omarchy, sway, river, wayfire, labwc | wlr-screencopy, virtual pointer/keyboard, `hyprctl` | None | Hyprland only |

Video goes over PipeWire on GNOME and KDE and is encoded with VA-API (AMD, Intel) or
NVENC (NVIDIA). Set `TAILREMOTE_BACKEND=gnome|portal|wlr` in the service environment to
override the detection. `tailremote status` prints the backend in use.

GNOME shows its usual "screen is being shared" indicator while a viewer is connected.

## Linux Mint / Ubuntu / Debian (.deb)

Build dependencies:

```bash
sudo apt install build-essential cmake ninja-build pkg-config libwayland-dev wayland-protocols libpipewire-0.3-dev libspa-0.2-dev libsystemd-dev libssl-dev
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

Optional but recommended: `sudo apt install wl-clipboard` for clipboard sync. Tailscale
must be installed and logged in (`sudo tailscale up`). If `ufw` is enabled, allow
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
distrobox enter tailremote-build -- sudo dnf install -y gcc cmake ninja-build pkgconf-pkg-config wayland-devel wayland-protocols-devel pipewire-devel systemd-devel openssl-devel python3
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

On KDE Plasma, the first viewer connection opens the desktop's screen-sharing dialog on
the Bazzite PC: select all screens, allow remote control, and confirm. The approval is
stored in `~/.config/tailremote/portal-restore-token`; delete that file to ask again.

Bazzite ships Tailscale; log in with `sudo tailscale up`. Bazzite's firewalld blocks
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
- KDE: the cursor is always drawn into the video, and virtual displays are not
  available yet.
- Clipboard sync uses `wl-copy` / `wl-paste`; GNOME does not offer the clipboard
  protocol these use in the background, so clipboard sync may be unreliable there.
