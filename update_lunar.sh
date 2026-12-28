#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DIST_DIR="${ROOT_DIR}/dist"
PAGES_DIR="${ROOT_DIR}/docs"
APT_DIR="${PAGES_DIR}/apt"
REPO_SOURCE_LINE="deb [arch=amd64 signed-by=/usr/share/keyrings/lunar-archive-keyring.gpg] https://lunar-entertainment.github.io/Lunar_DE/apt noble main"

DO_BUILD=0
BUILD_VERSION=""
REBUILD_WALLPAPERS=0
DO_PUSH=0
DO_SYSTEM_UPGRADE=1
DO_RESTART=1
DRY_RUN=0

usage() {
    cat <<'EOF'
Usage: ./update_lunar.sh [OPTIONS]

Updates the local APT repository (docs/apt), installs the latest Lunar DE
packages on this machine, upgrades all system components, syncs the Antigravity
plugin, and live-reloads the running Lunar DE session.

Options:
  --build [VERSION]     Build .deb packages first via scripts/build_deb.sh
                        (defaults to latest version in dist/ or 1.2.14)
  --rebuild-wallpapers  When used with --build, also rebuild wallpaper packs
  --push                Commit docs/ (APT repo & website) and push to origin
  --no-system-upgrade   Skip apt-get full-upgrade / autoremove / flatpak / snap
  --no-restart          Do not live-reload lunar-wm / lunar-panel / picom
  --dry-run             Print planned actions without modifying system or repo
  -h, --help            Show this help message and exit
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build)
            DO_BUILD=1
            if [[ $# -ge 2 && "${2}" != -* ]]; then
                BUILD_VERSION="${2}"
                shift 2
            else
                shift
            fi
            ;;
        --rebuild-wallpapers)
            REBUILD_WALLPAPERS=1
            shift
            ;;
        --push)
            DO_PUSH=1
            shift
            ;;
        --no-system-upgrade)
            DO_SYSTEM_UPGRADE=0
            shift
            ;;
        --no-restart)
            DO_RESTART=0
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[lunar-update] Error: Unknown option '$1'" >&2
            usage >&2
            exit 1
            ;;
    esac
done

log() {
    printf '[lunar-update] %s\n' "$*"
}

run_cmd() {
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        printf '[dry-run] +'
        printf ' %q' "$@"
        printf '\n'
        return 0
    fi
    "$@"
}

latest_deb_matching() {
    local pattern="$1"
    local best_file=""
    local best_ver=""
    local prev_nullglob
    prev_nullglob="$(shopt -p nullglob || true)"
    shopt -s nullglob
    local files=( ${pattern} )
    eval "${prev_nullglob}"

    for f in "${files[@]}"; do
        [[ -f "${f}" ]] || continue
        local ver
        ver="$(dpkg-deb -f "${f}" Version 2>/dev/null || true)"
        [[ -n "${ver}" ]] || continue
        if [[ -z "${best_file}" ]] || dpkg --compare-versions "${ver}" gt "${best_ver}"; then
            best_file="${f}"
            best_ver="${ver}"
        fi
    done

    if [[ -n "${best_file}" ]]; then
        printf '%s\n%s\n' "${best_file}" "${best_ver}"
    fi
}

resolve_packages() {
    MAIN_DEB=""
    MAIN_VER=""
    GREETER_DEB=""
    GREETER_VER=""
    WP_DEBS=()

    local info
    info="$(latest_deb_matching "${DIST_DIR}/lunar-de_*_amd64.deb" || true)"
    if [[ -n "${info}" ]]; then
        MAIN_DEB="$(printf '%s\n' "${info}" | sed -n '1p')"
        MAIN_VER="$(printf '%s\n' "${info}" | sed -n '2p')"
    fi

    local ginfo
    ginfo="$(latest_deb_matching "${DIST_DIR}/lunar-greeter_*_all.deb" || true)"
    if [[ -n "${ginfo}" ]]; then
        GREETER_DEB="$(printf '%s\n' "${ginfo}" | sed -n '1p')"
        GREETER_VER="$(printf '%s\n' "${ginfo}" | sed -n '2p')"
    fi

    local i wp_info wp_file
    for i in 1 2 3; do
        wp_info="$(latest_deb_matching "${DIST_DIR}/lunar-de-wallpapers-${i}_*_all.deb" || true)"
        if [[ -n "${wp_info}" ]]; then
            wp_file="$(printf '%s\n' "${wp_info}" | sed -n '1p')"
            WP_DEBS+=("${wp_file}")
        fi
    done
}

