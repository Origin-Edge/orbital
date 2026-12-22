#!/usr/bin/env bash
set -euo pipefail

# Orbital Universal One-Line Installer
# Supports: Linux (x86_64). Windows: Microsoft Store (https://apps.microsoft.com/detail/9NCD7MMCW569)
# Usage: curl -fsSL https://raw.githubusercontent.com/Origin-Edge/orbital/main/install.sh | bash

BOLD='\033[1m'
CYAN='\033[0;36m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
RED='\033[0;31m'
NC='\033[0m'

REPO="kefy266/orbital"
RELEASE_URL="https://github.com/${REPO}/releases/latest/download"

printf "${BOLD}${CYAN}✦ Orbital Kurulumu Başlatılıyor...${NC}\n"

OS="$(uname -s)"
ARCH="$(uname -m)"

if [ "$OS" = "Linux" ]; then
  printf "${CYAN}→ İşletim Sistemi:${NC} Linux (%s)\n" "$ARCH"
  TARGET_DIR="${HOME}/.local/bin"
  mkdir -p "$TARGET_DIR"
  TARGET_BIN="${TARGET_DIR}/orbital"

  printf "${CYAN}→ Orbital AppImage indiriliyor...${NC}\n"
  curl -fSL --progress-bar "${RELEASE_URL}/Orbital-x86_64.AppImage" -o "$TARGET_BIN"
  chmod +x "$TARGET_BIN"

  DESKTOP_DIR="${HOME}/.local/share/applications"
  mkdir -p "$DESKTOP_DIR"
  cat > "${DESKTOP_DIR}/orbital.desktop" << 'EOF'
[Desktop Entry]
Type=Application
Name=Orbital
Exec=orbital
Icon=orbital
Categories=Development;Utility;
Comment=AI-powered code assistant
Terminal=false
EOF

  printf "${GREEN}✓ Orbital başarıyla kuruldu: %s${NC}\n" "$TARGET_BIN"
  printf "${BOLD}${CYAN}→ Orbital başlatılıyor...${NC}\n"
  nohup "$TARGET_BIN" >/dev/null 2>&1 &

else
  printf "${RED}Hata: Desteklenmeyen işletim sistemi: %s${NC}\n" "$OS"
  exit 1
fi

printf "\n${BOLD}${GREEN}✦ Orbital hazır! İyi çalışmalar.${NC}\n"
