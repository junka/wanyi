#!/bin/sh
# Builds the example session bundles (session_bundle.hpp) the docs and a
# quick manual run use. Each is one tar with everything the simulator reads:
#
#   manifest.json        the session (duration, camera, member paths)
#   camera.h264          the camera video, H.264 Annex-B
#   imu.json             an IMU timeline
#   sensors.json         sensor plug-ins
#   location.jsonl       phone GPS / place fixes
#   navigation.jsonl     routes, position fixes, turn-by-turn
#   network.jsonl        the phone's recorded internet traffic
#   notifications.jsonl  ANCS notifications and calls
#   scenario.txt         the user's own actions
#
#   sim/tools/make_session.sh [out.tar] [name]
#
# name: nanjing_walk (default), hud_apps, run_hud, sensors, pov_taps, road_watch,
#       archery, vision_tiers.
#
# The video is synthesized here (a test pattern of the length the session
# needs) so the sample needs no download. SESSION_VIDEO=/path/to/clip.mp4
# reuses a recorded clip instead, trimmed to the session length.

set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
name=${2:-nanjing_walk}
out=${1:-$root/sim/sessions/$name.tar}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# seconds, then written out for the video below
case "$name" in
    nanjing_walk) duration=60 ;;
    hud_apps)     duration=75 ;;
    run_hud)      duration=90 ;;
    sensors)      duration=30 ;;
    pov_taps)     duration=75 ;;
    road_watch)   duration=75 ;;
    archery)      duration=50 ;;
    vision_tiers) duration=30 ;;
    *) echo "unknown session '$name' (nanjing_walk, hud_apps, run_hud, sensors, pov_taps, road_watch, archery, vision_tiers)" >&2; exit 2 ;;
esac

# The archery demo is a game screen: it needs no phone traffic, notifications
# or navigation (those would cover the game), and the IMU only drives the head.
# Minimal sessions skip those members; the manifest is built from what exists.
minimal=0
[ "$name" = "archery" ] && minimal=1
# The vision-tier probe keeps the scenario alone: no notifications or calls
# that would interleave with the answers the eval table reads.
[ "$name" = "vision_tiers" ] && minimal=1

# --- video: an H.264 clip, decoded by ffmpeg as the camera -----------------
# A real first-person walk when one was fetched (sim/tools/fetch_session_video.sh
# writes sim/media/street_walk.mp4); otherwise the synthetic test pattern.
vsrc="${SESSION_VIDEO:-}"
[ -n "$vsrc" ] || [ ! -s "$root/sim/media/street_walk.mp4" ] || vsrc="$root/sim/media/street_walk.mp4"
if [ -n "$vsrc" ]; then
    # Loop a short source up to the round's length; crop to the camera's 16:9.
    ffmpeg -v error -y -stream_loop -1 -i "$vsrc" -an -t "$duration" \
        -vf "scale=640:360:force_original_aspect_ratio=increase,crop=640:360,fps=30" \
        -c:v libx264 -preset veryfast -crf 30 -pix_fmt yuv420p -g 15 "$work/camera.mp4"
else
    ffmpeg -v error -y -f lavfi -i "testsrc2=size=640x360:rate=30:duration=$duration" \
        -c:v libx264 -preset veryfast -crf 30 -pix_fmt yuv420p -g 15 "$work/camera.mp4"
fi
# Raw Annex-B H.264: no container, so the tar member is a plain stream.
ffmpeg -v error -y -i "$work/camera.mp4" -c:v copy -bsf:v h264_mp4toannexb -f h264 "$work/camera.h264"

# --- IMU -------------------------------------------------------------------
cat > "$work/imu.json" <<'JSON'
{
  "rate_hz": 50,
  "segments": [
    {"t": 0,  "until": 12, "mode": "walk", "speed_kmh": 4},
    {"t": 12, "until": 40, "mode": "ride", "speed_kmh": 16},
    {"t": 40, "until": 90, "mode": "walk", "speed_kmh": 4}
  ]
}
JSON

# --- sensors ---------------------------------------------------------------
cat > "$work/sensors.json" <<'JSON'
{
  "sensors": [
    {"kind": "temperature", "id": "temperature", "name": "镜腿温度", "domain": "mcu",
     "period_ms": 1000, "value": 26,
     "timeline": [{"t": 0, "value": 26}, {"t": 20, "value": 31}, {"t": 50, "value": 34}]},
    {"kind": "temperature", "id": "soc_temperature", "name": "SoC 温度", "domain": "soc",
     "period_ms": 1000, "value": 40}
  ]
}
JSON

