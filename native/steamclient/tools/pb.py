# tiny protobuf wire helpers + .proto reader (own code)
import re, struct
def rv(b, i):
    r = 0; s = 0
    while True:
        c = b[i]; i += 1; r |= (c & 0x7f) << s; s += 7
        if not c & 0x80: return r, i
def wv(v):
    v &= (1 << 64) - 1; o = bytearray()
    while True:
        c = v & 0x7f; v >>= 7
        if v: o.append(c | 0x80)
        else: o.append(c); return bytes(o)
class Schema:
    def __init__(self, path):
        self.msgs = {}; stack = []
        for line in open(path):
            line = line.strip()
            m = re.match(r'message (\w+) \{', line)
            if m:
                name = '.'.join([s for s in stack] + [m.group(1)]) if stack else m.group(1)
                stack.append(name if not stack else name); self.msgs[stack[-1]] = {}; continue
            if line.startswith('enum '): stack.append(None); continue
            if line == '}':
                if stack: stack.pop()
                continue
            m = re.match(r'(optional|repeated|required) ([\w.]+) (\w+) = (\d+)', line)
            if m and stack and stack[-1]:
                self.msgs[stack[-1]][int(m.group(4))] = (m.group(3), m.group(2), m.group(1) == 'repeated')
    def decode(self, name, b):
        f = self.msgs.get(name, {}); out = {}; i = 0
        try:
            while i < len(b):
                k, i = rv(b, i); fn, wt = k >> 3, k & 7
                if wt == 0: v, i = rv(b, i)
                elif wt == 1: v = struct.unpack_from('<Q', b, i)[0]; i += 8
                elif wt == 5: v = struct.unpack_from('<I', b, i)[0]; i += 4
                elif wt == 2: n, i = rv(b, i); v = b[i:i+n]; i += n
                else: break
                nm, ty, rep = f.get(fn, ('f%d' % fn, '?', False))
                if wt == 2:
                    if ty in ('string',): v = v.decode('utf-8', 'replace')
                    elif ty == 'bytes' or ty == '?': 
                        try: v = v.decode('utf-8') if ty == '?' else v
                        except Exception: pass
                    else:
                        sub = ty if ty in self.msgs else (name + '.' + ty.split('.')[-1])
                        if sub not in self.msgs: sub = ty.replace(name.split('.')[0] + '.', name.split('.')[0] + '.')
                        v = self.decode(sub if sub in self.msgs else ty, v)
                elif ty == 'double' and wt == 1: v = struct.unpack('<d', struct.pack('<Q', v))[0]
                elif ty == 'float' and wt == 5: v = struct.unpack('<f', struct.pack('<I', v))[0]
                elif ty in ('int32', 'int64') and v >= 1 << 63: v -= 1 << 64
                elif ty == 'bool': v = bool(v)
                if rep: out.setdefault(nm, []).append(v)
                else: out[nm] = v
        except Exception as e:
            out['_err'] = str(e)
        return out
    def encode(self, name, d):
        f = {v[0]: (k, v[1], v[2]) for k, v in self.msgs[name].items()}; o = bytearray()
        for nm, val in d.items():
            fn, ty, rep = f[nm]
            for v in (val if rep else [val]):
                if ty in ('string', 'bytes'):
                    b = v.encode() if isinstance(v, str) else v; o += wv(fn << 3 | 2) + wv(len(b)) + b
                elif ty == 'double': o += wv(fn << 3 | 1) + struct.pack('<d', v)
                elif ty == 'float': o += wv(fn << 3 | 5) + struct.pack('<f', v)
                elif ty in ('fixed64',): o += wv(fn << 3 | 1) + struct.pack('<Q', v)
                elif ty in ('fixed32',): o += wv(fn << 3 | 5) + struct.pack('<I', v)
                elif isinstance(v, dict):
                    sub = ty if ty in self.msgs else name + '.' + ty.split('.')[-1]
                    b = self.encode(sub, v); o += wv(fn << 3 | 2) + wv(len(b)) + b
                else: o += wv(fn << 3) + wv(int(v))
        return bytes(o)
