#!/bin/sh
# Downloads a real first-person street clip for the session bundles: walking
# through a city park, along a path with roads, cars and pedestrians. The
# glasses' camera feeds from this in every bundle made by make_session.sh
# (SESSION_VIDEO points at the result).
#
#   sim/tools/fetch_session_video.sh [OUT]      (default sim/media/street_walk.mp4)
#
# Sources, in order:
#   1. samplelib.com sample-30s / 20s / 15s — real footage shot by the
#      project's authors, "free of charge and without license restrictions"
#      (https://samplelib.com/sample-mp4.html). Re-encoded to 640x360 H.264.
#   2. If samplelib is unreachable, Wikimedia Commons' first-person walk
#      clip (sim/tools/fetch_pov_clips.sh downloads the full set; its
#      walk_nanjing_road.mp4 works here too).
#
# Downloaded clips are not committed (sim/media/.gitignore); a bundle made
# from one is a local artefact.

set -eu
out=${1:-$(cd "$(dirname "$0")/.." && pwd)/media/street_walk.mp4}
mkdir -p "$(dirname "$out")"
ua="wanyi-glasses-sim/1.0 (local research)"

# Re-encode any input to the simulator's 640x360 / 30 fps camera size, looping
# short sources up to ~40 s so the bundle's scene has time to play out.
encode() {
    ffmpeg -v error -y -stream_loop -1 -i "$1" -an -t 40 \
        -vf "scale=640:360:force_original_aspect_ratio=increase,crop=640:360,fps=30" \
        -c:v libx264 -preset veryfast -crf 26 -pix_fmt yuv420p -g 15 "$2"
}

sources="https://download.samplelib.com/mp4/sample-30s.mp4 \
https://download.samplelib.com/mp4/sample-20s.mp4 \
https://download.samplelib.com/mp4/sample-15s.mp4"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
got=""
for url in $sources; do
    echo "try $url"
    if timeout 120 curl -fsSL -A "$ua" -o "$tmp/in.mp4" "$url" 2>/dev/null && [ -s "$tmp/in.mp4" ]; then
        got=$url
        break
    fi
    echo "  failed"
done

if [ -z "$got" ]; then
    pov=$(cd "$(dirname "$0")/.." && pwd)/media/pov/walk_nanjing_road.mp4
    if [ -s "$pov" ]; then
        got=$pov
    else
        echo "no reachable source; run sim/tools/fetch_pov_clips.sh (Wikimedia) or pass a file" >&2
        exit 1
    fi
fi

encode "$tmp/in.mp4" "$out" 2>/dev/null || encode "$got" "$out"
echo "$out"
echo "source: $got"
