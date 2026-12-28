#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"
DIST_DIR="${ROOT_DIR}/dist"
BUILD_WALLPAPERS=1
VERSION=""
for arg in "$@"; do
    case "${arg}" in
        --no-wallpapers)
            BUILD_WALLPAPERS=0
            ;;
        *)
            if [[ -z "${VERSION}" ]]; then
                VERSION="${arg}"
            fi
            ;;
    esac
done
VERSION="${VERSION:-${LUNAR_VERSION:-1.2.13}}"
WP_VERSION="${LUNAR_WP_VERSION:-1.0.12}"
ARCH="amd64"
PKG_NAME="lunar-de"
OUT_DEB="${DIST_DIR}/${PKG_NAME}_${VERSION}_${ARCH}.deb"

echo "[lunar] Building Release binaries for ${PKG_NAME} (${VERSION})..."
cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD_DIR}" -j"$(nproc)"

STAGE_DIR="$(mktemp -d)"
chmod 0755 "${STAGE_DIR}"
trap 'rm -rf "${STAGE_DIR}"' EXIT

mkdir -p \
    "${STAGE_DIR}/DEBIAN" \
    "${STAGE_DIR}/usr/bin" \
    "${STAGE_DIR}/usr/share/applications" \
    "${STAGE_DIR}/usr/share/xsessions" \
    "${STAGE_DIR}/usr/share/xdg-desktop-portal" \
    "${STAGE_DIR}/usr/share/polkit-1/actions" \
    "${STAGE_DIR}/usr/share/polkit-1/rules.d" \
    "${STAGE_DIR}/usr/share/lunar-de/config" \
    "${STAGE_DIR}/usr/share/lunar-de/scripts" \
    "${STAGE_DIR}/usr/share/lunar-de/assets/wallpapers" \
    "${STAGE_DIR}/usr/share/lunar-de/assets/live-wallpapers" \
    "${STAGE_DIR}/usr/share/lunar-de/antigravity-plugin" \
    "${STAGE_DIR}/usr/share/icons/hicolor/scalable/apps" \
    "${STAGE_DIR}/usr/share/nautilus-python/extensions" \
    "${STAGE_DIR}/usr/lib/systemd/user" \
    "${STAGE_DIR}/etc/systemd/system"

install -m 0755 "${BUILD_DIR}/lunar-wm" "${STAGE_DIR}/usr/bin/lunar-wm"
install -m 0755 "${BUILD_DIR}/lunar-panel" "${STAGE_DIR}/usr/bin/lunar-panel"
install -m 0755 "${BUILD_DIR}/lunar-notify" "${STAGE_DIR}/usr/bin/lunar-notify"
install -m 0755 "${BUILD_DIR}/lunar-gl-wallpaper" "${STAGE_DIR}/usr/bin/lunar-gl-wallpaper"
install -m 0755 "${BUILD_DIR}/lunar-clip-daemon" "${STAGE_DIR}/usr/bin/lunar-clip-daemon"
if [[ -x "${BUILD_DIR}/luna" ]]; then
    install -m 0755 "${BUILD_DIR}/luna" "${STAGE_DIR}/usr/bin/luna"
