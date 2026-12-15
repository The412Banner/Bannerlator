# bench peer: logs every message Steam sends to its "browser", answers the minimum
import socket, struct, json, time, sys
from pb import Schema
S = Schema('htmlmessages.proto'); C = {int(k): v for k, v in json.load(open('cmds.json')).items()}
def frame(cmd, handle, payload): return struct.pack('<III', len(payload), cmd, handle) + payload
def rd(s, n):
    b = b''
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c: raise EOFError
        b += c
    return b
s = None
while s is None:
    try: s = socket.create_connection(('127.0.0.1', 57343))
    except OSError: time.sleep(0.5)
print('connected', flush=True)
nexth = 1
def send(cmd, handle, name, d):
    p = S.encode(name, d); s.sendall(frame(cmd, handle, p)); print('  >> %d %s %s' % (cmd, name, d), flush=True)
while True:
    size, cmd, handle = struct.unpack('<III', rd(s, 12)); p = rd(s, size) if size else b''
    name, msg = C.get(cmd, ('?', '?'))
    d = S.decode(msg, p) if msg in S.msgs else {'raw': p[:200]}
    txt = json.dumps(d, default=lambda o: o.hex() if isinstance(o, bytes) else str(o))
    print('%3d %-28s h=%d %s' % (cmd, name, handle if handle != 0xffffffff else -1, txt[:600]), flush=True)
    if cmd == 3:
        h = nexth; nexth += 1
        send(88, h, 'CMsgBrowserCreateResponse', {'browser_handle': h, 'request_id': d.get('request_id', 0)})
        send(90, h, 'CMsgBrowserReady', {'browser_handle': h})
    elif cmd == 62: send(84, handle, 'CMsgAckPIDShuttingDown', {})
