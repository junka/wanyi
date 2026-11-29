#!/bin/sh
# Downloads first-person (POV) clips of riding and walking from Wikimedia
# Commons for the glasses simulator (docs/pov-datasets.md): the 480p
# transcode of each video, one at a time with a pause (Commons rate-limits),
# cut to a 75 s clip. Every clip is CC BY; attribution goes to ATTRIBUTION.txt.
#
#   sim/tools/fetch_pov_clips.sh [DIR]          (default sim/media/pov)
#
# Fields: name | start s | 480p URL | page | license | license URL | author |
# title | OCR ignore region (normalized x0,y0,x1,y1 of a burned-in overlay)
set -eu
dir="${1:-$(cd "$(dirname "$0")/.." && pwd)/media/pov}"
mkdir -p "$dir"
ua="wanyi-glasses-sim/1.0 (local research)"
: > "$dir/ATTRIBUTION.txt"
while IFS='|' read -r name start url page license license_url artist title ignore; do
    [ -n "$name" ] || continue
    if [ ! -s "$dir/$name.mp4" ]; then
        curl -fsSL --retry 4 --retry-delay 30 -A "$ua" -o "$dir/$name.full.webm" "$url"
        ffmpeg -v error -y -ss "$start" -t 75 -i "$dir/$name.full.webm" -an \
            -c:v libx264 -preset veryfast -crf 23 "$dir/$name.mp4"
        rm -f "$dir/$name.full.webm"
        echo "ok   $name"
        sleep 15
    else
        echo "ok   $name (cached)"
    fi
    printf '%s.mp4: "%s" by %s, %s (%s), %s - 75 s excerpt from %s s, re-encoded\n' \
        "$name" "$title" "$artist" "$license" "$license_url" "$page" "$start" >> "$dir/ATTRIBUTION.txt"
    [ -z "$ignore" ] || echo "$ignore" > "$dir/$name.ocr_ignore"
done <<'CATALOG'
scooter_ljubljana|90|https://upload.wikimedia.org/wikipedia/commons/transcoded/0/0d/Daily_Scooter_Commute_in_Ljubljana_%E2%80%93_Episode_380_-_POV_Ride_Experience.webm/Daily_Scooter_Commute_in_Ljubljana_%E2%80%93_Episode_380_-_POV_Ride_Experience.webm.480p.vp9.webm|https://commons.wikimedia.org/wiki/File%3ADaily_Scooter_Commute_in_Ljubljana_%E2%80%93_Episode_380_-_POV_Ride_Experience.webm|CC BY 4.0|https://creativecommons.org/licenses/by/4.0|Oddspite rides|Daily Scooter Commute in Ljubljana – Episode 380 - POV Ride Experience.webm|
bike_china|60|https://upload.wikimedia.org/wikipedia/commons/transcoded/c/c2/First-person_videos_from_within_the_US_and_China_%E2%80%93_What_does_biking_infrastructure_look_like_in_China.webm/First-person_videos_from_within_the_US_and_China_%E2%80%93_What_does_biking_infrastructure_look_like_in_China.webm.480p.vp9.webm|https://commons.wikimedia.org/wiki/File%3AFirst-person_videos_from_within_the_US_and_China_%E2%80%93_What_does_biking_infrastructure_look_like_in_China.webm|CC BY 3.0|https://creativecommons.org/licenses/by/3.0|bike bike nudge nudge|First-person videos from within the US and China – What does biking infrastructure look like in China.webm|
bike_berlin|120|https://upload.wikimedia.org/wikipedia/commons/transcoded/2/23/Discover_Berlin_by_bike-_Alexanderplatz_%26_Fernsehturm_-_Die_Tage_werden_wieder_l%C3%A4nger_-_endlich.webm/Discover_Berlin_by_bike-_Alexanderplatz_%26_Fernsehturm_-_Die_Tage_werden_wieder_l%C3%A4nger_-_endlich.webm.480p.vp9.webm|https://commons.wikimedia.org/wiki/File%3ADiscover_Berlin_by_bike-_Alexanderplatz_%26_Fernsehturm_-_Die_Tage_werden_wieder_l%C3%A4nger_-_endlich.webm|CC BY 3.0|https://creativecommons.org/licenses/by/3.0|Berlin360°|Discover Berlin by bike- Alexanderplatz & Fernsehturm - Die Tage werden wieder länger - endlich.webm|0,0,0.22,0.25
walk_nanjing_road|40|https://upload.wikimedia.org/wikipedia/commons/transcoded/2/21/Walking_China_-_A_Short_Stroll_Along_Nanjing_Road%2C_THE_Most_Famous_Shopping_Street_in_Shanghai.webm/Walking_China_-_A_Short_Stroll_Along_Nanjing_Road%2C_THE_Most_Famous_Shopping_Street_in_Shanghai.webm.480p.vp9.webm|https://commons.wikimedia.org/wiki/File%3AWalking_China_-_A_Short_Stroll_Along_Nanjing_Road%2C_THE_Most_Famous_Shopping_Street_in_Shanghai.webm|CC BY 3.0|https://creativecommons.org/licenses/by/3.0|Walking China|Walking China - A Short Stroll Along Nanjing Road, THE Most Famous Shopping Street in Shanghai.webm|
walk_shanghai_night|60|https://upload.wikimedia.org/wikipedia/commons/transcoded/a/a6/Explore_Shanghai%27s_Most_Famous_Shopping_Street_at_Night_on_Foot_-_China_Walking_Tour.webm/Explore_Shanghai%27s_Most_Famous_Shopping_Street_at_Night_on_Foot_-_China_Walking_Tour.webm.480p.vp9.webm|https://commons.wikimedia.org/wiki/File%3AExplore_Shanghai%27s_Most_Famous_Shopping_Street_at_Night_on_Foot_-_China_Walking_Tour.webm|CC BY 3.0|https://creativecommons.org/licenses/by/3.0|AmbienceX|Explore Shanghai's Most Famous Shopping Street at Night on Foot - China Walking Tour.webm|
moto_slovenia|120|https://upload.wikimedia.org/wikipedia/commons/transcoded/1/1d/Yamaha_XSR_125_Slovenian_Countryside_Ride%2C_Exhaust_Sound.webm/Yamaha_XSR_125_Slovenian_Countryside_Ride%2C_Exhaust_Sound.webm.480p.vp9.webm|https://commons.wikimedia.org/wiki/File%3AYamaha_XSR_125_Slovenian_Countryside_Ride%2C_Exhaust_Sound.webm|CC BY 3.0|https://creativecommons.org/licenses/by/3.0|Big Mark Moto|Yamaha XSR 125 Slovenian Countryside Ride, Exhaust Sound.webm|0,0.72,0.38,1
walk_macao|10|https://upload.wikimedia.org/wikipedia/commons/transcoded/7/7a/13h30_in_Macao.webm/13h30_in_Macao.webm.480p.vp9.webm|https://commons.wikimedia.org/wiki/File%3A13h30_in_Macao.webm|CC BY 3.0|https://creativecommons.org/licenses/by/3.0|Nomadik Footprints|13h30 in Macao.webm|
CATALOG
echo "Clips in $dir (see ATTRIBUTION.txt)"
