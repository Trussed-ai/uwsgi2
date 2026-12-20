#!/bin/bash
#
# Falcon's ASGI server tests (tests/asgi/test_asgi_servers.py) against the
# asgi engine, and against uvicorn as a baseline. Falcon runs one set of
# tests against several real servers (uvicorn, daphne, Granian, Hypercorn),
# each started as a subprocess; falcon-uwsgi.patch adds the engine as one
# more. The tests cover HTTP methods, request bodies (bounded, large,
# multipart, invalid Content-Length), server-sent events and client
# disconnects, static files, lifespan, and WebSockets (close codes, receive
# queues, message types).
#
#   t/asgi/falcon_servers.sh                 # the engine and uvicorn
#   SERVERS=uwsgi t/asgi/falcon_servers.sh
#   t/asgi/falcon_servers.sh -x -k websocket # more pytest arguments
#
# Environment:
#   SERVERS     uwsgi, uvicorn, granian, hypercorn, daphne (default "uwsgi uvicorn");
#               granian, hypercorn and daphne are installed when asked for
#   UWSGI_ARGS  extra options for the engine
#   VENV        the tests' virtualenv (default .tools/falcon-venv, made on the Python
#               the uwsgi binary is linked with)
#
# Falcon is cloned at FALCON_VERSION into .tools/falcon, and the patch is
# applied there. Needs uv, git and a built uwsgi in the repository root.

set -eu
cd "$(dirname "$0")"
HERE=$(pwd)
ROOT=$(cd ../.. && pwd)
FALCON_VERSION=4.4.0
FALCON=$ROOT/.tools/falcon
VENV=${VENV:-$ROOT/.tools/falcon-venv}
SERVERS=${SERVERS:-uwsgi uvicorn}
PATCH=$HERE/falcon-uwsgi.patch

[ -x "$ROOT/uwsgi" ] || { echo "missing: $ROOT/uwsgi (build it first)" >&2; exit 2; }

# Falcon at the pinned version, patched
if [ ! -d "$FALCON/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$FALCON_VERSION" https://github.com/falconry/falcon.git "$FALCON"
fi
if [ "$(git -C "$FALCON" describe --tags 2>/dev/null)" != "$FALCON_VERSION" ]; then
	echo "$FALCON is not Falcon $FALCON_VERSION: remove it to clone again" >&2
	exit 2
fi
if ! git -C "$FALCON" apply --reverse --check "$PATCH" 2>/dev/null; then
	git -C "$FALCON" apply "$PATCH"
fi

# the virtualenv: Falcon without Cython, its test dependencies, and the servers
extra=()
for server in $SERVERS; do
	case "$server" in
	uwsgi | uvicorn) ;;
	granian | hypercorn | daphne) extra+=("$server") ;;
	*) echo "unknown server: $server" >&2; exit 2 ;;
	esac
done
if [ ! -x "$VENV/bin/python" ]; then
	PYTHON=$(ldd "$ROOT/uwsgi" | awk '/libpython/ { sub(/\/lib\/libpython.*/, "", $3); print $3 "/bin/python3" }')
	uv venv -q --python "$PYTHON" "$VENV"
fi
FALCON_DISABLE_CYTHON=Y VIRTUAL_ENV=$VENV uv pip install -q "$FALCON" pytest requests httpx \
	'websockets==16.1' 'uvicorn[standard]==0.57.0' 'uvloop==0.23.0' "${extra[@]}"

# the servers' test ids end in [<server>] or [<server>-...]
selection=""
for server in $SERVERS; do
	selection="${selection:+$selection or }$server"
done

cd "$FALCON"
UWSGI_BIN=$ROOT/uwsgi "$VENV/bin/python" -m pytest tests/asgi/test_asgi_servers.py \
	-p no:cacheprovider -q -rfEs -k "$selection" "$@"
