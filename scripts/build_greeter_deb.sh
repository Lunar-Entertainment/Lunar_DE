#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIST_DIR="${ROOT_DIR}/dist"
STAGE_DIR="$(mktemp -d /tmp/lunar-greeter-pkg-XXXXXX)"
chmod 0755 "${STAGE_DIR}"
trap 'rm -rf "${STAGE_DIR}"' EXIT

VERSION="${1:-1.1.11}"
PKG_NAME="lunar-greeter"
ARCH="all"

echo "[lunar-greeter] Building optional Debian package ${PKG_NAME} (${VERSION})..."

mkdir -p \
    "${STAGE_DIR}/DEBIAN" \
    "${STAGE_DIR}/usr/bin" \
    "${STAGE_DIR}/usr/share/xgreeters" \
    "${STAGE_DIR}/etc/lunar-de" \
    "${STAGE_DIR}/etc/lightdm/lightdm.conf.d" \
    "${STAGE_DIR}/etc/systemd/system/lightdm.service.d"

install -m 0755 "${ROOT_DIR}/scripts/lunar-greeter" "${STAGE_DIR}/usr/bin/lunar-greeter"
install -m 0644 "${ROOT_DIR}/config/lunar-greeter.desktop" "${STAGE_DIR}/usr/share/xgreeters/lunar-greeter.desktop"
install -m 0644 "${ROOT_DIR}/config/lunar-greeter.conf" "${STAGE_DIR}/etc/lunar-de/greeter.conf"
install -m 0644 "${ROOT_DIR}/config/greeter-categories.ini" "${STAGE_DIR}/etc/lunar-de/greeter-categories.ini"
install -m 0644 "${ROOT_DIR}/config/50-lunar-greeter.conf" "${STAGE_DIR}/etc/lightdm/lightdm.conf.d/50-lunar-greeter.conf"
install -m 0644 "${ROOT_DIR}/config/10-lunar-plymouth.conf" "${STAGE_DIR}/etc/systemd/system/lightdm.service.d/10-lunar-plymouth.conf"

cat > "${STAGE_DIR}/DEBIAN/conffiles" <<'EOF'
/etc/lunar-de/greeter.conf
/etc/lunar-de/greeter-categories.ini
/etc/lightdm/lightdm.conf.d/50-lunar-greeter.conf
/etc/systemd/system/lightdm.service.d/10-lunar-plymouth.conf
EOF
chmod 0644 "${STAGE_DIR}/DEBIAN/conffiles"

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
Depends: lightdm, gir1.2-lightdm-1, liblightdm-gobject-1-0, xserver-xorg-core, xserver-xorg-video-amdgpu, libgl1-mesa-dri, xserver-xorg-input-libinput, x11-xserver-utils, python3, python3-gi, python3-gi-cairo, python3-cairo, gir1.2-gtk-3.0
Recommends: python3-pil, x11-xkb-utils, accountsservice, lunar-de
Description: Fast dark glassmorphism GTK3 LightDM login screen for Lunar DE
 Lunar Greeter is an optional standalone LightDM greeter built with native
 GTK3 and Cairo matching Lunar DE's dark glassmorphism design.
 .
 Features instant multi-monitor blurred wallpaper backdrops, all local user
 accounts with avatars and active session badges, a clickable current-DE
 pill under the password box with an extensible categorized DE picker
 (Lunar, Zorin, Custom, plus X-Lunar-Category and greeter-categories.ini),
 keyboard layout switching, Caps Lock indicator, power menu, and full
 customization via /etc/lunar-de/greeter.conf.
 .
 Installing lunar-greeter does not forcibly overwrite your existing display
 manager; run 'sudo dpkg-reconfigure lightdm' at any time to switch between
 gdm3 and lightdm.
EOF
chmod 0644 "${STAGE_DIR}/DEBIAN/control"

cat > "${STAGE_DIR}/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    systemctl daemon-reload >/dev/null 2>&1 || true
fi
echo "[lunar-greeter] Installed Lunar Greeter (/usr/bin/lunar-greeter)."
echo "[lunar-greeter] Config: /etc/lunar-de/greeter.conf & /etc/lunar-de/greeter-categories.ini"
echo "[lunar-greeter] To switch between gdm3 and LightDM (Lunar Greeter), run:"
echo "  sudo dpkg-reconfigure lightdm"
exit 0
EOF
chmod 0755 "${STAGE_DIR}/DEBIAN/postinst"

cat > "${STAGE_DIR}/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    systemctl daemon-reload >/dev/null 2>&1 || true
fi
exit 0
EOF
chmod 0755 "${STAGE_DIR}/DEBIAN/postrm"

mkdir -p "${DIST_DIR}"
DEB_OUT="${DIST_DIR}/${PKG_NAME}_${VERSION}_${ARCH}.deb"
dpkg-deb --build --root-owner-group "${STAGE_DIR}" "${DEB_OUT}"
echo "[lunar-greeter] Built package: ${DEB_OUT}"