# --- location: the phone's GPS along Nanjing Road --------------------------
if [ "$minimal" -eq 0 ]; then
cat > "$work/location.jsonl" <<'JSONL'
# t, place and GPS; each line changes only the fields it names.
{"t":0,"lat":31.2367,"lon":121.4805,"accuracy_m":15,"place":"南京东路步行街","category":"商业街","locality":"上海市黄浦区","country":"中国","activity":"walking","activity_confidence":80,"speed_kmh":4,"course_deg":90,"pressure_kpa":101.2,"local_time":"周五 18:40","battery":76}
{"t":15,"activity":"cycling","activity_confidence":90,"speed_kmh":16,"course_deg":45,"local_time":"周五 18:41"}
{"t":45,"activity":"walking","speed_kmh":4,"place":"外婆家（来福士店）","category":"餐厅","local_time":"周五 18:42"}
JSONL
fi

# --- navigation: a route once, then fixes, then turn-by-turn ----------------
if [ "$minimal" -eq 0 ]; then
cat > "$work/navigation.jsonl" <<'JSONL'
# The phone's maps app sends the route once and position fixes afterwards.
{"t":0,"type":"route","dest":"外婆家","steps":[["straight",0,"南京东路"],["right",120,"河南中路"],["left",90,"福州路"],["arrive",60,"外婆家"]],"line":[0,0,2,60,0,120,45,122,90,120,92,195,90,270],"pois":[["外婆家",90,120],["地铁 2 号线",-30,100]]}
{"t":5,"type":"fix","x":16,"y":8,"heading":80,"speed_kmh":4.2}
{"t":10,"type":"fix","x":34,"y":24,"heading":85,"speed_kmh":4.0}
{"t":15,"type":"fix","x":52,"y":46,"heading":60,"speed_kmh":4.1}
{"t":20,"type":"fix","x":72,"y":70,"heading":70,"speed_kmh":4.0}
{"t":25,"type":"fix","x":88,"y":96,"heading":20,"speed_kmh":4.3}
{"t":30,"type":"fix","x":92,"y":124,"heading":10,"speed_kmh":4.0}
{"t":40,"type":"fix","x":91,"y":170,"heading":5,"speed_kmh":4.2}
{"t":50,"type":"fix","x":90,"y":214,"heading":350,"speed_kmh":4.0}
{"t":55,"type":"guide","turn":"arrive","meters":40,"street":"外婆家","remain_meters":40,"remain_seconds":36,"dest":"外婆家","active":true}
{"t":58,"type":"guide","turn":"arrive","meters":0,"street":"外婆家","remain_meters":0,"remain_seconds":0,"dest":"外婆家","active":false}
JSONL
fi

# --- network: the recorded answers behind the table code -------------------
if [ "$minimal" -eq 0 ]; then
cat > "$work/network.jsonl" <<'JSONL'
# The menu the ordering service returns for the table code (app_network.hpp).
{"t":0,"method":"GET","url":"wanyi-menu://外婆家?table=12","status":200,"body":{"shop":"外婆家","table":"12 号桌","items":[["茶香鸡",48],["西湖醋鱼",68],["东坡肉",58],["麻婆豆腐",22],["米饭",3]]}}
# The order confirmation, when "下单" is confirmed.
{"t":0,"method":"POST","url":"wanyi-order://外婆家","status":200,"body":{"order_id":"A1037","wait_minutes":12}}
JSONL
fi

# --- notifications: WeChat, a missed call, a late-night message ------------
if [ "$minimal" -eq 0 ]; then
cat > "$work/notifications.jsonl" <<'JSONL'
# ANCS notifications and calls over the phone link (phone-notify.md).
{"t":2,"type":"notify","app":"com.tencent.xin","category":"social","title":"张三","message":"晚上一起吃饭吗"}
{"t":8,"type":"call","name":"妈妈","seconds":7,"answered":false}
{"t":30,"type":"clock","time":"23:30"}
{"t":32,"type":"notify","app":"com.tencent.xin","category":"social","title":"王五","message":"睡了吗"}
JSONL
fi

# --- scenario: what the user does, per session -----------------------------
case "$name" in
  nanjing_walk)
    cat > "$work/scenario.txt" <<'TXT'
# The wearer's own actions; the phone's traffic and notifications come from
# the other members of the bundle.
0s    scene none
3s    scene person 张三
+4s   say   你好
+5s   scene none
+6s   tap
+8s   scene object qr:wanyi-menu://外婆家?table=12
+2s   tap
+4s   swipe f
+2s   tap
+6s   say   导航到外婆家
+20s  say   结束导航
+6s   scene none
+2s   end
TXT
    ;;
  hud_apps)
    cat > "$work/scenario.txt" <<'TXT'
# The color display's screens: watch face, toast, table code -> menu -> order,
# a payment code, navigation, and a call over the navigation card.
2s    notify  com.tencent.xin social 张三 | 晚上一起吃饭吗
+3s   scene   object qr:wanyi-menu://外婆家?table=12
+1s   tap
+3s   swipe   f
+1s   tap
+1s   swipe   f
+1s   tap
+1s   tap
+2s   say     再来两份米饭
+2s   say     下单
+2s   say     确认
+5s   scene   object qr:wxp://f2f0abc
+1s   tap
+2s   tap
+5s   scene   none
+1s   say     导航到外婆家
+20s  call    妈妈 6
+12s  say     结束导航
+3s   end
TXT
    ;;
  run_hud)
    cat > "$work/scenario.txt" <<'TXT'
