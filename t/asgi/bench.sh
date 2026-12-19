#!/bin/bash
# Compare uvicorn (httptools + uvloop) with the uwsgi asgi engine, one worker each.
#
#   t/asgi/bench.sh [seconds per case]
#
# Needs wrk (WRK, default .tools/wrk in the repository) and ab; PYTHON is the
# interpreter that has uvicorn, uvloop and fastapi, VENV the virtualenv of the same.
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
WRK=${WRK:-$ROOT/.tools/wrk}
VENV=${VENV:-/home/web/tc-dp/aggregator/.venv}
PYTHON=${PYTHON:-$VENV/bin/python}
SECONDS_PER_CASE=${1:-8}
PORT=7392
LOG=$(mktemp)
trap 'rm -f "$LOG"' EXIT

wait_port() {
	for _ in $(seq 50); do
		curl -s -o /dev/null "http://127.0.0.1:$PORT$1" && return 0
		sleep 0.1
	done
	echo "server did not start" >&2
	return 1
}

rps() {
	"$WRK" -t2 -c64 -d"${SECONDS_PER_CASE}s" "$@" | awk '/Requests\/sec/ {printf "%d", $2} /Non-2xx/ {bad=1} END {if (bad) printf " (errors!)"}'
}

run_cases() {
	# $1: server name, $2: application, rest: command
	local name=$1 app=$2
	shift 2
	"$@" >"$LOG" 2>&1 &
	local pid=$!
	if [ "$app" = hello ]; then
		wait_port / || { kill $pid; return; }
		printf '%-10s %-28s %s\n' "$name" "hello, keep-alive" "$(rps http://127.0.0.1:$PORT/)"
		printf '%-10s %-28s %s\n' "$name" "bare stream, 20 chunks" "$(rps http://127.0.0.1:$PORT/stream)"
		printf '%-10s %-28s %s\n' "$name" "hello, new connections (ab)" "$(ab -q -c 64 -n 40000 http://127.0.0.1:$PORT/ 2>&1 | awk '/Requests per second/ {printf "%d", $4}')"
	else
		wait_port /json || { kill $pid; return; }
		printf '%-10s %-28s %s\n' "$name" "fastapi GET json" "$(rps http://127.0.0.1:$PORT/json)"
		printf '%-10s %-28s %s\n' "$name" "fastapi POST 2KB json" "$(rps -s post.lua http://127.0.0.1:$PORT/completion)"
		printf '%-10s %-28s %s\n' "$name" "fastapi stream, 20 chunks" "$(rps http://127.0.0.1:$PORT/stream)"
	fi
	kill -TERM $pid
	wait $pid 2>/dev/null
}

uwsgi_cmd() {
	echo "$ROOT/uwsgi" --http-socket 127.0.0.1:$PORT --asgi "$1" --master --workers 1 --virtualenv "$VENV" --die-on-term --disable-logging --listen 1024 ${UWSGI_ARGS:-}
}

run_cases uvicorn hello "$PYTHON" run_uvicorn.py hello:app $PORT
run_cases uwsgi hello $(uwsgi_cmd hello:app)
run_cases uvicorn fastapi "$PYTHON" run_uvicorn.py fastapi_app:app $PORT
run_cases uwsgi fastapi $(uwsgi_cmd fastapi_app:app)
