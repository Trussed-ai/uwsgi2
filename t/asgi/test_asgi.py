"""
Tests of the asgi loop engine against a real uwsgi process.

    python t/asgi/test_asgi.py            (from the repository root, after a build)

UWSGI_BIN selects the binary (default: ./uwsgi), ASGI_TEST_VENV a virtualenv
for the workers, ASGI_TEST_LOOP the event loop (auto, uvloop, asyncio) and
ASGI_TEST_ARGS more options for every server (e.g. --asgi-loop-poll).
The clients are raw sockets on purpose: the tests are about what is on the wire.
"""

import base64
import hashlib
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
UWSGI_BIN = os.environ.get('UWSGI_BIN', os.path.join(ROOT, 'uwsgi'))
PORT = int(os.environ.get('ASGI_TEST_PORT', '7411'))


class Client:
    """One HTTP/1.x connection with a response reader that keeps what it over-reads."""

    def __init__(self, timeout=10, rcvbuf=None):
        if rcvbuf:
            # a small receive window: the server's socket fills up as soon as the client stops reading
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
            self.sock.settimeout(timeout)
            self.sock.connect(('127.0.0.1', PORT))
        else:
            self.sock = socket.create_connection(('127.0.0.1', PORT), timeout=timeout)
        # small writes in a row must not wait for the server's delayed ACK
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b''

    def close(self):
        self.sock.close()

    def send(self, data):
        self.sock.sendall(data)

    def _fill(self):
        data = self.sock.recv(65536)
        if not data:
            return False
        self.buf += data
        return True

    def _line(self):
        while b'\r\n' not in self.buf:
            if not self._fill():
                raise EOFError('connection closed inside a line: %r' % self.buf[:200])
        line, self.buf = self.buf.split(b'\r\n', 1)
        return line

    def _exactly(self, n):
        while len(self.buf) < n:
            if not self._fill():
                raise EOFError('connection closed after %d of %d bytes' % (len(self.buf), n))
        data, self.buf = self.buf[:n], self.buf[n:]
        return data

    def read_head(self):
        status_line = self._line().decode('latin-1')
        version, status, _ = (status_line.split(' ', 2) + [''])[:3]
        headers = {}
        while True:
            line = self._line()
            if not line:
                break
            name, value = line.decode('latin-1').split(':', 1)
            headers.setdefault(name.strip().lower(), []).append(value.strip())
        return version, int(status), headers

    def read_response(self, head_only=False):
        version, status, headers = self.read_head()
        if head_only or status in (204, 304) or status < 200:
            return status, headers, b''
        if 'chunked' in ','.join(headers.get('transfer-encoding', [])):
            body = b''
            while True:
                size = int(self._line().split(b';')[0], 16)
                if not size:
                    while self._line():
                        pass
                    return status, headers, body
                body += self._exactly(size)
                assert self._exactly(2) == b'\r\n'
        if 'content-length' in headers:
            return status, headers, self._exactly(int(headers['content-length'][0]))
        # the end of the connection is the end of the body
        while self._fill():
            pass
        body, self.buf = self.buf, b''
        return status, headers, body

    def get(self, path, headers=''):
        self.send(('GET %s HTTP/1.1\r\nHost: test\r\n%s\r\n' % (path, headers)).encode())
        return self.read_response()

    def closed_by_server(self, wait=2):
        self.sock.settimeout(wait)
        try:
            return self.sock.recv(1) == b''
        except socket.timeout:
            return False
        except ConnectionError:
            return True


def get(path, headers=''):
    client = Client()
    try:
        return client.get(path, headers)
    finally:
        client.close()


