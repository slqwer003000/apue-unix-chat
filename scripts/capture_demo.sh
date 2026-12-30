#!/usr/bin/env bash
# Capture real Linux runtime evidence for the presentation/video.
set -euo pipefail
export LANG=C.UTF-8
export LC_ALL=C.UTF-8

cd "$(dirname "$0")/.."
EVID="demo-evidence"
mkdir -p "$EVID"
rm -f /tmp/apue_demo.log /tmp/apue_demo.db*

./bin/apue_server \
  --port 19000 --file-port 19001 --workers 3 --threads 3 \
  --db-conns 3 --db /tmp/apue_demo.db --root webroot --heartbeat 2 \
  > /tmp/apue_demo.log 2>&1 &
SERVER_PID=$!

cleanup() {
  kill "$SERVER_PID" 2>/dev/null || true
  tmux kill-server 2>/dev/null || true
}
trap cleanup EXIT

for _ in $(seq 1 50); do
  if (echo > /dev/tcp/127.0.0.1/19000) 2>/dev/null && \
     (echo > /dev/tcp/127.0.0.1/19001) 2>/dev/null; then
    break
  fi
  sleep 0.1
done
sleep 0.5

tmux kill-server 2>/dev/null || true
tmux new-session -d -s alice -x 100 -y 30 -c "$PWD" \
  "./bin/apue_tui 127.0.0.1 19000 alice"
tmux new-session -d -s bob -x 100 -y 30 -c "$PWD" \
  "./bin/apue_tui 127.0.0.1 19000 bob"
sleep 1.2

tmux send-keys -t alice "hello from ncurses" Enter
sleep 0.6
tmux send-keys -t bob "hi alice, cross-worker message" Enter
sleep 1.2
tmux capture-pane -p -t alice > "$EVID/tui_alice.txt"
tmux capture-pane -p -t bob > "$EVID/tui_bob.txt"

tmux send-keys -t alice "/stats" Enter
sleep 0.7
tmux capture-pane -p -t alice > "$EVID/tui_alice_stats.txt"
tmux send-keys -t alice "/history" Enter
sleep 0.7
tmux capture-pane -p -t alice > "$EVID/tui_alice_history.txt"

# Synchronous HTTP file server + sendfile evidence.
curl -sS http://127.0.0.1:19001/README.txt > "$EVID/http_body.txt"

# Kill one worker and show the prefork process pool respawning it.
WORKER_PID=""
for _ in $(seq 1 30); do
  WORKER_PID=$(grep -oE '\[master\] worker id=0 pid=[0-9]+' /tmp/apue_demo.log \
    | head -1 | grep -oE '[0-9]+$' || true)
  if [ -n "$WORKER_PID" ]; then
    break
  fi
  sleep 0.1
done
if [ -z "$WORKER_PID" ]; then
  echo "worker 0 pid not found" >&2
  exit 1
fi
kill -9 "$WORKER_PID"
sleep 2
{
  echo "worker id=0 original pid=$WORKER_PID"
  echo "--- ps ---"
  ps -eo pid,ppid,stat,comm,args | grep '[a]pue_server'
  echo "--- respawn log ---"
  grep -E 'exited status|respawns|respawned' /tmp/apue_demo.log || true
} > "$EVID/worker_respawn.txt"

{
  echo "=== server log (selected) ==="
  grep -E '\[master\]|\[worker [0-9]+\] pid=|\[file\]|respawned' /tmp/apue_demo.log || true
  echo
  echo "=== server log tail ==="
  tail -40 /tmp/apue_demo.log
} > "$EVID/server_summary.txt"

tmux send-keys -t alice "/quit" Enter
tmux send-keys -t bob "/quit" Enter
sleep 0.5
tmux kill-server 2>/dev/null || true
kill "$SERVER_PID" 2>/dev/null || true
wait "$SERVER_PID" 2>/dev/null || true
SERVER_PID=""
trap - EXIT
