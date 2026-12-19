"""
WebSocket echo throughput: how many messages per second a server echoes.

    python ws_bench.py PORT [--host 127.0.0.1] [--path /] [--size 32] [--batch 50]
                            [--connections 16] [--processes 1] [--seconds 10] [--warmup 2]
                            [--backend-pids "PID ..."] [--nginx-pids "PID ..."]

Every connection sends a batch of prepared text frames in one write, waits
for all the echoes, and sends the next batch. --batch 1 is a plain
request/response exchange. Each client process is one thread on
non-blocking sockets and does not parse what comes back (an echoed frame has
a known size), so it spends little time per message; --processes splits the
connections between several processes.

Prints one tab-separated line:
    messages/s, p50 and p99 of the batch round trip (ms),
    CPU of the backend and of nginx per 1000 messages (ms, "-" without pids),
    CPU of the client processes (% of one CPU).
"""

import argparse
import base64
import os
import pickle
import selectors
import socket
import time

CLK_TCK = os.sysconf('SC_CLK_TCK')


def connect(host, port, path):
    sock = socket.create_connection((host, port))
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    key = base64.b64encode(os.urandom(16)).decode()
    sock.sendall(
        (
            f'GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
            f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n'
        ).encode()
    )
    head = b''
    while b'\r\n\r\n' not in head:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError('closed during the handshake')
        head += chunk
    status_line = head.split(b'\r\n', 1)[0]
    if status_line.split(b' ')[1] != b'101':
        raise ConnectionError(status_line.decode())
    if not head.endswith(b'\r\n\r\n'):
        raise ConnectionError('data after the handshake')
    sock.setblocking(False)
    return sock


