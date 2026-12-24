# Minimal Kodi JSON-RPC over TCP 9090: kjson.py '<method>' '<params json>'
import json, socket, sys
def call(method, params=None, timeout=10):
    s = socket.create_connection(("127.0.0.1", 9090), timeout=timeout)
    req = {"jsonrpc": "2.0", "id": 1, "method": method}
    if params is not None: req["params"] = params
    s.sendall(json.dumps(req).encode())
    buf, dec = "", json.JSONDecoder()
    while True:
        buf += s.recv(65536).decode()
        while buf.strip():
            try: obj, end = dec.raw_decode(buf.lstrip())
            except ValueError: break
            buf = buf.lstrip()[end:]
            if obj.get("id") == 1: s.close(); return obj
if __name__ == "__main__":
    print(json.dumps(call(sys.argv[1], json.loads(sys.argv[2]) if len(sys.argv) > 2 else None)))
