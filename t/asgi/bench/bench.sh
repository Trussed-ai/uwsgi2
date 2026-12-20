#!/bin/bash
#
# The uWSGI asgi engine against uvicorn[standard] (httptools, uvloop and the
# websockets library) and Granian (Rust: hyper and tokio, with uvloop), one
# worker each, serving the same ASGI application, with and without nginx in
# front.
#
#   t/asgi/bench/bench.sh [seconds per case] [rounds]
#
# Paths (VIA, default all three):
#   direct      client -> backend over TCP
#   nginx-tcp   client -> nginx -> backend over TCP, upstream keep-alive
#   nginx-unix  client -> nginx -> backend over a unix socket, upstream keep-alive
#
# Cases (CASES, default all):
#   get     GET, a short response (wrk, 64 keep-alive connections)
#   post    POST of a 2 KB JSON body (wrk, post.lua); hello echoes it back
#   stream  GET of a response streamed in 20 chunks, no Content-Length (wrk)
#   close   GET with a new connection for every request (wrk, Connection: close);
#           direct only: behind nginx it measures nginx accepting connections
#   ws      WebSocket echo, 32-byte messages, 16 connections sending 50 at a time
#   ws1     WebSocket echo, 32-byte messages, 64 connections, one at a time (ping-pong)
#   ws16k   WebSocket echo, 16 KB messages, 16 connections sending 4 at a time
#   asset   GET of an 8 KB static file (framework applications only: the framework's static
#           files, like a bundled frontend)
#   bundle  GET of a 3.3 MB static file (framework applications only), the size of a frontend's
#           JS bundle
#   spa     GET of a page of the single-page application: index.html (framework applications only)
#           (the file cases are left out of the default CASES)
#
# Applications (APPS, default "hello"):
#   hello       hello.py, a bare ASGI application
#   starlette   starlette_app.py, the same cases through Starlette (JSON with the standard library)
#   fastapi     fastapi_app.py, the handlers of starlette_app.py as FastAPI routes (no Pydantic)
#   blacksheep  blacksheep_app.py, the same cases through BlackSheep
#
# Environment:
#   VIA, CASES, APPS
#   SERVERS     what to compare, the first one is the reference (default "uvicorn granian engine"):
#               uvicorn, granian, engine, engine-nobatch (the engine with --asgi-no-write-batching),
#               engine-static (the engine with --static-map /static=...: uWSGI serves the files,
#               the application only the pages of spa)
#   NGINX       nginx binary (default: the one in PATH, else /usr/sbin/nginx)
#   WRK         wrk binary (default: .tools/wrk in the repository)
#   VENV        virtualenv with the packages of requirements.txt (default: .tools/bench-venv
#               in the repository, made by setup_venv.sh)
#   PIN         1 (default): backend on CPU 0, nginx on CPUs 1-2, the client on CPU 3
#               (CPUs 2-3 when direct); 0: no pinning
#   ACCESS_LOG  1: the servers log every request, the way each does by default (uvicorn's
#               access logger, the engine's C request logger, Granian's --access-log),
#               to a file; 0 (default): no request logging anywhere
#   UWSGI_ARGS  extra options for the engine
#   GRANIAN_ARGS  extra options for Granian
#   OUT         a file to keep the raw results in (tab-separated)
#
# nginx runs as a private instance (its own config, ports and temporary
# directory); a system nginx is left alone. It proxies like the dev server:
# HTTP/1.1, upstream keep-alive, X-Forwarded-* headers, WebSocket upgrades.
#
# Reported for each case: requests or messages per second, latency (wrk's
# percentiles; for WebSockets the round trip of a batch), the CPU time the
# backend and nginx spend per 1000 requests or messages, and the client's CPU
# use, which shows whether the client was the limit.

set -u
cd "$(dirname "$0")"
ROOT=$(cd ../../.. && pwd)
HERE=$(pwd)
WRK=${WRK:-$ROOT/.tools/wrk}
VENV=${VENV:-$ROOT/.tools/bench-venv}
PYTHON=$VENV/bin/python
NGINX=${NGINX:-$(command -v nginx || echo /usr/sbin/nginx)}
VIA=${VIA:-direct nginx-tcp nginx-unix}
CASES=${CASES:-get post stream close ws ws1 ws16k}
APPS=${APPS:-hello}
SERVERS=${SERVERS:-uvicorn granian engine}
DURATION=${1:-10}
ROUNDS=${2:-2}
PIN=${PIN:-1}
ACCESS_LOG=${ACCESS_LOG:-0}
[ "$(nproc)" -lt 4 ] && PIN=0

