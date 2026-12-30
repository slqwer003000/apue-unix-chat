#!/usr/bin/env bash
# Build the narrated explanation video from the final slide exports.
set -euo pipefail
cd "$(dirname "$0")/.."

python3 - <<'PY'
import json
with open("deliverables/timeline.json", encoding="utf-8") as f:
    durations = json.load(f)
with open("slides.txt", "w", encoding="utf-8") as out:
    for i, seconds in enumerate(durations, 1):
        out.write(f"file 'deliverables/slides/page-{i:04d}.png'\n")
        out.write(f"duration {seconds:.3f}\n")
    # ffmpeg's concat demuxer can drop part of the final still's duration; add
    # the last slide once more so the video stream never ends before the
    # narration.  -shortest then ends the file exactly at the audio duration.
    out.write("file 'deliverables/slides/page-0009.png'\n")
    out.write("duration 4.000\n")
print("slides:", len(durations), "total:", sum(durations))
PY

ffmpeg -hide_banner -y \
  -f concat -safe 0 -i slides.txt \
  -i deliverables/audio/narration.wav \
  -vf "scale=1920:1080:force_original_aspect_ratio=decrease,pad=1920:1080:(ow-iw)/2:(oh-ih)/2:color=0x080D18,format=yuv420p" \
  -r 10 \
  -c:v libx264 -preset medium -crf 22 \
  -c:a aac -b:a 128k \
  -shortest -movflags +faststart \
  -metadata title="APUE UNIX Chat + File Server - Shao Liangseng 924106840130" \
  APUE_demo_924106840130.mp4

ffprobe -v error -show_entries format=duration,size -of default=noprint_wrappers=1 APUE_demo_924106840130.mp4
