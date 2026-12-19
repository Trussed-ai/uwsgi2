# Benchmarks: the asgi engine against uvicorn

`bench.sh` runs the same ASGI application on the uWSGI asgi engine and on
uvicorn[standard] (httptools, uvloop and the websockets library), one worker
each. It measures HTTP and WebSocket cases with and without nginx in front.

```sh
t/asgi/bench/bench.sh                  # 10 s per case, 2 rounds, every path and case
t/asgi/bench/bench.sh 5 1              # quicker
VIA=direct CASES="get ws" t/asgi/bench/bench.sh
APPS="hello fastapi" OUT=results.tsv t/asgi/bench/bench.sh
SERVERS="uvicorn engine-nobatch engine" t/asgi/bench/bench.sh   # write batching off and on
```

The header of `bench.sh` lists the paths, cases and environment variables.
The script needs a built `uwsgi` in the repository root, wrk (`.tools/wrk` by
default), nginx for the nginx paths, and a virtualenv (`VENV`) with
uvicorn[standard], plus fastapi for `APPS=fastapi`.

| File | |
|---|---|
| `bench.sh` | starts the servers and a private nginx, runs the cases, prints a summary |
| `hello.py` | the bare ASGI application: `/`, `/echo` (body echo), `/stream` (20 chunks), WebSocket echo |
| `fastapi_app.py` | the same through FastAPI: `/json`, `/completion`, `/stream`, `/ws` |
| `run_uvicorn.py` | uvicorn the way the baseline runs it: `module:app PORT` or `module:app /path.sock` |
| `post.lua` | wrk script: a 2 KB chat-completion-like JSON POST |
| `ws_bench.py` | WebSocket echo client: messages per second, round trips, server CPU per message |

With `PIN=1` (the default on 4 or more CPUs), the backend runs on CPU 0, nginx
on CPUs 1–2 and the client on CPU 3. A direct client gets CPUs 2–3. The
`client` column shows how busy the client was: near 100% per client CPU means
the client, not the server, set the rate.
