#!/bin/bash
#
# The Autobahn|Testsuite WebSocket conformance cases (its fuzzing client)
# against the asgi engine, and against uvicorn as a baseline, serving the
# same echo application (t/asgi/bench/hello.py).
#
#   t/asgi/autobahn.sh
#   SERVERS=engine t/asgi/autobahn.sh
#
# The permessage-deflate cases (12.* and 13.*) are left out: the engine does
# not offer compression. Messages up to 16 MB are sent (9.*), so both servers
# allow 32 MB.
#
# Environment:
#   SERVERS  engine and/or uvicorn (default "engine uvicorn")
#   CASES    a JSON list of case patterns (default ["*"])
#   VENV     virtualenv for the servers (default: .tools/bench-venv, see bench/setup_venv.sh)
#   OUT      where to keep the report (default: a new temporary directory)
#
# Needs docker (the crossbario/autobahn-testsuite image, pulled on first use)
# and a built uwsgi in the repository root. Prints the results per server and
# every case that is not OK for one of them; the HTML report is in
# $OUT/reports/index.html. Exits with 1 when a case fails for the engine.

set -u
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
VENV=${VENV:-$ROOT/.tools/bench-venv}
SERVERS=${SERVERS:-engine uvicorn}
CASES=${CASES:-'["*"]'}
OUT=${OUT:-$(mktemp -d)}
IMAGE=crossbario/autobahn-testsuite
ENGINE_PORT=9101
UVICORN_PORT=9102
PIDS=()

cleanup() {
	for pid in "${PIDS[@]}"; do
		kill "$pid" 2>/dev/null
		wait "$pid" 2>/dev/null
	done
}
trap cleanup EXIT
trap 'exit 130' INT TERM

for tool in docker "$ROOT/uwsgi" "$VENV/bin/python"; do
	command -v "$tool" >/dev/null || { echo "missing: $tool" >&2; exit 2; }
done
mkdir -p "$OUT/reports"

agents=()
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
		"$ROOT/uwsgi" --http-socket 127.0.0.1:$port --asgi hello:app --chdir "$ROOT/t/asgi/bench" --master --workers 1 \
			--die-on-term --virtualenv "$VENV" --websockets-max-size 32768 --disable-logging \
			</dev/null >"$OUT/engine.log" 2>&1 &
	else
		(cd bench && exec "$VENV/bin/python" -m uvicorn hello:app --host 127.0.0.1 --port $port \
			--ws-max-size 33554432 --no-access-log --log-level warning </dev/null >"$OUT/uvicorn.log" 2>&1) &
	fi
	PIDS+=($!)
	for _ in $(seq 50); do
		curl -sf -o /dev/null "http://127.0.0.1:$port/" && break
		sleep 0.2
	done
	curl -sf -o /dev/null "http://127.0.0.1:$port/" || { echo "$server did not start, see $OUT/$server.log" >&2; exit 2; }
	agents+=("{\"agent\": \"$server\", \"url\": \"ws://127.0.0.1:$port\"}")
done

cat >"$OUT/fuzzingclient.json" <<EOF
{
  "outdir": "/ab/reports",
  "servers": [$(IFS=,; echo "${agents[*]}")],
  "cases": $CASES,
  "exclude-cases": ["12.*", "13.*"],
  "exclude-agent-cases": {}
}
EOF

docker run --rm --network host -u "$(id -u):$(id -g)" -v "$OUT:/ab" "$IMAGE" \
	wstest -m fuzzingclient -s /ab/fuzzingclient.json >"$OUT/wstest.log" 2>&1 || {
	echo "wstest failed, see $OUT/wstest.log" >&2
	exit 2
}

"$VENV/bin/python" - "$OUT/reports/index.json" <<'EOF'
import collections, json, sys

index = json.load(open(sys.argv[1]))
agents = sorted(index)

def key(case):
    return tuple(int(p) for p in case.split('.'))

for agent in agents:
    counts = collections.Counter((r['behavior'], r['behaviorClose']) for r in index[agent].values())
    print('%-8s %d cases: %s' % (agent, len(index[agent]), ', '.join('%s/%s %d' % (b, c, n) for (b, c), n in sorted(counts.items()))))
print()
print('not OK (behaviour/close behaviour, close code sent by the server):')
print('  %-8s' % 'case' + ''.join('%-36s' % a for a in agents))
for case in sorted({c for a in agents for c in index[a]}, key=key):
    rows = [index[a].get(case) for a in agents]
    if all(r and r['behavior'] == 'OK' and r['behaviorClose'] == 'OK' for r in rows):
        continue
    print('  %-8s' % case + ''.join('%-36s' % ('%s/%s %s' % (r['behavior'], r['behaviorClose'], r.get('remoteCloseCode')) if r else '-') for r in rows))
failed = [c for c, r in index.get('engine', {}).items() if 'FAILED' in (r['behavior'], r['behaviorClose'])]
print()
print('engine: %s' % ('failed %s' % ', '.join(sorted(failed, key=key)) if failed else 'no failures'))
sys.exit(1 if failed else 0)
EOF
status=$?
echo "report: $OUT/reports/index.html"
exit $status
