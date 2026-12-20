# CLAUDE.md

Trussed AI's fork of uWSGI. The `asgi` branch adds a native ASGI loop engine,
`plugins/asgi/`, so that Trussed's FastAPI services can run on uWSGI itself
instead of uvicorn inside uWSGI workers, keeping uWSGI's mules, caches and
locks. The rest of the tree is upstream uWSGI 2.0.31 with Trussed's patches
(`trussed/2.0.31`).

## Read first

- `plugins/asgi/DESIGN.md`: why the engine exists, how it works, the rules
  the code relies on, the decisions taken and why, measurements, open
  questions. Read it before changing `plugins/asgi/`, `core/websockets.c`,
  `core/writer.c` or `proto/http.c`, and keep its decisions and gaps current
  when you change the engine.
- `plugins/asgi/README.md`: what the engine does and how to run it (options,
  behaviour). Update it with any user-visible change.
- `t/asgi/bench/README.md`: the benchmark suite.

## Commands

Run from the repository root. The build links against the Python that runs
`uwsgiconfig.py`, so use the interpreter (or virtualenv) the engine should
embed.

```sh
# build (profile buildconf/asgi.ini)
CPUCOUNT=4 python uwsgiconfig.py --build asgi

# after editing plugins/asgi/asgi.h or uwsgi.h: the build does not track header
# dependencies, so delete the plugin objects first or mismatched structs get linked
find plugins -name '*.o' -delete

# tests: real uwsgi processes on port 7411 (and 7412). ASGI_TEST_VENV is the
# workers' virtualenv; with uvloop, starlette (anyio) and uvicorn in it nothing is
# skipped (the python running the tests imports uvicorn too)
ASGI_TEST_VENV=/path/to/venv python t/asgi/test_asgi.py
ASGI_TEST_VENV=/path/to/venv python t/asgi/test_asgi.py PathsendTest StaticMapTest   # some classes

# benchmarks: own virtualenv (.tools/bench-venv), wrk in .tools/wrk
t/asgi/bench/setup_venv.sh
t/asgi/bench/bench.sh [seconds] [rounds]

# third-party conformance suites, engine against uvicorn (results in DESIGN.md)
t/asgi/falcon_servers.sh   # Falcon's ASGI server tests: after HTTP or WebSocket changes
t/asgi/autobahn.sh         # WebSocket protocol (docker): after WebSocket or codec changes
t/asgi/http11probe.sh      # HTTP/1.1 parsing and smuggling (docker): after parser or framing changes
```

Before committing an engine change, run the whole suite in all four
configurations; separate ports let them run in parallel:

```sh
ASGI_TEST_PORT=7411 python t/asgi/test_asgi.py
ASGI_TEST_PORT=7421 ASGI_TEST_LOOP=asyncio python t/asgi/test_asgi.py
ASGI_TEST_PORT=7431 ASGI_TEST_ARGS=--asgi-loop-poll python t/asgi/test_asgi.py
ASGI_TEST_PORT=7441 ASGI_TEST_ARGS="--asgi-no-write-batching --asgi-no-eager" python t/asgi/test_asgi.py
```

## Working on the engine

- Tests talk to real servers over raw sockets: they check what is on the
  wire. A new test should fail without the change it covers; break the code
  on purpose once to see it fail.
- Benchmarks compare servers per CPU core: each server pinned to one CPU
  (the default `PIN=1`), one worker, one thread, request logging off unless
  `ACCESS_LOG=1`. Ratios between servers matter, not absolute numbers.
- Run servers and nginx as private instances on spare ports; never use or
  reconfigure a system nginx. Stop what you started.
- Commit locally on `asgi`; push only when asked.
