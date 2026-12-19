"""
Tests of the asgi loop engine against a real uwsgi process.

    python t/asgi/test_asgi.py            (from the repository root, after a build)

UWSGI_BIN selects the binary (default: ./uwsgi), ASGI_TEST_VENV a virtualenv
for the workers, ASGI_TEST_LOOP the event loop (auto, uvloop, asyncio).
The clients are raw sockets on purpose: the tests are about what is on the wire.
"""

import json
import os
import signal
import socket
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

    def __init__(self, timeout=10):
        self.sock = socket.create_connection(('127.0.0.1', PORT), timeout=timeout)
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


class Server:
    def __init__(self, *args, env=None):
        self.log = tempfile.NamedTemporaryFile(prefix='uwsgi-asgi-test-', suffix='.log', delete=False)
        cmd = [
            UWSGI_BIN,
            '--http-socket', '127.0.0.1:%d' % PORT,
            '--asgi', 'apps:app',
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
        client = Client()
        self.addCleanup(client.close)
        client.send(b'POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n')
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


class AsgiLifecycleTest(unittest.TestCase):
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

    def test_startup_failure_is_logged(self):
        with self.assertRaises(RuntimeError) as raised:
            server = Server('--need-app', '--lazy-apps', env={'ASGI_TEST_FAIL_STARTUP': '1'})
            server.stop()
        self.assertIn('application startup failed: told to fail', str(raised.exception))


if __name__ == '__main__':
    unittest.main(verbosity=2)
