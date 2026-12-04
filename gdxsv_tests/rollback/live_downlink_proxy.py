"""Downlink impairment for live_rig.py --impair: listens on 127.0.0.2 and forwards to the
lobby on 127.0.0.1. Lobby TCP passes through; lobby->spectator UDP datagrams and HTTP
stream bytes are delayed by base + U(0, jitter) ms. A 'loss' drops a datagram, or holds a
stream chunk (and everything after it) for hold ms, as a TCP retransmit would.
Spectator->lobby traffic is not impaired."""
import argparse
import heapq
import random
import socket
import threading
import time

ap = argparse.ArgumentParser()
ap.add_argument("--lobby-port", type=int, default=9876)
ap.add_argument("--http-port", type=int, default=3380)
ap.add_argument("--base-ms", type=float, default=30)
ap.add_argument("--jitter-ms", type=float, default=120)
ap.add_argument("--loss", type=float, default=0.03)
ap.add_argument("--hold-ms", type=float, default=250)
ap.add_argument("--seed", type=int, default=1)

def max_delay_ms(a):
    """The longest extra delay one byte or datagram can get."""
    return a.base_ms + a.jitter_ms + (a.hold_ms if 0 < a.loss else 0)


def serve(a):
    LISTEN, UP = "127.0.0.2", "127.0.0.1"
    rng = random.Random(a.seed)
    lock = threading.Lock()
    stats = {"udp_in": 0, "udp_drop": 0, "tcp_chunks": 0, "tcp_hold": 0}


    def delay():
        return (a.base_ms + rng.uniform(0, a.jitter_ms)) / 1000


    class Sched:
        def __init__(self):
            self.q, self.cv, self.n = [], threading.Condition(), 0
            threading.Thread(target=self.run, daemon=True).start()

        def put(self, at, fn):
            with self.cv:
                self.n += 1
                heapq.heappush(self.q, (at, self.n, fn))
                self.cv.notify()

        def run(self):
            while True:
                with self.cv:
                    while not self.q or self.q[0][0] > time.perf_counter():
                        self.cv.wait(None if not self.q else max(0, self.q[0][0] - time.perf_counter()))
                    _, _, fn = heapq.heappop(self.q)
                try:
                    fn()
                except OSError:
                    pass


    sched = Sched()


    def pipe(src, dst, impaired):
        last = 0.0
        try:
            while True:
                b = src.recv(65536)
                if not b:
                    break
                if not impaired:
                    dst.sendall(b)
                    continue
                with lock:
                    stats["tcp_chunks"] += 1
                    d = delay()
                    if rng.random() < a.loss:
                        stats["tcp_hold"] += 1
                        d += a.hold_ms / 1000
                last = max(last, time.perf_counter() + d)
                sched.put(last, lambda b=b: dst.sendall(b))
        except OSError:
            pass
        finally:
            sched.put(last + 0.001, lambda: dst.shutdown(socket.SHUT_WR))


    def tcp(port, impaired):
        ls = socket.socket()
        ls.bind((LISTEN, port))
        ls.listen(16)
        while True:
            c, _ = ls.accept()
            u = socket.create_connection((UP, port))
            for s in (c, u):
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            threading.Thread(target=pipe, args=(c, u, False), daemon=True).start()
            threading.Thread(target=pipe, args=(u, c, impaired), daemon=True).start()


    def udp(port):
        ls = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ls.bind((LISTEN, port))
        ups = {}

        def back(u, client):
            while True:
                try:
                    b = u.recv(65536)
                except OSError:
                    return
                with lock:
                    stats["udp_in"] += 1
                    if rng.random() < a.loss:
                        stats["udp_drop"] += 1
                        continue
                    d = delay()
                sched.put(time.perf_counter() + d, lambda b=b: ls.sendto(b, client))

        while True:
            try:
                b, client = ls.recvfrom(65536)
            except OSError:
                continue
            u = ups.get(client)
            if u is None:
                u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                u.connect((UP, port))
                ups[client] = u
                threading.Thread(target=back, args=(u, client), daemon=True).start()
            u.send(b)


    threading.Thread(target=tcp, args=(a.lobby_port, False), daemon=True).start()
    threading.Thread(target=tcp, args=(a.http_port, True), daemon=True).start()
    threading.Thread(target=udp, args=(a.lobby_port,), daemon=True).start()
    print("proxy up", vars(a), flush=True)
    while True:
        time.sleep(10)
        with lock:
            print("stats", stats, flush=True)


if __name__ == "__main__":
    serve(ap.parse_args())
