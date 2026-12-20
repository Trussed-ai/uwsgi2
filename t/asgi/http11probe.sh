#!/bin/bash
#
# Http11Probe (github.com/http-arena/Http11Probe) against the asgi engine, and
# against uvicorn as a baseline: about 220 raw-socket tests of how an HTTP/1.1
# server handles malformed, ambiguous and smuggling-prone requests, scored
# against the MUST/SHOULD/MAY wording of RFC 9110 and RFC 9112 (Pass, Fail,
# or Warn when the RFC allows both behaviours). Both servers run the probe's
# own ASGI application (src/Servers/UvicornServer/app.py).
#
#   t/asgi/http11probe.sh
#   SERVERS=engine t/asgi/http11probe.sh
#   t/asgi/http11probe.sh --category Smuggling      # more probe arguments
#
# Environment:
#   SERVERS     engine and/or uvicorn (default "engine uvicorn")
#   UWSGI_ARGS  extra options for the engine
#   VENV        virtualenv for the servers (default: .tools/bench-venv, see bench/setup_venv.sh)
#   OUT         where to keep the results (default: a new temporary directory)
#
# The probe is cloned at PROBE_COMMIT into .tools/Http11Probe and built and
# run with the .NET SDK image (docker). Prints each server's score and every
# test that fails for one of them; exits with 1 when a scored test fails for
# the engine.

set -u
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
VENV=${VENV:-$ROOT/.tools/bench-venv}
SERVERS=${SERVERS:-engine uvicorn}
OUT=${OUT:-$(mktemp -d)}
PROBE=$ROOT/.tools/Http11Probe
PROBE_COMMIT=d91311da62c48bf8985818545abc29069a882eb4
SDK=mcr.microsoft.com/dotnet/sdk:10.0
APP_DIR=$PROBE/src/Servers/UvicornServer
ENGINE_PORT=9201
UVICORN_PORT=9202
PIDS=()

cleanup() {
	for pid in "${PIDS[@]}"; do
		kill "$pid" 2>/dev/null
		wait "$pid" 2>/dev/null
	done
}
trap cleanup EXIT
trap 'exit 130' INT TERM

for tool in docker git "$ROOT/uwsgi" "$VENV/bin/python"; do
	command -v "$tool" >/dev/null || { echo "missing: $tool" >&2; exit 2; }
done
mkdir -p "$OUT"

dotnet() {
	docker run --rm -u "$(id -u):$(id -g)" -e HOME=/src/.home -e DOTNET_CLI_TELEMETRY_OPTOUT=1 -e DOTNET_NOLOGO=1 \
		--network host -v "$PROBE:/src" -v "$OUT:/out" -w /src "$SDK" dotnet "$@"
}

# the probe at the pinned commit, built once
if [ ! -d "$PROBE/.git" ]; then
	git clone -q --filter=blob:none https://github.com/http-arena/Http11Probe.git "$PROBE" || exit 2
fi
if [ "$(git -C "$PROBE" rev-parse HEAD)" != "$PROBE_COMMIT" ]; then
	git -C "$PROBE" -c advice.detachedHead=false checkout -q "$PROBE_COMMIT" || exit 2
	rm -rf "$PROBE/.out"
fi
if [ ! -f "$PROBE/.out/Http11Probe.Cli.dll" ]; then
	mkdir -p "$PROBE/.home"
	dotnet publish src/Http11Probe.Cli -c Release -o /src/.out >"$OUT/build.log" 2>&1 || {
		echo "the probe did not build, see $OUT/build.log" >&2
		exit 2
	}
fi

status=0
for server in $SERVERS; do
	case "$server" in
	engine) port=$ENGINE_PORT ;;
	uvicorn) port=$UVICORN_PORT ;;
	*) echo "unknown server: $server" >&2; exit 2 ;;
	esac
	if ss -Hltn "sport = :$port" | grep -q .; then
		echo "port $port is taken" >&2
		exit 2
	fi
	if [ "$server" = engine ]; then
		# shellcheck disable=SC2086
		"$ROOT/uwsgi" --http-socket 127.0.0.1:$port --asgi app:app --chdir "$APP_DIR" --master --workers 1 \
			--die-on-term --virtualenv "$VENV" --buffer-size 32768 --disable-logging ${UWSGI_ARGS:-} \
			</dev/null >"$OUT/engine.log" 2>&1 &
	else
		(cd "$APP_DIR" && exec "$VENV/bin/python" -m uvicorn app:app --host 127.0.0.1 --port $port \
			--no-access-log --log-level warning </dev/null >"$OUT/uvicorn.log" 2>&1) &
	fi
	PIDS+=($!)
	for _ in $(seq 50); do
		curl -sf -o /dev/null "http://127.0.0.1:$port/" && break
		sleep 0.2
	done
	curl -sf -o /dev/null "http://127.0.0.1:$port/" || { echo "$server did not start, see $OUT/$server.log" >&2; exit 2; }
	dotnet /src/.out/Http11Probe.Cli.dll --host 127.0.0.1 --port $port --output "/out/$server.json" "$@" \
		>"$OUT/$server.out" 2>&1 || { echo "the probe failed on $server, see $OUT/$server.out" >&2; exit 2; }
done

"$VENV/bin/python" - "$OUT" $SERVERS <<'EOF'
import json, sys

out, servers = sys.argv[1], sys.argv[2:]
results = {s: {r['id']: r for r in json.load(open('%s/%s.json' % (out, s)))['results']} for s in servers}
for s in servers:
    summary = json.load(open('%s/%s.json' % (out, s)))['summary']
    print('%-8s %d/%d scored tests pass, %d fail, %d warnings, %d unscored, %d errors' % (
        s, summary['passed'] + summary['warnings'], summary['scored'], summary['failed'], summary['warnings'],
        summary['total'] - summary['scored'], summary['errors']))
print()

def failing(r):
    return r['scored'] and r['verdict'] == 'Fail'

ids = sorted({i for s in servers for i, r in results[s].items() if failing(r)}, key=lambda i: (results[servers[0]][i]['category'], i))
if ids:
    print('failing for one of them (verdict, status, connection):')
    print('  %-42s %-6s %s' % ('test', 'level', ''.join('%-26s' % s for s in servers)))
    for i in ids:
        first = results[servers[0]][i]
        cells = ''.join('%-26s' % ('%s %s %s' % (results[s][i]['verdict'], results[s][i].get('statusCode'), results[s][i].get('connectionState'))) for s in servers)
        print('  %-42s %-6s %s' % (i, first['rfcLevel'][:6], cells))
engine_failed = 'engine' in results and any(failing(r) for r in results['engine'].values())
sys.exit(1 if engine_failed else 0)
EOF
status=$?
echo "results: $OUT/<server>.json, the probe's output in $OUT/<server>.out"
exit $status
