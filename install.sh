#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${HOME}/.local"

for command_name in cmake pkg-config; do
    if ! command -v "$command_name" >/dev/null 2>&1; then
        printf 'Missing command: %s\n' "$command_name" >&2
        exit 1
    fi
done

if ! pkg-config --exists gtk+-3.0 gtksourceview-4; then
    cat >&2 <<'MESSAGE'
Rook needs GTK 3 and GtkSourceView 4 development packages.
On Linux Mint / Ubuntu / Debian, install them with:

  sudo apt install build-essential cmake ninja-build pkg-config libgtk-3-dev libgtksourceview-4-dev libvte-2.91-dev
MESSAGE
    exit 1
fi

if ! pkg-config --exists vte-2.91; then
    printf '%s\n' 'Note: VTE not found. The integrated terminal will be disabled.' >&2
    printf '%s\n' 'Install libvte-2.91-dev and run install.sh again to enable it.' >&2
fi

"$ROOT/build.sh"
cmake --install "$ROOT/build" --prefix "$PREFIX"

APP_DIR="$PREFIX/share/applications"
BIN="$PREFIX/bin/rook-c-studio"
DESKTOP_DIR="$(xdg-user-dir DESKTOP 2>/dev/null || true)"
if [[ -z "$DESKTOP_DIR" ]]; then
    DESKTOP_DIR="$HOME/Desktop"
fi
mkdir -p "$APP_DIR" "$DESKTOP_DIR"

write_launcher() {
    local destination="$1"
    cat > "$destination" <<DESKTOP
[Desktop Entry]
Type=Application
Name=Rook C Studio
Comment=Native C editor, project builder and terminal
Exec="$BIN"
TryExec="$BIN"
Icon=dev.rook.CStudio
Terminal=false
Categories=Development;IDE;TextEditor;
StartupNotify=true
DESKTOP
    chmod +x "$destination"
}

write_launcher "$APP_DIR/rook-c-studio.desktop"
write_launcher "$DESKTOP_DIR/Rook C Studio.desktop"

if command -v gio >/dev/null 2>&1; then
    gio set "$DESKTOP_DIR/Rook C Studio.desktop" metadata::trusted true 2>/dev/null || true
fi
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$APP_DIR" >/dev/null 2>&1 || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f "$PREFIX/share/icons/hicolor" >/dev/null 2>&1 || true
fi

printf '\nRook C Studio is installed.\n'
printf 'Launch it from the application menu or run:\n  %s\n' "$BIN"
printf 'Desktop shortcut: %s/Rook C Studio.desktop\n' "$DESKTOP_DIR"