# Running mode: pace, heart-rate zone, distance, cadence; the backdrop under a
# route can be the map, the turn card, or only the numbers.
1s    motion  run 10.5
+1s   workout start
+6s   say     导航到外婆家
+12s  say     跑步显示导航
+8s   say     只看数据
+6s   workout hr 184
+14s  workout hr auto
+2s   workout hr off
+20s  workout pause
+4s   workout resume
+4s   say     结束跑步
+4s   end
TXT
    ;;
  sensors)
    cat > "$work/scenario.txt" <<'TXT'
# The thermometer's own commands go to the sensor by id (sensors.md).
0     temperature set 33
+3s   tap
+2s   soc_temperature set 55
+5s   temperature set 38
+5s   end
TXT
    ;;
  pov_taps)
    cat > "$work/scenario.txt" <<'TXT'
# The wearer taps every 15 s to ask "what is in front of me".
15s   tap
+15s  tap
+15s  tap
+15s  tap
+12s  end
TXT
    ;;
  road_watch)
    cat > "$work/scenario.txt" <<'TXT'
# Walking a road: the MCU's road detector wakes the SoC on its own (no tap),
# and the SoC looks ahead (local vision model, else the cloud it calls) about
# once a minute. Later a person crosses, for contrast.
0s    scene road 人行道旁的机动车道
+40s  scene person 张三
+6s   scene road
+2s   scene none
+6s   end
TXT
    ;;
  archery)
    cat > "$work/scenario.txt" <<'TXT'
# The AR archery game (sim/glasses/archery_game.cpp): start by voice, turn the
# head to look around, hold still to aim and fire. Zombies come from all sides.
1s    say   开始射箭
+3s   head  turn left
+2s   head  turn right
+1s   head  dwell 0 40
+40s  end
TXT
    ;;
  vision_tiers)
    cat > "$work/scenario.txt" <<'TXT'
# The vision-tier question set (sim/tools/eval_vision_tiers.py): one question
# per policy row, on the same frames for every backend (local VLM, phone stub,
# direct cloud); the last step is a foreign sign, which the translator app
# asks as a translate task.
3s    say   前面有人吗
+4s   say   你好
+4s   say   那辆车在靠近吗
+4s   say   今天天气怎么样
+4s   scene text PLEASE DO NOT TOUCH
+6s   scene none
+4s   end
TXT
    ;;
esac

# --- configuration members --------------------------------------------------
# The filter rules and the simulated phone's data (calendar / reminders /
# contacts). Copied from sim/configs/ when present. Skipped for a minimal
# session: those would put a phone UI over the game screen.
if [ "$minimal" -eq 0 ]; then
    cp "$root/sim/configs/notify_rules.json" "$work/notify_rules.json" 2>/dev/null || true
    cp "$root/sim/configs/phone_day.json" "$work/phone.json" 2>/dev/null || true
fi

# --- manifest ---------------------------------------------------------------
# Built from the members that actually exist, so a missing optional input is
# never named (the loader refuses a manifest that names an absent member).
manifest='{"version":1'
manifest="$manifest,\"name\":\"$name\""
manifest="$manifest,\"duration_s\":$duration"
manifest="$manifest,\"seed\":1"
manifest="$manifest,\"camera\":{\"fps\":30,\"mcu_fps\":1,\"soc_fps\":10,\"width\":640}"
for pair in "video:camera.h264" "imu:imu.json" "sensors:sensors.json" \
            "location:location.jsonl" "navigation:navigation.jsonl" \
            "network:network.jsonl" "notifications:notifications.jsonl" \
            "scenario:scenario.txt" "notify_rules:notify_rules.json" "phone:phone.json"; do
    key=${pair%%:*}
    file=${pair#*:}
    [ -f "$work/$file" ] || continue
    manifest="$manifest,\"$key\":\"$file\""
done
manifest="$manifest}"
printf '%s\n' "$manifest" > "$work/manifest.json"

mkdir -p "$(dirname "$out")"
# Absolute, because the archive is built from inside the temp directory.
case "$out" in
    /*) ;;
    *) out="$PWD/$out" ;;
esac
# Sorted, no owner names: the same inputs make the same archive. Only the
# members that exist go in.
members="manifest.json"
for f in camera.h264 imu.json sensors.json location.jsonl navigation.jsonl \
         network.jsonl notifications.jsonl scenario.txt notify_rules.json phone.json; do
    [ -f "$work/$f" ] && members="$members $f"
done
( cd "$work" && tar --sort=name --owner=0 --group=0 --numeric-owner -cf "$out" $members )
echo "$out"