fi
install -m 0755 "${ROOT_DIR}/scripts/lunar-session" "${STAGE_DIR}/usr/bin/lunar-session"
install -m 0755 "${ROOT_DIR}/scripts/lunar-debug" "${STAGE_DIR}/usr/bin/lunar-debug"
install -m 0755 "${ROOT_DIR}/scripts/lunar-restart-update" "${STAGE_DIR}/usr/bin/lunar-restart-update"
install -m 0755 "${ROOT_DIR}/scripts/lunar-displays" "${STAGE_DIR}/usr/bin/lunar-displays"
install -m 0755 "${ROOT_DIR}/scripts/lunar-settings" "${STAGE_DIR}/usr/bin/lunar-settings"
install -m 0755 "${ROOT_DIR}/scripts/lunar-capture" "${STAGE_DIR}/usr/bin/lunar-capture"
install -m 0755 "${ROOT_DIR}/scripts/lunar-win" "${STAGE_DIR}/usr/bin/lunar-win"
install -m 0755 "${ROOT_DIR}/scripts/lunar-live-wallpaper" "${STAGE_DIR}/usr/bin/lunar-live-wallpaper"
install -m 0755 "${ROOT_DIR}/scripts/lunar-desktop-action" "${STAGE_DIR}/usr/bin/lunar-desktop-action"
install -m 0755 "${ROOT_DIR}/scripts/lunar-terminal" "${STAGE_DIR}/usr/bin/lunar-terminal"
install -m 0755 "${ROOT_DIR}/scripts/lunar-connect" "${STAGE_DIR}/usr/bin/lunar-connect"
install -m 0755 "${ROOT_DIR}/scripts/lunar-api" "${STAGE_DIR}/usr/bin/lunar-api"
install -m 0755 "${ROOT_DIR}/scripts/lunar-sandbox" "${STAGE_DIR}/usr/bin/lunar-sandbox"
install -m 0755 "${ROOT_DIR}/scripts/lunar-osd-action" "${STAGE_DIR}/usr/bin/lunar-osd-action"
install -m 0755 "${ROOT_DIR}/scripts/lunar-scripts" "${STAGE_DIR}/usr/bin/lunar-scripts"
install -m 0755 "${ROOT_DIR}/scripts/lunar-tray-watcher" "${STAGE_DIR}/usr/bin/lunar-tray-watcher"
install -m 0755 "${ROOT_DIR}/scripts/lunar-lock" "${STAGE_DIR}/usr/bin/lunar-lock"
install -m 0755 "${ROOT_DIR}/scripts/lunar-clip" "${STAGE_DIR}/usr/bin/lunar-clip"
install -m 0755 "${ROOT_DIR}/scripts/lunar-overview" "${STAGE_DIR}/usr/bin/lunar-overview"
install -m 0755 "${ROOT_DIR}/scripts/lunar-whats-new" "${STAGE_DIR}/usr/bin/lunar-whats-new"
install -m 0755 "${ROOT_DIR}/scripts/lunar-greeter-admin" "${STAGE_DIR}/usr/bin/lunar-greeter-admin"
install -m 0755 "${ROOT_DIR}/scripts/lunar-cursor" "${STAGE_DIR}/usr/bin/lunar-cursor"
install -m 0755 "${ROOT_DIR}/scripts/lunar-theme-sync" "${STAGE_DIR}/usr/bin/lunar-theme-sync"
install -m 0755 "${ROOT_DIR}/scripts/lunar-pip" "${STAGE_DIR}/usr/bin/lunar-pip"
install -m 0755 "${ROOT_DIR}/scripts/lunar-profiles" "${STAGE_DIR}/usr/bin/lunar-profiles"
install -m 0755 "${ROOT_DIR}/scripts/lunar-gamemode" "${STAGE_DIR}/usr/bin/lunar-gamemode"
install -m 0755 "${ROOT_DIR}/scripts/lunar-services" "${STAGE_DIR}/usr/bin/lunar-services"
install -m 0755 "${ROOT_DIR}/scripts/lunar-widgets" "${STAGE_DIR}/usr/bin/lunar-widgets"

install -m 0644 "${ROOT_DIR}/config/lunar-displays.desktop" "${STAGE_DIR}/usr/share/applications/lunar-displays.desktop"
install -m 0644 "${ROOT_DIR}/config/lunar-settings.desktop" "${STAGE_DIR}/usr/share/applications/lunar-settings.desktop"
install -m 0644 "${ROOT_DIR}/config/lunar-terminal.desktop" "${STAGE_DIR}/usr/share/applications/lunar-terminal.desktop"
install -m 0644 "${ROOT_DIR}/config/lunar-whats-new.desktop" "${STAGE_DIR}/usr/share/applications/lunar-whats-new.desktop"

