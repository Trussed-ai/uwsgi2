# The asgi engine: design and history

The [README](README.md) says how to build, run and configure the engine. This
document says why it is built the way it is: what it is for, how it works
inside, the rules the code relies on, the decisions taken and their
reasons, what was measured, and what is still open. Read it before changing
`plugins/asgi/` or the core code it depends on.

## Why it exists

uWSGI is old, but gold: a feature-rich, high-performance application
server written mostly in C. Above all, it has coordination features that
ASGI servers don't:

- **Mules:** background processes managed by the master next to the
  workers, restarted with them, reachable by uWSGI signals and messages.
- **Caches:** key-value stores in shared memory that every worker and mule
  reads and writes directly, with no IPC round trip, optionally persisted
  to a file.
- **Locks:** a locking subsystem shared by all the processes of the
  instance.
- The master around them: graceful reloads, worker recycling, stats, and
  request logging in C.

Trussed AI's services depend on them. The aggregator (an LLM gateway,
FastAPI) runs its queue drainer and periodic jobs as mules, keeps its rate
limits in a uWSGI cache, and uses uWSGI's locks. To keep all of that, they
are ASGI applications run under uWSGI, but before this engine uWSGI never
saw their requests: a `python-worker-override` (`uwsgi_asyncworker.py` in
the aggregator) hands the listening sockets to uvicorn with uvloop, so
uWSGI is only the process manager around another server.

The engine serves ASGI natively, so that uWSGI's own request path (its
parsers, its C request log, its accounting and its static files) replaces
uvicorn, httptools and the websockets library, and the coordination
features stay where they are.

