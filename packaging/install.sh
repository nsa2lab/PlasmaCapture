#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${1:-${SCRIPT_DIR}/../build}"
BIN_DIR="${HOME}/.local/bin"
APP_DIR="${HOME}/.local/share/applications"
SYSTEMD_DIR="${HOME}/.config/systemd/user"
LIB_DIR="${HOME}/.local/lib/plasmacapture"

mkdir -p "${BIN_DIR}" "${APP_DIR}" "${SYSTEMD_DIR}" "${LIB_DIR}"

for bin in plasmacapture plasmacapture-ui plasmacapture-shot plasmacapture-ocr plasmacapture-translate plasmacapture-aec; do
  if [[ -x "${BUILD_DIR}/${bin}" ]]; then
    install -Dm755 "${BUILD_DIR}/${bin}" "${BIN_DIR}/${bin}"
  fi
done

if [[ -f "${BUILD_DIR}/libspa-aec-dtln.so" ]]; then
  install -Dm755 "${BUILD_DIR}/libspa-aec-dtln.so" "${LIB_DIR}/libspa-aec-dtln.so"
fi

shopt -s nullglob
ort_libs=("${BUILD_DIR}"/libonnxruntime.so*)
if (( ${#ort_libs[@]} > 0 )); then
  cp -a "${ort_libs[@]}" "${LIB_DIR}/"
fi
shopt -u nullglob

sed "s|^Exec=plasmacapture |Exec=${BIN_DIR}/plasmacapture |g" \
  "${SCRIPT_DIR}/org.plasmacapture.PlasmaCapture.desktop" > "${APP_DIR}/org.plasmacapture.PlasmaCapture.desktop"

install -Dm644 "${SCRIPT_DIR}/plasmacapture.service" "${SYSTEMD_DIR}/plasmacapture.service"

if command -v kbuildsycoca6 >/dev/null 2>&1; then
  kbuildsycoca6 --noincremental >/dev/null 2>&1 || true
fi

# Create default config (or upgrade an untouched legacy default that left OCR off),
# while preserving any user-customized config.ini.
CONFIG_PATH="$("${BIN_DIR}/plasmacapture" config-path)"

if command -v systemctl >/dev/null 2>&1; then
  systemctl --user daemon-reload || true
  if systemctl --user is-active --quiet plasmacapture.service; then
    systemctl --user restart plasmacapture.service || true
  else
    pkill -u "$(id -u)" -f '(^|/)plasmacapture daemon$' >/dev/null 2>&1 || true
    systemctl --user enable --now plasmacapture.service || true
  fi
else
  pkill -u "$(id -u)" -f '(^|/)plasmacapture daemon$' >/dev/null 2>&1 || true
fi

echo "Installed PlasmaCapture to ${BIN_DIR}"
echo "Config file: ${CONFIG_PATH}"
echo "Assign shortcuts in KDE System Settings -> Keyboard -> Shortcuts -> Add New -> Application -> PlasmaCapture"