install -m 0644 "${ROOT_DIR}/scripts/lunar.desktop" "${STAGE_DIR}/usr/share/xsessions/lunar.desktop"

install -m 0644 "${ROOT_DIR}/config/picom.conf" "${STAGE_DIR}/usr/share/lunar-de/config/picom.conf"
install -m 0644 "${ROOT_DIR}/config/lunar-terminal-rc.sh" "${STAGE_DIR}/usr/share/lunar-de/config/lunar-terminal-rc.sh"
install -m 0644 "${ROOT_DIR}/config/lunar-api.service" "${STAGE_DIR}/usr/lib/systemd/user/lunar-api.service"
install -m 0644 "${ROOT_DIR}/config/lunar-portals.conf" "${STAGE_DIR}/usr/share/xdg-desktop-portal/lunar-portals.conf"
install -m 0644 "${ROOT_DIR}/config/lunarde-portals.conf" "${STAGE_DIR}/usr/share/xdg-desktop-portal/lunarde-portals.conf"
install -m 0644 "${ROOT_DIR}/config/49-lunar-de-autoupdate.rules" "${STAGE_DIR}/usr/share/polkit-1/rules.d/49-lunar-de-autoupdate.rules"
install -m 0644 "${ROOT_DIR}/config/49-lunar-de-greeter.rules" "${STAGE_DIR}/usr/share/polkit-1/rules.d/49-lunar-de-greeter.rules"
install -m 0644 "${ROOT_DIR}/config/org.lunar-de.greeter-admin.policy" "${STAGE_DIR}/usr/share/polkit-1/actions/org.lunar-de.greeter-admin.policy"
install -m 0755 "${ROOT_DIR}/scripts/lunar_live.py" "${STAGE_DIR}/usr/share/lunar-de/scripts/lunar_live.py"
install -m 0755 "${ROOT_DIR}/scripts/render_icons.py" "${STAGE_DIR}/usr/share/lunar-de/scripts/render_icons.py"
install -m 0644 "${ROOT_DIR}/scripts/nautilus-lunar-taskbar-pin.py" "${STAGE_DIR}/usr/share/nautilus-python/extensions/lunar-taskbar-pin.py"
if [[ -f "${ROOT_DIR}/docs/index.html" ]]; then
    python3 "${ROOT_DIR}/scripts/lunar-whats-new" --from-html "${ROOT_DIR}/docs/index.html" --dump-json > "${STAGE_DIR}/usr/share/lunar-de/changelog.json"
    chmod 0644 "${STAGE_DIR}/usr/share/lunar-de/changelog.json"
fi

mkdir -p "${DIST_DIR}"
# Wallpapers are packaged into lunar-de-wallpapers-{1,2,3}_*_all.deb so code updates stay small
# and every .deb remains under GitHub's 100 MB push limit.
if [[ -d "${ROOT_DIR}/assets/live-wallpapers" ]]; then
    cp -a "${ROOT_DIR}/assets/live-wallpapers/." "${STAGE_DIR}/usr/share/lunar-de/assets/live-wallpapers/"
fi

if [[ -d "${ROOT_DIR}/assets/cursors" ]]; then
    mkdir -p "${STAGE_DIR}/usr/share/icons"
    cp -a "${ROOT_DIR}/assets/cursors/." "${STAGE_DIR}/usr/share/icons/"
fi