for tool in "$WRK" "$PYTHON" "$ROOT/uwsgi"; do
	[ -x "$tool" ] || { echo "missing: $tool (setup_venv.sh makes the virtualenv)" >&2; exit 1; }
done
case "$VIA" in *nginx*) [ -x "$NGINX" ] || { echo "missing: $NGINX" >&2; exit 1; } ;; esac

TMP=$(mktemp -d)
RESULTS=${OUT:-$TMP/results}
: >"$RESULTS"

# the static files of the file cases
mkdir -p "$TMP/static/assets"
head -c 1200 /dev/urandom | base64 -w 100 | sed '1i <!doctype html>' >"$TMP/static/index.html"
head -c 6000 /dev/urandom | base64 -w 100 >"$TMP/static/assets/app.css"
head -c 2500000 /dev/urandom | base64 -w 100 >"$TMP/static/assets/index.js"
BACKEND_PID=
NGINX_RUNNING=

on_cpu() {
	# on_cpu CPUS command...: pinned when PIN=1
	if [ "$PIN" = 1 ]; then taskset -c "$1" "${@:2}"; else "${@:2}"; fi
}

stop_backend() {
	[ -n "$BACKEND_PID" ] || return
	kill -TERM "$BACKEND_PID" 2>/dev/null
	wait "$BACKEND_PID" 2>/dev/null
	BACKEND_PID=
}

cleanup() {
	stop_backend
	[ -n "$NGINX_RUNNING" ] && "$NGINX" -s quit -p "$TMP" -c "$TMP/nginx.conf" -e "$TMP/error.log" 2>/dev/null
	sleep 0.5
	rm -rf "$TMP"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# ---------------------------------------------------------------- nginx

# one server block per backend address: 7581 tcp, 7582 unix
server_block() {
	cat <<EOF
    upstream backend_$1 { server $2; keepalive 256; }
    server {
        listen 127.0.0.1:$3;
        location / {
            proxy_pass http://backend_$1;
            proxy_http_version 1.1;
            proxy_set_header Upgrade \$http_upgrade;
            proxy_set_header Connection \$connection_upgrade;
            proxy_set_header Host \$host;
            proxy_set_header X-Real-IP \$remote_addr;
            proxy_set_header X-Forwarded-For \$proxy_add_x_forwarded_for;
            proxy_set_header X-Forwarded-Proto \$scheme;
        }
    }
EOF
}

start_nginx() {
	local affinity=
	[ "$PIN" = 1 ] && affinity="worker_cpu_affinity 0010 0100;"
	cat >"$TMP/nginx.conf" <<EOF
worker_processes 2;
$affinity
pid $TMP/nginx.pid;
error_log $TMP/error.log warn;
events { worker_connections 4096; }
http {
    access_log off;
    client_body_temp_path $TMP/body;
    proxy_temp_path $TMP/proxy;
    fastcgi_temp_path $TMP/fastcgi;
    uwsgi_temp_path $TMP/uwsgi;
    scgi_temp_path $TMP/scgi;
    # "Connection: upgrade" for WebSockets, no Connection header otherwise,
    # so that plain requests keep the upstream connection alive
    map \$http_upgrade \$connection_upgrade { default upgrade; '' ''; }
$(server_block tcp 127.0.0.1:7591 7581)
$(server_block unix unix:$TMP/backend.sock 7582)
}
EOF
	"$NGINX" -p "$TMP" -c "$TMP/nginx.conf" -e "$TMP/error.log" || exit 1
	NGINX_RUNNING=1
	sleep 0.5
}

# ---------------------------------------------------------------- backends

# the port the client talks to
client_port() {
	case "$1" in
	direct) echo 7591 ;;
	nginx-tcp) echo 7581 ;;
	nginx-unix) echo 7582 ;;
	esac
}

