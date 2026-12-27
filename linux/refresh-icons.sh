#!/bin/sh
# A pre-existing hicolor cache can hide newly installed icons from GNOME.
# A desktop without GTK can still use the installed PNGs directly.
for tool in gtk4-update-icon-cache gtk-update-icon-cache; do
    if command -v "$tool" >/dev/null && "$tool" -f -t "$1"; then
        exit 0
    fi
done
if [ -f "$1/icon-theme.cache" ]; then
    echo "FullBleed installed, but the desktop icon cache could not be refreshed." >&2
fi
