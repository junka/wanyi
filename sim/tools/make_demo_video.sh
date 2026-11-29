#!/bin/sh
# Builds a demo video for the real-vision glasses simulator from two freely
# licensed photos on Wikimedia Commons (no annotations needed):
#   0-8 s   buildings (nobody in view)
#   8-10 s  the view tilts down to a crosswalk with pedestrians
#   10-20 s pedestrians, cars, traffic lights
#   20-30 s a neon hotel sign (text to read)
#
#   sim/tools/make_demo_video.sh [out.mp4]      (default /tmp/glasses_demo.mp4)
#
# Photos:
#   "Pedestrians on a crosswalk (Unsplash)" - CC0
#     https://commons.wikimedia.org/wiki/File:Pedestrians_on_a_crosswalk_(Unsplash).jpg
#   "Boulevard Hotel (Neon sign), Miami Beach" - public domain
#     https://commons.wikimedia.org/wiki/File:Boulevard_Hotel_(Neon_sign),_Miami_Beach.jpg
set -eu
out="${1:-/tmp/glasses_demo.mp4}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
ua="wanyi-glasses-sim/1.0"
curl -fsSL -A "$ua" -o "$work/street.jpg" \
    "https://upload.wikimedia.org/wikipedia/commons/0/09/Pedestrians_on_a_crosswalk_%28Unsplash%29.jpg"
curl -fsSL -A "$ua" -o "$work/sign.jpg" \
    "https://upload.wikimedia.org/wikipedia/commons/2/2d/Boulevard_Hotel_%28Neon_sign%29%2C_Miami_Beach.jpg"
ffmpeg -v error -y -i "$work/street.jpg" -vf scale=1280:854 "$work/street_s.jpg"
ffmpeg -v error -y -i "$work/sign.jpg" -vf scale=1280:854 "$work/sign_s.jpg"
# Street: hold the top, tilt down over 2 s, hold the crosswalk (1280x480 window).
ffmpeg -v error -y -loop 1 -i "$work/street_s.jpg" -t 20 -r 30 \
    -vf "crop=1280:480:0:'min(374,max(0,(t-8)*187))',format=yuv420p" "$work/a.mp4"
# Sign: a 1280x480 window around it.
ffmpeg -v error -y -loop 1 -i "$work/sign_s.jpg" -t 10 -r 30 \
    -vf "crop=1280:480:0:180,format=yuv420p" "$work/b.mp4"
printf "file '%s'\nfile '%s'\n" "$work/a.mp4" "$work/b.mp4" > "$work/list.txt"
ffmpeg -v error -y -f concat -safe 0 -i "$work/list.txt" -c copy "$out"
echo "$out"
