#!/bin/sh
# Prueba el núcleo (búfer y MP4) en Linux. Necesita g++ y ffmpeg.
set -e
cd "$(dirname "$0")/.."
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
ffmpeg -v error -f lavfi -i testsrc2=s=1280x720:r=60:d=60 -c:v libx264 -preset ultrafast -b:v 12M -bf 0 -g 120 "$t/v.h264" &
ffmpeg -v error -f lavfi -i sine=440:r=48000:d=60 -ac 2 -c:a aac "$t/a.aac" &
for san in address thread; do
  g++ -std=c++17 -O1 -g -Wall -Wextra -fsanitize=$san tests/core_test.cpp src/ring.cpp src/mp4.cpp -lpthread -o "$t/t-$san" &
done
wait

check() {  # modo sanitizador
  "$t/t-$2" "$t/v.h264" "$t/a.aac" "$t/$1-$2.mp4" 15 "$1" || return 1
  for f in "$t/$1-$2.mp4" "$t/$1-$2.mp4.mitad.mp4"; do
    ffprobe -v error -show_entries stream=codec_name,duration,nb_frames,start_time -of csv "$f" || return 1
    e=$(ffmpeg -v warning -xerror -i "$f" -f null - 2>&1) || return 1
    [ -z "$e" ] || { echo "$e"; return 1; }
  done
}
pids=
for modo in ram disco; do
  for san in address thread; do
    { check $modo $san > "$t/$modo-$san.log" 2>&1; } & pids="$pids $!"
  done
done
fail=0
for p in $pids; do wait "$p" || fail=1; done
tail -n +1 "$t"/*.log
exit $fail
