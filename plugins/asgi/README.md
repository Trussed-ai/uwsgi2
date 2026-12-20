# asgi: an ASGI loop engine for uWSGI

The asgi plugin serves an [ASGI 3.0](https://asgi.readthedocs.io/) application
(FastAPI, Starlette, a bare `async def app(scope, receive, send)`) from uWSGI
workers, with HTTP/1.1 and WebSockets.

Each worker runs one asyncio event loop: uvloop when it can be imported,
otherwise asyncio. The connections, the HTTP parser, the WebSocket framing
and the writes are C code driven by the loop, and the application is a
coroutine run by an asyncio task for each request. No C stack is ever
suspended, so there are no greenlets. The application can use the loop for
its own I/O (HTTP clients, databases, `asyncio.create_task()`) as it would
under any ASGI server.

[DESIGN.md](DESIGN.md) explains how the engine works inside, the decisions
behind it and what is still open.

## Building

The plugin is built into the binary together with the python plugin:

```sh
python uwsgiconfig.py --build asgi        # buildconf/asgi.ini: main_plugin = python,asgi
```

The build does not track header changes. After editing `uwsgi.h` or
`plugins/asgi/asgi.h`, run `find plugins -name '*.o' -delete` first.

It needs Python 3.11 or newer (the build stops with an error otherwise).
Python 3.12 or newer starts each request's task eagerly: the application runs
right away, up to its first real wait. On 3.11 tasks start through the event
loop.

## Running

```ini
[uwsgi]
http-socket = 127.0.0.1:7007
asgi = server:app
master = true
workers = 4
die-on-term = true
```

`--asgi module:callable` loads the application and selects the engine. A
worker holds up to `--async` connections at a time (1024 when not given):
each open connection, idle keep-alive and WebSocket included, takes one of
them.

| Option | |
|---|---|
| `--asgi module:callable` | the application |
| `--asgi-loop auto\|uvloop\|asyncio` | the event loop (default `auto`: uvloop when it can be imported) |
| `--asgi-keepalive SECONDS` | how long an idle HTTP keep-alive connection stays open (default 5) |
| `--asgi-no-lifespan` | do not run the lifespan protocol |
| `--asgi-forwarded-allow-ips LIST` | proxies whose `X-Forwarded-For` and `X-Forwarded-Proto` are trusted (see [Proxy headers](#proxy-headers)) |
| `--asgi-no-proxy-headers` | ignore `X-Forwarded-For` and `X-Forwarded-Proto` |
| `--asgi-no-write-batching` | write every response chunk and WebSocket message at once (see [Write batching](#write-batching)) |
| `--asgi-write-timeout SECONDS` | drop a connection whose client has not read any of its response for that long (default 60, 0: never) |
| `--asgi-no-ws-open-log` | no log line when a WebSocket opens (see [Logging](#logging)) |
| `--asgi-no-eager` | start request tasks through the event loop, even on Python 3.12 or newer |
| `--asgi-loop-poll` | let the event loop watch every connection (`add_reader`/`add_writer`) instead of the engine's own epoll set: slower, for debugging |

uWSGI options that apply as usual: `--buffer-size` (the largest request
head), `--socket-timeout` (how long a request head may take to arrive),
`--max-requests` (counted when a request ends), `--websockets-max-size` (KB,
default 1024), `--websockets-ping-freq` (seconds, default 30) and
`--websockets-pong-tolerance` (seconds, default 3), and the logging options.

## Sockets

- **`--http-socket`**: HTTP/1.1 with keep-alive and pipelining, HTTP/1.0,
  chunked request bodies, `Expect: 100-continue`, WebSockets. TCP sockets get
  `TCP_NODELAY`.
- **`--socket`** (the uwsgi protocol, for nginx's `uwsgi_pass`): one request
  per connection, WebSockets included. nginx never keeps uwsgi-protocol
  connections to the backend alive, so behind nginx, `proxy_pass` to an
  `--http-socket` with an `upstream { keepalive ...; }` is faster, and a unix
  socket is faster than TCP.
- **TLS sockets (`--https-socket`) and FastCGI sockets** are skipped with a
  warning: terminate TLS in front of uWSGI.

## HTTP

- **Requests on HTTP sockets are parsed by llhttp,** the parser of Node.js
  and of uvicorn (through httptools), strictly: a request whose framing or
  syntax RFC 9110 and RFC 9112 do not allow is answered with an error, its
  connection is closed, it is logged, and the application never sees it:

  | Status | Requests |
  |---|---|
  | 400 | `Content-Length` with `Transfer-Encoding`; a malformed, repeated or listed `Content-Length`; a transfer coding list that does not end with one `chunked`, or any on HTTP/1.0; obs-fold, a space before a colon, NUL, CR or LF in a value, bare LF line ends; a missing (HTTP/1.1), repeated or malformed `Host`; a method llhttp does not know; `*` with a method other than `OPTIONS`; a malformed chunked body |
  | 431 | a head bigger than `--buffer-size`, or more distinct header names than `--max-vars` leaves room for (about 112 by default) |
  | 501 | a transfer coding other than `chunked`; `CONNECT` |
  | 505 | an HTTP version other than 1.0 and 1.1, the HTTP/2 preface |

  A body that turns out malformed after the application has started ends
  the request and closes the connection.
- **Headers in the scope** are as the client sent them: names lowercased,
  values without surrounding whitespace, repeated headers as separate
  entries, `x-foo` and `x_foo` different. uWSGI's request vars
  (`--log-format`, `uwsgi.*` functions) still follow CGI. A chunked body's
  trailer fields are not passed on.
- **The target** can be absolute (`GET http://host/path`): the scope gets
  its path and query.
- **`--enable-proxy-protocol`**: a PROXY v1 line before the first request of
  a connection gives the scope's `client` and `server` for all its
  requests, and the trust of `X-Forwarded-For` is decided for that client.
- A response without `Content-Length` is sent chunked (HTTP/1.1), or ends
  with the connection (HTTP/1.0). `Date` and, when needed, `Connection` are
  added.
- **Backpressure:** `send()` waits for the client once 64 KB are queued for
  it. The socket is not read while 1 MB of request body waits for
  `receive()`.
- **Disconnects:** when the client goes away, `receive()` returns
  `http.disconnect`. The application may go on working after its response
  is complete: its `send()` and `receive()` become no-ops and
  `http.disconnect`.
- An application that fails before any of its response was written gets a
  500 sent for it (`http.response.start` alone writes nothing: the head
  leaves with the first body message). One that fails in the middle of a
  response gets its connection closed.
- **Write timeout:** a connection whose client reads none of what is queued
  for it for `--asgi-write-timeout` seconds (default 60) is dropped.

## WebSockets

- RFC 6455: masked client frames, fragmented messages, ping/pong, close codes
  and the closing handshake, UTF-8 validation of text messages.
- **Pings:** the engine pings every connection every `--websockets-ping-freq`
  seconds. It drops one whose pong doesn't come within
  `--websockets-pong-tolerance` seconds.
- **Subprotocols:** `scope['subprotocols']` lists the client's;
  `websocket.accept` may choose one and add headers.
- **Refusing a handshake:** `websocket.close` before `websocket.accept`
  answers 403. The `websocket.http.response` extension lets the application
  answer with any HTTP response instead.
- **Message size:** messages over `--websockets-max-size` close the
  connection with 1009. permessage-deflate is not offered.
- **Backpressure:** `send()` waits for the client once 64 KB are queued.
  The socket is not read while 1 MB of messages wait for `receive()`.
- **Stopping and reloading:** open WebSockets are closed with 1012 (service
  restart). The application gets that as its `websocket.disconnect`.

## Lifespan

The lifespan protocol runs once in each worker: `lifespan.startup` before the
worker takes its first connection, `lifespan.shutdown` after its last request.

- **A failed startup** (`lifespan.startup.failed` or an exception) stops the
  worker with uWSGI's "failed application" exit code.
- **An application that does not handle lifespan** is fine: the engine logs
  it once and goes on.
- **`scope['state']`:** what the startup puts in `scope['state']` is copied
  (shallow) into the scope of every request.

Between startup and shutdown, the loop serves requests inside a main task,
started with `loop.run_until_complete()` the way `asyncio.run()` starts its
own. Libraries look for that task: anyio, which runs Starlette's
`run_in_threadpool` and FastAPI's sync endpoints and dependencies, keeps its
worker threads alive as long as that task, from one request to the next.

## The scope

HTTP and WebSocket scopes have the keys the ASGI specification gives them:

- `type`, `asgi` (`{'version': '3.0', 'spec_version': '2.3'}`), `http_version`
- `method` (HTTP only), `scheme`, `path` (decoded), `raw_path`, `query_string`
- `root_path` (uWSGI's `SCRIPT_NAME`), `headers`, `client`, `server`
- `state` (unless `--asgi-no-lifespan`), `extensions`
- `subprotocols` (WebSocket only)

`scheme` comes from the socket (`http`/`ws`). On uwsgi-protocol sockets it
comes from the `UWSGI_SCHEME`, `REQUEST_SCHEME` or `HTTPS` variables that
nginx sends. A trusted `X-Forwarded-Proto` overrides it (see
[Proxy headers](#proxy-headers)).

### Extensions

`scope['extensions']` says what the server offers beyond the specification:

| Key | Scopes | Value |
|---|---|---|
| `uasgi` | HTTP, WebSocket | the engine's own data about the request, see below |
| `websocket.http.response` | WebSocket | `{}`: the handshake can be answered with an HTTP response, sent as `websocket.http.response.start` and `websocket.http.response.body` |
| `http.response.pathsend` | HTTP | `{}`: the body can be a file, sent as `{'type': 'http.response.pathsend', 'path': ...}`, see [Files](#files) |

`scope['extensions']['uasgi']`:

| Key | Type | Value |
|---|---|---|
| `start_time` | `float` | When the request started, in seconds since the epoch, like `time.time()`. It's the moment the request's first bytes were read, before its head was parsed. On a keep-alive connection that's when the request arrived, not when the previous one ended. The request log measures `%(msecs)` from the same moment. Under a clock that isn't Unix time (`--clock monotonic`) the engine converts it. |

```python
import time

async def app(scope, receive, send):
    uasgi = scope.get('extensions', {}).get('uasgi')   # absent under other servers
    ...
    if uasgi:
        elapsed = time.time() - uasgi['start_time']
```

## Files

### `http.response.pathsend`

After `http.response.start`, `{'type': 'http.response.pathsend', 'path': path}`
makes the file the whole body of the response. Starlette's `FileResponse`
and `StaticFiles` (FastAPI's too) use it by themselves when the extension is
there; under a server without it they read the file in chunks, in threads.

- **Path:** absolute, or relative to the worker's directory (`--chdir`),
  `str`, `bytes` or path-like.
- **Errors:** the file is opened by `send()`, which raises `OSError` when it
  can't be (`FileNotFoundError`, `IsADirectoryError`...). Nothing of the
  response is written yet, so an application that lets the error through
  gets a 500.
- **Headers:** the engine adds `Content-Length` (the file's size) when the
  application didn't set one, also for `HEAD`. If the application's
  `Content-Length` is smaller, the file is cut there. If it's bigger, the
  body ends short and the connection is closed. With
  `Transfer-Encoding: chunked`, the file is sent as one chunk.
- `send()` returns at once: the engine owns the file and closes it when it
  has been sent. `HEAD`, 204 and 304 responses don't touch it.

### Static files (`static-map`)

uWSGI's own static file serving works under the engine: `--static-map`,
`--static-map2`, `--check-static`, `--static-index`, with their companions
(`--static-gzip*` for precompressed `.gz`/`.br` variants, `--static-expires*`,
`--honour-range` for `Range` requests, `--mimefile`...). uWSGI answers a GET
or HEAD for an existing file itself and the application never sees it. It
sends `Last-Modified` and answers `If-Modified-Since` with a 304, but has no
`ETag`s (Starlette's `StaticFiles` has both). Any other request,
including a path that matches no file, goes to the application. That
suits a single-page application's bundle: `--static-map /static=dist` serves
the files, and the application answers the pages (`index.html`) of the
paths that aren't files.

uWSGI writes those responses through the engine's connections: keep-alive,
pipelining, the request log (`via sendfile()`) and the write timeout work as
for the application's responses. `--offload-threads` is not used by the
engine's sockets (an offload thread would take the connection away from the
engine).

### How files are sent

- A file of up to 32 KB is read into the output buffer and leaves with the
  response head in one system call.
- A bigger one goes from the page cache to the socket with `sendfile()`,
  the head first (with `MSG_MORE`, so they share a packet). A connection
  sends at most 4 MB of a file per turn of the event loop; when the client
  is slow, the rest goes as the socket takes it.
- **Disk reads block:** `sendfile()` never waits for the socket, but a part
  of the file that isn't in the page cache is read from the disk while the
  worker waits, like with `read()`. Files that are served often stay in the
  page cache; behind nginx, nginx serving the files itself (or
  `X-Accel-Redirect`) avoids the question.

## Proxy headers

`X-Forwarded-For` and `X-Forwarded-Proto` are honoured from trusted clients
only, the way uvicorn's `ProxyHeadersMiddleware` does it:

- **Client address:** `scope['client']` becomes the right-most untrusted
  address of `X-Forwarded-For`, or the left-most one when every address in
  it is trusted.
- **Scheme:** `X-Forwarded-Proto` sets `scope['scheme']`: `http` or `https`,
  `ws` or `wss` for WebSockets.

Trusted clients are `--asgi-forwarded-allow-ips` if given, else the
`FORWARDED_ALLOW_IPS` environment variable, else `127.0.0.1,::1,unix`. The
list takes addresses, networks (`10.0.0.0/8`), `unix` for the clients of unix
sockets, and `*` for anyone. `--asgi-no-proxy-headers` turns all of this off.

uWSGI itself would take `X-Forwarded-Proto` and `X-Forwarded-SSL` from anyone;
the engine does not use those values.

## Write batching

Response chunks and WebSocket messages are not written one system call each.
They wait in the connection's output buffer and go out together:

- when the application is about to wait in `receive()`;
- at the end of its turn of the event loop;
- with a write that can't wait (the last chunk of a response, a close frame,
  a pong);
- or once 32 KB are batched.

Writes of 8 KB or more are not copied: they go out at once, right after what
is batched.

A request/response exchange is written exactly when it would be without
batching. Bursts (a streamed response, several messages in a row) cost one
system call instead of one per piece, which saves CPU in the engine and in
whatever reads the connection (nginx).

The one difference: a message sent just before the application runs
blocking, synchronous code waits until that code returns, because the
event loop has to get control back to write it. Without batching it would
already be on its way. Blocking code stalls every connection of the worker
anyway. `--asgi-no-write-batching` writes everything at once.

## Logging

Requests are logged by uWSGI's request logger in C, like any uWSGI request,
with `--log-format`, `--disable-logging`, `--req-logger` and the rest.

**WebSockets** get two lines:

- **When the application accepts the handshake:**
  `... GET /chat => WebSocket opened (HTTP/1.1 101) subprotocol realtime`, or
  the `--log-format` line. `--asgi-no-ws-open-log` drops this line.
- **When the connection ends:** the request line, with the connection's whole
  duration and every byte sent.

A refused handshake is an ordinary HTTP request line.

**Log variables** for `--log-format`, set by the engine on WebSockets:

| Variable | Value |
|---|---|
| `%(ws_event)` | `open` or `close` |
| `%(ws_code)` | the close code (1006: the connection was lost) |
| `%(ws_in)`, `%(ws_in_bytes)` | messages received, their payload bytes |
| `%(ws_out)`, `%(ws_out_bytes)` | messages sent, their payload bytes |
| `%(ws_protocol)` | the subprotocol the application chose |

A variable without a value prints `-`.

**The application's own variables** are set with `uwsgi.set_logvar()`:

```python
import uwsgi

uwsgi.set_logvar('request_id', request_id)      # then --log-format '... rid=%(request_id)'
uwsgi.get_logvar('request_id')                  # b'...' or None
```

- **Which request:** `uwsgi.*` functions act on the request of the asyncio
  task that calls them, and of the tasks that task starts. The engine keeps
  the request in a context variable, so this holds with many requests in
  flight and anywhere in the application's code.
- **Context variables:** each request starts from a context of its own, a
  copy of the worker's context as it was after the application was
  imported. What a request sets, even while the application is being
  called, never reaches another request: not the next one on a keep-alive
  connection, nor a pipelined one. Values set at import time are in every
  request; values set during lifespan startup are in none, as with uvicorn.
  (uvicorn itself lets a pipelined request see what the previous one set.)
- **When:** a variable must be set before the request ends, because its
  line is written then. A task that outlives its request gets `SystemError`.
- **WebSockets:** a variable set before `websocket.accept` is in both lines.
- **Size:** keys and values are limited to 255 bytes.

## Stopping and reloading

- **`SIGTERM` and `SIGINT`** (with `--die-on-term`) and **`SIGHUP`** (reload)
  stop the worker gracefully:
  1. it stops accepting connections;
  2. idle keep-alive connections are closed, and open WebSockets get 1012;
  3. requests in flight finish;
  4. the lifespan shutdown runs;
  5. the loop is closed the way `asyncio.run()` closes it.
- **`--max-requests`** and the other recycling options stop the worker the
  same way.
- **`SIGPIPE`** is ignored in the worker, as asyncio expects. A broken
  connection is an `EPIPE` error.

## Not supported

HTTP/2, TLS on uWSGI's own sockets, permessage-deflate, the
`http.response.trailers` and `http.response.zerocopysend` extensions,
offload threads, and the old uWSGI WebSocket API
(`uwsgi.websocket_handshake()` and friends) inside ASGI applications.

## Tests and benchmarks

```sh
ASGI_TEST_VENV=/path/to/venv python t/asgi/test_asgi.py
```

The tests start real uWSGI servers on port 7411 (`ASGI_TEST_PORT`).
`ASGI_TEST_LOOP=asyncio` and `ASGI_TEST_ARGS='--asgi-no-write-batching'`
(any options) run them in other configurations.

`t/asgi/bench/` compares the engine with uvicorn and Granian, directly and
behind nginx; see its [README](../../t/asgi/bench/README.md).

Three third-party suites run against the engine and uvicorn, with their
results in [DESIGN.md](DESIGN.md#conformance):

- `t/asgi/falcon_servers.sh`: Falcon's ASGI server tests;
- `t/asgi/autobahn.sh`: the Autobahn|Testsuite WebSocket cases (docker);
- `t/asgi/http11probe.sh`: Http11Probe's HTTP/1.1 parsing and smuggling
  tests (docker).
