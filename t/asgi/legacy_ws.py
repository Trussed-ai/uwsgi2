"""WSGI application for the tests of the blocking websocket API (uwsgi.websocket_*)."""

import uwsgi


def application(env, start_response):
    if env['PATH_INFO'] == '/':
        start_response('200 OK', [('Content-Type', 'text/plain'), ('Content-Length', '13')])
        return [b'Hello, world!']

    uwsgi.websocket_handshake()
    while True:
        try:
            message = uwsgi.websocket_recv()
        except IOError:
            return []
        uwsgi.websocket_send_binary(message)
