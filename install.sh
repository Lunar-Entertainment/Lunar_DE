#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${ROOT_DIR}/build"

echo "[lunar] Building Release binaries..."
cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD_DIR}" -j"$(nproc)"

echo "[lunar] Installing binaries and session files (requires sudo)..."
sudo install -Dm755 "${BUILD_DIR}/lunar-wm" /usr/local/bin/lunar-wm
sudo install -Dm755 "${BUILD_DIR}/lunar-panel" /usr/local/bin/lunar-panel
sudo install -Dm755 "${BUILD_DIR}/lunar-notify" /usr/local/bin/lunar-notify
if [[ -x "${BUILD_DIR}/luna" ]]; then
    sudo install -Dm755 "${BUILD_DIR}/luna" /usr/local/bin/luna
fi
for script_name in \
    lunar-session lunar-debug lunar-restart-update lunar-displays lunar-settings \
    lunar-capture lunar-win lunar-live-wallpaper lunar-desktop-action lunar-terminal \
    lunar-connect lunar-api lunar-sandbox lunar-osd-action lunar-scripts lunar-tray-watcher \
    lunar-lock lunar-clip lunar-overview lunar-whats-new lunar-greeter-admin lunar-cursor
do
    sudo install -Dm755 "${ROOT_DIR}/scripts/${script_name}" "/usr/local/bin/${script_name}"
done

sudo install -Dm644 "${ROOT_DIR}/config/picom.conf" /usr/local/share/lunar-de/config/picom.conf
sudo install -Dm644 "${ROOT_DIR}/config/lunar-terminal-rc.sh" /usr/local/share/lunar-de/config/lunar-terminal-rc.sh
sudo install -Dm644 "${ROOT_DIR}/config/lunar-api.service" /usr/local/lib/systemd/user/lunar-api.service
sudo install -Dm644 "${ROOT_DIR}/config/lunar-displays.desktop" /usr/share/applications/lunar-displays.desktop
sudo install -Dm644 "${ROOT_DIR}/config/lunar-settings.desktop" /usr/share/applications/lunar-settings.desktop
sudo install -Dm644 "${ROOT_DIR}/config/lunar-terminal.desktop" /usr/share/applications/lunar-terminal.desktop
sudo install -Dm644 "${ROOT_DIR}/config/lunar-whats-new.desktop" /usr/share/applications/lunar-whats-new.desktop
sudo install -Dm644 "${ROOT_DIR}/config/lunar-portals.conf" /usr/share/xdg-desktop-portal/lunar-portals.conf
sudo install -Dm644 "${ROOT_DIR}/config/lunarde-portals.conf" /usr/share/xdg-desktop-portal/lunarde-portals.conf
sudo install -Dm644 "${ROOT_DIR}/config/49-lunar-de-autoupdate.rules" /usr/share/polkit-1/rules.d/49-lunar-de-autoupdate.rules
sudo install -Dm644 "${ROOT_DIR}/config/49-lunar-de-greeter.rules" /usr/share/polkit-1/rules.d/49-lunar-de-greeter.rules
sudo install -Dm644 "${ROOT_DIR}/config/org.lunar-de.greeter-admin.policy" /usr/share/polkit-1/actions/org.lunar-de.greeter-admin.policy
sudo install -Dm755 "${ROOT_DIR}/scripts/lunar_live.py" /usr/local/share/lunar-de/scripts/lunar_live.py
sudo install -Dm755 "${ROOT_DIR}/scripts/render_icons.py" /usr/local/share/lunar-de/scripts/render_icons.py
sudo install -Dm644 "${ROOT_DIR}/scripts/nautilus-lunar-taskbar-pin.py" /usr/share/nautilus-python/extensions/lunar-taskbar-pin.py
if [[ -f "${ROOT_DIR}/docs/index.html" ]]; then
    sudo mkdir -p /usr/local/share/lunar-de
    python3 "${ROOT_DIR}/scripts/lunar-whats-new" --from-html "${ROOT_DIR}/docs/index.html" --dump-json | sudo tee /usr/local/share/lunar-de/changelog.json >/dev/null
    sudo chmod 0644 /usr/local/share/lunar-de/changelog.json
fi

sudo mkdir -p /usr/local/share/lunar-de/assets/wallpapers /usr/local/share/lunar-de/assets/live-wallpapers
sudo cp -f "${ROOT_DIR}/assets/wallpapers/"* /usr/local/share/lunar-de/assets/wallpapers/
if [[ -d "${ROOT_DIR}/assets/live-wallpapers" ]]; then
    sudo cp -a "${ROOT_DIR}/assets/live-wallpapers/." /usr/local/share/lunar-de/assets/live-wallpapers/
fi
if [[ -d "${ROOT_DIR}/assets/cursors" ]]; then
    sudo mkdir -p /usr/share/icons
    sudo cp -a "${ROOT_DIR}/assets/cursors/." /usr/share/icons/
fi

sudo install -Dm644 "${ROOT_DIR}/scripts/lunar.desktop" /usr/share/xsessions/lunar.desktop

echo "[lunar] Installed! Log out and select 'Lunar DE' on the login screen."
