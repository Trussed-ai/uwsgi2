#!/bin/bash
#
# nginx in front of the uWSGI asgi engine, and in front of uvicorn
# (httptools + uvloop, what uvicorn[standard] installs): one worker each,
# the same bare ASGI application (hello.py), measured with wrk through nginx.
#
#   t/asgi/nginx_bench.sh [seconds per case] [rounds]
#
# nginx runs as a private instance (its own config, ports and temporary
# directory); a system nginx is left alone. It proxies the way the dev server
# does: HTTP/1.1 with upstream keep-alive and X-Forwarded-* headers.
#
# Environment:
#   NGINX       nginx binary (default: the one in PATH, else /usr/sbin/nginx)
#   WRK         wrk binary (default: .tools/wrk in the repository)
#   VENV        virtualenv with uvicorn, uvloop and httptools (default: the aggregator's)
#   TRANSPORTS  between nginx and the backends: "tcp unix" (default), "tcp" or "unix"
#   PIN         1 (default): backend on CPU 0, nginx on CPUs 1-2, wrk on CPU 3; 0: no pinning
#
# For each case: requests per second, wrk's latency percentiles, and the CPU
# time the backend and nginx spend per 1000 requests.

set -u
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
HERE=$(pwd)
WRK=${WRK:-$ROOT/.tools/wrk}
VENV=${VENV:-/home/web/tc-dp/aggregator/.venv}
PYTHON=$VENV/bin/python
NGINX=${NGINX:-$(command -v nginx || echo /usr/sbin/nginx)}
TRANSPORTS=${TRANSPORTS:-tcp unix}
DURATION=${1:-10}
ROUNDS=${2:-2}
PIN=${PIN:-1}
[ "$(nproc)" -lt 4 ] && PIN=0

for tool in "$WRK" "$NGINX" "$PYTHON" "$ROOT/uwsgi"; do
	[ -x "$tool" ] || { echo "missing: $tool" >&2; exit 1; }
done

TMP=$(mktemp -d)
RESULTS=$TMP/results
BACKEND_PID=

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
	[ -f "$TMP/nginx.pid" ] && "$NGINX" -s quit -p "$TMP" -c "$TMP/nginx.conf" -e "$TMP/error.log" 2>/dev/null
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
            proxy_set_header Connection "";
            proxy_set_header Host \$host;
            proxy_set_header X-Real-IP \$remote_addr;
            proxy_set_header X-Forwarded-For \$proxy_add_x_forwarded_for;
            proxy_set_header X-Forwarded-Proto \$scheme;
        }
    }
EOF
}

affinity=
[ "$PIN" = 1 ] && affinity="worker_cpu_affinity 0010 0100;"
cat > "$TMP/nginx.conf" <<EOF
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
$(server_block tcp 127.0.0.1:7591 7581)
$(server_block unix unix:$TMP/backend.sock 7582)
}
EOF
"$NGINX" -p "$TMP" -c "$TMP/nginx.conf" -e "$TMP/error.log" || exit 1
sleep 0.5

# ---------------------------------------------------------------- backends

start_backend() {
	# start_backend engine|uvicorn tcp|unix
	local address=127.0.0.1:7591 port=7581 cmd
	if [ "$2" = unix ]; then
		address=$TMP/backend.sock
		port=7582
		rm -f "$address"
	elif ss -Hltn "sport = :7591" | grep -q .; then
		echo "port 7591 is taken by another process" >&2
		return 1
	fi
	if [ "$1" = engine ]; then
		cmd=("$ROOT/uwsgi" --http-socket "$address" --asgi hello:app --chdir "$HERE" --master --workers 1
			--virtualenv "$VENV" --die-on-term --disable-logging --listen 1024)
	else
		cmd=("$PYTHON" run_uvicorn.py hello:app "${address#127.0.0.1:}")
	fi
	# taskset execs the server: $! is the server itself
	[ "$PIN" = 1 ] && cmd=(taskset -c 0 "${cmd[@]}")
	"${cmd[@]}" >"$TMP/backend.log" 2>&1 &
	BACKEND_PID=$!
	for _ in $(seq 100); do
		if ! kill -0 "$BACKEND_PID" 2>/dev/null; then
			break
		fi
		curl -s -o /dev/null "http://127.0.0.1:$port/" && return 0
		sleep 0.1
	done
	echo "$1 did not start on $2:" >&2
	cat "$TMP/backend.log" >&2
	BACKEND_PID=
	return 1
}

