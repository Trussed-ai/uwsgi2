"""
The framework benchmark's application on BlackSheep: the routes of starlette_app.py with
BlackSheep's own means. json() responses and request.json() (the standard library's json),
StreamedContent, its WebSocket, and serve_files() for $BENCH_STATIC_DIR with index.html as
the fallback of the single-page application.
"""

import asyncio
import os

from blacksheep import Application, Request, Response, StreamedContent, WebSocket, WebSocketDisconnectError, json

STATIC_DIR = os.environ.get('BENCH_STATIC_DIR')
THING = {'id': 1, 'object': 'thing', 'tags': ['a', 'b', 'c'], 'nested': {'ok': True}}

app = Application()


@app.router.get('/json')
async def read_json():
    return json(THING)


@app.router.post('/completion')
async def completion(request: Request):
    body = await request.json()
    messages = body['messages']
    return json({'model': body['model'], 'count': len(messages), 'last': messages[-1]['content'][:20]})


@app.router.get('/stream')
async def stream(request: Request):
    chunks = int(request.query.get('chunks', ['20'])[0])
    delay = float(request.query.get('delay', ['0'])[0])

    async def events():
        for i in range(chunks):
            yield b'data: {"index": %d, "delta": "token"}\n\n' % i
            if delay:
                await asyncio.sleep(delay)
        yield b'data: [DONE]\n\n'

    return Response(200, content=StreamedContent(b'text/event-stream', events))


@app.router.ws('/ws')
async def websocket_echo(websocket: WebSocket):
    await websocket.accept(subprotocol='realtime' if 'realtime' in websocket.scope.get('subprotocols', ()) else None)
    try:
        while True:
            message = await websocket.receive()
            if message.get('text') is not None:
                await websocket.send_text(message['text'])
            else:
                await websocket.send_bytes(message['bytes'])
    except WebSocketDisconnectError:
        pass


if STATIC_DIR:
    app.serve_files(STATIC_DIR, root_path='static', fallback_document='index.html')
