"""
The framework benchmark's application on FastAPI: the handlers of starlette_app.py,
registered as FastAPI routes. They take the Request and return Starlette responses, so no
Pydantic model validates a body or serializes a result, and no parameter goes through
Pydantic: what remains is FastAPI's own routing and dependency resolution.
"""

from fastapi import FastAPI

from starlette_app import STATIC_DIR, completion, read_json, serve_static_files, stream, websocket_echo

app = FastAPI()
app.add_api_route('/json', read_json, methods=['GET'])
app.add_api_route('/completion', completion, methods=['POST'])
app.add_api_route('/stream', stream, methods=['GET'])
app.add_api_websocket_route('/ws', websocket_echo)
if STATIC_DIR:
    app.add_api_route('/static/{full_path:path}', serve_static_files, methods=['GET'], include_in_schema=False)