if [[ -d "${ROOT_DIR}/antigravity-plugin/lunar-de" ]]; then
    cp -a "${ROOT_DIR}/antigravity-plugin/lunar-de" "${STAGE_DIR}/usr/share/lunar-de/antigravity-plugin/"
    chmod 0755 "${STAGE_DIR}/usr/share/lunar-de/antigravity-plugin/lunar-de/scripts/lunar_mcp.py"
    if [[ -f "${STAGE_DIR}/usr/share/lunar-de/antigravity-plugin/lunar-de/scripts/backends/a11y_worker.py" ]]; then
        chmod 0755 "${STAGE_DIR}/usr/share/lunar-de/antigravity-plugin/lunar-de/scripts/backends/a11y_worker.py"
    fi
    cat > "${STAGE_DIR}/usr/share/lunar-de/antigravity-plugin/lunar-de/mcp_config.json" <<'EOF'
{
  "mcpServers": {
    "lunar-de": {
      "command": "python3",
      "args": [
        "/usr/share/lunar-de/antigravity-plugin/lunar-de/scripts/lunar_mcp.py"
      ]
    }
  }
}
EOF
    if [[ -f "${ROOT_DIR}/antigravity-plugin/lunar-de/assets/logo.svg" ]]; then
        install -m 0644 "${ROOT_DIR}/antigravity-plugin/lunar-de/assets/logo.svg" \
            "${STAGE_DIR}/usr/share/icons/hicolor/scalable/apps/lunar-de.svg"
    fi
fi

cat > "${STAGE_DIR}/etc/systemd/system/lunar-de-autoupdate.service" <<'EOF'
[Unit]
Description=Auto-update Lunar DE from GitHub Pages APT repository
After=display-manager.service multi-user.target

[Service]
Type=oneshot
Nice=15
IOSchedulingClass=idle
TimeoutStartSec=180
Environment=DEBIAN_FRONTEND=noninteractive
ExecStart=/bin/sh -c 'if [ -f /etc/apt/sources.list.d/lunar-de.list ]; then PKGS="lunar-de"; dpkg-query -W -f="${Status}\n" lunar-greeter 2>/dev/null | grep -q "install ok installed" && PKGS="$PKGS lunar-greeter"; apt-get update -o Dir::Etc::sourcelist="sources.list.d/lunar-de.list" -o Dir::Etc::sourceparts="-" -o APT::Get::List-Cleanup="0" && apt-get install -y --only-upgrade $PKGS; fi'
EOF
chmod 0644 "${STAGE_DIR}/etc/systemd/system/lunar-de-autoupdate.service"

cat > "${STAGE_DIR}/etc/systemd/system/lunar-de-autoupdate.timer" <<'EOF'
[Unit]
Description=Asynchronous post-boot auto-update timer for Lunar DE

[Timer]
OnBootSec=45s
OnUnitActiveSec=6h
RandomizedDelaySec=60s
Persistent=true
Unit=lunar-de-autoupdate.service

[Install]
WantedBy=timers.target
EOF
chmod 0644 "${STAGE_DIR}/etc/systemd/system/lunar-de-autoupdate.timer"

INSTALLED_KB="$(du -sk "${STAGE_DIR}" | awk '{print $1}')"