detect_gpg_key() {
    if [[ -n "${LUNAR_GPG_KEY:-}" ]]; then
        if ! gpg --list-secret-keys "${LUNAR_GPG_KEY}" >/dev/null 2>&1; then
            echo "[lunar-update] Error: Secret GPG key '${LUNAR_GPG_KEY}' not found in keyring." >&2
            exit 1
        fi
        printf '%s\n' "${LUNAR_GPG_KEY}"
        return 0
    fi

    gpg --list-secret-keys --with-colons 2>/dev/null | awk -F: '
        $1 == "sec" { in_sec = 1; cur_fpr = ""; next }
        $1 == "ssb" { in_sec = 0; next }
        $1 == "fpr" && in_sec && cur_fpr == "" {
            cur_fpr = $10
            if (first_fpr == "") first_fpr = cur_fpr
            next
        }
        $1 == "uid" && in_sec && cur_fpr != "" {
            if ($10 ~ /Lunar DE/) {
                preferred = cur_fpr
                exit
            }
        }
        END {
            if (preferred != "") print preferred
            else if (first_fpr != "") print first_fpr
        }
    '
}

resolve_packages

if [[ "${DO_BUILD}" -eq 1 || -z "${MAIN_DEB}" ]]; then
    if [[ -z "${BUILD_VERSION}" ]]; then
        BUILD_VERSION="${MAIN_VER:-1.2.14}"
    fi
    log "Building Debian package(s) version ${BUILD_VERSION}..."
    if [[ "${REBUILD_WALLPAPERS}" -eq 1 ]]; then
        run_cmd "${ROOT_DIR}/scripts/build_deb.sh" "${BUILD_VERSION}"
    else
        run_cmd "${ROOT_DIR}/scripts/build_deb.sh" --no-wallpapers "${BUILD_VERSION}"
    fi
    if [[ -x "${ROOT_DIR}/scripts/build_greeter_deb.sh" ]]; then
        run_cmd "${ROOT_DIR}/scripts/build_greeter_deb.sh" "${BUILD_VERSION}"
    fi
    if [[ "${DRY_RUN}" -eq 0 ]]; then
        resolve_packages
    fi
fi

if [[ -z "${MAIN_DEB}" || ! -f "${MAIN_DEB}" ]]; then
    echo "[lunar-update] Error: No lunar-de_*_amd64.deb found in ${DIST_DIR}." >&2
    echo "[lunar-update] Run with --build to generate it first." >&2
    exit 1
fi

