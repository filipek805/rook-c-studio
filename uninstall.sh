#!/usr/bin/env bash
set -euo pipefail

PREFIX="${HOME}/.local"
DESKTOP_DIR="$(xdg-user-dir DESKTOP 2>/dev/null || true)"
if [[ -z "$DESKTOP_DIR" ]]; then
    DESKTOP_DIR="$HOME/Desktop"
fi

rm -f "$PREFIX/bin/rook-c-studio"
rm -f "$PREFIX/share/applications/rook-c-studio.desktop"
rm -f "$PREFIX/share/rook-c-studio/rook.css"
rm -f "$PREFIX/share/icons/hicolor/scalable/apps/dev.rook.CStudio.svg"
rm -f "$DESKTOP_DIR/Rook C Studio.desktop"

if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$PREFIX/share/applications" >/dev/null 2>&1 || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f "$PREFIX/share/icons/hicolor" >/dev/null 2>&1 || true
fi

printf 'Rook C Studio has been removed from %s.\n' "$PREFIX"
printf 'User settings in %s/rook-c-studio were kept.\n' "${XDG_CONFIG_HOME:-$HOME/.config}"