The bar was set at the start: the engine is worth having if it is at least
a little faster than uvicorn with uvloop. The first analysis doubted it
would be, since uvicorn's parts are mature and fast. The experiment showed
otherwise: the engine outperformed uvicorn, by about 2× on bare
applications and less under FastAPI, where the framework dominates. Speed
is measured **per CPU core**, because the engine is meant to run as one
worker process with one thread per core (see [Measurements](#measurements)).

Status: the `asgi` branch of the Trussed-ai/uwsgi2 fork, based on
`trussed/2.0.31`. Not deployed. A copy of the aggregator runs on it for
comparison (`/home/web/tc-dp2` on the development machine). The control
plane, which serves its own frontend from FastAPI, is the reason for
`pathsend` and the `static-map` support.

## How it works

### One loop per worker

- The engine is a uWSGI loop engine (`--asgi module:callable` selects it).
  Each worker creates one asyncio event loop, uvloop when it can be
  imported (`--asgi-loop`), and runs everything on it: the engine's own
  callbacks, the application's coroutines, its outgoing connections, its
  timers and its executor.
- **No C stack is ever suspended.** Connections are accepted, parsed and
  answered from loop callbacks; the application is a coroutine driven by an
  asyncio Task. There is no greenlet or ugreen. The application's own
  `await` is the only place where anything waits.
- **The loop's life:** the lifespan startup runs with
  `loop.run_until_complete()`, then the worker serves requests inside
  `loop.run_until_complete(Serving.main())` (see `lifespan.c`), then the
  lifespan shutdown runs, and the loop is closed the way `asyncio.run()`
  closes it: leftover tasks cancelled and awaited, async generators and the
  default executor shut down. The lifespan and closing code is Python source
  embedded in `lifespan.c`, because it runs only twice in a worker's life.
- **The serving phase has a main task**, as under `asyncio.run()`.
  Libraries look for it: anyio ties its worker threads to it. Without one
  (the engine used `run_forever()` at first), every `to_thread.run_sync()`
  scanned all the tasks and tied its threads to the request's task, which
  ended them with the request.

### Connections and cores

- A connection uses one uWSGI core (`struct wsgi_request`) for as long as it
  is open; the requests of a keep-alive connection reuse it. So `--async`
  (1024 by default under the engine) is the number of open connections a
  worker can hold, idle keep-alive connections included.
- Each core has a `struct asgi_conn` (`asgi.h`): the connection's state
  (`ASGI_FREE`, `ASGI_HEAD` waiting for a request head, `ASGI_ACTIVE`
  serving a request), its input and output buffers, and its flags.
- `gen` numbers the requests of a connection. The `receive()` and `send()`
  callables carry the `gen` of their request; once the request is over,
  they are stale and become no-ops (`http.disconnect`), even if the core is
  serving another request by then.
- When every core holds a connection, the engine stops accepting and leaves
  new connections in the kernel's listen queue until a core is free.

### The poller

- On Linux the engine keeps its own epoll set with the listening sockets and
  all the connections, and registers that one descriptor with the event
  loop (`add_reader`). One loop callback (`asgi_poll()`) takes the events of
  every connection in one go. This saves the loop's bookkeeping and several
  `epoll_ctl()` calls per connection: a few percent on keep-alive traffic,
  up to 8% with a new connection per request.
- `--asgi-loop-poll` (and systems without epoll) uses `add_reader` and
  `add_writer` per connection instead. The tests run in both modes.
- Listening sockets live in a static array (`asgi_listeners`, at most
  `ASGI_MAX_LISTENERS`, 64); `asgi_poll()` tells them from connections by
  address. Sockets beyond the limit are logged and not served.
- libuv directly (uvloop exposes its `uv_loop_t`) was considered and left
  out: it would need uWSGI built against the same libuv as uvloop, and the
  loop glue turned out to be a small share of the cost.

### Requests

- **HTTP sockets are parsed by llhttp,** Node.js's HTTP/1.x parser (the C
  that llparse generates, vendored as released in `plugins/asgi/llhttp/`).
  It parses the whole request stream: the head, then the body (chunked or
  not), and pauses at the end of each request. The engine reads a head into
  `wsgi_req->proto_parser_buf` (at most `--buffer-size`), so its parts stay
  where they arrived and llhttp's callbacks only note their offsets.
- **What llhttp leaves to the server** is checked by the engine once the
  head is complete: only HTTP/1.0 and 1.1, exactly one valid `Host` on
  HTTP/1.1, no transfer coding but `chunked` and none on HTTP/1.0, no
  `CONNECT`, `*` only for `OPTIONS`, at most about 112 distinct header names
  (`--max-vars`). A request llhttp or these checks refuse is answered with
  400, 431, 501 or 505, the connection is closed, and the request is logged;
  the application never sees it.
- **uWSGI's request vars are built by the engine** from the same offsets,
  as uWSGI's HTTP parser builds them (`proto/http.c` `http_parse()`), then
  `uwsgi_parse_vars()` fills the request as for any uWSGI request: the
  request log, accounting, `max-requests`, static files and the `uwsgi.*`
  functions keep working. `--enable-proxy-protocol` is handled by the engine
  (a PROXY v1 line before the first request of a connection).
- **The scope's headers come from the head itself:** names lowercased, values
  as sent, repeated headers apart, `-` and `_` different, like uvicorn. The
  request vars still follow CGI: there, repeated headers are joined with
  `, ` and `-` and `_` are the same.
- **uwsgi-protocol sockets** (`--socket`, nginx's `uwsgi_pass`) keep uWSGI's
  parser: the front end has parsed the request, and the scope is built from
  its vars.
- **The application runs at once.** The request's task is started eagerly
  (Python 3.12 or newer; `--asgi-no-eager` turns it off), so a request that
  never really waits is read, run and answered inside one loop callback.
  `receive()` and `send()` return an already completed awaitable when there
  is nothing to wait for, and a future only when there is (no body yet, a
  full socket).
- **The current request** is kept in a context variable that the request's
  task, and every task it starts, inherits. The engine sets uWSGI's
  `current_wsgi_req` hook from it, so `uwsgi.*` functions
  (`uwsgi.set_logvar()`...) act on the request of the running task. A task
  that outlives its request gets `SystemError`. Each request gets a
  context of its own: a copy of a snapshot taken when the engine starts,
  after the application is imported (`uasgi.base_ctx`), with the variable
  set. The application is called in it and its task runs in it
  (`Task(..., context=)`), so nothing a request sets reaches another (see
  decision 15).
- **Proxy headers** follow uvicorn's `ProxyHeadersMiddleware`, so an
  application sees the same scope under either server. The scheme comes
  from the socket or from trusted proxies only: uWSGI's core copies
  `X-Forwarded-Proto` into the request from anyone, and the engine does not
  use that field.

### Writing

- **Writes go to the socket at once** (`asgi_conn_writev()`); only what the
  socket refuses is queued in the connection's output buffer, and the
  socket is then watched for writing. `send()` waits for the client (a
  future) once 64 KB are queued (`ASGI_OUT_HIGH`).
- **Write batching** (`asgi_conn_write()`): chunks and WebSocket messages
  wait in the output buffer and leave together in one system call when the
  application is about to wait in `receive()`, when its turn of the loop is
  over (one `call_soon` callback per turn for all connections), when a write
  that cannot wait comes (the last chunk, control frames), or at 32 KB.
  Writes of 8 KB or more are not copied.
- **The response head is written with the first body message**, not with
  `http.response.start`. That is how the engine knows the body's framing
  (Content-Length or chunked), and why an application that fails before
  any body can still get a 500.
- **Files** (`http.response.pathsend`, static files): up to 32 KB, read into
  the output buffer and sent with the head in one system call; bigger,
  `sendfile()` after the head (`MSG_MORE`), at most 4 MB per connection per
  loop turn, resumed when the socket takes more.
- **uWSGI's own response writers** (static files) write through the
  connection: the engine installs its `proto_write`, `proto_write_headers`
  and `proto_sendfile` on its sockets (`asgi_conn_hook_socket()`). Its
  sockets never offload: an offload thread would take the connection away.
- **Write timeout:** a connection whose client has read none of its queued
  output for `--asgi-write-timeout` seconds (60) is dropped.

### WebSockets

- `core/websockets.c` is a codec without I/O: bytes in, events out
  (message, ping, pong, close, protocol error), with its state per
  connection. The engine and uWSGI's old blocking API
  (`uwsgi.websocket_recv()`) both use it. The handshake does not need an
  OpenSSL build.
- Pings come from the engine's once-a-second sweep, so they do not depend on
  the application reading. A closing handshake has a time limit, and a
  stopping worker closes its WebSockets with 1012.
- Messages that arrived before a connection ended stay readable by the
  application after its core has been released.

### Logging

- A request is logged by `uwsgi_close_request()`, called from
  `asgi_request_finish()` when its response is written (or the connection
  is lost). The log is uWSGI's C logger: about 4 µs a line, against about
  43 µs for uvicorn's access log.
- A WebSocket gets a line when it opens and its request line when it
  closes, with `ws_*` log variables for `--log-format`.

### Stopping

`SIGTERM`, `SIGINT` (with `--die-on-term`), `SIGHUP` and the recycling
options (`max-requests`...) stop the worker gracefully: no new connections,
idle ones closed, WebSockets told 1012, requests in flight finish, then the
serving main task ends, the lifespan shutdown runs and the loop is closed.

## Rules the code relies on

Break one of these and something fails far from the change.

- **Nothing in C waits.** The engine sets uWSGI's `wait_read_hook` and
  `wait_write_hook` to fail: core code that would wait for a socket must
  fail instead of blocking the loop. Core code that writes responses goes
  through the engine's protocol hooks instead.
- **Every callback holds the GIL;** the loop gives it up only while it waits
  for events. A callback must never block: one blocked callback stalls every
  connection of the worker.
- **Flush before blocking.** Before `receive()` returns a future, batched
  output is written; otherwise a client waits for a reply that is sitting in
  the buffer.
- **A file is the last part of a response.** Only its tail (the end of a
  chunked body) follows it. The output buffer goes first, then the file,
  then the tail.
- **`uwsgi_close_request()` must not write.** The engine marks the headers
  as sent before calling it, so core code never writes (blocking) at the end
  of a request.
- **Stale callables do nothing.** Check `gen` and the state before acting on
  a connection from a callable or a future's callback.
- **Head offsets are valid only for the head.** llhttp's head callbacks
  (method, URL, header names and values) record offsets in
  `proto_parser_buf`; they ignore everything after the head (a chunked
  body's trailer fields come in other buffers). The buffer is freed when the
  request ends, before the request log is written: what the log of a
  refused request shows is copied into the vars buffer first.
- **A request's context is a copy of `uasgi.base_ctx`,** never of the
  context current at dispatch. The event loop runs each callback in the
  context it was registered from, and the engine registers some from a
  request's task (a write that blocks, a flush) and dispatches the next
  request from them: a copy of the current context hands one request's
  context variables to the next.
- **SIGPIPE is ignored** in the worker, as asyncio expects: uWSGI's own
  handler would call `current_wsgi_req()` from a signal handler, which must
  not run Python code.
- **Header changes need a clean build.** uWSGI's build does not track header
  dependencies for plugins: after editing `asgi.h` or `uwsgi.h`, delete
  `plugins/*/*.o` first, or objects with different struct layouts get linked
  together.

## Changes outside the plugin

- `proto/http.c`: `uwsgi_proto_http_parser_feed()`, to parse bytes the
  parser did not read itself (the engine used it before llhttp; uWSGI's own
  parser still runs through it).
- `core/writer.c`: `uwsgi_response_finalize_headers()`, to complete the
  response headers without writing them.
- `core/websockets.c`: the codec, and the blocking API rebuilt on it.
- `plugins/python`: a new app type (`PYTHON_APP_TYPE_ASGI`): the Python
  plugin only loads the callable, the engine serves it.
- `uwsgi.h`, `core/utils.c`: the codec's types, the blocking API's decoder
  state in `wsgi_request` (freed with the request), the parser feed's
  declaration.
- `buildconf/asgi.ini`: the build profile.

## Decisions

In order. The commit messages of the `asgi` branch have the details.

1. **A callback-driven engine, not stack switching.** The first analysis
   compared two designs. Design 1, an ASGI app type on the existing asyncio
   plugin with greenlets, would have needed no core changes but inherited
   every blocking path of the core and paid two Python calls per wait: a
   proof of concept at best. Design 2 builds the scope after parsing, runs
   the application as a Task, and finishes the request from its callbacks:
   no C code suspends, at the cost of reworking parts of the core. Design 2
   was chosen, on its own epoll set, with libuv only if profiling showed the
   loop glue mattered (it did not).
2. **Eager tasks and ready awaitables** are where the speed comes from: a
   request that does not wait costs one loop callback.
3. **`TCP_NODELAY` on every TCP socket.** Without it, a response written in
   pieces waited about 40 ms for the client's delayed ACK.
4. **WebSockets on a rewritten codec.** The old `core/websockets.c` was
   blocking throughout and had protocol bugs (a process-wide fragment
   buffer, empty pongs, no close codes, frame-only size limits). Fixing it
   once, as a codec without I/O, fixed the old API too. permessage-deflate
   was left out (uvicorn offers it); zlib is linked, so it can be added if
   measurements ask for it.
5. **The uwsgi protocol works, but `proxy_pass` is the recommended front.**
   WebSockets work over `uwsgi_pass` (nginx tunnels after the 101), but a
   uwsgi response has no length framing, so nginx never keeps a backend
   connection alive: every request opens one. `proxy_pass` with upstream
   keep-alive measured faster, and faster still over a unix socket.
6. **Proxy headers as uvicorn applies them,** plus a `unix` trust entry
   (uvicorn cannot apply them on unix sockets) so `proxy_pass` over a unix
   socket keeps the real client address.
7. **Measured per CPU core.** Benchmarks pin each server to one CPU. Granian
   uses about two CPUs per worker (Rust I/O threads), so its unpinned
   numbers are a side note. Request logging is off for every server unless
   `ACCESS_LOG=1`.
8. **Write batching on by default, switchable.** It only merges writes to
   the same connection, and never waits for a timer or the network. A
   request/response exchange is written exactly when it was before. The one
   behaviour change: a message sent just before blocking synchronous code
   leaves only when that code ends (`--asgi-no-write-batching` restores the
   old behaviour).
9. **WebSocket open lines and log variables;** `uwsgi.set_logvar()` made to
   act on the running task's request instead of adding a new API. The
   context variable costs about 0.3–0.8 µs a request, so it is always on.
   Giving the task its context instead of setting and resetting the
   variable around the call made it about 0.06 µs cheaper (about 0.23 µs of
   context work a request remains), and stopped a context variable set
   while the application is called from leaking into later requests.
10. **A request starts when its first bytes are read,** not at `accept()`
    as in stock uWSGI: on keep-alive connections, timing from accept would
    count the idle time before each request.
11. **The start time is exposed as `scope['extensions']['uasgi']['start_time']`.**
    In ASGI, an extension's value is a dict (as for `tls`), dotted names
    such as `websocket.http.response` name features rather than fields, and
    the `asgi.` prefix belongs to the spec. So the engine's data lives under
    its own key, `uasgi`, with room for more fields. It was first called
    `uwsgi` and renamed.
12. **`pathsend` and `static-map` share one file path.** Starlette uses
    `pathsend` by itself. `static-map` used to write with core functions
    that cannot wait for the socket: big files were cut short, connections
    were dropped after each file, and offload threads were given sockets
    the engine then closed. Installing the engine's own protocol writers
    fixed all of it without changing the core. `zerocopysend` was left out:
    nothing found uses it.
13. **The serving phase got a main task** when a benchmark of Starlette's
    `StaticFiles` showed the anyio thread pool churning (see
    [One loop per worker](#one-loop-per-worker)).
14. **llhttp replaced uWSGI's HTTP parser on HTTP sockets.** Http11Probe
    showed uWSGI's parser accepting request-smuggling vectors (Content-Length
    with Transfer-Encoding, conflicting or malformed lengths, unknown
    codings, obs-fold) that uvicorn refuses. Two fixes were weighed: a strict
    check of the head before uWSGI's parser (about 300 lines, about 1 ns a
    byte), or llhttp. llhttp was chosen: it is the parser uvicorn uses
    (through httptools), maintained for Node.js, it decodes chunked bodies
    (the engine's own decoder went away), and it gives the exact header
    names and values uWSGI's CGI-style vars had lost. The engine adds the
    checks llhttp leaves to servers, and builds uWSGI's request vars itself
    so the rest of uWSGI is unchanged. llhttp also refuses methods it does
    not know (any token was accepted before), as uvicorn does. Throughput
    did not change measurably: the old and new binaries alternated on the
    bare app gave the same GET, POST, stream and WebSocket rates within
    run-to-run noise (GET 62.3k both).
15. **Requests' contexts are isolated, and Python 3.11 is required.** Tasks
    copied the context current at dispatch, and that was often the previous
    request's: a pipelined request, or with `--asgi-loop-poll` the request
    after a write that blocked, saw the context variables the previous
    request's task had set, and a variable set while the application was
    being called stayed in the engine's context for every later request.
    uvicorn has the same flaw with pipelined requests. Every request now
    starts from a copy of one snapshot taken at startup, handed to its task
    with `Task(..., context=)` (Python 3.11), so 3.10 and older were
    dropped (3.10 reached its end of life in October 2026). The tests try
    each path in every loop mode.

## Measurements

From the development machine (4-CPU Xeon 8370C), 20 December 2026, build
`c3b9f3f6` (later builds measured the same), backend pinned to one CPU,
mean of two 10-second rounds, requests or messages per second.
`t/asgi/bench/bench.sh` reproduces them; absolute numbers move between runs
and machines (±2–3%), ratios are what matters.

| Case (direct, no nginx) | uvicorn | Granian | engine |
|---|---|---|---|
| bare ASGI GET | 29,447 | 37,410 | 61,587 |
| bare POST 2 KB, echoed | 22,849 | 19,097 | 50,314 |
| bare stream, 20 chunks | 5,496 | 7,152 | 39,464 |
| bare GET, a new connection each | 8,344 | 21,359 | 29,180 (client-bound) |
| WebSocket echo, 32 B, batches of 50 | 66,605 | 28,400 | 958,832 |
| WebSocket ping-pong, 32 B | 45,712 | 33,366 | 114,096 (client-bound) |
| WebSocket echo, 16 KB | 32,239 | 18,651 | 58,740 |
| FastAPI GET JSON | 8,238 | 7,909 | 8,719 |
| FastAPI `StaticFiles`, 8 KB file | 2,061 | 3,370 | 3,315 (50,013 with `static-map`) |
| FastAPI `StaticFiles`, 3.3 MB file | 172 | 534 | 1,330 (client-bound) |

- **The bare app** shows the server's own cost: the engine is about 2.1×
  to 2.2× uvicorn on plain requests, 7× on streamed responses and far more
  on bursts of WebSocket messages.
- **Features since the first measurements cost about 1.7 µs a request:**
  the bare GET was 69,558 before `uwsgi.set_logvar()` was made to act on
  the running task's request. Run
  side by side, the builds of each step gave 68.9k, then 65.0k with the
  context variable (decision 9), 63.1k with the start time in the scope
  (decision 11), and 61.6k with pathsend, static-map and llhttp; nothing
  of it is measurable under a framework.
- **Under FastAPI** the framework dominates: the engine is a few percent to
  10% ahead on request/response, more on WebSockets and files. Profiles put
  the engine's own code at 2–3% of a FastAPI worker. A FastAPI request
  costs the worker about 115 µs against about 16 µs for the bare app, which
  is why the aggregator is moving off FastAPI (planned for long, decided in
  December 2026): from then on the bare numbers are the ones that matter.
- **With request logging on** (`ACCESS_LOG=1`), uvicorn loses about half its
  throughput (43 µs a line), the engine about a fifth (4 µs a line).
- **Behind nginx** the ratios hold for plain requests; large WebSocket
  messages and big files are limited by nginx.

### Conformance

There is no official conformance suite for ASGI servers or for HTTP/1.1
servers. Three third-party suites are run against the engine, each with
uvicorn as a baseline, by scripts in `t/asgi/`. December 2026:

| Suite | What it checks | engine | uvicorn |
|---|---|---|---|
| Falcon's ASGI server tests, 4.4.0 (`falcon_servers.sh`) | an application's view of a server: methods, bodies, SSE and disconnects, static files, WebSockets | 45 of 45 | 45 of 45 |
| Autobahn\|Testsuite (`autobahn.sh`) | WebSocket protocol | 0 failures | 1 failure |
| Http11Probe (`http11probe.sh`) | HTTP/1.1 request parsing against RFC 9110/9112: smuggling, malformed input | 170 of 170 | 159 of 170 |

**Falcon** runs one test module against several real servers (uvicorn,
daphne, Granian, Hypercorn); `t/asgi/falcon-uwsgi.patch` adds the engine.

**Http11Probe** was the engine's weakest part while it parsed requests
with uWSGI's `proto/http.c`: 54 of 170 scored tests failed, 36 of them
request-smuggling vectors (`Content-Length` with `Transfer-Encoding`,
conflicting or malformed lengths, unknown codings, obs-fold, space before a
colon), plus NUL and obs-fold reaching the application inside header values,
`Host` missing, repeated or with a path, `CONNECT` and `*` served, and
`PRI * HTTP/2.0` answered as `HTTP/2.0 200`. That led to decision 14: with
llhttp and the engine's own checks, all 170 pass. uvicorn's 11 failures are
`Host` rules (missing, repeated, with a path or userinfo), an empty
`Transfer-Encoding`, `GET *`, no header limit, and two HTTP/1.0 response
rules (a `100 Continue` and a chunked response sent to an HTTP/1.0 client).
Both servers get 17 scored warnings, nearly all on the same tests:
SHOULD-level choices about unknown methods and versions, `Expect` values,
`TRACE`, and conditional requests that the application answers.

**Autobahn**: `t/asgi/autobahn.sh` runs the Autobahn|Testsuite fuzzing client (301 cases;
the permessage-deflate ones, 12.* and 13.*, are left out) against the
engine and uvicorn, serving the same echo application. December 2026:

| | OK | non-strict | informational | failed |
|---|---|---|---|---|
| engine | 287 | 11 | 3 | 0 |
| uvicorn (websockets) | 286 | 11 | 3 | 1 (7.1.5: close code 1002 instead of 1000) |

- **Non-strict, both servers:** 3.2, 3.3, 4.1.3, 4.1.4, 4.2.3, 4.2.4, 5.15:
  when a valid message and a faulty frame arrive together, the connection
  is failed (1002) before the valid message is echoed. 6.4.1–6.4.4: invalid
  UTF-8 in a fragmented text message is detected when the message is
  complete, not as soon as the bad fragment arrives (1007).
- **Informational:** 7.1.6 (a close processed before a big echo was
  written) and 7.13.1–7.13.2 (close codes outside the valid ranges,
  answered with 1002) are implementation-defined.
- uWSGI's old blocking API (`uwsgi.websocket_recv()`) is not run: it does
  not tell text from binary, so an echo cannot be conformant.

The aggregator itself on the engine behaved identically to uvicorn in a
27-check comparison (`/home/web/tc-dp2/compare_servers.py`); its throughput
has not been measured.

## Open questions and known gaps

- **Blocking code in the application** stalls every connection of the
  worker, as under any async server; with batching it also holds back what
  was sent just before it. Whether the aggregator's streaming and realtime
  paths do synchronous work between sends has not been checked.
- **Disk reads block:** a file part not in the page cache is read while the
  worker waits. Fine for a frontend bundle that stays cached.
- **No per-request timeouts** beyond the head (`--socket-timeout`) and the
  write timeout: request bodies have none, and the engine does not arm
  uWSGI's harakiri.
- **The listen queue:** the engine never re-runs `listen()`, so uWSGI's
  `listen` (default 100) is the real accept queue. uvicorn under the current
  worker override raises it to 2048 itself. Set `listen` when switching.
- **Not built:** HTTP/2, TLS on uWSGI's sockets, permessage-deflate,
  `http.response.trailers`, `http.response.zerocopysend`, offload threads,
  uWSGI's internal routing on the engine's requests.
- **WebSocket conformance is not strict everywhere.** See
  [Conformance](#conformance): the engine fails the connection without
  first delivering a message that arrived with the faulty frame, and checks
  UTF-8 per message rather than per fragment. Autobahn accepts both.
- **Switching the aggregator** needs more than the binary: `--http-socket`
  instead of `--socket`, logging configured from `log.yaml` (uvicorn did it),
  WebSocket limits set to uvicorn's (16 MB messages, 20 s pings), and
  `listen`. `/home/web/tc-dp2/aggregator/uwsgi_asgi.ini` has all of them.

## Where things are

| Path | |
|---|---|
| `plugins/asgi/asgi.c` | options, the loop, the poller, accepting, the sweep, stopping, the current-request hook |
| `plugins/asgi/conn.c` | connection I/O: reading, writing, batching, files, the protocol hooks |
| `plugins/asgi/http.c` | the HTTP scope, `receive()`, `send()`, `pathsend`, static responses, errors |
| `plugins/asgi/ws.c` | the WebSocket scope and messages, pings, closing, the WebSocket log lines |
| `plugins/asgi/proxy.c` | trusted proxies, `X-Forwarded-For` and `X-Forwarded-Proto` |
| `plugins/asgi/lifespan.c` | lifespan, the serving main task, closing the loop |
| `plugins/asgi/types.c` | the C callables given to the loop and the application |
| `plugins/asgi/llhttp/` | llhttp, as released (MIT): replaced by a newer release, never edited |
| `t/asgi/test_asgi.py`, `t/asgi/apps.py` | the tests, against real uWSGI processes, and their application |
| `t/asgi/bench/` | the benchmark suite (its own README) |
| `t/asgi/autobahn.sh` | the Autobahn WebSocket conformance run |
| `t/asgi/http11probe.sh` | the Http11Probe HTTP/1.1 conformance run |
| `t/asgi/falcon_servers.sh`, `t/asgi/falcon-uwsgi.patch` | Falcon's ASGI server tests, with the engine added |
