#!/usr/bin/env bash
# Record a real terminal process (no narration/audio) under Xvfb.
set -euo pipefail
export LANG=C.UTF-8
export LC_ALL=C.UTF-8
export DISPLAY=:99

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
OUT=APUE_demo_924106840130.mp4
LOG=/tmp/apue_demo.log
MARKS=/tmp/apue_demo_marks.txt
rm -f "$OUT" "$LOG" "$MARKS" /tmp/apue_demo.db*

# make sure the binaries are rebuilt inside the recording
make -s clean

# clean environment
tmux kill-server 2>/dev/null || true
pkill -f 'Xvfb :99' 2>/dev/null || true
sleep 0.5

Xvfb :99 -screen 0 1600x900x24 -nolisten tcp -ac > /tmp/xvfb.log 2>&1 &
XVFB_PID=$!
sleep 1

tmux new-session -d -s demo -x 160 -y 54 -n shell -c "$ROOT" bash
tmux set-option -g default-size 160x54
tmux set -g window-size manual
tmux set -g status-left-length 50
tmux set -g status-right-length 36
tmux set -g status-style 'bg=#111c2e fg=#8fa7c4'
tmux set -g status-left ' APUE DEMO '
tmux set -g status-right ' starting '
tmux set -g status-interval 1
tmux set -g window-status-current-style 'fg=#5ee6f2,bg=#1b2c45'
tmux set -g default-terminal 'xterm-256color'

xterm -display :99 -geometry 160x55+0+0 -fa 'DejaVu Sans Mono' -fs 11 \
  -bg '#080D18' -fg '#D7E3F4' -b 2 -bw 0 \
  -e tmux attach-session -t demo > /tmp/xterm.log 2>&1 &
XTERM_PID=$!
sleep 1.5
tmux resize-window -t demo:0 -x 160 -y 54 2>/dev/null || true
{
  tmux list-clients -F 'client #{client_width}x#{client_height}' 2>/dev/null || true
  tmux list-windows -F 'window #{window_name} #{window_width}x#{window_height}' 2>/dev/null || true
} > /tmp/demo_sizes.txt

START=$(date +%s)
ffmpeg -hide_banner -loglevel error -y \
  -f x11grab -draw_mouse 0 -video_size 1600x900 -framerate 12 -i :99 \
  -c:v libx264 -preset ultrafast -crf 27 -pix_fmt yuv420p \
  -movflags +faststart "$OUT" > /tmp/ffmpeg_record.log 2>&1 &
FF_PID=$!

# Visible relative clock in tmux status bar.
(
  while kill -0 "$FF_PID" 2>/dev/null; do
    E=$(( $(date +%s) - START ))
    printf -v TS '%02d:%02d' $((E / 60)) $((E % 60))
    tmux set -g status-right " APUE DEMO | $TS " 2>/dev/null || true
    sleep 1
  done
) &
TIMER_PID=$!

mark() {
  printf '%s %s\n' "$(( $(date +%s) - START ))" "$1" >> "$MARKS"
}

# 1) Build
tmux select-window -t demo:0
tmux set -g status-left ' APUE · build '
mark build
tmux send-keys -t demo:0 "clear" Enter
sleep 0.2
tmux send-keys -t demo:0 "make -j4" Enter
sleep 3
mark build_done

# 2) Start prefork server and show process tree
tmux set -g status-left ' APUE · prefork '
mark server_start
tmux send-keys -t demo:0 "./bin/apue_server --port 9000 --file-port 9001 --workers 3 --threads 3 --db-conns 3 --db /tmp/apue_demo.db --root webroot --heartbeat 2 > /tmp/apue_demo.log 2>&1 & echo \$! > /tmp/apue_demo.pid" Enter
sleep 1
tmux send-keys -t demo:0 "ps -eo pid,ppid,stat,args | grep '[a]pue_server'" Enter
sleep 3
mark prefork

# Server log window (master + workers + epoll/threadpool info)
tmux new-window -d -t demo:1 -n server -c "$ROOT" "tail -n +1 -f /tmp/apue_demo.log"
tmux resize-window -t demo:1 -x 160 -y 54 2>/dev/null || true
tmux select-window -t demo:1
sleep 3
mark server_log

# 3) TUI with two clients
tmux new-window -d -t demo:2 -n tui -c "$ROOT" bash
tmux resize-window -t demo:2 -x 160 -y 54 2>/dev/null || true
tmux split-window -h -t demo:2.0 -c "$ROOT"
tmux send-keys -t demo:2.0 "./bin/apue_tui 127.0.0.1 9000 alice" Enter
tmux send-keys -t demo:2.1 "./bin/apue_tui 127.0.0.1 9000 bob" Enter
sleep 1.2
tmux select-window -t demo:2
tmux set -g status-left ' APUE · GUI + chat '
mark tui
sleep 1.5
tmux send-keys -t demo:2.0 "hello from alice" Enter
sleep 0.8
tmux send-keys -t demo:2.1 "hi alice, this crosses workers" Enter
sleep 1.5
mark chat
sleep 3.0
mark heartbeat

# Connection pool / history
tmux set -g status-left ' APUE · DB pool + history '
tmux send-keys -t demo:2.0 "/stats" Enter
sleep 1
tmux send-keys -t demo:2.0 "/history" Enter
sleep 2.5
mark stats_history

# 4) Synchronous HTTP file service + sendfile
tmux select-window -t demo:0
tmux set -g status-left ' APUE · sync file + sendfile '
tmux send-keys -t demo:0 "curl -sS http://127.0.0.1:9001/README.txt | head -5" Enter
sleep 2.5
mark curl
tmux select-window -t demo:1
sleep 2.5
mark sendfile

# 5) Kill one worker and show automatic respawn
tmux select-window -t demo:0
tmux set -g status-left ' APUE · kill + respawn '
tmux send-keys -t demo:0 "bash scripts/demo_kill_worker.sh" Enter
sleep 3
mark respawn
tmux select-window -t demo:1
sleep 3
mark respawn_log

# 6) End-to-end tests
tmux select-window -t demo:0
tmux set -g status-left ' APUE · tests '
tmux send-keys -t demo:0 "python3 tests/smoke_test.py 2>&1 | tee /tmp/apue_video_test.log | grep '\\[PASS\\]'" Enter
sleep 8
mark tests
tmux send-keys -t demo:0 "echo DEMO COMPLETE" Enter
sleep 2
tmux set -g status-left ' APUE · done '
mark end

# finalize recording
kill -INT "$FF_PID" 2>/dev/null || true
wait "$FF_PID" 2>/dev/null || true
kill "$TIMER_PID" 2>/dev/null || true
cp "$MARKS" demo_marks.txt
cp /tmp/demo_sizes.txt demo_sizes.txt 2>/dev/null || true
tmux kill-server 2>/dev/null || true
kill "$XTERM_PID" 2>/dev/null || true
kill "$XVFB_PID" 2>/dev/null || true
if [ -f /tmp/apue_demo.pid ]; then
  kill "$(cat /tmp/apue_demo.pid)" 2>/dev/null || true
fi
trap - EXIT
