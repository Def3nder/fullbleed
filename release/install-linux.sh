#!/usr/bin/env bash
# Per-user install for the portable archive. File associations stay opt-in.
set -euo pipefail
cd -- "$(dirname -- "$0")"
prefix="${HOME:?}/.local"
data="${XDG_DATA_HOME:-$prefix/share}"
dest="$prefix/opt/fullbleed"
exe="$dest/bin/fullbleed"
link="$prefix/bin/fullbleed"
if [[ $HOME != /* || $data != /* || $HOME == *[[:cntrl:]]* ]]; then
    echo "FullBleed needs an absolute home and data directory." >&2
    exit 1
fi
install -Dm755 bin/fullbleed "$exe"
install -Dm644 lib/fullbleed/libwgpu_native.so "$dest/lib/fullbleed/libwgpu_native.so"
install -Dm644 -t "$dest/share/doc/fullbleed" share/doc/fullbleed/*
for icon in share/icons/hicolor/*/apps/fullbleed.png; do
    install -Dm644 "$icon" "$data/${icon#share/}"
done
sh ./refresh-icons.sh "$data/icons/hicolor"
mkdir -p "$prefix/bin" "$data/applications"
if [[ ! -e $link && ! -L $link ]]; then
    ln -s "$exe" "$link"
elif [[ ! $link -ef $exe ]]; then
    echo "Keeping existing $link. Use $exe for the CLI." >&2
fi

# Desktop entries unescape twice, first as strings and then as Exec arguments.
quoted=$(printf '%s' "$exe" | sed 's/["`$\\]/\\&/g;s/\\/\\\\/g;s/%/%%/g')
for entry in share/applications/fullbleed*.desktop; do
    while IFS= read -r line; do
        case "$line" in
            'Exec=fullbleed '*) printf 'Exec="%s"%s\n' "$quoted" "${line#Exec=fullbleed}" ;;
            *) printf '%s\n' "$line" ;;
        esac
    done <"$entry" >"$data/applications/${entry##*/}"
done
if command -v update-desktop-database >/dev/null; then
    update-desktop-database "$data/applications"
fi
echo "Installed FullBleed in $dest. Open Settings → General to choose it for Markdown."
