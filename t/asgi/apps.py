"""ASGI application used by test_asgi.py: one behaviour per path."""

import asyncio
import json
import os
from urllib.parse import parse_qs

EVENTS = []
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


async def app(scope, receive, send):
    if scope['type'] == 'lifespan':
        return await lifespan(scope, receive, send)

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

    elif path == '/twice':
        await send({'type': 'http.response.start', 'status': 200, 'headers': []})
        try:
            await send({'type': 'http.response.start', 'status': 200, 'headers': []})
        except RuntimeError as e:
            await send({'type': 'http.response.body', 'body': ('error: %s' % e).encode()})

    else:
        await respond(send, b'not found', status=404)
