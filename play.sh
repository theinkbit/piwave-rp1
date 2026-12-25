#!/bin/bash
set -e
if [ $# -lt 1 ]; then
  echo "usage: ./play.sh <audio file | tone> [MHz] [rp1tx options]"
  exit 2
fi
if [ "$1" = tone ]; then
  INPUT=(-f lavfi -i "sine=frequency=1000:duration=30")
else
  INPUT=(-i "$(realpath -- "$1")")
fi
FREQ=${2:-102.2}
shift $(( $# < 2 ? $# : 2 ))
cd "$(dirname "$(realpath "$0")")"
make -s tx/rp1tx
sudo -n true 2>/dev/null || sudo -v
WAV=$(mktemp --suffix=.wav)
trap 'sudo python3 tools/txstop.py >/dev/null; sudo pinctrl set 4 no; rm -f "$WAV"; echo "GPIO 4 off."' EXIT
trap : INT
ffmpeg -v error -nostdin -y "${INPUT[@]}" -vn -c:a pcm_s16le "$WAV"
sudo pinctrl set 4 a0
sudo tx/rp1tx "$WAV" --freq "$FREQ" "$@"
