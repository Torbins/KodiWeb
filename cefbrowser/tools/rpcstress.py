#!/usr/bin/env python3
"""Stress Kodi's JSON-RPC TCP server (port 9090) the way the browser addon and
remote apps use it: one connection stays open and receives announcements, while
short connections each send JSONRPC.NotifyAll and hang up at once.

Unpatched Kodi 21.3 crashes in CTCPServer::Announce: the server thread erases
and deletes clients from m_connections while the announcement thread iterates
over it (see kodi-patches/kodi-999.06-kodiweb-jsonrpc-tcp-race.patch).

usage: rpcstress.py [SECONDS] [THREADS]
"""
import socket
import sys
import threading
import time

SECS = float(sys.argv[1]) if len(sys.argv) > 1 else 30
THREADS = int(sys.argv[2]) if len(sys.argv) > 2 else 8
ADDR = ("127.0.0.1", 9090)
MSG = (b'{"jsonrpc":"2.0","id":1,"method":"JSONRPC.NotifyAll",'
       b'"params":{"sender":"rpcstress","message":"ping","data":{"pad":"' + b"x" * 2000 + b'"}}}')

stop = time.time() + SECS
counts = [0] * THREADS
received = [0]
errors = [0]


def listener():
    while time.time() < stop:
        try:
            s = socket.create_connection(ADDR, timeout=2)
            while time.time() < stop:
                try:
                    b = s.recv(65536)
                except socket.timeout:
                    continue
                if not b:
                    break
                received[0] += len(b)
            s.close()
        except OSError:
            errors[0] += 1
            time.sleep(0.2)


def worker(k):
    global stop
    while time.time() < stop:
        try:
            s = socket.create_connection(ADDR, timeout=2)
            s.sendall(MSG)
            s.close()
            counts[k] += 1
        except ConnectionRefusedError:
            # Kodi is gone. Stop now: hammering the restarted Kodi crashes it
            # again, and 5 crashes in 15 min put LibreELEC into safe mode.
            print("connection refused: Kodi died", flush=True)
            stop = 0
        except OSError:
            errors[0] += 1
            time.sleep(0.2)


ts = [threading.Thread(target=listener) for _ in range(3)]
ts += [threading.Thread(target=worker, args=(k,)) for k in range(THREADS)]
for t in ts:
    t.start()
for t in ts:
    t.join()
print(f"notifies {sum(counts)}, announcement bytes received {received[0]}, connect errors {errors[0]}")
