#!/usr/bin/env bash
set -euo pipefail

LOG=/tmp/apue_demo.log
PID=$(grep -oE '\[master\] worker id=0 pid=[0-9]+' "$LOG" | head -1 | grep -oE '[0-9]+$' || true)
if [ -z "$PID" ]; then
  echo "worker 0 not found"
  exit 1
fi
printf 'kill -9 worker 0 pid=%s\n' "$PID"
kill -9 "$PID"
sleep 1
ps -eo pid,ppid,stat,args | grep '[a]pue_server' || true