# route APP CASE: the path a case requests
route() {
	case "$1:$2" in
	hello:post) echo /echo ;;
	hello:stream) echo /stream ;;
	hello:*) echo / ;;
	# the framework applications
	*:get | *:close) echo /json ;;
	*:post) echo /completion ;;
	*:stream) echo /stream ;;
	*:ws*) echo /ws ;;
	*:asset) echo /static/assets/app.css ;;
	*:bundle) echo /static/assets/index.js ;;
	*:spa) echo /static/settings/profile ;;
	esac
}

module() {
	case "$1" in
	hello) echo hello:app ;;
	starlette | fastapi | blacksheep) echo "$1_app:app" ;;
	*) echo "unknown application: $1" >&2; return 1 ;;
	esac
}

start_backend() {
	# start_backend engine|uvicorn VIA APP
	local address=127.0.0.1:7591 port cmd
	port=$(client_port "$2")
	if [ "$2" = nginx-unix ]; then
		address=$TMP/backend.sock
		rm -f "$address"
	elif ss -Hltn "sport = :7591" | grep -q .; then
		echo "port 7591 is taken by another process" >&2
		return 1
	fi
	if [ "$1" = granian ]; then
		local listen=(--host 127.0.0.1 --port 7591)
		[ "$2" = nginx-unix ] && listen=(--uds "$address")
		local logging=(--log-level warning)
		[ "$ACCESS_LOG" = 1 ] && logging=(--log-level info --access-log)
		cmd=("$VENV/bin/granian" --interface asgi --workers 1 --loop uvloop --http 1 --backlog 1024
			"${logging[@]}" "${listen[@]}" ${GRANIAN_ARGS:-} "$(module "$3")")
	elif [ "$1" != uvicorn ]; then
		# shellcheck disable=SC2206
		cmd=("$ROOT/uwsgi" --http-socket "$address" --asgi "$(module "$3")" --chdir "$HERE" --master --workers 1
			--virtualenv "$VENV" --die-on-term --listen 1024 ${UWSGI_ARGS:-})
		[ "$ACCESS_LOG" = 1 ] || cmd+=(--disable-logging)
		case "$1" in
		engine) ;;
		engine-nobatch) cmd+=(--asgi-no-write-batching) ;;
		engine-static) cmd+=(--static-map "/static=$TMP/static") ;;
		*) echo "unknown server: $1" >&2; return 1 ;;
		esac
	else
		cmd=("$PYTHON" run_uvicorn.py "$(module "$3")" "${address#127.0.0.1:}")
	fi
	# taskset execs the server: $! is the server itself
	[ "$PIN" = 1 ] && cmd=(taskset -c 0 "${cmd[@]}")
	BENCH_STATIC_DIR=$TMP/static ACCESS_LOG=$ACCESS_LOG "${cmd[@]}" >"$TMP/backend.log" 2>&1 &
	BACKEND_PID=$!
	for _ in $(seq 100); do
		if ! kill -0 "$BACKEND_PID" 2>/dev/null; then
			break
		fi
		curl -sf -o /dev/null "http://127.0.0.1:$port$(route "$3" get)" && return 0
		sleep 0.1
	done
	echo "$1 did not start for $2:" >&2
	cat "$TMP/backend.log" >&2
	BACKEND_PID=
	return 1
}

# the process that serves requests: the worker of the engine or of Granian
# (with all its threads), or uvicorn itself
serving_pid() {
	local child
	child=$(pgrep -P "$BACKEND_PID" | head -1)
	echo "${child:-$BACKEND_PID}"
}

cpu_ticks() {
	local total=0 pid fields
	for pid in "$@"; do
		read -r -a fields <"/proc/$pid/stat" || continue
		total=$((total + fields[13] + fields[14]))
	done
	echo $total
}

# ---------------------------------------------------------------- measurement

# result VIA APP CASE SERVER RATE P50 P99 BACKEND NGINX CLIENT FLAG: keep and print a row
result() {
	local IFS=$'\t'
	echo "$*" | tee -a "$RESULTS" |
		awk -F'\t' '{ printf "  %-10s %-7s %-6s %-14s %9d/s   p50 %7s ms  p99 %7s ms   backend %6s  nginx %6s ms/1k   client %3s%% %s\n",
			$1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11 }'
}