class WebSocket(Client):
    """A WebSocket client that sends exactly the frames it is told to."""

    def __init__(self, path, headers='', version='13', timeout=10, extra=b''):
        super().__init__(timeout=timeout)
        self.key = base64.b64encode(os.urandom(16)).decode()
        request = (
            'GET %s HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n'
            'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: %s\r\n%s\r\n' % (path, self.key, version, headers)
        )
        self.send(request.encode() + extra)
        _, self.status, self.headers = self.read_head()

    @staticmethod
    def build(opcode, payload=b'', fin=True, mask=True, rsv=0):
        if isinstance(payload, str):
            payload = payload.encode()
        head = bytes([(0x80 if fin else 0) | rsv | opcode])
        size = len(payload)
        bit = 0x80 if mask else 0
        if size < 126:
            head += bytes([bit | size])
        elif size <= 0xFFFF:
            head += bytes([bit | 126]) + struct.pack('!H', size)
        else:
            head += bytes([bit | 127]) + struct.pack('!Q', size)
        if not mask:
            return head + payload
        key = os.urandom(4)
        masked = bytes(a ^ b for a, b in zip(payload, key * (size // 4 + 1))) if size < 4096 else xor(payload, key)
        return head + key + masked

    def frame(self, opcode, payload=b'', **kwargs):
        self.send(self.build(opcode, payload, **kwargs))

    def text(self, payload):
        self.frame(1, payload)

    def binary(self, payload):
        self.frame(2, payload)

    def close_frame(self, code=1000, reason=''):
        self.frame(8, struct.pack('!H', code) + reason.encode())

    def recv_frame(self):
        first, second = self._exactly(2)
        self.last_fin = bool(first & 0x80)
        assert not second & 0x80, 'a server must not mask its frames'
        size = second & 0x7F
        if size == 126:
            (size,) = struct.unpack('!H', self._exactly(2))
        elif size == 127:
            (size,) = struct.unpack('!Q', self._exactly(8))
        return first & 0x0F, self._exactly(size)

    def recv_close(self):
        opcode, payload = self.recv_frame()
        assert opcode == 8, 'expected a close frame, got opcode %d: %r' % (opcode, payload[:60])
        if not payload:
            return None, ''
        return struct.unpack('!H', payload[:2])[0], payload[2:].decode()


class UwsgiWebSocket(WebSocket):
    """A WebSocket handshake sent the way nginx's uwsgi_pass sends it: as a uwsgi packet."""

    def __init__(self, port, path, extra_vars=(), timeout=10):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b''
        self.key = base64.b64encode(os.urandom(16)).decode()
        self.send(uwsgi_packet(
            ('REQUEST_METHOD', 'GET'), ('REQUEST_URI', path), ('PATH_INFO', path), ('QUERY_STRING', ''),
            ('SERVER_PROTOCOL', 'HTTP/1.1'), ('REMOTE_ADDR', '203.0.113.7'), ('REMOTE_PORT', '40000'),
            ('HTTP_HOST', 'test'), ('HTTP_UPGRADE', 'websocket'), ('HTTP_CONNECTION', 'Upgrade'),
            ('HTTP_SEC_WEBSOCKET_KEY', self.key), ('HTTP_SEC_WEBSOCKET_VERSION', '13'), *extra_vars,
        ))  # fmt: skip
        _, self.status, self.headers = self.read_head()


def uwsgi_packet(*pairs):
    body = b''
    for key, value in pairs:
        key, value = key.encode(), value.encode()
        body += struct.pack('<H', len(key)) + key + struct.pack('<H', len(value)) + value
    return struct.pack('<BHB', 0, len(body), 0) + body


def xor(payload, key):
    """Mask a big payload without a Python loop over its bytes."""
    size = len(payload)
    mask = int.from_bytes(key * (size // 4) + key[: size % 4], 'big')
    return (int.from_bytes(payload, 'big') ^ mask).to_bytes(size, 'big')


def accept_key(key):
    return base64.b64encode(hashlib.sha1((key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()).decode()


class Server:
    def __init__(self, *args, env=None, app=('--asgi', 'apps:app')):
        self.log = tempfile.NamedTemporaryFile(prefix='uwsgi-asgi-test-', suffix='.log', delete=False)
        cmd = [
            UWSGI_BIN,
            '--http-socket', '127.0.0.1:%d' % PORT,
            *app,
            '--chdir', HERE,
            '--master',
            '--workers', '1',
            '--die-on-term',
            '--buffer-size', '8192',
            *args,
        ]  # fmt: skip
        if os.environ.get('ASGI_TEST_VENV'):
            cmd += ['--virtualenv', os.environ['ASGI_TEST_VENV']]
        if os.environ.get('ASGI_TEST_LOOP'):
            cmd += ['--asgi-loop', os.environ['ASGI_TEST_LOOP']]
        # more options for every server, e.g. ASGI_TEST_ARGS=--asgi-loop-poll
        cmd += os.environ.get('ASGI_TEST_ARGS', '').split()
        self.proc = subprocess.Popen(cmd, stdout=self.log, stderr=subprocess.STDOUT, env={**os.environ, **(env or {})}, start_new_session=True)
        try:
            self.wait_ready()
        except BaseException:
            # do not leave a server that holds the port behind
            self.kill()
            raise

    def wait_ready(self, timeout=15):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError('uwsgi exited with %s:\n%s' % (self.proc.returncode, self.output()))
            try:
                status, _, _ = get('/')
                if status == 200:
                    return
            except OSError:
                time.sleep(0.1)
        raise RuntimeError('uwsgi did not start:\n%s' % self.output())

    def output(self):
        with open(self.log.name, errors='replace') as f:
            return f.read()

    def kill(self):
        if self.proc.poll() is None:
            # the master and its workers
            os.killpg(self.proc.pid, signal.SIGKILL)
            self.proc.wait()

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(15)
            except subprocess.TimeoutExpired:
                self.kill()
        output = self.output()
        os.unlink(self.log.name)
        return output


class AsgiTest(unittest.TestCase):
    server = None
    shutdown_file = None

    @classmethod
    def setUpClass(cls):
        cls.shutdown_file = tempfile.mktemp(prefix='uwsgi-asgi-shutdown-')
        cls.server = Server(env={'ASGI_TEST_SHUTDOWN_FILE': cls.shutdown_file})

    @classmethod
    def tearDownClass(cls):
        output = cls.server.stop()
        try:
            # the worker ran the lifespan shutdown before leaving
            assert os.path.exists(cls.shutdown_file), 'lifespan shutdown did not run:\n' + output[-3000:]
            # and cancelled the task the application left running
            assert os.path.exists(cls.shutdown_file + '.cancelled'), 'leftover task not cancelled:\n' + output[-3000:]
        finally:
            for name in (cls.shutdown_file, cls.shutdown_file + '.cancelled'):
                if os.path.exists(name):
                    os.unlink(name)

    def tearDown(self):
        # whatever a test did, the worker must still answer
        status, _, body = get('/')
        self.assertEqual((status, body), (200, b'Hello, world!'))

    def test_hello(self):
        status, headers, body = get('/')
        self.assertEqual(status, 200)
        self.assertEqual(body, b'Hello, world!')
        self.assertEqual(headers['content-length'], ['13'])
        self.assertIn('date', headers)

    def test_scope(self):
        client = Client()
        self.addCleanup(client.close)
        status, _, body = client.get('/scope?a=1&b=%20x', 'X-Custom: some value\r\nAccept: */*\r\n')
        scope = json.loads(body)
        self.assertEqual(scope['type'], 'http')
        self.assertEqual(scope['asgi']['version'], '3.0')
        self.assertEqual(scope['http_version'], '1.1')
        self.assertEqual(scope['method'], 'GET')
        self.assertEqual(scope['scheme'], 'http')
        self.assertEqual(scope['path'], '/scope')
        self.assertEqual(scope['raw_path'], '/scope')
        self.assertEqual(scope['query_string'], 'a=1&b=%20x')
        self.assertEqual(scope['root_path'], '')
        self.assertEqual(scope['server'], ['127.0.0.1', PORT])
        self.assertEqual(scope['client'], list(client.sock.getsockname()))
        self.assertIn(['host', 'test'], scope['headers'])
        self.assertIn(['x-custom', 'some value'], scope['headers'])
        self.assertIn(['accept', '*/*'], scope['headers'])
        self.assertEqual(scope['state'], {'started': 'yes'})

    def test_path_is_decoded(self):
        _, _, body = get('/sc%6Fpe?x=%41')
        scope = json.loads(body)
        self.assertEqual(scope['path'], '/scope')
        self.assertEqual(scope['raw_path'], '/sc%6Fpe')
        self.assertEqual(scope['query_string'], 'x=%41')

    def test_request_headers_content_type_and_length(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /scope HTTP/1.1\r\nHost: test\r\nContent-Type: text/x-test\r\nContent-Length: 3\r\n\r\nabc')
        _, _, body = client.read_response()
        headers = json.loads(body)['headers']
        self.assertIn(['content-type', 'text/x-test'], headers)
        self.assertIn(['content-length', '3'], headers)

    def test_echo(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\n\r\nhello')
        status, headers, body = client.read_response()
        self.assertEqual((status, body), (200, b'hello'))
        self.assertEqual(headers['x-receives'], ['1'])

    def test_echo_body_in_pieces(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 10\r\n\r\n')
        time.sleep(0.1)
        client.send(b'01234')
        time.sleep(0.1)
        client.send(b'56789')
        status, _, body = client.read_response()
        self.assertEqual((status, body), (200, b'0123456789'))

    def test_echo_large(self):
        payload = os.urandom(3 * 1024 * 1024 + 17)
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: %d\r\n\r\n' % len(payload))
        client.send(payload)
        status, headers, body = client.read_response()
        self.assertEqual(status, 200)
        self.assertEqual(body, payload)
        self.assertGreater(int(headers['x-receives'][0]), 1)

    def test_echo_chunked(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n')
        client.send(b'5\r\nhello\r\n')
        time.sleep(0.05)
        client.send(b'6;ext=1\r\n world\r\nA\r\n0123456789\r\n0\r\nX-Trailer: yes\r\n\r\n')
        status, _, body = client.read_response()
        self.assertEqual((status, body), (200, b'hello world0123456789'))
        # the connection is still usable after the trailers
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_bad_chunked_body_closes(self):
        # sent with the head: refused before the application runs
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n')
        status, headers, _ = client.read_response()
        self.assertEqual((status, headers['connection']), (400, ['close']))
        self.assertTrue(client.closed_by_server())
        # after the head: the request is ended
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n')
        time.sleep(0.1)
        client.send(b'5\r\nhello\r\nzz\r\n')
        self.assertTrue(client.closed_by_server())

    def test_expect_continue(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\nExpect: 100-continue\r\n\r\n')
        version, status, _ = client.read_head()
        self.assertEqual(status, 100)
        client.send(b'body')
        status, _, body = client.read_response()
        self.assertEqual((status, body), (200, b'body'))

    def test_stream_is_chunked(self):
        status, headers, body = get('/stream?n=3&size=5')
        self.assertEqual(status, 200)
        self.assertEqual(headers['transfer-encoding'], ['chunked'])
        self.assertNotIn('content-length', headers)
        self.assertEqual(body, b'aaaaabbbbbccccc')

    def test_stream_with_waits(self):
        started = time.time()
        status, _, body = get('/stream?n=4&size=3&delay=0.05')
        self.assertEqual(body, b'aaabbbcccddd')
        self.assertGreater(time.time() - started, 0.15)

    def test_chunk_before_a_wait_is_not_held(self):
        # the chunk must go out when the application starts waiting, not with the next one
        client = Client()
        self.addCleanup(client.close)
        started = time.time()
        client.send(b'GET /stream?n=2&size=3&delay=1 HTTP/1.1\r\nHost: test\r\n\r\n')
        client.read_head()
        self.assertEqual(client._line(), b'3')
        self.assertEqual(client._exactly(5), b'aaa\r\n')
        self.assertLess(time.time() - started, 0.5)

    def test_worker_threads_outlive_requests(self):
        # anyio (Starlette's run_in_threadpool, FastAPI's sync code) ties its worker threads
        # to the task the loop was started with: the same thread serves request after request
        numbers = set()
        for _ in range(5):
            status, _, body = get('/to-thread')
            if status == 501:
                self.skipTest('anyio is not installed')
            numbers.add(body)
        self.assertEqual(len(numbers), 1, numbers)

    def test_start_time_extension(self):
        client = Client()
        self.addCleanup(client.close)
        # a fresh connection: the request starts when it is sent
        sent = time.time()
        times = json.loads(client.get('/start-time')[2])
        self.assertTrue(sent - 0.05 <= times['start'] <= times['now'], (sent, times))
        self.assertLess(times['now'] - times['start'], 0.2)
        # a head that arrives slowly: from its first bytes
        sent = time.time()
        client.send(b'GET /start-time HTTP/1.1\r\n')
        time.sleep(0.3)
        client.send(b'Host: test\r\n\r\n')
        times = json.loads(client.read_response()[2])
        self.assertTrue(sent - 0.05 <= times['start'] <= sent + 0.05, (sent, times))
        self.assertGreaterEqual(times['now'] - times['start'], 0.29)
        # after an idle keep-alive connection: not from the end of the previous request
        time.sleep(0.5)
        sent = time.time()
        times = json.loads(client.get('/start-time')[2])
        self.assertTrue(sent - 0.05 <= times['start'] <= times['now'], (sent, times))

    def test_small_chunks_are_not_delayed(self):
        # without TCP_NODELAY every request of a keep-alive connection that is
        # answered in several small writes waits ~40 ms for the client's delayed ACK
        client = Client()
        self.addCleanup(client.close)
        client.get('/stream?n=20&size=40')
        started = time.time()
        for _ in range(10):
            self.assertEqual(len(client.get('/stream?n=20&size=40')[2]), 800)
        self.assertLess(time.time() - started, 0.2)

    def test_stream_http10_ends_with_the_connection(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'GET /stream?n=3&size=5 HTTP/1.0\r\n\r\n')
        status, headers, body = client.read_response()
        self.assertEqual(status, 200)
        self.assertNotIn('transfer-encoding', headers)
        self.assertEqual(body, b'aaaaabbbbbccccc')

    def test_keepalive(self):
        client = Client()
        self.addCleanup(client.close)
        for _ in range(20):
            status, headers, body = client.get('/')
            self.assertEqual((status, body), (200, b'Hello, world!'))
            self.assertNotIn('connection', headers)

    def test_http10_closes_by_default(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'GET / HTTP/1.0\r\n\r\n')
        status, headers, body = client.read_response()
        self.assertEqual((status, body), (200, b'Hello, world!'))
        self.assertTrue(client.closed_by_server())

    def test_http10_keepalive(self):
        client = Client()
        self.addCleanup(client.close)
        for _ in range(3):
            client.send(b'GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n')
            status, headers, body = client.read_response()
            self.assertEqual((status, body), (200, b'Hello, world!'))
            self.assertEqual(headers['connection'], ['keep-alive'])

    def test_connection_close(self):
        client = Client()
        self.addCleanup(client.close)
        status, headers, body = client.get('/', 'Connection: close\r\n')
        self.assertEqual(body, b'Hello, world!')
        self.assertEqual(headers['connection'], ['close'])
        self.assertTrue(client.closed_by_server())

    def test_pipelining(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(
            b'GET / HTTP/1.1\r\nHost: test\r\n\r\n'
            b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 9\r\n\r\npipelined'
            b'GET /stream?n=2&size=2 HTTP/1.1\r\nHost: test\r\n\r\n'
            b'GET /sleep?delay=0.1 HTTP/1.1\r\nHost: test\r\n\r\n'
            b'GET / HTTP/1.1\r\nHost: test\r\n\r\n'
        )
        self.assertEqual(client.read_response()[2], b'Hello, world!')
        self.assertEqual(client.read_response()[2], b'pipelined')
        self.assertEqual(client.read_response()[2], b'aabb')
        self.assertEqual(client.read_response()[2], b'slept')
        self.assertEqual(client.read_response()[2], b'Hello, world!')

    def test_head(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'HEAD / HTTP/1.1\r\nHost: test\r\n\r\n')
        status, headers, _ = client.read_response(head_only=True)
        self.assertEqual(status, 200)
        self.assertEqual(headers['content-length'], ['13'])
        # no body followed: the next response starts right here
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_no_content(self):
        client = Client()
        self.addCleanup(client.close)
        status, headers, _ = client.get('/nocontent')
        self.assertEqual(status, 204)
        self.assertNotIn('content-length', headers)
        self.assertNotIn('transfer-encoding', headers)
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_not_found(self):
        self.assertEqual(get('/nothing')[0], 404)

    def test_big_response(self):
        size = 20 * 1024 * 1024
        status, headers, body = get('/big?size=%d' % size)
        self.assertEqual(len(body), size)
        self.assertEqual(body.count(b'x'), size)

    def test_big_stream_to_a_slow_reader(self):
        client = Client(timeout=30)
        self.addCleanup(client.close)
        client.send(b'GET /stream?n=400&size=65536 HTTP/1.1\r\nHost: test\r\n\r\n')
        # let the server run into a full socket before reading
        time.sleep(0.5)
        status, _, body = client.read_response()
        self.assertEqual(len(body), 400 * 65536)
        self.assertEqual(body[:65536], b'a' * 65536)
        self.assertEqual(body[-65536:], bytes([97 + 399 % 26]) * 65536)

    def test_bytes_like_objects(self):
        status, headers, body = get('/bytearray')
        self.assertEqual(headers['x-kind'], ['views'])
        self.assertEqual(body, b'from a memoryview')

    def test_exception_before_the_response(self):
        client = Client()
        self.addCleanup(client.close)
        status, headers, body = client.get('/raise')
        self.assertEqual(status, 500)
        self.assertEqual(body, b'Internal Server Error')
        self.assertTrue(client.closed_by_server())

    def test_exception_in_the_response(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'GET /raise-late HTTP/1.1\r\nHost: test\r\n\r\n')
        version, status, headers = client.read_head()
        self.assertEqual(status, 200)
        # the body is cut short: the connection is closed, not reused
        with self.assertRaises(EOFError):
            client._exactly(100)

    def test_no_response(self):
        status, _, body = get('/noresponse')
        self.assertEqual(status, 500)

    def test_start_twice(self):
        _, _, body = get('/twice')
        self.assertTrue(body.startswith(b'error:'), body)

    def test_disconnect_is_reported(self):
        client = Client()
        client.send(b'GET /wait-disconnect HTTP/1.1\r\nHost: test\r\n\r\n')
        client.read_head()
        client.close()
        time.sleep(0.3)
        self.assertIn('disconnect seen', json.loads(get('/events')[2]))

    def test_background_work_does_not_hold_the_connection(self):
        client = Client()
        self.addCleanup(client.close)
        started = time.time()
        self.assertEqual(client.get('/background?delay=0.6')[2], b'answered')
        self.assertEqual(client.get('/')[2], b'Hello, world!')
        self.assertLess(time.time() - started, 0.4)
        time.sleep(0.8)
        self.assertIn('background done, receive gave http.disconnect', json.loads(get('/events')[2]))

    def test_application_io_runs_on_the_serving_loop(self):
        view = json.loads(get('/loop')[2])
        self.assertEqual(view['fetched'], 'Hello, world!')
        self.assertEqual(view['in_thread'], 6)
        wanted = os.environ.get('ASGI_TEST_LOOP')
        if wanted == 'uvloop':
            self.assertTrue(view['loop'].startswith('uvloop'), view['loop'])
        elif wanted == 'asyncio':
            self.assertTrue(view['loop'].startswith('asyncio'), view['loop'])

    def test_requests_run_concurrently(self):
        results = []

        def one():
            results.append(get('/sleep?delay=0.5')[2])

        threads = [threading.Thread(target=one) for _ in range(40)]
        started = time.time()
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(results, [b'slept'] * 40)
        self.assertLess(time.time() - started, 1.5)

    def test_large_request_head(self):
        status, _, body = get('/scope', 'X-Big: %s\r\n' % ('v' * 6000))
        self.assertEqual(status, 200)
        self.assertIn(['x-big', 'v' * 6000], json.loads(body)['headers'])

    def test_head_arriving_slowly(self):
        client = Client()
        self.addCleanup(client.close)
        for piece in (b'GET / HT', b'TP/1.1\r\nHo', b'st: test\r\n', b'\r\n'):
            client.send(piece)
            time.sleep(0.05)
        self.assertEqual(client.read_response()[2], b'Hello, world!')


class WebSocketTestCase(unittest.TestCase):
    server = None

    def ws(self, path='/ws/echo', **kwargs):
        ws = WebSocket(path, **kwargs)
        self.addCleanup(ws.close)
        return ws

    def events(self):
        return json.loads(get('/events')[2])

    def wait_event(self, event, timeout=3):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if event in self.events():
                return
            time.sleep(0.05)
        self.fail('%r not in %r' % (event, self.events()))


def raw_exchange(data, timeout=3):
    """Send raw bytes on a new connection: the status of the answer (None if there is none) and whether the server closed."""
    client = Client(timeout=timeout)
    try:
        client.send(data)
        try:
            _, status, headers = client.read_head()
        except (EOFError, ConnectionError):
            return None, True
        return status, client.closed_by_server()
    finally:
        client.close()


class RequestParsingTest(unittest.TestCase):
    """HTTP sockets parse requests with llhttp, and refuse what RFC 9110/9112 does not allow."""

    @classmethod
    def setUpClass(cls):
        cls.server = Server('--buffer-size', '8192')

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def tearDown(self):
        status, _, body = get('/')
        self.assertEqual((status, body), (200, b'Hello, world!'))

    REFUSED = [
        # request smuggling: the body's framing must be unambiguous
        ('CL and TE', b'POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n', 400),
        ('two CL', b'POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello!', 400),
        ('same CL twice', b'POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nhello', 400),
        ('CL list', b'POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5, 5\r\n\r\nhello', 400),
        ('CL -1', b'POST / HTTP/1.1\r\nHost: a\r\nContent-Length: -1\r\n\r\n', 400),
        ('CL +5', b'POST / HTTP/1.1\r\nHost: a\r\nContent-Length: +5\r\n\r\nhello', 400),
        ('CL hex', b'POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 0x5\r\n\r\nhello', 400),
        ('TE identity', b'POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: identity\r\n\r\n', 400),
        ('TE chunked twice', b'POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked, chunked\r\n\r\n0\r\n\r\n', 400),
        ('TE empty', b'POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: \r\n\r\n', 400),
        ('TE unknown coding', b'POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n', 501),
        ('TE in HTTP/1.0', b'POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n', 400),
        ('chunk size with SP', b'POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n 5\r\nhello\r\n0\r\n\r\n', 400),
        # field syntax
        ('obs-fold', b'GET / HTTP/1.1\r\nHost: a\r\nX-A: b\r\n c\r\n\r\n', 400),
        ('SP before colon', b'GET / HTTP/1.1\r\nHost : a\r\n\r\n', 400),
        ('NUL in a value', b'GET / HTTP/1.1\r\nHost: a\r\nX-A: b\x00c\r\n\r\n', 400),
        ('CR in a value', b'GET / HTTP/1.1\r\nHost: a\r\nX-A: b\rc\r\n\r\n', 400),
        ('bare LF', b'GET / HTTP/1.1\nHost: a\n\n', 400),
        ('SP before the first header', b'GET / HTTP/1.1\r\n Host: a\r\n\r\n', 400),
        # the request line
        ('unknown method', b'FOO / HTTP/1.1\r\nHost: a\r\n\r\n', 400),
        ('HTTP/2.0', b'GET / HTTP/2.0\r\nHost: a\r\n\r\n', 505),
        ('HTTP/1.2', b'GET / HTTP/1.2\r\nHost: a\r\n\r\n', 505),
        ('HTTP/2 preface', b'PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n', 505),
        ('CONNECT', b'CONNECT a:443 HTTP/1.1\r\nHost: a:443\r\n\r\n', 501),
        ('* without OPTIONS', b'GET * HTTP/1.1\r\nHost: a\r\n\r\n', 400),
        # Host
        ('no Host', b'GET / HTTP/1.1\r\n\r\n', 400),
        ('two Hosts', b'GET / HTTP/1.1\r\nHost: a\r\nHost: a\r\n\r\n', 400),
        ('Host with a path', b'GET / HTTP/1.1\r\nHost: a/b\r\n\r\n', 400),
        ('Host with userinfo', b'GET / HTTP/1.1\r\nHost: u@a\r\n\r\n', 400),
        # sizes
        ('too many headers', b'GET / HTTP/1.1\r\nHost: a\r\n' + b''.join(b'X-H%d: v\r\n' % i for i in range(200)) + b'\r\n', 431),
        ('head too large', b'GET / HTTP/1.1\r\nHost: a\r\nX-Big: ' + b'v' * 9000 + b'\r\n\r\n', 431),
    ]

    def test_refused(self):
        for name, request, expected in self.REFUSED:
            with self.subTest(name):
                self.assertEqual(raw_exchange(request), (expected, True))

    def test_refused_requests_are_logged(self):
        raw_exchange(b'POST /smuggle HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n')
        line = wait_log(self.server, 'POST /smuggle')[-1]
        self.assertIn('(HTTP/1.1 400)', line)
        self.assertIn('127.0.0.1', line)

    def test_accepted(self):
        for name, request in [
            ('TE Chunked (case)', b'POST /echo HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: Chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n'),
            ('HTTP/1.0 without Host', b'GET / HTTP/1.0\r\n\r\n'),
            ('empty Host', b'GET / HTTP/1.1\r\nHost:\r\n\r\n'),
            ('Host with a port', b'GET / HTTP/1.1\r\nHost: a:8080\r\n\r\n'),
            ('IPv6 Host', b'GET / HTTP/1.1\r\nHost: [::1]:8080\r\n\r\n'),
            ('non-ASCII value', b'GET / HTTP/1.1\r\nHost: a\r\nX-Name: caf\xc3\xa9\r\n\r\n'),
            ('chunk extension and trailer', b'POST /echo HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n2;x=y\r\nok\r\n0\r\nX-T: 1\r\n\r\n'),
        ]:
            with self.subTest(name):
                status, closed = raw_exchange(request)
                self.assertEqual(status, 200)

    def test_options_asterisk(self):
        status, _ = raw_exchange(b'OPTIONS * HTTP/1.1\r\nHost: a\r\n\r\n')
        self.assertNotIn(status, (None, 400))

    def test_absolute_form(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'GET http://test/scope?a=1 HTTP/1.1\r\nHost: test\r\n\r\n')
        status, _, body = client.read_response()
        scope = json.loads(body)
        self.assertEqual((scope['path'], scope['raw_path'], scope['query_string']), ('/scope', '/scope', 'a=1'))

    def test_headers_as_sent(self):
        # the names as they came (lowercased), repeated headers apart, - and _ not mixed up
        client = Client()
        self.addCleanup(client.close)
        status, _, body = client.get('/scope', 'X-Rep: 1\r\nX-Rep: 2\r\nX_Under: u\r\nX-Under: d\r\nX-Trail: v  \r\n')
        headers = json.loads(body)['headers']
        self.assertEqual([h for h in headers if h[0].startswith('x')], [['x-rep', '1'], ['x-rep', '2'], ['x_under', 'u'], ['x-under', 'd'], ['x-trail', 'v']])

    def test_body_split_everywhere(self):
        # a chunked body (extension, trailer) one byte per write, then a pipelined request
        client = Client()
        self.addCleanup(client.close)
        data = b'POST /echo HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n5;e=1\r\nhello\r\n6\r\n world\r\n0\r\nX-T: 1\r\n\r\nGET / HTTP/1.1\r\nHost: a\r\n\r\n'
        for i in range(len(data)):
            client.send(data[i : i + 1])
        self.assertEqual(client.read_response()[:3:2], (200, b'hello world'))
        self.assertEqual(client.read_response()[2], b'Hello, world!')

    def test_pipelined_bodies(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(
            b'POST /echo HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n\r\nabc'
            b'POST /echo HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nde\r\n0\r\n\r\n'
            b'GET / HTTP/1.1\r\nHost: a\r\n\r\n'
        )
        self.assertEqual(client.read_response()[2], b'abc')
        self.assertEqual(client.read_response()[2], b'de')
        self.assertEqual(client.read_response()[2], b'Hello, world!')


class ProxyProtocolTest(unittest.TestCase):
    """--enable-proxy-protocol: a PROXY v1 line before the first request of a connection."""

    @classmethod
    def setUpClass(cls):
        cls.server = Server('--enable-proxy-protocol', '--log-format', 'PP %(addr) %(uri)')

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def test_proxy_line(self):
        client = Client()
        self.addCleanup(client.close)
        client.send(b'PROXY TCP4 203.0.113.9 10.0.0.1 5555 8080\r\nGET /scope HTTP/1.1\r\nHost: a\r\n\r\n')
        scope = json.loads(client.read_response()[2])
        self.assertEqual(scope['client'], ['203.0.113.9', 5555])
        # it stands for the whole connection
        scope = json.loads(client.get('/scope')[2])
        self.assertEqual(scope['client'], ['203.0.113.9', 5555])
        self.assertTrue(wait_log(self.server, 'PP 203.0.113.9 /scope'))

    def test_without_proxy_line(self):
        status, _, body = get('/')
        self.assertEqual((status, body), (200, b'Hello, world!'))


class AsgiWebSocketTest(WebSocketTestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = Server()

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def tearDown(self):
        # HTTP and new WebSocket connections are still served
        self.assertEqual(get('/')[2], b'Hello, world!')

    def test_handshake(self):
        ws = self.ws()
        self.assertEqual(ws.status, 101)
        self.assertEqual(ws.headers['upgrade'][0].lower(), 'websocket')
        self.assertEqual(ws.headers['connection'][0].lower(), 'upgrade')
        self.assertEqual(ws.headers['sec-websocket-accept'], [accept_key(ws.key)])
        self.assertEqual(ws.headers['x-accepted'], ['yes'])
        self.assertNotIn('sec-websocket-protocol', ws.headers)
        self.assertNotIn('sec-websocket-origin', ws.headers)

    def test_one_subprotocol_is_selected(self):
        ws = self.ws('/ws/subprotocol', headers='Sec-WebSocket-Protocol: chat, realtime\r\n')
        self.assertEqual(ws.headers['sec-websocket-protocol'], ['realtime'])

    def test_scope(self):
        ws = self.ws('/ws/scope?a=1', headers='Sec-WebSocket-Protocol: chat, realtime\r\nX-Custom: yes\r\n')
        opcode, payload = ws.recv_frame()
        scope = json.loads(payload)
        self.assertEqual(opcode, 1)
        self.assertEqual(scope['type'], 'websocket')
        self.assertEqual(scope['scheme'], 'ws')
        self.assertEqual(scope['path'], '/ws/scope')
        self.assertEqual(scope['query_string'], 'a=1')
        self.assertEqual(scope['http_version'], '1.1')
        self.assertEqual(scope['subprotocols'], ['chat', 'realtime'])
        self.assertEqual(scope['extensions'], ['uasgi', 'websocket.http.response'])
        self.assertTrue(0 <= scope['start_age'] < 1, scope['start_age'])
        self.assertIn(['x-custom', 'yes'], scope['headers'])
        self.assertEqual(scope['state'], {'started': 'yes'})
        self.assertEqual(ws.recv_close(), (1000, ''))

    def test_echo_text_and_binary(self):
        ws = self.ws()
        for payload in ('hello', '', 'caf\u00e9 \u65e5\u672c\u8a9e \U0001f600'):
            ws.text(payload)
            self.assertEqual(ws.recv_frame(), (1, payload.encode()))
        for payload in (b'\x00\x01\xff', b''):
            ws.binary(payload)
            self.assertEqual(ws.recv_frame(), (2, payload))

    def test_echo_sizes(self):
        ws = self.ws()
        for size in (125, 126, 127, 65535, 65536, 300000):
            payload = os.urandom(size)
            ws.binary(payload)
            opcode, echoed = ws.recv_frame()
            self.assertEqual((opcode, len(echoed)), (2, size))
            self.assertEqual(echoed, payload)

    def test_fragments_are_put_together_around_a_ping(self):
        ws = self.ws()
        ws.frame(1, 'Hel', fin=False)
        ws.frame(9, b'probe')
        ws.frame(0, 'lo ', fin=False)
        ws.frame(0, 'world')
        # the pong repeats the payload of the ping
        self.assertEqual(ws.recv_frame(), (10, b'probe'))
        self.assertEqual(ws.recv_frame(), (1, b'Hello world'))

    def test_frames_in_tiny_pieces(self):
        ws = self.ws()
        data = ws.build(1, 'split everywhere') + ws.build(2, os.urandom(200))
        for i in range(0, 40):
            ws.send(data[i : i + 1])
            time.sleep(0.002)
        ws.send(data[40:])
        self.assertEqual(ws.recv_frame(), (1, b'split everywhere'))
        self.assertEqual(ws.recv_frame()[0], 2)

    def test_frames_sent_with_the_handshake(self):
        ws = self.ws(extra=WebSocket.build(1, 'early'))
        self.assertEqual(ws.status, 101)
        self.assertEqual(ws.recv_frame(), (1, b'early'))

    def test_invalid_utf8_is_refused(self):
        ws = self.ws()
        ws.frame(1, b'\xff\xfe not text')
        self.assertEqual(ws.recv_close()[0], 1007)
        self.assertTrue(ws.closed_by_server())

    def test_protocol_violations_are_refused(self):
        cases = {
            'unmasked frame': lambda ws: ws.frame(1, 'hello', mask=False),
            'reserved bit': lambda ws: ws.frame(1, 'hello', rsv=0x40),
            'unknown opcode': lambda ws: ws.frame(3, 'hello'),
            'continuation of nothing': lambda ws: ws.frame(0, 'hello'),
            'fragmented ping': lambda ws: ws.frame(9, 'hello', fin=False),
            'oversized ping': lambda ws: ws.frame(9, b'x' * 126),
            'message inside a message': lambda ws: (ws.frame(1, 'a', fin=False), ws.frame(1, 'b')),
            'close with one byte': lambda ws: ws.frame(8, b'x'),
            'close with a reserved status': lambda ws: ws.frame(8, struct.pack('!H', 1005)),
        }
        for name, violate in cases.items():
            with self.subTest(name):
                ws = self.ws()
                violate(ws)
                self.assertEqual(ws.recv_close()[0], 1002)
                self.assertTrue(ws.closed_by_server())

    def test_client_close(self):
        ws = self.ws()
        ws.text('one')
        self.assertEqual(ws.recv_frame(), (1, b'one'))
        ws.close_frame(4000, 'done here')
        # the status comes back, then the server closes the connection
        self.assertEqual(ws.recv_close(), (4000, ''))
        self.assertTrue(ws.closed_by_server())
        self.wait_event('ws disconnect 4000 done here')
        self.wait_event('ws send after disconnect raised OSError')

    def test_client_close_without_status(self):
        ws = self.ws()
        ws.frame(8)
        self.assertEqual(ws.recv_close(), (None, ''))
        self.wait_event('ws disconnect 1005 None')

    def test_messages_before_a_close_are_delivered(self):
        ws = self.ws('/ws/record')
        ws.send(ws.build(1, 'a') + ws.build(1, 'b') + ws.build(1, 'c') + ws.build(8, struct.pack('!H', 1000)))
        # the close is answered at once, and the application still reads everything that came before it
        self.assertEqual(ws.recv_close(), (1000, ''))
        self.wait_event('recorded a,b,c then 1000')

    def test_connection_lost(self):
        ws = self.ws()
        ws.text('still here')
        ws.recv_frame()
        ws.close()
        self.wait_event('ws disconnect 1006 None')

    def test_server_close(self):
        ws = self.ws('/ws/close?code=4001&reason=bye')
        self.assertEqual(ws.recv_frame(), (1, b'bye soon'))
        self.assertEqual(ws.recv_close(), (4001, 'bye'))
        ws.close_frame(4001)
        self.assertTrue(ws.closed_by_server())
        # the application got the end of the connection right after closing it
        self.wait_event('close: then websocket.disconnect 4001 bye')
        self.wait_event('close: late send raised RuntimeError')

    def test_handshake_denied_with_an_http_response(self):
        ws = self.ws('/ws/deny')
        self.assertEqual(ws.status, 401)
        self.assertEqual(ws.headers['content-type'], ['application/json'])
        self.assertEqual(ws._exactly(int(ws.headers['content-length'][0])), b'{"error": "denied"}')

    def test_handshake_refused_by_closing(self):
        ws = self.ws('/ws/reject')
        self.assertEqual(ws.status, 403)
        self.wait_event('reject: then websocket.disconnect 1006')

    def test_handshake_not_answered(self):
        self.assertEqual(self.ws('/ws/noanswer').status, 500)
        self.assertEqual(self.ws('/ws/raise-early').status, 500)

    def test_unsupported_version(self):
        ws = self.ws(version='8')
        self.assertEqual(ws.status, 426)
        self.assertEqual(ws.headers['sec-websocket-version'], ['13'])

    def test_application_error_closes_with_1011(self):
        ws = self.ws('/ws/raise')
        self.assertEqual(ws.status, 101)
        self.assertEqual(ws.recv_close()[0], 1011)

    def test_application_return_closes_with_1000(self):
        ws = self.ws('/ws/return')
        self.assertEqual(ws.recv_close()[0], 1000)

    def test_push_to_a_slow_reader(self):
        ws = self.ws('/ws/push?n=300&size=65536', timeout=30)
        # let the server run into a full socket
        time.sleep(0.5)
        for i in range(300):
            opcode, payload = ws.recv_frame()
            self.assertEqual((opcode, len(payload), payload[:1]), (2, 65536, bytes([i % 256])))
        self.assertEqual(ws.recv_close(), (1000, ''))

    def test_message_before_a_wait_is_not_held(self):
        ws = self.ws('/ws/push-wait?delay=1')
        started = time.time()
        self.assertEqual(ws.recv_frame(), (1, b'first'))
        self.assertLess(time.time() - started, 0.5)
        self.assertEqual(ws.recv_frame(), (1, b'second'))
        self.assertEqual(ws.recv_close()[0], 1000)

    def test_burst_keeps_the_order(self):
        # small messages wait in a batch, a big one is written at once: the order must hold
        ws = self.ws('/ws/burst')
        for tag in ('x', 'y', 'z'):
            ws.text(tag)
        for tag in ('x', 'y', 'z'):
            expected = [(1, ('%s-a%d' % (tag, i)).encode()) for i in range(10)]
            expected.append((2, tag.encode() * 10000))
            expected += [(1, ('%s-b%d' % (tag, i)).encode()) for i in range(10)]
            self.assertEqual([ws.recv_frame() for _ in range(21)], expected)
        ws.close_frame()
        self.assertEqual(ws.recv_close()[0], 1000)

    def test_slow_application_gets_every_message(self):
        ws = self.ws('/ws/count?delay=0.5', timeout=30)
        chunk = os.urandom(65536)
        frame = ws.build(2, chunk)
        for _ in range(100):
            ws.send(frame)
        ws.text('done')
        opcode, payload = ws.recv_frame()
        self.assertEqual(json.loads(payload), {'messages': 100, 'bytes': 100 * 65536})

    def test_many_connections_at_once(self):
        sockets = [self.ws() for _ in range(50)]
        for i, ws in enumerate(sockets):
            ws.text('client %d' % i)
        for i, ws in enumerate(sockets):
            self.assertEqual(ws.recv_frame(), (1, b'client %d' % i))


class LegacyWebSocketTest(WebSocketTestCase):
    """The blocking API (uwsgi.websocket_recv() and friends) on top of the same codec."""

    @classmethod
    def setUpClass(cls):
        cls.server = Server('--threads', '4', app=('--wsgi-file', 'legacy_ws.py'))

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def test_handshake(self):
        ws = self.ws('/ws', headers='Sec-WebSocket-Protocol: chat, realtime\r\n')
        self.assertEqual(ws.status, 101)
        self.assertEqual(ws.headers['sec-websocket-accept'], [accept_key(ws.key)])
        # one subprotocol is selected, and the header of the old drafts is gone
        self.assertEqual(ws.headers['sec-websocket-protocol'], ['chat'])
        self.assertNotIn('sec-websocket-origin', ws.headers)

    def test_echo(self):
        ws = self.ws('/ws')
        for size in (0, 5, 126, 70000):
            payload = os.urandom(size)
            ws.binary(payload)
            self.assertEqual(ws.recv_frame(), (2, payload))

    def test_fragments_of_two_connections_do_not_mix(self):
        one, two = self.ws('/ws'), self.ws('/ws')
        one.frame(2, b'one-', fin=False)
        two.frame(2, b'two-', fin=False)
        time.sleep(0.1)
        one.frame(9, b'probe')
        one.frame(0, b'first', fin=False)
        two.frame(0, b'second')
        one.frame(0, b'!')
        # the whole message and nothing else, for each of them
        self.assertEqual(two.recv_frame(), (2, b'two-second'))
        self.assertEqual(one.recv_frame(), (10, b'probe'))
        self.assertEqual(one.recv_frame(), (2, b'one-first!'))

    def test_close_status_comes_back(self):
        ws = self.ws('/ws')
        ws.close_frame(4000)
        self.assertEqual(ws.recv_close(), (4000, ''))

    def test_message_size_is_limited_as_a_whole(self):
        ws = self.ws('/ws')
        # the default limit is 1024 KB: 3 frames under it, more than it together
        chunk = b'x' * (400 * 1024)
        ws.frame(2, chunk, fin=False)
        ws.frame(0, chunk, fin=False)
        ws.frame(0, chunk)
        self.assertEqual(ws.recv_close()[0], 1009)


class UnixClient(Client):
    def __init__(self, path, timeout=10):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(path)
        self.buf = b''


def uwsgi_scope(port, *extra_vars):
    """The scope of a request sent to a uwsgi-protocol socket, as nginx's uwsgi_pass sends it."""
    client = Client()
    client.sock.close()
    client.sock = socket.create_connection(('127.0.0.1', port), timeout=10)
    try:
        client.send(uwsgi_packet(
            ('REQUEST_METHOD', 'GET'), ('REQUEST_URI', '/scope'), ('PATH_INFO', '/scope'), ('QUERY_STRING', ''),
            ('SERVER_PROTOCOL', 'HTTP/1.1'), ('HTTP_HOST', 'test'), *extra_vars,
        ))  # fmt: skip
        return json.loads(client.read_response()[2])
    finally:
        client.close()


def forwarded_scope(xff=None, xfp=None, ws=False, client=None):
    """The scope of a request with forwarded headers; with ws, of a websocket handshake."""
    headers = ''.join('X-Forwarded-For: %s\r\n' % v for v in ([xff] if isinstance(xff, str) else xff or ()))
    if xfp is not None:
        headers += 'X-Forwarded-Proto: %s\r\n' % xfp
    if ws:
        socket_ = WebSocket('/ws/scope', headers=headers)
        try:
            return json.loads(socket_.recv_frame()[1]), socket_.sock.getsockname()
        finally:
            socket_.close()
    client = client or Client()
    try:
        _, _, body = client.get('/scope', headers)
        return json.loads(body), client.sock.getsockname()
    finally:
        client.close()


# the same values go through the engine and through uvicorn's middleware
XFF_CASES = [
    '203.0.113.7',
    '203.0.113.7:4567',
    '198.51.100.1, 203.0.113.7, 127.0.0.1',
    '198.51.100.1,203.0.113.7',
    '127.0.0.1, ::1',
    '[2001:db8::1]:8080',
    '[2001:db8::1]',
    '[2001:db8::1]x',
    '2001:db8::1',
    '::1, 2001:db8::5',
    '',
    ' , ',
    '203.0.113.7:abc',
    '10.0.0.1:1:2',
    'unknown, 127.0.0.1',
    ['198.51.100.1', '203.0.113.7, 127.0.0.1'],
]


def uvicorn_client(xff, peer):
    """What uvicorn's ProxyHeadersMiddleware makes of X-Forwarded-For, trusting its default proxies."""
    import asyncio

    from uvicorn.middleware.proxy_headers import ProxyHeadersMiddleware

    seen = {}

    async def app(scope, receive, send):
        seen.update(scope)

    values = [xff] if isinstance(xff, str) else xff
    scope = {'type': 'http', 'client': peer, 'scheme': 'http', 'headers': [(b'x-forwarded-for', v.encode()) for v in values]}
    asyncio.run(ProxyHeadersMiddleware(app, trusted_hosts='127.0.0.1,::1')(scope, None, None))
    return list(seen['client'])


class ProxyHeadersTest(unittest.TestCase):
    def server(self, *args, env=None):
        server = Server(*args, env=env)
        self.addCleanup(server.stop)
        return server

    def test_default_trusts_loopback_like_uvicorn(self):
        self.server()
        try:
            import uvicorn  # noqa: F401
        except ImportError:
            self.skipTest('uvicorn is not installed')
        for xff in XFF_CASES:
            with self.subTest(xff=xff):
                scope, peer = forwarded_scope(xff)
                self.assertEqual(scope['client'], uvicorn_client(xff, peer))

    def test_forwarded_proto(self):
        self.server()
        for value, scheme in (('https', 'https'), (' https ', 'https'), ('http', 'http'), ('wss', 'wss'), ('ftp', 'http'), ('http, https', 'https')):
            with self.subTest(value=value):
                self.assertEqual(forwarded_scope(xfp=value)[0]['scheme'], scheme)
        # a websocket follows it with its own schemes
        self.assertEqual(forwarded_scope(xfp='https', ws=True)[0]['scheme'], 'wss')
        self.assertEqual(forwarded_scope(xfp='http', ws=True)[0]['scheme'], 'ws')
        scope, _ = forwarded_scope(xff='203.0.113.7', ws=True)
        self.assertEqual(scope['type'], 'websocket')

    def test_websocket_client(self):
        self.server()
        self.assertEqual(forwarded_websocket_client('203.0.113.7:99'), ['203.0.113.7', 99])

    def test_untrusted_proxy_is_ignored(self):
        for args, env in ((('--asgi-forwarded-allow-ips', '10.0.0.1'), None), (('--asgi-no-proxy-headers',), None), ((), {'FORWARDED_ALLOW_IPS': '10.0.0.1'})):
            with self.subTest(args=args, env=env):
                server = Server(*args, env=env)
                try:
                    scope, peer = forwarded_scope('203.0.113.7', xfp='https')
                    self.assertEqual(scope['client'], list(peer))
                    self.assertEqual(scope['scheme'], 'http')
                finally:
                    server.stop()

    def test_networks_and_option_over_environment(self):
        self.server('--asgi-forwarded-allow-ips', '127.0.0.0/8, 10.0.0.0/8', env={'FORWARDED_ALLOW_IPS': '10.0.0.1'})
        self.assertEqual(forwarded_scope('203.0.113.9, 10.1.2.3, 127.0.0.5')[0]['client'], ['203.0.113.9', 0])

    def test_trust_everyone(self):
        self.server('--asgi-forwarded-allow-ips', '*')
        # the left-most entry, whatever the others are
        self.assertEqual(forwarded_scope('198.51.100.1, 203.0.113.7')[0]['client'], ['198.51.100.1', 0])

    def test_unix_socket_clients(self):
        path = tempfile.mktemp(prefix='uwsgi-asgi-', suffix='.sock')
        self.server('--http-socket', path)
        scope, _ = forwarded_scope('203.0.113.7', xfp='https', client=UnixClient(path))
        self.assertEqual((scope['client'], scope['scheme']), (['203.0.113.7', 0], 'https'))

    def test_unix_socket_clients_not_trusted(self):
        path = tempfile.mktemp(prefix='uwsgi-asgi-', suffix='.sock')
        self.server('--http-socket', path, '--asgi-forwarded-allow-ips', '127.0.0.1')
        scope, _ = forwarded_scope('203.0.113.7', client=UnixClient(path))
        self.assertIsNone(scope['client'])

    def test_untrusted_clients_cannot_set_the_scheme(self):
        # uWSGI copies these headers into the request for WSGI whoever sends them
        self.server('--asgi-forwarded-allow-ips', '10.0.0.1')
        scope, _ = forwarded_scope(xfp='https')
        self.assertEqual(scope['scheme'], 'http')
        client = Client()
        self.addCleanup(client.close)
        _, _, body = client.get('/scope', 'X-Forwarded-SSL: on\r\nX-Forwarded-Proto: https\r\n')
        self.assertEqual(json.loads(body)['scheme'], 'http')

    def test_uwsgi_socket(self):
        uwsgi_port = PORT + 1
        self.server('--socket', '127.0.0.1:%d' % uwsgi_port)
        # the scheme comes from the front end's variables
        self.assertEqual(uwsgi_scope(uwsgi_port, ('REQUEST_SCHEME', 'https'))['scheme'], 'https')
        self.assertEqual(uwsgi_scope(uwsgi_port, ('HTTPS', 'on'))['scheme'], 'https')
        self.assertEqual(uwsgi_scope(uwsgi_port, ('HTTPS', 'off'))['scheme'], 'http')
        self.assertEqual(uwsgi_scope(uwsgi_port, ('REMOTE_ADDR', '203.0.113.50'), ('HTTP_X_FORWARDED_PROTO', 'https'))['scheme'], 'http')
        # REMOTE_ADDR is the address the front end saw: trusted when it is a proxy
        scope = uwsgi_scope(uwsgi_port, ('REMOTE_ADDR', '127.0.0.1'), ('REMOTE_PORT', '5000'),
                            ('HTTP_X_FORWARDED_FOR', '198.51.100.1'), ('HTTP_X_FORWARDED_FOR', '203.0.113.7'))  # fmt: skip
        self.assertEqual(scope['client'], ['203.0.113.7', 0])
        scope = uwsgi_scope(uwsgi_port, ('REMOTE_ADDR', '203.0.113.50'), ('REMOTE_PORT', '5000'), ('HTTP_X_FORWARDED_FOR', '198.51.100.1'))
        self.assertEqual(scope['client'], ['203.0.113.50', 5000])


def forwarded_websocket_client(xff):
    ws = WebSocket('/ws/scope', headers='X-Forwarded-For: %s\r\n' % xff)
    try:
        payload = json.loads(ws.recv_frame()[1])
    finally:
        ws.close()
    return payload['client']


LOG_FORMAT = 'WSLOG %(uri) %(status) %(ws_event) %(ws_code) %(ws_in)/%(ws_in_bytes) %(ws_out)/%(ws_out_bytes) %(ws_protocol)'


def wait_log(server, needle, timeout=3):
    """The log lines of server that contain needle, once there is one."""
    deadline = time.time() + timeout
    while True:
        lines = [line for line in server.output().splitlines() if needle in line]
        if lines or time.time() > deadline:
            return lines
        time.sleep(0.05)


class WebSocketLogTest(WebSocketTestCase):
    """A websocket is logged when it opens and when it closes, with log variables."""

    @classmethod
    def setUpClass(cls):
        cls.server = Server('--log-format', LOG_FORMAT)

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def log(self, uri, event=None):
        lines = wait_log(self.server, 'WSLOG %s ' % uri)
        return [line.split(' ', 1)[1] for line in lines if event is None or ' %s ' % event in line]

    def test_open_is_logged_at_accept(self):
        ws = self.ws('/ws/echo?t=open')
        self.assertEqual(self.log('/ws/echo?t=open'), ['/ws/echo?t=open 101 open - -/- -/- -'])
        ws.close_frame(1000)
        ws.recv_close()

    def test_close_counts_messages_and_bytes(self):
        ws = self.ws('/ws/echo?t=counts')
        for text in ('ab', 'cde'):
            ws.text(text)
            self.assertEqual(ws.recv_frame(), (1, text.encode()))
        ws.close_frame(4001, 'bye')
        ws.recv_close()
        self.assertEqual(self.log('/ws/echo?t=counts', 'close'), ['/ws/echo?t=counts 101 close 4001 2/5 2/5 -'])

    def test_close_code_of_the_application(self):
        ws = self.ws('/ws/close?code=4000')
        self.assertEqual(ws.recv_frame(), (1, b'bye soon'))
        self.assertEqual(ws.recv_close()[0], 4000)
        ws.close_frame(4000)
        self.assertEqual(self.log('/ws/close?code=4000', 'close'), ['/ws/close?code=4000 101 close 4000 0/0 1/8 -'])

    def test_lost_connection_is_1006(self):
        ws = self.ws('/ws/echo?t=lost')
        ws.text('x')
        ws.recv_frame()
        ws.close()
        self.assertEqual(self.log('/ws/echo?t=lost', 'close'), ['/ws/echo?t=lost 101 close 1006 1/1 1/1 -'])

    def test_subprotocol(self):
        ws = self.ws('/ws/subprotocol?t=proto', headers='Sec-WebSocket-Protocol: chat, realtime\r\n')
        ws.close_frame(1000)
        ws.recv_close()
        lines = self.log('/ws/subprotocol?t=proto', 'close')
        self.assertEqual(lines, ['/ws/subprotocol?t=proto 101 close 1000 0/0 0/0 realtime'])
        self.assertEqual(self.log('/ws/subprotocol?t=proto', 'open'), ['/ws/subprotocol?t=proto 101 open - -/- -/- realtime'])

    def test_refused_handshake_is_an_http_request(self):
        ws = WebSocket('/ws/deny')
        self.addCleanup(ws.close)
        self.assertEqual(ws.status, 401)
        self.assertEqual(self.log('/ws/deny'), ['/ws/deny 401 - - -/- -/- -'])


class LogVarTest(WebSocketTestCase):
    """uwsgi.set_logvar() and uwsgi.get_logvar() act on the request of the task that calls them."""

    @classmethod
    def setUpClass(cls):
        cls.server = Server('--log-format', 'LV %(uri) rid=%(request_id) sid=%(session_id) ev=%(ws_event)')

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def lines(self, needle):
        return [line[3:] for line in wait_log(self.server, 'LV ' + needle)]

    def test_concurrent_requests_keep_their_own(self):
        # set, wait, answer: in an order that differs from the order of arrival
        clients = []
        for i in range(20):
            client = Client()
            self.addCleanup(client.close)
            client.send(b'GET /logvar?id=r%d&delay=%.2f HTTP/1.1\r\nHost: test\r\n\r\n' % (i, (20 - i) * 0.01))
            clients.append(client)
        for i, client in enumerate(clients):
            self.assertEqual(client.read_response()[2], b'r%d' % i)
        for i in range(20):
            self.assertEqual(self.lines('/logvar?id=r%d&' % i), ['/logvar?id=r%d&delay=%.2f rid=r%d sid=- ev=-' % (i, (20 - i) * 0.01, i)])

    def test_tasks_of_the_request(self):
        self.assertEqual(get('/logvar?id=c1&child=s1')[2], b'c1')
        self.assertEqual(self.lines('/logvar?id=c1&'), ['/logvar?id=c1&child=s1 rid=c1 sid=s1 ev=-'])

    def test_after_the_request(self):
        get('/events/clear')
        self.assertEqual(get('/logvar-late')[2], b'answered')
        self.wait_event('late logvar refused')
        self.assertEqual(self.lines('/logvar-late'), ['/logvar-late rid=- sid=- ev=-'])

    def test_websocket_lines(self):
        ws = self.ws('/ws/logvar?sid=w1')
        self.assertEqual(self.lines('/ws/logvar?sid=w1'), ['/ws/logvar?sid=w1 rid=- sid=w1 ev=open'])
        ws.close_frame(1000)
        ws.recv_close()
        self.assertEqual(self.lines('/ws/logvar?sid=w1 rid=- sid=w1 ev=close'), ['/ws/logvar?sid=w1 rid=- sid=w1 ev=close'])


class RequestContextTest(unittest.TestCase):
    """The application is called in its request's own context, not in the engine's."""

    @classmethod
    def setUpClass(cls):
        cls.server = Server('--log-format', 'RC %(uri) rid=%(request_id)', app=('--asgi', 'apps:sync_call_app'))

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def test_context_variable_set_by_the_call_stays_with_its_request(self):
        client = Client()
        try:
            self.assertEqual(client.get('/call-var?set=a')[2], b'a')
            # the next request of the same connection, and of another one, start without it
            self.assertEqual(client.get('/call-var')[2], b'-')
        finally:
            client.close()
        self.assertEqual(get('/call-var')[2], b'-')

    def assertNoLeak(self, client, first):
        # the request after first, on the same connection, must not see first's value
        self.assertEqual(client.read_response()[0], 200)
        self.assertEqual(client.read_response()[2], b'-', first)

    def test_keep_alive_request_after_a_request_that_set_a_variable(self):
        for query in ('v=k1', 'v=k2&delay=0.05'):
            client = Client()
            try:
                self.assertEqual(client.get('/ctx-set?' + query)[0], 200)
                time.sleep(0.05)
                self.assertEqual(client.get('/ctx-get')[2], b'-', query)
            finally:
                client.close()

    def test_pipelined_request_after_a_request_that_set_a_variable(self):
        for query in ('v=p1', 'v=p2&delay=0.05'):
            client = Client()
            try:
                client.send(b'GET /ctx-set?%s HTTP/1.1\r\nHost: a\r\n\r\nGET /ctx-get HTTP/1.1\r\nHost: a\r\n\r\n' % query.encode())
                self.assertNoLeak(client, query)
            finally:
                client.close()

    def test_request_after_a_blocked_write(self):
        # the first response fills the socket: the engine waits for it to be writable
        client = Client(rcvbuf=4096)
        try:
            client.send(b'GET /ctx-set?v=w1&size=4000000 HTTP/1.1\r\nHost: a\r\n\r\nGET /ctx-get HTTP/1.1\r\nHost: a\r\n\r\n')
            time.sleep(0.3)
            self.assertNoLeak(client, 'w1')
        finally:
            client.close()

    def test_new_connection_after_a_request_that_set_a_variable(self):
        self.assertEqual(get('/ctx-set?v=n1')[0], 200)
        self.assertEqual(get('/ctx-get')[2], b'-')

    def test_what_requests_start_with(self):
        # set at import: in every request; set during lifespan startup: in none
        self.assertEqual(get('/ctx-import')[2], b'imported')
        self.assertEqual(get('/ctx-get')[2], b'-')

    def test_logvar_set_by_the_call(self):
        self.assertEqual(get('/call-var?rid=c1')[2], b'-')
        self.assertEqual([line[3:] for line in wait_log(self.server, 'RC /call-var?rid=c1')], ['/call-var?rid=c1 rid=c1'])


class RequestTimeLogTest(unittest.TestCase):
    """%(msecs) is the time of the request itself: not the idle time of its keep-alive connection."""

    @classmethod
    def setUpClass(cls):
        cls.server = Server('--log-format', 'MS %(uri) %(msecs)')

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()

    def msecs(self, uri):
        lines = wait_log(self.server, 'MS %s ' % uri)
        self.assertEqual(len(lines), 1, lines)
        return int(lines[0].rsplit(' ', 1)[1])

    def test_request_time(self):
        client = Client()
        self.addCleanup(client.close)
        client.get('/sleep?delay=0.25')
        time.sleep(0.5)
        client.get('/?after-idle')
        client.get('/stream?n=4&delay=0.05')
        self.assertTrue(240 <= self.msecs('/sleep?delay=0.25') < 400)
        self.assertLess(self.msecs('/?after-idle'), 50)
        self.assertTrue(190 <= self.msecs('/stream?n=4&delay=0.05') < 350)


class WebSocketDefaultLogTest(WebSocketTestCase):
    def test_default_format(self):
        server = Server()
        self.addCleanup(server.stop)
        ws = self.ws('/ws/subprotocol?t=default', headers='Sec-WebSocket-Protocol: chat, realtime\r\n')
        opened = wait_log(server, 'GET /ws/subprotocol?t=default => WebSocket opened (HTTP/1.1 101) subprotocol realtime')
        self.assertEqual(len(opened), 1)
        self.assertEqual(wait_log(server, 'GET /ws/subprotocol?t=default => generated', timeout=0.3), [])
        ws.close_frame(1000)
        ws.recv_close()
        self.assertEqual(len(wait_log(server, 'GET /ws/subprotocol?t=default => generated')), 1)

    def test_no_open_line(self):
        server = Server('--asgi-no-ws-open-log')
        self.addCleanup(server.stop)
        ws = self.ws('/ws/echo?t=quiet')
        ws.close_frame(1000)
        ws.recv_close()
        self.assertEqual(len(wait_log(server, 'GET /ws/echo?t=quiet => generated')), 1)
        self.assertEqual(wait_log(server, 'WebSocket opened', timeout=0.3), [])


def make_files(directory):
    """Files of random bytes: small (inline), big (more than a socket buffer takes) and empty."""
    files = {}
    for name, size in (('small.bin', 1000), ('big.bin', 8 * 1024 * 1024 + 7), ('empty.bin', 0)):
        data = os.urandom(size)
        with open(os.path.join(directory, name), 'wb') as f:
            f.write(data)
        files[name] = data
    return files


def read_until_closed(client):
    """Everything the server sends until it closes the connection."""
    while True:
        try:
            if not client._fill():
                break
        except ConnectionError:
            break
    data, client.buf = client.buf, b''
    return data


class FileTestCase(unittest.TestCase):
    server = None

    @classmethod
    def tearDownClass(cls):
        cls.server.stop()
        for name in os.listdir(cls.dir):
            os.unlink(os.path.join(cls.dir, name))
        os.rmdir(cls.dir)

    def tearDown(self):
        status, _, body = get('/')
        self.assertEqual((status, body), (200, b'Hello, world!'))

    def client(self, **kwargs):
        client = Client(**kwargs)
        self.addCleanup(client.close)
        return client

    def events(self):
        return json.loads(get('/events')[2])


class PathsendTest(FileTestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.mkdtemp(prefix='uwsgi-asgi-files-')
        cls.files = make_files(cls.dir)
        cls.server = Server()

    def url(self, name, extra=''):
        return '/pathsend?file=%s%s' % (os.path.join(self.dir, name), extra)

    def test_extension(self):
        scope = json.loads(get('/scope')[2])
        self.assertEqual(sorted(scope['extensions']), ['http.response.pathsend', 'uasgi'])
        self.assertEqual(scope['extensions']['http.response.pathsend'], {})

    def test_files_and_keep_alive(self):
        client = self.client()
        for name in ('small.bin', 'empty.bin', 'big.bin', 'small.bin'):
            status, headers, body = client.get(self.url(name))
            self.assertEqual(status, 200)
            self.assertEqual(headers['content-length'], [str(len(self.files[name]))])
            self.assertEqual(body, self.files[name], name)
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_slow_reader(self):
        client = self.client(rcvbuf=16384)
        client.send(('GET %s HTTP/1.1\r\nHost: test\r\n\r\n' % self.url('big.bin')).encode())
        # the socket fills up: the rest is sent when the client reads again
        time.sleep(0.5)
        status, _, body = client.read_response()
        self.assertEqual(status, 200)
        self.assertTrue(body == self.files['big.bin'])
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_head(self):
        client = self.client()
        client.send(('HEAD %s HTTP/1.1\r\nHost: test\r\n\r\n' % self.url('big.bin')).encode())
        status, headers, _ = client.read_response(head_only=True)
        self.assertEqual(status, 200)
        self.assertEqual(headers['content-length'], [str(len(self.files['big.bin']))])
        # nothing follows the head
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_missing_file_is_a_500(self):
        get('/events/clear')
        client = self.client()
        status, _, body = client.get(self.url('nope.bin'))
        self.assertEqual((status, body), (500, b'Internal Server Error'))
        self.assertTrue(client.closed_by_server())
        self.assertIn('pathsend raised FileNotFoundError', self.events())

    def test_directory_is_refused(self):
        get('/events/clear')
        status, _, _ = get('/pathsend?file=%s' % self.dir)
        self.assertEqual(status, 500)
        self.assertIn('pathsend raised IsADirectoryError', self.events())

    def test_chunked(self):
        client = self.client()
        for name in ('small.bin', 'big.bin', 'empty.bin'):
            status, headers, body = client.get(self.url(name, '&chunked=1'))
            self.assertEqual(headers['transfer-encoding'], ['chunked'])
            self.assertNotIn('content-length', headers)
            self.assertTrue(body == self.files[name], name)
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_content_length_of_the_application(self):
        client = self.client()
        # shorter than the file: the file is cut there
        for name in ('small.bin', 'big.bin'):
            status, headers, body = client.get(self.url(name, '&cl=100'))
            self.assertEqual((status, headers['content-length'], body), (200, ['100'], self.files[name][:100]))
        self.assertEqual(client.get('/')[2], b'Hello, world!')
        # longer: the body ends short, and the connection with it
        client = self.client()
        client.send(('GET %s HTTP/1.1\r\nHost: test\r\n\r\n' % self.url('small.bin', '&cl=2000')).encode())
        status, headers, = client.read_head()[1:]
        self.assertEqual((status, headers['content-length'], headers['connection']), (200, ['2000'], ['close']))
        self.assertEqual(read_until_closed(client), self.files['small.bin'])

    def test_relative_path(self):
        # relative to the worker's directory (--chdir)
        with open(os.path.join(HERE, 'apps.py'), 'rb') as f:
            expected = f.read()
        self.assertEqual(get('/pathsend?file=apps.py')[2], expected)

    def test_not_modified_has_no_body(self):
        client = self.client()
        status, _, body = client.get(self.url('small.bin', '&status=304'))
        self.assertEqual((status, body), (304, b''))
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_starlette(self):
        get('/events/clear')
        client = self.client()
        status, headers, body = client.get('/starlette/static/apps.py')
        if status == 501:
            self.skipTest('starlette is not installed')
        with open(os.path.join(HERE, 'apps.py'), 'rb') as f:
            expected = f.read()
        self.assertEqual((status, body), (200, expected))
        self.assertEqual(self.events(), ['starlette sent http.response.start', 'starlette sent http.response.pathsend'])
        # its conditional requests and HEAD do without the file
        etag = headers['etag'][0]
        status, _, body = client.get('/starlette/static/apps.py', 'If-None-Match: %s\r\n' % etag)
        self.assertEqual((status, body), (304, b''))
        client.send(b'HEAD /starlette/static/apps.py HTTP/1.1\r\nHost: test\r\n\r\n')
        status, headers, _ = client.read_response(head_only=True)
        self.assertEqual((status, headers['content-length']), (200, [str(len(expected))]))
        # FileResponse
        status, _, body = client.get('/starlette/file?file=%s' % os.path.join(self.dir, 'big.bin'))
        self.assertTrue((status, body) == (200, self.files['big.bin']))


class StaticMapTest(FileTestCase):
    """uWSGI's static file serving, written by the engine."""

    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.mkdtemp(prefix='uwsgi-asgi-static-')
        cls.files = make_files(cls.dir)
        with open(os.path.join(cls.dir, 'app.js'), 'wb') as f:
            f.write(b'console.log("plain");\n')
        with open(os.path.join(cls.dir, 'app.js.gz'), 'wb') as f:
            f.write(b'pretend this is gzip')
        cls.server = Server(
            '--static-map', '/static=%s' % cls.dir,
            '--honour-range',
            '--static-gzip-all',
            # the engine does not hand its connections to offload threads
            '--offload-threads', '1',
            '--asgi-write-timeout', '2',
        )  # fmt: skip

    def test_files_keep_alive_and_log(self):
        client = self.client()
        for name in ('small.bin', 'empty.bin', 'big.bin', 'small.bin'):
            status, headers, body = client.get('/static/' + name)
            self.assertEqual(status, 200)
            self.assertEqual(headers['content-length'], [str(len(self.files[name]))])
            self.assertTrue(body == self.files[name], name)
        self.assertEqual(client.get('/')[2], b'Hello, world!')
        line = wait_log(self.server, 'GET /static/big.bin =>')[-1]
        self.assertIn('generated %d bytes' % len(self.files['big.bin']), line)
        self.assertIn('(HTTP/1.1 200)', line)

    def test_slow_reader(self):
        client = self.client(rcvbuf=16384)
        client.send(b'GET /static/big.bin HTTP/1.1\r\nHost: test\r\n\r\n')
        time.sleep(0.5)
        status, _, body = client.read_response()
        self.assertEqual(status, 200)
        self.assertTrue(body == self.files['big.bin'])
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_head(self):
        client = self.client()
        client.send(b'HEAD /static/big.bin HTTP/1.1\r\nHost: test\r\n\r\n')
        status, headers, _ = client.read_response(head_only=True)
        self.assertEqual((status, headers['content-length']), (200, [str(len(self.files['big.bin']))]))
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_not_modified(self):
        client = self.client()
        status, _, body = client.get('/static/small.bin', 'If-Modified-Since: Fri, 01 Jan 2100 00:00:00 GMT\r\n')
        self.assertEqual((status, body), (304, b''))
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_ranges(self):
        client = self.client()
        status, headers, body = client.get('/static/big.bin', 'Range: bytes=1000-1999\r\n')
        self.assertEqual((status, body), (206, self.files['big.bin'][1000:2000]))
        self.assertEqual(headers['content-range'], ['bytes 1000-1999/%d' % len(self.files['big.bin'])])
        status, _, body = client.get('/static/big.bin', 'Range: bytes=100000-\r\n')
        self.assertTrue((status, body) == (206, self.files['big.bin'][100000:]))
        # unsatisfiable: no body, and the connection goes on
        status, headers, body = client.get('/static/small.bin', 'Range: bytes=5000-\r\n')
        self.assertEqual((status, headers['content-length'], body), (416, ['0'], b''))
        self.assertEqual(client.get('/')[2], b'Hello, world!')

    def test_missing_file_goes_to_the_application(self):
        # a single-page application's routes are not files
        self.assertEqual(get('/static/settings/profile')[:3:2], (404, b'not found'))

    def test_pipelined(self):
        client = self.client()
        client.send(b'GET /static/small.bin HTTP/1.1\r\nHost: test\r\n\r\nGET / HTTP/1.1\r\nHost: test\r\n\r\nGET /static/app.js HTTP/1.1\r\nHost: test\r\n\r\n')
        self.assertEqual(client.read_response()[2], self.files['small.bin'])
        self.assertEqual(client.read_response()[2], b'Hello, world!')
        self.assertEqual(client.read_response()[2], b'console.log("plain");\n')

    def test_precompressed_variant(self):
        client = self.client()
        status, headers, body = client.get('/static/app.js', 'Accept-Encoding: gzip, br\r\n')
        self.assertEqual((status, headers['content-encoding'], body), (200, ['gzip'], b'pretend this is gzip'))
        status, headers, body = client.get('/static/app.js')
        self.assertEqual((status, body), (200, b'console.log("plain");\n'))
        self.assertNotIn('content-encoding', headers)

    def test_connection_close(self):
        client = self.client()
        status, _, body = client.get('/static/small.bin', 'Connection: close\r\n')
        self.assertEqual((status, body), (200, self.files['small.bin']))
        self.assertTrue(client.closed_by_server())

    def test_client_that_stops_reading(self):
        client = self.client(rcvbuf=16384)
        client.send(b'GET /static/big.bin HTTP/1.1\r\nHost: test\r\n\r\n')
        # --asgi-write-timeout 2
        self.assertTrue(wait_log(self.server, 'has not read any of its response for 2 seconds', timeout=6))
        received = read_until_closed(client)
        self.assertLess(len(received), len(self.files['big.bin']))



class AsgiLifecycleTest(WebSocketTestCase):
    def test_idle_keepalive_connection_is_closed(self):
        server = Server('--asgi-keepalive', '1')
        self.addCleanup(server.stop)
        client = Client()
        self.addCleanup(client.close)
        self.assertEqual(client.get('/')[2], b'Hello, world!')
        started = time.time()
        self.assertTrue(client.closed_by_server(wait=5))
        self.assertGreater(time.time() - started, 0.9)

    def test_graceful_reload_lets_requests_finish(self):
        server = Server()
        self.addCleanup(server.stop)
        client = Client()
        self.addCleanup(client.close)
        client.send(b'GET /sleep?delay=1 HTTP/1.1\r\nHost: test\r\n\r\n')
        time.sleep(0.2)
        server.proc.send_signal(signal.SIGHUP)
        self.assertEqual(client.read_response()[2], b'slept')
        server.wait_ready()

    def test_max_requests_recycles_the_worker(self):
        # a worker younger than min-worker-lifetime (60 seconds) is never recycled
        server = Server('--max-requests', '20', '--min-worker-lifetime', '0', '--disable-logging')
        self.addCleanup(server.stop)
        for _ in range(100):
            for attempt in range(50):
                try:
                    status, _, body = get('/')
                    break
                except OSError:
                    time.sleep(0.1)
            self.assertEqual(body, b'Hello, world!')
        self.assertIn('Respawned uWSGI worker', server.output(), 'the worker was never recycled')

    def test_connection_limit_queues_instead_of_failing(self):
        server = Server('--async', '4')
        self.addCleanup(server.stop)
        results = []

        def one():
            results.append(get('/sleep?delay=0.2')[2])

        threads = [threading.Thread(target=one) for _ in range(12)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(results, [b'slept'] * 12)

    def test_without_eager_start(self):
        server = Server('--asgi-no-eager')
        self.addCleanup(server.stop)
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\n\r\nhello' b'GET /stream?n=2&size=2 HTTP/1.1\r\nHost: test\r\n\r\n')
        self.assertEqual(client.read_response()[2], b'hello')
        self.assertEqual(client.read_response()[2], b'aabb')

    def test_with_the_event_loop_as_poller(self):
        server = Server('--asgi-loop-poll')
        self.addCleanup(server.stop)
        client = Client(timeout=30)
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\n\r\nhello' b'GET /stream?n=2&size=2 HTTP/1.1\r\nHost: test\r\n\r\n')
        self.assertEqual(client.read_response()[2], b'hello')
        self.assertEqual(client.read_response()[2], b'aabb')
        # enough to fill the socket: the writer side of the poller is used
        client.send(b'GET /stream?n=300&size=65536 HTTP/1.1\r\nHost: test\r\n\r\n')
        time.sleep(0.3)
        self.assertEqual(len(client.read_response()[2]), 300 * 65536)
        payload = os.urandom(2 * 1024 * 1024)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: %d\r\n\r\n' % len(payload) + payload)
        self.assertEqual(client.read_response()[2], payload)

    def test_uwsgi_protocol_socket(self):
        # nginx's uwsgi_pass: one request per connection, the real client in REMOTE_ADDR,
        # and a websocket tunnelled after the 101
        uwsgi_port = PORT + 1
        server = Server('--socket', '127.0.0.1:%d' % uwsgi_port)
        self.addCleanup(server.stop)

        client = Client()
        self.addCleanup(client.close)
        client.sock.close()
        client.sock = socket.create_connection(('127.0.0.1', uwsgi_port), timeout=10)
        client.send(uwsgi_packet(
            ('REQUEST_METHOD', 'GET'), ('REQUEST_URI', '/scope'), ('PATH_INFO', '/scope'), ('QUERY_STRING', ''),
            ('SERVER_PROTOCOL', 'HTTP/1.1'), ('REMOTE_ADDR', '203.0.113.7'), ('REMOTE_PORT', '40000'), ('HTTP_HOST', 'test'),
        ))  # fmt: skip
        status, headers, body = client.read_response()
        self.assertEqual(json.loads(body)['client'], ['203.0.113.7', 40000])
        # the end of the connection is the end of the response
        self.assertTrue(client.closed_by_server())

        ws = UwsgiWebSocket(uwsgi_port, '/ws/subprotocol', extra_vars=[('HTTP_SEC_WEBSOCKET_PROTOCOL', 'chat, realtime')])
        self.addCleanup(ws.close)
        self.assertEqual(ws.status, 101)
        self.assertEqual(ws.headers['sec-websocket-accept'], [accept_key(ws.key)])
        self.assertEqual(ws.headers['sec-websocket-protocol'], ['realtime'])
        ws.text('over uwsgi')
        self.assertEqual(ws.recv_frame(), (1, b'over uwsgi'))
        ws.close_frame(1000)
        self.assertEqual(ws.recv_close(), (1000, ''))
        self.assertTrue(ws.closed_by_server())

    def test_websocket_keepalive(self):
        server = Server('--websockets-ping-freq', '1', '--websockets-pong-tolerance', '1')
        self.addCleanup(server.stop)
        # the application only waits: the pings come from the server itself
        ws = self.ws('/ws/count')
        for _ in range(2):
            self.assertEqual(ws.recv_frame(), (9, b''))
            ws.frame(10)
        # a client that stops answering is dropped
        self.assertEqual(ws.recv_frame(), (9, b''))
        started = time.time()
        self.assertTrue(ws.closed_by_server(wait=6))
        self.assertGreater(time.time() - started, 0.9)

    def test_websocket_message_size_limit(self):
        server = Server('--websockets-max-size', '64')
        self.addCleanup(server.stop)
        ws = self.ws()
        ws.binary(b'x' * 60000)
        self.assertEqual(len(ws.recv_frame()[1]), 60000)
        ws.binary(b'x' * 70000)
        self.assertEqual(ws.recv_close()[0], 1009)
        # in pieces it is the same message
        ws = self.ws()
        ws.frame(2, b'x' * 30000, fin=False)
        ws.frame(0, b'x' * 30000, fin=False)
        ws.frame(0, b'x' * 30000)
        self.assertEqual(ws.recv_close()[0], 1009)

    def test_graceful_reload_closes_websockets(self):
        server = Server()
        self.addCleanup(server.stop)
        ws = self.ws()
        ws.text('before')
        self.assertEqual(ws.recv_frame(), (1, b'before'))
        server.proc.send_signal(signal.SIGHUP)
        # "service restart": the client is told to come back
        self.assertEqual(ws.recv_close()[0], 1012)
        ws.close_frame(1012)
        self.assertTrue(ws.closed_by_server())
        server.wait_ready()

    def test_startup_failure_is_logged(self):
        with self.assertRaises(RuntimeError) as raised:
            server = Server('--need-app', '--lazy-apps', env={'ASGI_TEST_FAIL_STARTUP': '1'})
            server.stop()
        self.assertIn('application startup failed: told to fail', str(raised.exception))


if __name__ == '__main__':
    unittest.main(verbosity=2)