cat > "${STAGE_DIR}/DEBIAN/control" <<EOF
Package: ${PKG_NAME}
Version: ${VERSION}
Section: x11
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_KB}
Maintainer: Lunar Entertainment <lunar@users.noreply.github.com>
Homepage: https://lunar-entertainment.github.io/Lunar_DE/
Depends: libc6, libstdc++6, libdbus-1-3, libgl1, libx11-6, libxfixes3, libxrandr2, libxcb1, libxcb-util1, libxcb-ewmh2, libxcb-icccm4, libxcb-keysyms1, libxcb-randr0, libxkbcommon0, libjpeg-turbo8 | libjpeg8, libpng16-16t64 | libpng16-16, libfontconfig1, libfreetype6, picom, python3, python3-gi, python3-gi-cairo, python3-websockets, gir1.2-gtk-3.0, x11-xserver-utils, xdotool, pulseaudio-utils, lunar-de-wallpapers-1 (>= ${WP_VERSION}), lunar-de-wallpapers-2 (>= ${WP_VERSION}), lunar-de-wallpapers-3 (>= ${WP_VERSION})
Recommends: ffmpeg, wmctrl, xclip, xinput, playerctl, libnotify-bin, mpv, gir1.2-webkit2-4.1 | gir1.2-webkit2-4.0, gir1.2-vte-2.91, xserver-xephyr, libxcursor1, libxfixes3, libxi6, python3-nautilus, squashfs-tools, at-spi2-core, gir1.2-atspi-2.0
Description: Minimal modular C++20 X11 Desktop Environment
 Lunar DE is built from scratch in C++20 directly on libxcb and libdbus-1,
 featuring multi-monitor RandR support, Aero Snap, 6 panel & dock layouts
 with merged draggable taskbar icons, native D-Bus notification daemon
 (lunar-notify) with glassmorphism toasts & slide-out Notification Center
 with Do Not Disturb, translucent live-wallpaper taskbar & Frosted App
 Grid, Allow Apps Over Taskbar mode with edge reveal, Background Apps viewer
 & quick closer, Lunar Settings with Testing Sandbox VM (Xephyr), toggleable
 window borders & titlebars, configurable shortcuts, Alt+F2 Command Palette
 with area screenshot & screen recording, targeted background window
 automation (lunar-win), custom skinned Lunar Terminal (5 themes), Lunar DE
 Connect Android companion daemon with notification mirroring, 60 Hz UDP
 touchpad & opt-in screen viewer, 48 lossless 2K PNG wallpapers, 32
 stabilized live wallpapers with per-monitor fullscreen pause, Gemini Live
 voice integration (Super+Shift+G), and boot auto-updates.
EOF
chmod 0644 "${STAGE_DIR}/DEBIAN/control"

cat > "${STAGE_DIR}/DEBIAN/postinst" <<'EOF'
#!/usr/bin/env bash
set -e
if command -v systemctl >/dev/null 2>&1 && [[ -d /run/systemd/system ]]; then
    # Remove legacy boot-blocking service symlink so display-manager starts immediately
    rm -f /etc/systemd/system/multi-user.target.wants/lunar-de-autoupdate.service || true
    systemctl disable lunar-de-autoupdate.service >/dev/null 2>&1 || true
    systemctl daemon-reload || true
    systemctl enable --now lunar-de-autoupdate.timer || true
fi

if [[ -x /usr/bin/luna && -w /etc/shells ]]; then
    grep -qxF '/usr/bin/luna' /etc/shells 2>/dev/null || echo '/usr/bin/luna' >> /etc/shells
fi

# Hot-reload any active Lunar DE X11 session into the newly installed binaries + picom
if [[ "${LUNAR_SKIP_POSTINST_RESTART:-0}" != "1" ]] && [[ "$1" == "configure" ]] && [[ -x /usr/bin/lunar-restart-update ]]; then
    for wmpid in $(pgrep -x lunar-wm 2>/dev/null || true); do
        [[ -r "/proc/${wmpid}/environ" ]] || continue
        WM_UID="$(stat -c '%u' "/proc/${wmpid}" 2>/dev/null || true)"
        WM_USER="$(id -nu "${WM_UID}" 2>/dev/null || true)"
        [[ -n "${WM_USER}" && "${WM_UID}" -ge 1000 ]] || continue
        python3 - "${wmpid}" "${WM_USER}" <<'PY' >/dev/null 2>&1 || true
import os, pwd, subprocess, sys
pid, user = sys.argv[1], sys.argv[2]
raw = open(f"/proc/{pid}/environ", "rb").read().split(b"\x00")
env = {}
for item in raw:
    if b"=" in item:
        k, v = item.split(b"=", 1)
        ks = k.decode("utf-8", "ignore")
        if ks in ("DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS", "XDG_RUNTIME_DIR", "HOME", "PATH", "LUNAR_XEPHYR"):
            env[ks] = v.decode("utf-8", "ignore")
if env.get("DISPLAY") and env.get("LUNAR_XEPHYR", "0") in ("", "0"):
    pw = pwd.getpwnam(user)
    cmd = ["runuser", "-u", user, "--", "env"]
    for k, v in env.items():
        cmd.append(f"{k}={v}")
    cmd.extend(["/usr/bin/lunar-restart-update", "--no-apt"])
    subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