measure_wrk() {
	# measure_wrk VIA APP CASE SERVER CLIENT_CPUS
	local via=$1 app=$2 name=$3 server=$4 cpus=$5
	local port path worker nginx_workers=() b0 n0 b1 n1 args=()
	port=$(client_port "$via")
	path=$(route "$app" "$name")
	worker=$(serving_pid)
	[ -n "$NGINX_RUNNING" ] && [ "$via" != direct ] && read -r -a nginx_workers <<<"$(pgrep -P "$(cat "$TMP/nginx.pid")" | tr '\n' ' ')"
	case "$name" in
	post) args=(-s post.lua) ;;
	close) args=(-H 'Connection: close') ;;
	esac

	on_cpu "$cpus" "$WRK" -t2 -c64 -d2s "${args[@]}" "http://127.0.0.1:$port$path" >/dev/null # warm-up

	b0=$(cpu_ticks "$worker")
	n0=$(cpu_ticks "${nginx_workers[@]}")
	TIMEFORMAT='%R %U %S'
	{ time on_cpu "$cpus" "$WRK" -t2 -c64 -d"${DURATION}s" --latency "${args[@]}" "http://127.0.0.1:$port$path" >"$TMP/wrk.out"; } 2>"$TMP/wrk.time"
	b1=$(cpu_ticks "$worker")
	n1=$(cpu_ticks "${nginx_workers[@]}")

	# shellcheck disable=SC2046
	result "$via" "$app" "$name" "$server" $(awk -v bt=$((b1 - b0)) -v nt=$((n1 - n0)) -v hz="$(getconf CLK_TCK)" \
		-v nginx=${#nginx_workers[@]} -v times="$(cat "$TMP/wrk.time")" '
		function ms(v) {
			if (v ~ /us$/) return v / 1000
			if (v ~ /ms$/) return v + 0
			if (v ~ /m$/) return v * 60000
			return v * 1000
		}
		/Requests\/sec/ { rps = $2 }
		/requests in/ { n = $1 }
		/^ +50%/ { p50 = ms($2) }
		/^ +99%/ { p99 = ms($2) }
		/Non-2xx|Socket errors/ { errors = 1 }
		END {
			split(times, t, " ")
			printf "%d %.2f %.2f %.1f %s %d %s", rps, p50, p99, bt * 1000 / hz / n * 1000,
				nginx ? sprintf("%.1f", nt * 1000 / hz / n * 1000) : "-", (t[2] + t[3]) / t[1] * 100, errors ? "ERRORS" : "-"
		}' "$TMP/wrk.out")
}

measure_ws() {
	# measure_ws VIA APP CASE SERVER CLIENT_CPUS
	local via=$1 app=$2 name=$3 server=$4 cpus=$5
	local port path nginx_workers= args out
	port=$(client_port "$via")
	path=$(route "$app" "$name")
	[ -n "$NGINX_RUNNING" ] && [ "$via" != direct ] && nginx_workers=$(pgrep -P "$(cat "$TMP/nginx.pid")" | tr '\n' ' ')
	case "$name" in
	ws) args=(--size 32 --batch 50 --connections 16) ;;
	ws1) args=(--size 32 --batch 1 --connections 64) ;;
	ws16k) args=(--size 16384 --batch 4 --connections 16) ;;
	esac
	# one client process per client CPU
	[ "$cpus" = 2-3 ] && args+=(--processes 2)
	if out=$(on_cpu "$cpus" "$PYTHON" ws_bench.py "$port" --path "$path" "${args[@]}" --seconds "$DURATION" --warmup 2 \
		--backend-pids "$(serving_pid)" --nginx-pids "$nginx_workers" 2>"$TMP/ws.err"); then
		# shellcheck disable=SC2086
		result "$via" "$app" "$name" "$server" $out -
	else
		result "$via" "$app" "$name" "$server" 0 - - - - - ERRORS
		sed 's/^/    /' "$TMP/ws.err" | tail -3
		[ "$via" != direct ] && sed 's/^/    nginx: /' "$TMP/error.log" | tail -3
	fi
}

run_cases() {
	# run_cases VIA APP SERVER
	local cpus=3 name
	[ "$1" = direct ] && cpus=2-3
	for name in $CASES; do
		case "$2:$name" in
		hello:asset | hello:bundle | hello:spa) continue ;;
		esac
		case "$name" in
		close) [ "$1" = direct ] && measure_wrk "$1" "$2" "$name" "$3" "$cpus" ;;
		ws*) measure_ws "$1" "$2" "$name" "$3" "$cpus" ;;
		*) measure_wrk "$1" "$2" "$name" "$3" "$cpus" ;;
		esac
	done
}

