#!/bin/bash
# Make the benchmark's virtualenv (.tools/bench-venv in the repository) with
# uv, on the Python the uwsgi binary is linked with.
set -eu
cd "$(dirname "$0")"
ROOT=$(cd ../../.. && pwd)
VENV=${VENV:-$ROOT/.tools/bench-venv}
PYTHON=${PYTHON:-$(ldd "$ROOT/uwsgi" | awk '/libpython/ { sub(/\/lib\/libpython.*/, "", $3); print $3 "/bin/python3" }')}
uv venv --python "$PYTHON" "$VENV"
VIRTUAL_ENV=$VENV uv pip install -r requirements.txt
