#!/bin/sh
# Optional test with a compositor that advertises fractional-scale-v1.
# Run unprivileged, e.g. runuser -u nobody -- sh linux/fractional-smoke.sh
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export HOME="$tmp" XDG_RUNTIME_DIR="$tmp" XDG_CONFIG_HOME="$tmp/config"
export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1
unset DISPLAY WAYLAND_DISPLAY SWAYSOCK FULLBLEED_SOCKET
printf 'output * mode 1920x1080 scale 1.25\n' >"$tmp/config.sway"
echo '# Fractional scale' >"$tmp/Scale.md"
dbus-run-session -- sh -eu <<'SESSION'
sway -c "$HOME/config.sway" >"$HOME/sway.log" 2>&1 &
server=$!
trap 'kill "$server" 2>/dev/null || true' EXIT
timeout 10 sh -c 'until ls "$HOME"/wayland-*[0-9] >/dev/null 2>&1; do sleep .1; done' || { cat "$HOME/sway.log"; exit 1; }
export WAYLAND_DISPLAY=$(basename "$HOME"/wayland-*[0-9])
export SWAYSOCK=$(ls "$HOME"/sway-ipc*.sock)
WAYLAND_DEBUG=client .build/linux/fullbleed open "$HOME/Scale.md" >"$HOME/log" 2>&1 &
pid=$!
trap 'kill "$pid" "$server" 2>/dev/null || true' EXIT
for scale in 150 180 120; do
    case "$scale" in
        180) swaymsg output '*' scale 1.5 ;;
        120) swaymsg output '*' scale 1 ;;
    esac
    timeout 15 sh -c 'until grep -Eq "wp_fractional_scale_v1.*preferred_scale\\($1\\)" "$HOME/log"; do sleep .2; done' sh "$scale" || {
        tail -30 "$HOME/log"; exit 1;
    }
    sleep 1
    kill -0 "$pid"
done
grep -E 'wp_fractional_scale_v1.*preferred_scale|wp_viewport.*set_destination|wl_surface.*set_buffer_scale' "$HOME/log"
grep -q 'wp_viewport.*set_destination(' "$HOME/log"
if grep -E 'wl_display.*error\(|blood trap' "$HOME/log"; then exit 1; fi
SESSION