# ---------------------------------------------------------------- run

case "$VIA" in *nginx*) start_nginx ;; esac
versions=$("$PYTHON" -c 'import sys, importlib.metadata as m; print("python %d.%d.%d, " % sys.version_info[:3] + ", ".join("%s %s" % (p, m.version(p)) for p in ("uvicorn", "granian", "uvloop", "websockets", "starlette", "fastapi", "blacksheep")))')
echo "$versions${NGINX_RUNNING:+, nginx $("$NGINX" -v 2>&1 | sed 's/.*\///')}"
echo "$(nproc) CPUs ($(awk -F': ' '/model name/ { print $2; exit }' /proc/cpuinfo)), ${DURATION}s per case, $ROUNDS round(s), pinned: $([ "$PIN" = 1 ] && echo yes || echo no)"
echo "client: wrk -t2 -c64 for HTTP, ws_bench.py for WebSockets (one process per client CPU)"
echo "request logging: $([ "$ACCESS_LOG" = 1 ] && echo "on, to a file" || echo off)"
for round in $(seq "$ROUNDS"); do
	echo "round $round"
	for via in $VIA; do
		for app in $APPS; do
			for server in $SERVERS; do
				start_backend "$server" "$via" "$app" || exit 1
				run_cases "$via" "$app" "$server"
				[ "$ACCESS_LOG" = 1 ] && echo "  ($server wrote $(wc -l <"$TMP/backend.log") log lines)"
				stop_backend
			done
		done
	done
done

# ---------------------------------------------------------------- summary

echo
echo "mean over $ROUNDS round(s): requests or messages per second, p50 latency (ms), backend CPU (ms per 1000)"
echo "ratios are against $(echo $SERVERS | cut -d' ' -f1)"
awk -F'\t' -v servers="$SERVERS" '
	BEGIN { ns = split(servers, srv, " ") }
	{
		key = $1 "\t" $2 "\t" $3
		if (!(key in seen)) { seen[key] = 1; order[++k] = key }
		rate[key, $4] += $5; p50[key, $4] += $6; cpu[key, $4] += $8; cnt[key, $4]++
		if ($10 > client[key]) client[key] = $10
		if ($11 != "-") bad[key] = 1
	}
	function mean(a, key, s) { return cnt[key, s] ? a[key, s] / cnt[key, s] : 0 }
	function short(name) { return name == "engine-nobatch" ? "nobatch" : name == "engine-static" ? "static" : name }
	END {
		line = sprintf("  %-10s %-7s %-6s", "", "", "")
		for (j = 1; j <= ns; j++) line = line sprintf(" %9s", short(srv[j]))
		for (j = 2; j <= ns; j++) line = line sprintf(" %8s", "ratio")
		line = line "   p50:"
		for (j = 1; j <= ns; j++) line = line sprintf(" %7s", short(srv[j]))
		line = line "   CPU:"
		for (j = 1; j <= ns; j++) line = line sprintf(" %7s", short(srv[j]))
		print line "   client max"
		for (i = 1; i <= k; i++) {
			key = order[i]; split(key, part, "\t")
			line = sprintf("  %-10s %-7s %-6s", part[1], part[2], part[3])
			for (j = 1; j <= ns; j++) line = line sprintf(" %9d", mean(rate, key, srv[j]))
			ref = mean(rate, key, srv[1])
			for (j = 2; j <= ns; j++) {
				r = mean(rate, key, srv[j])
				line = line sprintf(" %8s", ref && r ? sprintf("%.2fx", r / ref) : "-")
			}
			line = line "       "
			for (j = 1; j <= ns; j++) line = line sprintf(" %7.2f", mean(p50, key, srv[j]))
			line = line "       "
			for (j = 1; j <= ns; j++) line = line sprintf(" %7.1f", mean(cpu, key, srv[j]))
			print line sprintf("   %3d%%%s", client[key], bad[key] ? "  ERRORS" : "")
		}
	}' "$RESULTS"
[ -n "${OUT:-}" ] && echo "raw results: $OUT"
exit 0