# the process that serves requests: the engine's worker, or uvicorn itself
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

measure() {
	# measure server transport case path [wrk args]
	local server=$1 transport=$2 name=$3 path=$4
	shift 4
	local port=7581
	[ "$transport" = unix ] && port=7582
	local worker nginx_workers b0 n0 b1 n1 out
	worker=$(serving_pid)
	nginx_workers=$(pgrep -P "$(cat "$TMP/nginx.pid")" | tr '\n' ' ')

	# warm-up
	on_cpu 3 "$WRK" -t2 -c64 -d2s "$@" "http://127.0.0.1:$port$path" >/dev/null

	b0=$(cpu_ticks "$worker")
	n0=$(cpu_ticks $nginx_workers)
	out=$(on_cpu 3 "$WRK" -t2 -c64 -d"${DURATION}s" --latency "$@" "http://127.0.0.1:$port$path")
	b1=$(cpu_ticks "$worker")
	n1=$(cpu_ticks $nginx_workers)

	echo "$out" | awk -v server="$server" -v transport="$transport" -v name="$name" \
		-v bt=$((b1 - b0)) -v nt=$((n1 - n0)) -v hz="$(getconf CLK_TCK)" '
		/Requests\/sec/ { rps = $2 }
		/requests in/ { n = $1 }
		/^ +50%/ { p50 = $2 }
		/^ +99%/ { p99 = $2 }
		/Non-2xx|Socket errors/ { errors = 1 }
		END {
			printf "%s\t%s\t%s\t%d\t%s\t%s\t%.1f\t%.1f\t%s\n", server, transport, name, rps, p50, p99,
				bt * 1000 / hz / n * 1000, nt * 1000 / hz / n * 1000, errors ? "ERRORS" : ""
		}' | tee -a "$RESULTS" | awk -F'\t' '{ printf "  %-8s %-5s %-24s %8d req/s   p50 %-8s p99 %-8s backend %5.1f ms/1k   nginx %5.1f ms/1k %s\n", $1, $2, $3, $4, $5, $6, $7, $8, $9 }'
}

run_cases() {
	measure "$1" "$2" "GET hello" /
	measure "$1" "$2" "POST 2 KB echo" /echo -s post.lua
	measure "$1" "$2" "stream, 20 chunks" /stream
}

echo "nginx $("$NGINX" -v 2>&1 | sed 's/.*\///'), uvicorn $("$PYTHON" -c 'import uvicorn; print(uvicorn.__version__)'), wrk -t2 -c64 -d${DURATION}s, pinned: $([ "$PIN" = 1 ] && echo yes || echo no)"
for round in $(seq "$ROUNDS"); do
	echo "round $round"
	for transport in $TRANSPORTS; do
		for server in uvicorn engine; do
			start_backend "$server" "$transport" || exit 1
			run_cases "$server" "$transport"
			stop_backend
		done
	done
done

# ---------------------------------------------------------------- summary

echo
echo "mean over $ROUNDS round(s), requests per second"
awk -F'\t' '
	{ key = $2 "\t" $3; sum[key, $1] += $4; cnt[key, $1]++; cpu[key, $1] += $7; if (!(key in seen)) { seen[key] = 1; order[++k] = key } }
	END {
		printf "  %-5s %-24s %10s %10s %7s   %s\n", "", "", "uvicorn", "engine", "ratio", "backend ms/1k (uvicorn / engine)"
		for (i = 1; i <= k; i++) {
			key = order[i]; split(key, part, "\t")
			u = sum[key, "uvicorn"] / cnt[key, "uvicorn"]; e = sum[key, "engine"] / cnt[key, "engine"]
			printf "  %-5s %-24s %10d %10d %6.2fx   %.1f / %.1f\n", part[1], part[2], u, e, e / u,
				cpu[key, "uvicorn"] / cnt[key, "uvicorn"], cpu[key, "engine"] / cnt[key, "engine"]
		}
	}' "$RESULTS"
