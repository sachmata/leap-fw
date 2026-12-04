#!/usr/bin/env bash
# Instant zero-dependency 115 fps live stereo IR viewer via leapcam + ffplay.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
"$DIR/leapcam" -f 2 -i 86956 -e 1500 -g 32 -L 1 -t 0 -s "$@" | \
  ffplay -an -loglevel warning -f rawvideo -pixel_format gray -video_size 1280x240 -framerate 115 \
         -fflags nobuffer -flags low_delay -window_title "leapcam stereo IR (115 fps)" -
