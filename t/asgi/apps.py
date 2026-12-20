"""ASGI application used by test_asgi.py: one behaviour per path."""

import asyncio
import contextvars
import itertools
import json
import os
import threading
import time
from urllib.parse import parse_qs

EVENTS = []
# a context variable that requests set and read: no request may see another's value
CALL_VAR = contextvars.ContextVar('call_var', default='-')
# set when the module is imported: every request sees it, as under uvicorn
IMPORT_VAR = contextvars.ContextVar('import_var', default='-')
IMPORT_VAR.set('imported')
TASKS = []


async def respond(send, body, status=200, headers=()):
    await send(
        {
            'type': 'http.response.start',
            'status': status,
            'headers': [(b'content-type', b'text/plain'), (b'content-length', str(len(body)).encode()), *headers],
        }
    )
    await send({'type': 'http.response.body', 'body': body})


async def read_body(receive):
    chunks = []
    while True:
        message = await receive()
        if message['type'] != 'http.request':
            raise RuntimeError('client disconnected while sending the body')
        chunks.append(message.get('body', b''))
        if not message.get('more_body'):
            return chunks


async def forever(marker):
    try:
        await asyncio.sleep(3600)
    except asyncio.CancelledError:
        with open(marker + '.cancelled', 'w') as f:
            f.write('cancelled')
        raise


async def lifespan(scope, receive, send):
    while True:
        message = await receive()
        if message['type'] == 'lifespan.startup':
            if os.environ.get('ASGI_TEST_FAIL_STARTUP'):
                await send({'type': 'lifespan.startup.failed', 'message': 'told to fail'})
                return
            scope['state']['started'] = 'yes'
            # stays in the lifespan's task: requests do not see it
            CALL_VAR.set('lifespan')
            if os.environ.get('ASGI_TEST_SHUTDOWN_FILE'):
                # a task the application never ends: the worker cancels it when it stops
                TASKS.append(asyncio.create_task(forever(os.environ['ASGI_TEST_SHUTDOWN_FILE'])))
            await send({'type': 'lifespan.startup.complete'})
        elif message['type'] == 'lifespan.shutdown':
            marker = os.environ.get('ASGI_TEST_SHUTDOWN_FILE')
            if marker:
                with open(marker, 'w') as f:
                    f.write('shutdown')
            await send({'type': 'lifespan.shutdown.complete'})
            return


