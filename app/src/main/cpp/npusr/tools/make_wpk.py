#!/usr/bin/env python3
"""Turn a trained network (PyTorch state dict: cin, conv.N, cout; leaky ReLU 0.1) into the INT8 model file npusr.c loads.

usage: make_wpk.py <net.pt> <out.wpk> <calibration.npz>
calibration.npz: array "x", N x H x W x 3 uint8, typical low-resolution frames (activation ranges are read from them).
"""
import struct, sys
import numpy as np, torch, torch.nn.functional as F

LEAK, PAD0, H, W = 0.1, 1056, 540, 960
APP_IN, APP_OUT, NATIVE, U8, S8_AXIS, S32_AXIS, CONV, PRELU = 0, 1, 2, 3, 9, 10, 1, 10
MAGIC = 0x314B505734525346


class Pack:
    def __init__(s): s.t, s.o, s.p = [], [], bytearray()

    def add(s, kind, dims, scale=1.0, offset=0, data=b"", axis=None):
        while len(s.p) % 16: s.p.append(0)
        off = len(s.p); s.p += data
        if axis is not None:
            while len(s.p) % 4: s.p.append(0)
            s.p += np.asarray(axis, "<f4").tobytes()
        s.t.append((len(s.t), kind, list(dims) + [1] * (4 - len(dims)), len(dims), scale, offset, off, len(data)))
        return len(s.t) - 1

    def op(s, kind, ins, out, p=(0, 0, 0, 0)): s.o.append((kind, (list(ins) + [0, 0, 0])[:3], len(ins), out, p))

    def conv(s, x, in_scale, w, b, out):
        w, b = w.astype(np.float64), b.astype(np.float64)
        sw = np.maximum(np.abs(w).reshape(len(w), -1).max(1), 1e-6) / 127
        qw = np.clip(np.round(w / sw[:, None, None, None]), -127, 127).astype(np.int8).transpose(2, 3, 1, 0)
        sb = sw * in_scale
        wi = s.add(S8_AXIS, qw.shape, data=qw.tobytes(), axis=sw)
        bi = s.add(S32_AXIS, [len(b)], data=np.round(b / sb).astype("<i4").tobytes(), axis=sb)
        s.op(CONV, [x, wi, bi], out, (1, 1, 1, 0))


def main():
    sd = {k: v.float() for k, v in torch.load(sys.argv[1], map_location="cpu").items()}
    n = len({k.split(".")[1] for k in sd if k.startswith("conv.")})
    layers = [("cin.weight", "cin.bias")] + [(f"conv.{i}.weight", f"conv.{i}.bias") for i in range(n)]
    y = torch.from_numpy(np.load(sys.argv[3])["x"]).permute(0, 3, 1, 2).float() / 255
    def rng(v):
        v = v.numpy()[:, :, ::3, ::3]
        return min(float(np.percentile(v, 0.005)), 0.0), max(float(np.percentile(v, 99.995)), 1e-3)
    g = Pack()
    x = g.add(APP_IN, [1, H, W, 4], 1 / 255); xs = 1 / 255
    alpha = g.add(U8, [1], LEAK / 255, 0, bytes([255]))
    with torch.no_grad():
        for k, (wk, bk) in enumerate(layers):
            w, b = sd[wk], sd[bk]
            c = F.conv2d(y, w, b, padding=1); y = F.leaky_relu(c, LEAK)
            if k == 0: w = torch.cat([w, torch.zeros_like(w[:, :1])], 1)  # RGBA in, alpha ignored
            for v, name in ((c, "conv"), (y, "act")):
                lo, hi = rng(v); sc = (hi - lo) / 255; t = g.add(NATIVE, [1, H, W, w.shape[0]], sc, int(round(lo / sc)))
                if name == "conv": g.conv(x, xs, w.numpy(), b.numpy(), t)
                else: g.op(PRELU, [x, alpha], t)
                x, xs = t, sc
        c = F.conv2d(y, sd["cout.weight"], sd["cout.bias"], padding=1)
    ds = 2 * max(float(np.percentile(np.abs(c.numpy()[:, :, ::2, ::2]), 99.99)), 0.05) / 255
    out = g.add(APP_OUT, [1, H, W, 12], ds, -128)
    g.conv(x, xs, sd["cout.weight"].numpy(), sd["cout.bias"].numpy(), out)
    while len(g.p) % 16: g.p.append(0)
    b = bytearray(struct.pack("<QIIIIIIIIIIffII", MAGIC, 1, H, W, 4, H, W, 12, len(g.t), len(g.o), 0, 1 / 255, ds, out, len(g.p))) + bytes(PAD0)
    for i, k, d, r, sc, of, do, dn in g.t: b += struct.pack("<IIIIIIIfiII", i, k, *d, r, sc, of, do, dn)
    for k, ins, ni, o, p in g.o: b += struct.pack("<IIIIIIIIII", k, *ins, ni, o, *p)
    open(sys.argv[2], "wb").write(b + g.p)
    print(f"{sys.argv[2]}: {len(b) + len(g.p)} bytes, {len(layers) + 1} layers, detail scale {ds:.6f}")


main()
