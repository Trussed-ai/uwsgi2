"""
The framework benchmark's application on Starlette alone: JSON out, JSON in, a streamed
response, a WebSocket echo, and static files from $BENCH_STATIC_DIR the way a bundled
single-page application serves them (StaticFiles, and index.html for the paths without a
dot). JSON is parsed and written with the standard library: no Pydantic.

fastapi_app.py registers the same handlers on FastAPI, and blacksheep_app.py does the same
on BlackSheep, so the frameworks differ only in their own layers.
"""

import asyncio
import json
import os

from starlette.applications import Starlette
from starlette.requests import Request
from starlette.responses import FileResponse, JSONResponse, StreamingResponse
from starlette.routing import Route, WebSocketRoute
from starlette.staticfiles import StaticFiles
from starlette.websockets import WebSocket, WebSocketDisconnect

STATIC_DIR = os.environ.get('BENCH_STATIC_DIR')
THING = {'id': 1, 'object': 'thing', 'tags': ['a', 'b', 'c'], 'nested': {'ok': True}}


async def read_json(request: Request):
    return JSONResponse(THING)


async def completion(request: Request):
    body = json.loads(await request.body())
    messages = body['messages']
    return JSONResponse({'model': body['model'], 'count': len(messages), 'last': messages[-1]['content'][:20]})


async def stream(request: Request):
    chunks = int(request.query_params.get('chunks', 20))
    delay = float(request.query_params.get('delay', 0))

    async def events():
        for i in range(chunks):
            yield 'data: {"index": %d, "delta": "token"}\n\n' % i
            if delay:
                await asyncio.sleep(delay)
        yield 'data: [DONE]\n\n'

    return StreamingResponse(events(), media_type='text/event-stream')


async def websocket_echo(websocket: WebSocket):
    await websocket.accept(subprotocol='realtime' if 'realtime' in websocket.scope['subprotocols'] else None)
    try:
        while True:
            message = await websocket.receive()
            if message['type'] == 'websocket.disconnect':
                break
            if message.get('text') is not None:
                await websocket.send_text(message['text'])
            else:
                await websocket.send_bytes(message['bytes'])
    except WebSocketDisconnect:
        pass


static = StaticFiles(directory=STATIC_DIR) if STATIC_DIR else None


async def serve_static_files(request: Request):
    full_path = request.path_params['full_path']
    if '.' not in full_path:
        # the pages of the single-page application
        return FileResponse(os.path.join(STATIC_DIR, 'index.html'))
    return await static.get_response(full_path, request.scope)


routes = [
    Route('/json', read_json),
    Route('/completion', completion, methods=['POST']),
    Route('/stream', stream),
    WebSocketRoute('/ws', websocket_echo),
]
if STATIC_DIR:
    routes.append(Route('/static/{full_path:path}', serve_static_files))

app = Starlette(routes=routes)
