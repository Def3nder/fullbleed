#!/bin/sh
# Real GPU uploads and viewport changes, independent of a user's session.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export HOME="$tmp" XDG_CONFIG_HOME="$tmp/config" XDG_RUNTIME_DIR="$tmp"
export FULLBLEED_FILE_DIALOG=path
unset WAYLAND_DISPLAY FULLBLEED_SOCKET
mkdir -p "$XDG_CONFIG_HOME/fullbleed"
printf '{"theme":"Dark","agent":"off"}\n' >"$XDG_CONFIG_HOME/fullbleed/settings.json"
convert -delay 20 -size 2400x1360 xc:red xc:blue -loop 0 "$tmp/first.gif"
convert -delay 20 -size 2400x1520 xc:lime xc:yellow -loop 0 "$tmp/last.gif"
for i in $(seq 1 33); do
    if [ "$i" -gt 29 ]; then src=last; else src=first; fi
    cp "$tmp/$src.gif" "$tmp/$i.gif"
    printf '![%s](%s.gif)\n\n' "$i" "$i" >>"$tmp/Gallery.md"
done
xvfb-run -a -s '-screen 0 1440x1000x24' sh -eu <<'SESSION'
.build/linux/fullbleed open "$HOME/Gallery.md" &
pid=$!
trap 'kill "$pid" 2>/dev/null || true' EXIT
id=$(timeout 18 xdotool search --sync --onlyvisible --name FullBleed | head -1)
xdotool windowfocus "$id"
sleep 1
test_frames() {
    a=0 b=0
    for i in $(seq 1 25); do
        rgb=$(import -window "$id" -crop 1x1+260+240 -depth 8 txt:- | tail -1)
        case "$rgb" in
            *"$1"*) a=1 ;;
            *"$2"*) b=1 ;;
        esac
        if [ "$a$b" = 11 ]; then grep -E 'VmRSS|VmHWM' "/proc/$pid/status"; return; fi
        sleep .1
    done
    echo "Expected $1 and $2, got $rgb ($a$b)" >&2
    import -window "$id" .build/linux/gif-failed.png
    exit 1
}
xdotool key ctrl+3
sleep 1
test_frames FF0000 0000FF
# The zoomed view must keep animating. Copy still produces a PNG.
xdotool mousemove --window "$id" 260 240 click 1
sleep .4
test_frames FF0000 0000FF
xdotool key ctrl+c
sleep .6
timeout 5 xclip -selection clipboard -o -target image/png > "$HOME/copied.png"
test "$(identify -format '%m' "$HOME/copied.png")" = PNG
xdotool key Escape
sleep .3
xdotool mousemove --window "$id" 400 300 click --repeat 700 --delay 6 5
sleep 1
test_frames 00FF00 FFFF00
# Evicting the first picture's texture must not drop its export snapshot.
xdotool key ctrl+shift+e
sleep .6
xdotool key Return
timeout 20 sh -c 'until [ -s "$HOME/Gallery.html" ]; do sleep .2; done'
grep -Fq 'alt="1" src="data:image/png;base64,' "$HOME/Gallery.html"
xdotool mousemove --window "$id" 400 300 click --repeat 700 --delay 6 4
sleep 1
test_frames FF0000 0000FF
xdotool key ctrl+4
sleep 1
test_frames FF0000 0000FF
echo 'GIF playback in Preview, zoom, PNG copy, export, scrolling through 33 GIFs and back, and Visual passed.'
SESSION