async def websocket(scope, receive, send):
    path = scope['path']
    query = {k: v[0] for k, v in parse_qs(scope['query_string'].decode()).items()}

    first = await receive()
    assert first == {'type': 'websocket.connect'}, first

    if path == '/ws/reject':
        await send({'type': 'websocket.close', 'code': 1008})
        after = await receive()
        EVENTS.append('reject: then %s %s' % (after['type'], after.get('code')))
        return
    if path == '/ws/deny':
        body = b'{"error": "denied"}'
        headers = [(b'content-type', b'application/json'), (b'content-length', str(len(body)).encode())]
        await send({'type': 'websocket.http.response.start', 'status': 401, 'headers': headers})
        await send({'type': 'websocket.http.response.body', 'body': body})
        return
    if path == '/ws/noanswer':
        return
    if path == '/ws/raise-early':
        raise RuntimeError('raised before the handshake was answered')

    if path == '/ws/logvar':
        # a session id known before the handshake is answered: in both log lines
        import uwsgi

        uwsgi.set_logvar('session_id', query['sid'])

    subprotocol = scope['subprotocols'][-1] if path == '/ws/subprotocol' else None
    await send({'type': 'websocket.accept', 'subprotocol': subprotocol, 'headers': [(b'x-accepted', b'yes')]})

    if path == '/ws/scope':
        view = {k: scope[k] for k in ('type', 'scheme', 'path', 'http_version', 'subprotocols', 'root_path', 'client')}
        view['query_string'] = scope['query_string'].decode()
        view['extensions'] = sorted(scope['extensions'])
        view['start_age'] = time.time() - scope['extensions']['uasgi']['start_time']
        view['headers'] = [[k.decode('latin-1'), v.decode('latin-1')] for k, v in scope['headers']]
        view['state'] = dict(scope.get('state') or {})
        await send({'type': 'websocket.send', 'text': json.dumps(view)})
        await send({'type': 'websocket.close'})
        return

    if path == '/ws/close':
        await send({'type': 'websocket.send', 'text': 'bye soon'})
        await send({'type': 'websocket.close', 'code': int(query.get('code', 1000)), 'reason': query.get('reason', '')})
        after = await receive()
        EVENTS.append('close: then %s %s %s' % (after['type'], after.get('code'), after.get('reason')))
        try:
            await send({'type': 'websocket.send', 'text': 'too late'})
        except Exception as e:
            EVENTS.append('close: late send raised ' + type(e).__name__)
        return

    if path == '/ws/raise':
        raise RuntimeError('raised after the handshake was accepted')
    if path == '/ws/return':
        return

    if path == '/ws/push':
        # the application only sends
        for i in range(int(query.get('n', 10))):
            await send({'type': 'websocket.send', 'bytes': bytes([i % 256]) * int(query.get('size', 10))})
        await send({'type': 'websocket.close'})
        return

    if path == '/ws/push-wait':
        # a message, then a wait for something else than the client
        await send({'type': 'websocket.send', 'text': 'first'})
        await asyncio.sleep(float(query.get('delay', 1)))
        await send({'type': 'websocket.send', 'text': 'second'})
        await send({'type': 'websocket.close'})
        return

    if path == '/ws/burst':
        # for every message: small messages, a big one, small ones again, all in one turn
        while True:
            message = await receive()
            if message['type'] == 'websocket.disconnect':
                return
            tag = message['text']
            for i in range(10):
                await send({'type': 'websocket.send', 'text': '%s-a%d' % (tag, i)})
            await send({'type': 'websocket.send', 'bytes': tag.encode() * 10000})
            for i in range(10):
                await send({'type': 'websocket.send', 'text': '%s-b%d' % (tag, i)})

    if path == '/ws/record':
        seen = []
        while True:
            message = await receive()
            if message['type'] == 'websocket.disconnect':
                EVENTS.append('recorded %s then %s' % (','.join(seen), message.get('code')))
                return
            seen.append(message['text'])

    if path == '/ws/count':
        # an application that is slow to read
        await asyncio.sleep(float(query.get('delay', 0)))
        messages = size = 0
        while True:
            message = await receive()
            if message['type'] == 'websocket.disconnect':
                return
            if message.get('text') == 'done':
                await send({'type': 'websocket.send', 'text': json.dumps({'messages': messages, 'bytes': size})})
                continue
            messages += 1
            size += len(message.get('bytes') or message.get('text') or '')

    # echo
    while True:
        message = await receive()
        if message['type'] == 'websocket.disconnect':
            EVENTS.append('ws disconnect %s %s' % (message.get('code'), message.get('reason')))
            try:
                await send({'type': 'websocket.send', 'text': 'anybody there?'})
            except OSError:
                EVENTS.append('ws send after disconnect raised OSError')
            return
        if message.get('text') is not None:
            await send({'type': 'websocket.send', 'text': message['text']})
        else:
            await send({'type': 'websocket.send', 'bytes': message['bytes']})


THREADS = threading.local()
THREAD_COUNT = itertools.count(1)


def thread_number():
    if not hasattr(THREADS, 'number'):
        THREADS.number = next(THREAD_COUNT)
    return THREADS.number


async def child_logvar(value):
    import uwsgi

    uwsgi.set_logvar('session_id', value)


