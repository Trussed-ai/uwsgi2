# Benchmarks: the asgi engine against uvicorn

`bench.sh` runs the same ASGI application on the uWSGI asgi engine, on
uvicorn[standard] (httptools, uvloop and the websockets library) and on
Granian (Rust I/O threads, uvloop), one worker each. It measures HTTP and
WebSocket cases with and without nginx in front.

```sh
t/asgi/bench/setup_venv.sh             # once: .tools/bench-venv from requirements.txt
t/asgi/bench/bench.sh                  # 10 s per case, 2 rounds, every path and case
t/asgi/bench/bench.sh 5 1              # quicker
VIA=direct CASES="get ws" t/asgi/bench/bench.sh
APPS="hello starlette fastapi blacksheep" OUT=results.tsv t/asgi/bench/bench.sh
SERVERS="uvicorn engine-nobatch engine" t/asgi/bench/bench.sh   # write batching off and on
ACCESS_LOG=1 t/asgi/bench/bench.sh     # every server logs every request, its own way
# static files of a bundled frontend: the framework's (pathsend where the server has it) and static-map
APPS="starlette fastapi blacksheep" CASES="asset bundle spa" SERVERS="uvicorn granian engine engine-static" t/asgi/bench/bench.sh
t/asgi/bench/frameworks.sh             # FastAPI against BlackSheep, on uvicorn and on the engine
```

The header of `bench.sh` lists the paths, cases and environment variables.
The script needs a built `uwsgi` in the repository root, wrk (`.tools/wrk` by
default), nginx for the nginx paths, and the virtualenv that `setup_venv.sh`
makes (or another one with the packages of `requirements.txt`, as `VENV`).

| File | |
|---|---|
| `bench.sh` | starts the servers and a private nginx, runs the cases, prints a summary |
| `frameworks.sh` | FastAPI against BlackSheep, each on uvicorn + uvloop and on the engine + uvloop (direct, 6 s per case): bench.sh, then a summary per server of the two frameworks |
| `hello.py` | the bare ASGI application: `/`, `/echo` (body echo), `/stream` (20 chunks), WebSocket echo |
| `starlette_app.py` | the framework cases on Starlette: `/json`, `/completion`, `/stream`, `/ws`, and `/static/...` (StaticFiles with an `index.html` fallback, like a single-page application bundled with its API); JSON with the standard library, no Pydantic |
| `fastapi_app.py` | the handlers of `starlette_app.py` registered as FastAPI routes: only FastAPI's routing and dependency resolution are added |
| `blacksheep_app.py` | the same routes on BlackSheep, with its own JSON, streaming, WebSocket and `serve_files()` |
| `requirements.txt`, `setup_venv.sh` | the benchmark's virtualenv: uvicorn and FastAPI as the aggregator pins them, Granian, BlackSheep |
| `run_uvicorn.py` | uvicorn the way the baseline runs it: `module:app PORT` or `module:app /path.sock` |
| `post.lua` | wrk script: a 2 KB chat-completion-like JSON POST |
| `ws_bench.py` | WebSocket echo client: messages per second, round trips, server CPU per message |

With `PIN=1` (the default on 4 or more CPUs), the backend runs on CPU 0, nginx
on CPUs 1–2 and the client on CPU 3. A direct client gets CPUs 2–3. The
`client` column shows how busy the client was: near 100% per client CPU means
the client, not the server, set the rate.

Pinning gives every server one CPU. Granian runs its I/O on Rust threads
next to the Python thread and, unpinned, uses about two CPUs per worker:
`PIN=0` shows that, at the cost of servers, nginx and the client competing
for CPUs.

The file cases (`asset`, `bundle`, `spa`) serve files that `bench.sh` makes
in its temporary directory. Starlette sends them with `http.response.pathsend`
on the engine and on Granian, and reads them in 64 KB chunks in threads on
uvicorn. `engine-static` serves `/static/` with uWSGI's `--static-map`, so the
application only answers `spa`.
