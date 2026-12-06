#!/usr/bin/env python3
"""TEST FIXTURE ONLY: forward <listen-port> on all container interfaces to 127.0.0.1:<target-port>.

remotewm-seamless-agent deliberately binds 127.0.0.1 only and has no option to change that. Docker port
publishing cannot reach a container's loopback, so the test endpoints run this tiny forwarder; the compose
file publishes the listen port on the HOST's 127.0.0.1 only. Never use this outside the test endpoints.
"""
import socket, sys, threading

def pipe(a, b):
    try:
        while (d := a.recv(65536)):
            b.sendall(d)
    except OSError:
        pass
    finally:
        for s in (a, b):
            try: s.shutdown(socket.SHUT_RDWR)
            except OSError: pass
            s.close()

def main():
    listen, target = int(sys.argv[1]), int(sys.argv[2])
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", listen))
    srv.listen(4)
    while True:
        c, _ = srv.accept()
        try:
            t = socket.create_connection(("127.0.0.1", target), timeout=3)
            t.settimeout(None)
        except OSError:
            c.close()
            continue
        threading.Thread(target=pipe, args=(c, t), daemon=True).start()
        threading.Thread(target=pipe, args=(t, c), daemon=True).start()

main()
