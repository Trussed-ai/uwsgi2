"""
A small FastAPI application for the benchmarks: JSON out, JSON in, a streamed response,
and static files from $BENCH_STATIC_DIR the way a bundled single-page application serves
them (StaticFiles, and index.html for the paths without a dot).
"""

import asyncio
import os

from fastapi import FastAPI, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

app = FastAPI()


class Message(BaseModel):
    role: str
    content: str


class Completion(BaseModel):
    model: str
    messages: list[Message]
    stream: bool = False


@app.get('/json')
async def read_json():
    return {'id': 1, 'object': 'thing', 'tags': ['a', 'b', 'c'], 'nested': {'ok': True}}


@app.post('/completion')
async def completion(body: Completion):
    return {'model': body.model, 'count': len(body.messages), 'last': body.messages[-1].content[:20]}


@app.get('/stream')
async def stream(chunks: int = 20, delay: float = 0):
    async def events():
        for i in range(chunks):
            yield 'data: {"index": %d, "delta": "token"}\n\n' % i
            if delay:
                await asyncio.sleep(delay)
        yield 'data: [DONE]\n\n'

    return StreamingResponse(events(), media_type='text/event-stream')


@app.websocket('/ws')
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


STATIC_DIR = os.environ.get('BENCH_STATIC_DIR')
if STATIC_DIR:
    static = StaticFiles(directory=STATIC_DIR)

    @app.get('/static/{full_path:path}', include_in_schema=False)
    async def serve_static_files(request: Request, full_path: str):
        if '.' not in full_path:
            # the pages of the single-page application
            return FileResponse(os.path.join(STATIC_DIR, 'index.html'))
        return await static.get_response(full_path, request.scope)
