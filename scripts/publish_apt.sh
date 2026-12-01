#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PAGES_DIR="${ROOT_DIR}/docs"
DEBS=()

if [[ $# -eq 0 ]]; then
    MAIN_DEB="$(ls -t "${ROOT_DIR}/dist"/lunar-de_*_amd64.deb 2>/dev/null | head -n1 || true)"
    [[ -n "${MAIN_DEB}" ]] && DEBS+=("${MAIN_DEB}")
    for i in 1 2 3; do
        WP_DEB="$(ls -t "${ROOT_DIR}/dist"/lunar-de-wallpapers-${i}_*_all.deb 2>/dev/null | head -n1 || true)"
        [[ -n "${WP_DEB}" ]] && DEBS+=("${WP_DEB}")
    done
    GREETER_DEB="$(ls -t "${ROOT_DIR}/dist"/lunar-greeter_*_all.deb 2>/dev/null | head -n1 || true)"
    [[ -n "${GREETER_DEB}" ]] && DEBS+=("${GREETER_DEB}")
else
    for arg in "$@"; do
        if [[ -d "${arg}" ]]; then
            PAGES_DIR="${arg}"
        else
            DEBS+=("${arg}")
        fi
    done
fi

if [[ ${#DEBS[@]} -eq 0 ]]; then
    echo "[lunar] Error: No .deb package found. Pass .deb path(s) or run ./scripts/build_deb.sh first." >&2
    exit 1
fi
for d in "${DEBS[@]}"; do
    if [[ ! -f "${d}" ]]; then
        echo "[lunar] Error: Package not found: ${d}" >&2
        exit 1
    fi
done

for tool in dpkg-scanpackages apt-ftparchive gpg gzip; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[lunar] Error: Required tool '${tool}' not found in PATH." >&2
        exit 1
    fi
done

if [[ -z "${LUNAR_GPG_KEY:-}" ]]; then
    echo "[lunar] Error: Set LUNAR_GPG_KEY to your local GPG key ID or fingerprint before publishing." >&2
    echo "[lunar] Example: gpg --quick-generate-key 'Lunar DE Repo <lunar@users.noreply.github.com>' rsa4096 sign 2y" >&2
    exit 1
fi

if ! gpg --list-secret-keys "${LUNAR_GPG_KEY}" >/dev/null 2>&1; then
    echo "[lunar] Error: Secret GPG key '${LUNAR_GPG_KEY}' not found in local keyring." >&2
    exit 1
fi

APT_DIR="${PAGES_DIR}/apt"
POOL_DIR="${APT_DIR}/pool/main"
BIN_DIR="${APT_DIR}/dists/noble/main/binary-amd64"
DIST_DIR="${APT_DIR}/dists/noble"

mkdir -p "${POOL_DIR}" "${BIN_DIR}"
for d in "${DEBS[@]}"; do
    cp -f "${d}" "${POOL_DIR}/"
done

(
    cd "${APT_DIR}"
    dpkg-scanpackages --arch amd64 --multiversion pool/main > "${BIN_DIR}/Packages"
    gzip -9c "${BIN_DIR}/Packages" > "${BIN_DIR}/Packages.gz"
)

(
    cd "${DIST_DIR}"
    rm -f Release Release.gpg InRelease
    apt-ftparchive \
        -o APT::FTPArchive::Release::Origin="Lunar DE" \
        -o APT::FTPArchive::Release::Label="Lunar DE" \
        -o APT::FTPArchive::Release::Suite="noble" \
        -o APT::FTPArchive::Release::Codename="noble" \
        -o APT::FTPArchive::Release::Architectures="amd64" \
        -o APT::FTPArchive::Release::Components="main" \
        release . > Release

    gpg --batch --yes --default-key "${LUNAR_GPG_KEY}" -abs -o Release.gpg Release
    gpg --batch --yes --default-key "${LUNAR_GPG_KEY}" --clearsign -o InRelease Release
)

gpg --batch --yes --export "${LUNAR_GPG_KEY}" > "${APT_DIR}/lunar-archive-keyring.gpg"
touch "${PAGES_DIR}/.nojekyll"

echo "[lunar] Published APT repository into ${APT_DIR}"
echo "[lunar]   Keyring:  ${APT_DIR}/lunar-archive-keyring.gpg"
echo "[lunar]   Packages: ${BIN_DIR}/Packages(.gz)"
echo "[lunar]   Signed:   ${DIST_DIR}/InRelease & Release.gpg"