if [[ ${#WP_DEBS[@]} -lt 3 ]]; then
    log "Warning: Expected 3 wallpaper packs in ${DIST_DIR}, found ${#WP_DEBS[@]}."
fi

LUNAR_GPG_KEY="$(detect_gpg_key || true)"
if [[ -z "${LUNAR_GPG_KEY}" ]]; then
    echo "[lunar-update] Error: No secret GPG key found for signing the APT repo." >&2
    echo "[lunar-update] Example: gpg --quick-generate-key 'Lunar DE <lunar@users.noreply.github.com>' rsa4096 sign 2y" >&2
    exit 1
fi

log "Resolved latest package: $(basename "${MAIN_DEB}") (version ${MAIN_VER})"
if [[ -n "${GREETER_DEB}" ]]; then
    log "Resolved optional greeter package: $(basename "${GREETER_DEB}") (version ${GREETER_VER})"
fi
for wp in ${WP_DEBS[@]+"${WP_DEBS[@]}"}; do
    log "Resolved wallpaper pack: $(basename "${wp}")"
done
log "Using GPG key: ${LUNAR_GPG_KEY}"

# ---------------------------------------------------------------------------
# 1. Update local APT repository (docs/apt)
# ---------------------------------------------------------------------------
log "Updating APT repository in ${APT_DIR}..."
PUBLISH_DEBS=("${MAIN_DEB}")
if [[ -n "${GREETER_DEB}" ]]; then
    PUBLISH_DEBS+=("${GREETER_DEB}")
fi
for wp in ${WP_DEBS[@]+"${WP_DEBS[@]}"}; do
    PUBLISH_DEBS+=("${wp}")
done
run_cmd env "LUNAR_GPG_KEY=${LUNAR_GPG_KEY}" \
    "${ROOT_DIR}/scripts/publish_apt.sh" "${PUBLISH_DEBS[@]}"

if [[ "${DO_PUSH}" -eq 1 ]]; then
    BRANCH="$(git -C "${ROOT_DIR}" branch --show-current 2>/dev/null || echo main)"
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        log "Would commit docs/ (APT repo & website) and push branch '${BRANCH}' to origin:"
        run_cmd git -C "${ROOT_DIR}" add -- docs/apt docs/index.html docs/assets/live
        run_cmd git -C "${ROOT_DIR}" commit --only -m "release: publish lunar-de ${MAIN_VER}" -- docs/apt docs/index.html docs/assets/live
        run_cmd git -C "${ROOT_DIR}" push origin "${BRANCH}"
    else
        DOCS_CHANGES="$(git -C "${ROOT_DIR}" status --porcelain -- docs/apt docs/index.html docs/assets/live)"
        if [[ -n "${DOCS_CHANGES}" ]]; then
            log "Committing updated docs/ (APT repo & website) and pushing to origin/${BRANCH}..."
            run_cmd git -C "${ROOT_DIR}" add -- docs/apt docs/index.html docs/assets/live
            run_cmd git -C "${ROOT_DIR}" commit --only -m "release: publish lunar-de ${MAIN_VER}" -- docs/apt docs/index.html docs/assets/live
            run_cmd git -C "${ROOT_DIR}" push origin "${BRANCH}"
        else
            log "No changes in docs/ to commit."
        fi
    fi
fi

# ---------------------------------------------------------------------------
# 2. Install latest Lunar DE & upgrade all system components
# ---------------------------------------------------------------------------
INSTALL_DEBS=(${WP_DEBS[@]+"${WP_DEBS[@]}"} "${MAIN_DEB}")
if [[ -n "${GREETER_DEB}" ]] && dpkg-query -W -f='${Status}\n' lunar-greeter 2>/dev/null | grep -q "install ok installed"; then
    log "Upgrading already-installed optional lunar-greeter (${GREETER_VER})..."
    INSTALL_DEBS+=("${GREETER_DEB}")
fi

HELPER_BIN="/usr/local/sbin/lunar-install-release"
USE_HELPER=0
if [[ -x "${HELPER_BIN}" && "$(stat -c '%u:%g' "${HELPER_BIN}" 2>/dev/null || true)" == "0:0" ]]; then
    if [[ "${DRY_RUN}" -eq 1 ]] || sudo -n "${HELPER_BIN}" --check >/dev/null 2>&1; then
        USE_HELPER=1
    fi
fi

if [[ "${USE_HELPER}" -eq 1 ]]; then
    log "Installing Lunar DE ${MAIN_VER} via scoped helper ${HELPER_BIN}..."
    HELPER_ARGS=()
    if [[ "${DO_SYSTEM_UPGRADE}" -eq 0 ]]; then
        HELPER_ARGS+=(--no-system-upgrade)
    fi
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        run_cmd sudo -n "${HELPER_BIN}" --dry-run "${HELPER_ARGS[@]}" "${INSTALL_DEBS[@]}"
    else
        sudo -n "${HELPER_BIN}" "${HELPER_ARGS[@]}" "${INSTALL_DEBS[@]}"
    fi

    if [[ "${DO_SYSTEM_UPGRADE}" -eq 1 ]] && command -v flatpak >/dev/null 2>&1; then
        log "Updating Flatpak applications/runtimes..."
        if [[ "${DRY_RUN}" -eq 1 ]]; then
            run_cmd flatpak update -y
        else
            flatpak update -y || true
        fi
    fi
else
    if [[ "${DRY_RUN}" -eq 0 ]]; then
        log "Requesting sudo credentials for system installation & upgrades..."
        sudo -v
    else
        run_cmd sudo -v
    fi

    if [[ -f "${APT_DIR}/lunar-archive-keyring.gpg" || "${DRY_RUN}" -eq 1 ]]; then
        log "Refreshing APT keyring and repository source..."
        run_cmd sudo install -Dm644 "${APT_DIR}/lunar-archive-keyring.gpg" /usr/share/keyrings/lunar-archive-keyring.gpg
    fi

    if [[ "${DRY_RUN}" -eq 1 ]]; then
        printf '[dry-run] + write %s to /etc/apt/sources.list.d/lunar-de.list\n' "${REPO_SOURCE_LINE}"
    else
        printf '%s\n' "${REPO_SOURCE_LINE}" | sudo tee /etc/apt/sources.list.d/lunar-de.list >/dev/null
        sudo chmod 0644 /etc/apt/sources.list.d/lunar-de.list
    fi

    STALE_LOCAL=()
    for bin_name in lunar-wm lunar-panel lunar-notify lunar-gl-wallpaper lunar-clip-daemon lunar-services lunar-widgets luna lunar-session lunar-debug lunar-restart-update lunar-displays lunar-settings lunar-capture lunar-win lunar-live-wallpaper lunar-desktop-action lunar-terminal lunar-connect lunar-api lunar-sandbox lunar-osd-action lunar-scripts lunar-tray-watcher lunar-lock lunar-clip lunar-overview lunar-whats-new lunar-greeter-admin lunar-greeter lunar-cursor lunar-theme-sync lunar-pip lunar-profiles lunar-gamemode; do
        if [[ -e "/usr/local/bin/${bin_name}" ]]; then
            STALE_LOCAL+=("/usr/local/bin/${bin_name}")
        fi
    done
    if [[ ${#STALE_LOCAL[@]} -gt 0 ]]; then
        log "Removing shadowing /usr/local/bin binaries so /usr/bin takes precedence..."
        run_cmd sudo rm -f "${STALE_LOCAL[@]}"
    fi

    log "Refreshing APT package lists..."
    run_cmd sudo apt-get update

    log "Installing Lunar DE ${MAIN_VER} packages..."
    run_cmd sudo env LUNAR_SKIP_POSTINST_RESTART=1 apt-get install -y --reinstall --allow-downgrades "${INSTALL_DEBS[@]}"

    if [[ "${DO_SYSTEM_UPGRADE}" -eq 1 ]]; then
        log "Upgrading all system packages..."
        run_cmd sudo apt-get full-upgrade -y
        run_cmd sudo apt-get autoremove -y

        if command -v flatpak >/dev/null 2>&1; then
            log "Updating Flatpak applications/runtimes..."
            if [[ "${DRY_RUN}" -eq 1 ]]; then
                run_cmd flatpak update -y
            else
                flatpak update -y || true
            fi
        fi

        if command -v snap >/dev/null 2>&1; then
            log "Refreshing Snap packages..."
            if [[ "${DRY_RUN}" -eq 1 ]]; then
                run_cmd sudo snap refresh
            else
                sudo snap refresh || true
            fi
        fi
    fi

    log "Refreshing desktop databases and systemd units..."
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        run_cmd sudo update-desktop-database /usr/share/applications
        run_cmd sudo gtk-update-icon-cache -q /usr/share/icons/hicolor
        run_cmd sudo rm -f /etc/systemd/system/multi-user.target.wants/lunar-de-autoupdate.service
        run_cmd sudo systemctl disable lunar-de-autoupdate.service
        run_cmd sudo systemctl daemon-reload
        run_cmd sudo systemctl enable --now lunar-de-autoupdate.timer
    else
        command -v update-desktop-database >/dev/null 2>&1 && sudo update-desktop-database /usr/share/applications || true
        command -v gtk-update-icon-cache >/dev/null 2>&1 && sudo gtk-update-icon-cache -q /usr/share/icons/hicolor || true
        if command -v systemctl >/dev/null 2>&1 && [[ -d /run/systemd/system ]]; then
            sudo rm -f /etc/systemd/system/multi-user.target.wants/lunar-de-autoupdate.service || true
            sudo systemctl disable lunar-de-autoupdate.service >/dev/null 2>&1 || true
            sudo systemctl daemon-reload || true
            sudo systemctl enable --now lunar-de-autoupdate.timer || true
        fi
    fi
fi

# ---------------------------------------------------------------------------
# 3. Sync Antigravity plugin
# ---------------------------------------------------------------------------
PLUGIN_SRC="${ROOT_DIR}/antigravity-plugin/lunar-de"
PLUGIN_DST="${HOME}/.gemini/config/plugins/lunar-de"
if [[ -d "${PLUGIN_SRC}" && -d "${HOME}/.gemini/config/plugins" ]]; then
    log "Syncing Antigravity Lunar DE plugin to ${PLUGIN_DST}..."
    run_cmd mkdir -p "${PLUGIN_DST}"
    run_cmd cp -a "${PLUGIN_SRC}/." "${PLUGIN_DST}/"
    run_cmd chmod 0755 "${PLUGIN_DST}/scripts/lunar_mcp.py"
    if [[ -f "${PLUGIN_DST}/scripts/backends/a11y_worker.py" ]]; then
        run_cmd chmod 0755 "${PLUGIN_DST}/scripts/backends/a11y_worker.py"
    fi
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        printf '[dry-run] + write %s/mcp_config.json pointing to %s/scripts/lunar_mcp.py\n' "${PLUGIN_DST}" "${PLUGIN_DST}"
    else
        cat > "${PLUGIN_DST}/mcp_config.json" <<EOF
{
  "mcpServers": {
    "lunar-de": {
      "command": "python3",
      "args": [
        "${PLUGIN_DST}/scripts/lunar_mcp.py"
      ]
    }
  }
}
EOF
    fi
fi

# ---------------------------------------------------------------------------
# 4. Live-reload running Lunar DE session
# ---------------------------------------------------------------------------
if [[ "${DO_RESTART}" -eq 1 && "${LUNAR_XEPHYR:-0}" != "1" ]]; then
    if pgrep -x lunar-wm >/dev/null 2>&1 || pgrep -x lunar-panel >/dev/null 2>&1; then
        PANEL_PID="$(pgrep -xo lunar-panel 2>/dev/null || true)"
        log "Live-reloading active Lunar DE session (panel PID: ${PANEL_PID:-none})..."
        if [[ -n "${PANEL_PID}" ]]; then
            run_cmd /usr/bin/lunar-restart-update --no-apt --panel-pid "${PANEL_PID}"
        else
            run_cmd /usr/bin/lunar-restart-update --no-apt
        fi
    fi
fi

log "Done! Lunar DE ${MAIN_VER} is installed and APT repo (${APT_DIR}) is updated."
if [[ "${DO_PUSH}" -eq 0 ]]; then
    log "Note: docs/apt was updated locally. Re-run with '--push' or 'git push' to publish it to GitHub Pages."
fi
