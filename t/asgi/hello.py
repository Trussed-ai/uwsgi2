"""Bare ASGI apps used for the ASGI engine benchmarks and smoke tests."""

BODY = b'Hello, world!'


async def app(scope, receive, send):
    if scope['type'] == 'lifespan':
        while True:
            message = await receive()
            if message['type'] == 'lifespan.startup':
                await send({'type': 'lifespan.startup.complete'})
            elif message['type'] == 'lifespan.shutdown':
                await send({'type': 'lifespan.shutdown.complete'})
                return
    assert scope['type'] == 'http'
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