def frame(opcode, payload):
    """A masked client frame."""
    n = len(payload)
    if n < 126:
        head = bytes([0x80 | opcode, 0x80 | n])
    elif n <= 0xFFFF:
        head = bytes([0x80 | opcode, 0x80 | 126]) + n.to_bytes(2, 'big')
    else:
        head = bytes([0x80 | opcode, 0x80 | 127]) + n.to_bytes(8, 'big')
    mask = os.urandom(4)
    key = int.from_bytes((mask * (n // 4 + 1))[:n], 'big')
    masked = (int.from_bytes(payload, 'big') ^ key).to_bytes(n, 'big') if n else b''
    return head + mask + masked


def echoed_size(n):
    """The size of the server's unmasked frame for an n-byte payload."""
    return (2 if n < 126 else 4 if n <= 0xFFFF else 10) + n


def cpu_ticks(pids):
    total = 0
    for pid in pids:
        with open(f'/proc/{pid}/stat') as f:
            fields = f.read().rsplit(')', 1)[1].split()
        # utime and stime: fields 14 and 15 of stat, counted here from the state (field 3)
        total += int(fields[11]) + int(fields[12])
    return total


class Connection:
    __slots__ = ('sock', 'out', 'pending', 'sent_at')


def client(args, connections, measure_from, measure_until):
    """Run connections until measure_until; count what was echoed from measure_from.

    Returns the messages echoed in the window, the batch round trips and the CPU seconds used.
    """
    batch = frame(1, b'x' * args.size) * args.batch
    expected = echoed_size(args.size) * args.batch

    sel = selectors.DefaultSelector()
    conns = []
    for _ in range(connections):
        c = Connection()
        c.sock = connect(args.host, args.port, args.path)
        c.out = None
        c.pending = 0
        conns.append(c)
    buf = bytearray(1 << 18)

    def start_batch(c, now):
        c.pending = expected
        c.sent_at = now
        sent = c.sock.send(batch)
        if sent < len(batch):
            c.out = memoryview(batch)[sent:]
            sel.modify(c.sock, selectors.EVENT_READ | selectors.EVENT_WRITE, c)

    now = time.perf_counter()
    for c in conns:
        sel.register(c.sock, selectors.EVENT_READ, c)
        start_batch(c, now)

    messages = 0
    rtts = []
    measuring = False
    while True:
        now = time.perf_counter()
        if not measuring and now >= measure_from:
            measuring = True
            messages = 0
            c0 = os.times()
        elif measuring and now >= measure_until:
            break
        for key, events in sel.select(timeout=0.05):
            c = key.data
            if events & selectors.EVENT_WRITE and c.out is not None:
                sent = c.sock.send(c.out)
                c.out = c.out[sent:] if sent < len(c.out) else None
                if c.out is None:
                    sel.modify(c.sock, selectors.EVENT_READ, c)
            if events & selectors.EVENT_READ:
                n = c.sock.recv_into(buf)
                if not n:
                    raise ConnectionError('the server closed a connection')
                c.pending -= n
                if c.pending == 0:
                    done = time.perf_counter()
                    if measuring:
                        messages += args.batch
                        rtts.append(done - c.sent_at)
                    start_batch(c, done)
                elif c.pending < 0:
                    raise ConnectionError('more data than echoed frames')

    c1 = os.times()
    close = frame(8, (1000).to_bytes(2, 'big'))
    for c in conns:
        try:
            c.sock.setblocking(True)
            c.sock.sendall(close)
        except OSError:
            pass
        c.sock.close()
    return messages, rtts, c1.user + c1.system - c0.user - c0.system


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('port', type=int)
    parser.add_argument('--host', default='127.0.0.1')
    parser.add_argument('--path', default='/')
    parser.add_argument('--size', type=int, default=32)
    parser.add_argument('--batch', type=int, default=50)
    parser.add_argument('--connections', type=int, default=16)
    parser.add_argument('--processes', type=int, default=1)
    parser.add_argument('--seconds', type=float, default=10)
    parser.add_argument('--warmup', type=float, default=2)
    parser.add_argument('--backend-pids', default='')
    parser.add_argument('--nginx-pids', default='')
    args = parser.parse_args()

    backend_pids = args.backend_pids.split()
    nginx_pids = args.nginx_pids.split()
    # perf_counter is CLOCK_MONOTONIC: the same clock in every process
    measure_from = time.perf_counter() + args.warmup
    measure_until = measure_from + args.seconds

    children = []
    for i in range(args.processes):
        share = args.connections // args.processes + (i < args.connections % args.processes)
        r, w = os.pipe()
        pid = os.fork()
        if pid == 0:
            os.close(r)
            status = 0
            try:
                result = client(args, share, measure_from, measure_until)
            except Exception as e:
                result, status = e, 1
            with os.fdopen(w, 'wb') as f:
                pickle.dump(result, f)
            os._exit(status)
        os.close(w)
        children.append((pid, r))

    time.sleep(max(0, measure_from - time.perf_counter()))
    t0, b0, n0 = time.perf_counter(), cpu_ticks(backend_pids), cpu_ticks(nginx_pids)
    time.sleep(max(0, measure_until - time.perf_counter()))
    t1, b1, n1 = time.perf_counter(), cpu_ticks(backend_pids), cpu_ticks(nginx_pids)
    elapsed = t1 - t0

    messages, rtts, cpu = 0, [], 0.0
    for pid, r in children:
        with os.fdopen(r, 'rb') as f:
            data = f.read()
        os.waitpid(pid, 0)
        result = pickle.loads(data) if data else ConnectionError('a client process died')
        if isinstance(result, Exception):
            raise result
        messages += result[0]
        rtts += result[1]
        cpu += result[2]

    def per_1k(ticks):
        return '%.1f' % (ticks * 1000 / CLK_TCK / messages * 1000)

    rtts.sort()
    print(
        '\t'.join(
            [
                '%d' % (messages / elapsed),
                '%.2f' % (rtts[len(rtts) // 2] * 1000),
                '%.2f' % (rtts[int(len(rtts) * 0.99)] * 1000),
                per_1k(b1 - b0) if backend_pids else '-',
                per_1k(n1 - n0) if nginx_pids else '-',
                '%d' % (cpu / elapsed * 100),
            ]
        )
    )


if __name__ == '__main__':
    main()