async def app(scope, receive, send):
    if scope['type'] == 'lifespan':
        return await lifespan(scope, receive, send)
    if scope['type'] == 'websocket':
        return await websocket(scope, receive, send)

    path = scope['path']
    query = {k: v[0] for k, v in parse_qs(scope['query_string'].decode()).items()}

    if path == '/':
        await respond(send, b'Hello, world!')

    elif path == '/scope':
        view = {k: v for k, v in scope.items() if k not in ('headers', 'raw_path', 'query_string', 'state')}
        view['headers'] = [[k.decode('latin-1'), v.decode('latin-1')] for k, v in scope['headers']]
        view['raw_path'] = scope['raw_path'].decode('latin-1')
        view['query_string'] = scope['query_string'].decode('latin-1')
        view['state'] = dict(scope.get('state') or {})
        await respond(send, json.dumps(view).encode())

    elif path == '/echo':
        chunks = await read_body(receive)
        await respond(send, b''.join(chunks), headers=[(b'x-receives', str(len(chunks)).encode())])

    elif path == '/stream':
        count, size = int(query.get('n', 3)), int(query.get('size', 5))
        await send({'type': 'http.response.start', 'status': 200, 'headers': [(b'content-type', b'text/plain')]})
        for i in range(count):
            await send({'type': 'http.response.body', 'body': bytes([97 + i % 26]) * size, 'more_body': True})
            if 'delay' in query:
                await asyncio.sleep(float(query['delay']))
        await send({'type': 'http.response.body', 'body': b''})

    elif path == '/big':
        await respond(send, b'x' * int(query.get('size', 1 << 20)))

    elif path == '/bytearray':
        await send({'type': 'http.response.start', 'status': 200, 'headers': [[bytearray(b'x-kind'), memoryview(b'views')]]})
        await send({'type': 'http.response.body', 'body': bytearray(b'from a '), 'more_body': True})
        await send({'type': 'http.response.body', 'body': memoryview(b'memoryview')})

    elif path == '/raise':
        raise RuntimeError('raised before the response')

    elif path == '/raise-late':
        await send({'type': 'http.response.start', 'status': 200, 'headers': [(b'content-length', b'100')]})
        await send({'type': 'http.response.body', 'body': b'partial', 'more_body': True})
        raise RuntimeError('raised in the middle of the response')

    elif path == '/noresponse':
        return

    elif path == '/nocontent':
        await send({'type': 'http.response.start', 'status': 204, 'headers': []})
        await send({'type': 'http.response.body', 'body': b''})

    elif path == '/wait-disconnect':
        await send({'type': 'http.response.start', 'status': 200, 'headers': []})
        await send({'type': 'http.response.body', 'body': b'waiting\n', 'more_body': True})
        while True:
            message = await receive()
            if message['type'] == 'http.disconnect':
                EVENTS.append('disconnect seen')
                return

    elif path == '/background':
        await respond(send, b'answered')
        # work that outlives the response must not hold the connection
        await asyncio.sleep(float(query.get('delay', 0.5)))
        late = await receive()
        EVENTS.append('background done, receive gave ' + late['type'])
        await send({'type': 'http.response.body', 'body': b'ignored'})

    elif path == '/sleep':
        await asyncio.sleep(float(query.get('delay', 0.2)))
        await respond(send, b'slept')

    elif path == '/events/clear':
        EVENTS.clear()
        await respond(send, b'cleared')

    elif path == '/events':
        await respond(send, json.dumps(EVENTS).encode())

    elif path == '/loop':
        # the application's own I/O runs on the loop that serves it
        loop = asyncio.get_running_loop()
        reader, writer = await asyncio.open_connection('127.0.0.1', scope['server'][1])
        writer.write(b'GET / HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n')
        answer = await reader.read()
        writer.close()
        await writer.wait_closed()
        in_thread = await loop.run_in_executor(None, sum, [1, 2, 3])
        view = {'loop': type(loop).__module__, 'fetched': answer.decode().rsplit('\r\n', 1)[-1], 'in_thread': in_thread}
        await respond(send, json.dumps(view).encode())

    elif path == '/logvar':
        # log variables of the request, set before and after waiting, by the task or one it starts
        import uwsgi

        uwsgi.set_logvar('request_id', query['id'])
        await asyncio.sleep(float(query.get('delay', 0)))
        if 'child' in query:
            await asyncio.create_task(child_logvar(query['child']))
        # bytes, or None
        await respond(send, uwsgi.get_logvar('request_id') or b'')

    elif path == '/logvar-late':
        # a task that outlives its request has no request to log into
        import uwsgi

        await respond(send, b'answered')
        try:
            uwsgi.set_logvar('request_id', 'late')
            EVENTS.append('late logvar accepted')
        except SystemError:
            EVENTS.append('late logvar refused')

    elif path == '/ctx-set':
        # set the context variable, maybe after waiting, then answer with size bytes
        await asyncio.sleep(float(query.get('delay', 0)))
        CALL_VAR.set(query['v'])
        await respond(send, b'x' * int(query.get('size', 1)))

    elif path == '/ctx-get':
        await respond(send, CALL_VAR.get().encode())

    elif path == '/ctx-import':
        await respond(send, IMPORT_VAR.get().encode())

    elif path == '/start-time':
        # when the engine says the request started, and when the application runs
        start = scope['extensions']['uasgi']['start_time']
        await respond(send, json.dumps({'start': start, 'now': time.time()}).encode())

    elif path == '/pathsend':
        # the body is the file ?file= (absolute, or relative to the worker's directory),
        # with ?cl= (a Content-Length of the application), ?chunked=1, ?status=
        headers = [(b'content-type', b'application/octet-stream')]
        if 'cl' in query:
            headers.append((b'content-length', query['cl'].encode()))
        if 'chunked' in query:
            headers.append((b'transfer-encoding', b'chunked'))
        await send({'type': 'http.response.start', 'status': int(query.get('status', 200)), 'headers': headers})
        try:
            await send({'type': 'http.response.pathsend', 'path': query['file']})
        except OSError as e:
            EVENTS.append('pathsend raised ' + type(e).__name__)
            raise

    elif path.startswith('/starlette/'):
        # Starlette's StaticFiles (/starlette/static/<file of this directory>) and
        # FileResponse (/starlette/file?file=): what they send is recorded
        try:
            from starlette.responses import FileResponse
            from starlette.staticfiles import StaticFiles
        except ImportError:
            return await respond(send, b'no starlette', status=501)

        async def recorded(message):
            EVENTS.append('starlette sent ' + message['type'])
            await send(message)

        if path == '/starlette/file':
            response = FileResponse(query['file'])
            return await response(scope, receive, recorded)
        static = StaticFiles(directory=os.path.dirname(os.path.abspath(__file__)))
        inner = dict(scope, path=path[len('/starlette/static') :], root_path='')
        return await static(inner, receive, recorded)

    elif path == '/to-thread':
        # which of anyio's worker threads runs the call: a thread-local number per thread
        try:
            import anyio.to_thread
        except ImportError:
            return await respond(send, b'no anyio', status=501)
        await respond(send, str(await anyio.to_thread.run_sync(thread_number)).encode())

    elif path == '/twice':
        await send({'type': 'http.response.start', 'status': 200, 'headers': []})
        try:
            await send({'type': 'http.response.start', 'status': 200, 'headers': []})
        except RuntimeError as e:
            await send({'type': 'http.response.body', 'body': ('error: %s' % e).encode()})

    else:
        await respond(send, b'not found', status=404)


class SyncCallApp:
    """An application object whose __call__ does work before returning its coroutine.

    What it sets in a context variable there belongs to its request, and the
    request's uwsgi.* functions already work.
    """

    def __call__(self, scope, receive, send):
        if scope['type'] == 'http' and scope['path'] == '/call-var':
            import uwsgi

            query = {k: v[0] for k, v in parse_qs(scope['query_string'].decode()).items()}
            if 'set' in query:
                CALL_VAR.set(query['set'])
            if 'rid' in query:
                uwsgi.set_logvar('request_id', query['rid'])
            return self.call_var(send)
        return app(scope, receive, send)

    async def call_var(self, send):
        await respond(send, CALL_VAR.get().encode())


sync_call_app = SyncCallApp()
