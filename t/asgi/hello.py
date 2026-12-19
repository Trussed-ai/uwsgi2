"""Bare ASGI apps used for the ASGI engine benchmarks and smoke tests."""

BODY = b'Hello, world!'
CHUNK = b'data: {"index": 0, "delta": "token"}\n\n'


async def app(scope, receive, send):
    if scope['type'] == 'lifespan':
        while True:
            message = await receive()
            if message['type'] == 'lifespan.startup':
                await send({'type': 'lifespan.startup.complete'})
            elif message['type'] == 'lifespan.shutdown':
                await send({'type': 'lifespan.shutdown.complete'})
                return
    if scope['type'] == 'websocket':
        # echo
        await receive()
        await send({'type': 'websocket.accept'})
        while True:
            message = await receive()
            if message['type'] == 'websocket.disconnect':
                return
            if message.get('text') is not None:
                await send({'type': 'websocket.send', 'text': message['text']})
            else:
                await send({'type': 'websocket.send', 'bytes': message['bytes']})
    assert scope['type'] == 'http'
    if scope['path'] == '/echo':
        # read the whole request body and send it back
        chunks = []
        while True:
            message = await receive()
            chunks.append(message.get('body', b''))
            if not message.get('more_body'):
                break
        body = b''.join(chunks)
        await send({'type': 'http.response.start', 'status': 200, 'headers': [(b'content-type', b'application/json'), (b'content-length', str(len(body)).encode())]})
        await send({'type': 'http.response.body', 'body': body})
        return
    if scope['path'] == '/stream':
        # a response without Content-Length, sent in 20 pieces
        await send({'type': 'http.response.start', 'status': 200, 'headers': [(b'content-type', b'text/plain')]})
        for _ in range(20):
            await send({'type': 'http.response.body', 'body': CHUNK, 'more_body': True})
        await send({'type': 'http.response.body', 'body': b''})
        return
    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [
                (b'content-type', b'text/plain'),
                (b'content-length', b'13'),
                # ab speaks HTTP/1.0 and only reuses a connection when the response says so
                (b'connection', b'keep-alive'),
            ],
        }
    )
    await send({'type': 'http.response.body', 'body': BODY})
