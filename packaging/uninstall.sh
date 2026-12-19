#!/usr/bin/env bash
set -euo pipefail

BIN_DIR="${HOME}/.local/bin"
APP_DIR="${HOME}/.local/share/applications"
SYSTEMD_DIR="${HOME}/.config/systemd/user"
LIB_DIR="${HOME}/.local/lib/plasmacapture"

if command -v systemctl >/dev/null 2>&1; then
  systemctl --user disable --now plasmacapture.service >/dev/null 2>&1 || true
fi

for bin in plasmacapture plasmacapture-ui plasmacapture-shot plasmacapture-ocr plasmacapture-aec; do
  rm -f "${BIN_DIR}/${bin}"
done

rm -rf "${LIB_DIR}"
rm -f "${APP_DIR}/org.plasmacapture.PlasmaCapture.desktop"
rm -f "${SYSTEMD_DIR}/plasmacapture.service"

if command -v systemctl >/dev/null 2>&1; then
  systemctl --user daemon-reload >/dev/null 2>&1 || true
fi

if command -v kbuildsycoca6 >/dev/null 2>&1; then
  kbuildsycoca6 --noincremental >/dev/null 2>&1 || true
fi

echo "Uninstalled PlasmaCapture from user directories (config preserved at ~/.config/plasmacapture/config.ini)."