PY
    done
fi
exit 0
EOF
chmod 0755 "${STAGE_DIR}/DEBIAN/postinst"

cat > "${STAGE_DIR}/DEBIAN/prerm" <<'EOF'
#!/usr/bin/env bash
set -e
if [[ "${1:-}" == "remove" ]] && command -v systemctl >/dev/null 2>&1 && [[ -d /run/systemd/system ]]; then
    systemctl disable --now lunar-de-autoupdate.timer >/dev/null 2>&1 || true
    systemctl disable lunar-de-autoupdate.service >/dev/null 2>&1 || true
fi
exit 0
EOF
chmod 0755 "${STAGE_DIR}/DEBIAN/prerm"

mkdir -p "${DIST_DIR}"
dpkg-deb --root-owner-group --build "${STAGE_DIR}" "${OUT_DEB}"
echo "[lunar] Built package: ${OUT_DEB}"

if [[ "${BUILD_WALLPAPERS}" -eq 1 ]]; then
    mapfile -d '' -t WP_PACK_LISTS < <(python3 - "${ROOT_DIR}/assets/wallpapers" <<'PYEOF'
import glob, os, sys
wp_dir = sys.argv[1]
files = sorted(glob.glob(os.path.join(wp_dir, "*.png")))
if not files:
    files = sorted(f for f in glob.glob(os.path.join(wp_dir, "*")) if os.path.isfile(f))
sized = sorted(((os.path.getsize(p), p) for p in files), reverse=True)
bins = [[0, []], [0, []], [0, []]]
for sz, p in sized:
    b = min(bins, key=lambda x: x[0])
    b[0] += sz
    b[1].append(p)
for i, (tot, paths) in enumerate(bins, 1):
    sys.stderr.write(f"[lunar] Wallpaper pack {i}: {len(paths)} files ({tot / (1024*1024):.1f} MiB raw)\n")
    sys.stdout.write("\n".join(sorted(paths)) + "\0")
PYEOF
    )

    for idx in 0 1 2; do
        pack_num=$((idx + 1))
        PACK_STAGE="$(mktemp -d)"
        mkdir -p "${PACK_STAGE}/DEBIAN" "${PACK_STAGE}/usr/share/lunar-de/assets/wallpapers"
        while IFS= read -r wp_file; do
            [[ -n "${wp_file}" ]] || continue
            install -m 0644 "${wp_file}" "${PACK_STAGE}/usr/share/lunar-de/assets/wallpapers/"
        done <<< "${WP_PACK_LISTS[$idx]}"
        PACK_KB="$(du -sk "${PACK_STAGE}" | awk '{print $1}')"
        cat > "${PACK_STAGE}/DEBIAN/control" <<EOF
Package: lunar-de-wallpapers-${pack_num}
Version: ${WP_VERSION}
Section: x11
Priority: optional
Architecture: all
Installed-Size: ${PACK_KB}
Maintainer: Lunar Entertainment <lunar@users.noreply.github.com>
Homepage: https://lunar-entertainment.github.io/Lunar_DE/
Replaces: lunar-de (<< 1.0.12)
Breaks: lunar-de (<< 1.0.12)
Description: Lunar DE lossless 2K PNG wallpapers (pack ${pack_num} of 3)
 Lossless 2560x1440 24-bit PNG desktop wallpapers bundled for Lunar DE.
EOF
        chmod 0644 "${PACK_STAGE}/DEBIAN/control"
        PACK_DEB="${DIST_DIR}/lunar-de-wallpapers-${pack_num}_${WP_VERSION}_all.deb"
        dpkg-deb --root-owner-group --build "${PACK_STAGE}" "${PACK_DEB}"
        rm -rf "${PACK_STAGE}"
        echo "[lunar] Built package: ${PACK_DEB}"
    done
fi
