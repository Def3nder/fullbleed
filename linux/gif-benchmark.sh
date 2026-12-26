#!/bin/sh
# Run after make linux-package, with the dependencies in linux/Dockerfile.
# Measure the app alone, including its Vulkan driver, in a private desktop.
set -eu
unset WAYLAND_DISPLAY DISPLAY FULLBLEED_SOCKET
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export HOME="$tmp" XDG_CONFIG_HOME="$tmp/config" XDG_RUNTIME_DIR="$tmp"
export APP="${1:-.build/linux/fullbleed}"
test -x "$APP"
mkdir -p "$XDG_CONFIG_HOME/fullbleed"
echo '{"agent":"off","theme":"Dark","remote_images":false}' > "$XDG_CONFIG_HOME/fullbleed/settings.json"

# Full canvas changes, 16 frames, 60 ms delay. Distinct file paths prevent
# document-level deduplication. Exclude fixture generation from the sample.
set --
for n in $(seq 1 16); do
    set -- "$@" '(' -size 2400x1440 gradient:'#2e3042-#766076' -fill '#c6395a' \
        -draw "rectangle $((n*90)),220 $((n*90+830)),1220" -fill white \
        -font DejaVu-Sans -pointsize 120 -annotate +220+730 "FullBleed  /  $n" ')'
done
convert -limit thread 2 -delay 6 "$@" -colors 64 -loop 0 "$tmp/frame.gif"
for i in $(seq 1 33); do
    cp "$tmp/frame.gif" "$tmp/$i.gif"
    printf '![%s](%s.gif)\n\n' "$i" "$i" >>"$tmp/Gallery.md"
done

dbus-run-session -- xvfb-run -a -s '-screen 0 3300x2100x24 -nolisten tcp' sh -eu <<'SESSION'
export WAYLAND_DISPLAY=fullbleed-check
weston --backend=x11-backend.so --renderer=pixman --socket="$WAYLAND_DISPLAY" \
    --width=1600 --height=1000 --scale=2 --idle-time=0 --no-config >"$HOME/weston.log" 2>&1 &
compositor=$!
trap 'kill "$compositor" 2>/dev/null || true' EXIT
timeout 10 sh -c 'until [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; do sleep .1; done' || { cat "$HOME/weston.log"; exit 1; }
host=$(timeout 10 sh -c 'while :; do
    set -- $(xdotool search --onlyvisible --name ".*")
    if [ "$#" -gt 1 ]; then echo "$2"; break; fi
    sleep .1
done')
xdotool windowfocus --sync "$host"
env -u DISPLAY WAYLAND_DEBUG=client "$APP" open "$HOME/Gallery.md" >"$HOME/app.log" 2>&1 &
pid=$!
trap 'kill "$pid" "$compositor" 2>/dev/null || true' EXIT
sample() {
    awk -v where="$1" '/^VmRSS:/ {rss=$2} /^VmHWM:/ {peak=$2}
        END {printf "%s  RSS %.1f MiB  peak %.1f MiB\n", where,rss/1024,peak/1024}' "/proc/$pid/status"
}
sleep 2
xdotool key ctrl+3
sleep 2
xdotool mousemove --window "$host" 1430 1050
sleep .4
sample Preview
for button in 5 4 5 4 5 4; do
    xdotool click --repeat 680 --delay 6 "$button"
    sleep 1.5
    if [ "$button" = 5 ]; then sample Down; else sample Up; fi
done
sleep 2
sample Settled
SESSION

# The app submits buffers to Weston. These are not display scanout times.
python3 - "$tmp/app.log" <<'PY'
import collections, re, statistics, sys
surfaces = collections.defaultdict(list)
sweeps = []
with open(sys.argv[1]) as log:
    for line in log:
        event = re.match(r"\[\s*([\d.]+)\].*?\b(wl_surface[#@]\d+\.attach\(wl_buffer|wl_pointer[#@]\d+\.axis\()", line)
        if not event:
            continue
        t = float(event[1])
        if event[2].startswith("wl_surface"):
            surfaces[event[2]].append(t)
        else:
            if not sweeps or t - sweeps[-1][-1] > 1000:
                sweeps.append([])
            sweeps[-1].append(t)
if len(sweeps) != 6 or not surfaces:
    sys.exit("Missing Wayland wheel events or buffer submissions")
frames = max(surfaces.values(), key=len)
for i, events in enumerate(sweeps, 1):
    active = [t for t in frames if events[0] <= t <= events[-1]]
    if len(active) < 3:
        sys.exit("Too few frames while scrolling")
    gaps = [b-a for a,b in zip(active, active[1:])]
    rate = len(active)*1000/(events[-1]-events[0])
    p95 = statistics.quantiles(gaps, n=20, method="inclusive")[18]
    print(f"Pass {i}  {len(events)} inputs  {rate:.1f} submissions/s  p95 {p95:.1f} ms  max {max(gaps):.1f} ms")
PY
