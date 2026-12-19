"""
WebSocket echo throughput: messages per second a server echoes.

    python t/asgi/ws_bench.py PORT [--path /] [--size 32] [--batch 50] [--connections 16] [--seconds 6]

Every connection sends a batch of prepared frames in one write and reads the
echoes back, so the client does almost no work per message and the server is
what is measured. --batch 1 is a plain request/response exchange.
"""

import argparse
import threading
import time

import test_asgi as t


def run(args, counts, index, stop):
    ws = t.WebSocket(args.path, timeout=30)
    assert ws.status == 101, ws.status
    payload = (b'x' * args.size).decode()
    batch = ws.build(1, payload) * args.batch
    # an echoed frame: the header of an unmasked frame, then the payload
    echoed = (2 if args.size < 126 else 4 if args.size <= 0xFFFF else 10) + args.size
    expected = echoed * args.batch
    while not stop.is_set():
        ws.sock.sendall(batch)
        ws._exactly(expected)
        counts[index] += args.batch
    ws.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('port', type=int)
    parser.add_argument('--path', default='/')
    parser.add_argument('--size', type=int, default=32)
    parser.add_argument('--batch', type=int, default=50)
    parser.add_argument('--connections', type=int, default=16)
    parser.add_argument('--seconds', type=float, default=6)
    args = parser.parse_args()

    t.PORT = args.port
    counts = [0] * args.connections
    stop = threading.Event()
    threads = [threading.Thread(target=run, args=(args, counts, i, stop), daemon=True) for i in range(args.connections)]
    for thread in threads:
        thread.start()
    time.sleep(1)
    before, started = sum(counts), time.time()
    time.sleep(args.seconds)
    rate = (sum(counts) - before) / (time.time() - started)
    stop.set()
    print('%d' % rate)


if __name__ == '__main__':
    main()
