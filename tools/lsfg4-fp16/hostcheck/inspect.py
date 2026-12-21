#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline check of an LSFG shader cache (version 2) for the LSFG 4 modules.

  inspect.py shaders.cache [--val spirv-val] [--dump DIR]

For each LSFG 4 module (ids 401-432 and the half-precision copies at 0x10000 + id) it prints the
descriptor bindings in binding order with their kind (uniform buffer / sampler / sampled image /
storage image), checks them against the LSFG 4 shader table (LSFG4-Android lsfg4/graph.cpp kSpecs,
the order its descriptor layout uses: buffers, samplers, sampled, storage), lists the declared
capabilities, and runs spirv-val (--target-env vulkan1.2) when --val is given.
"""
import struct
import subprocess
import sys
import tempfile
import os

# (id, sampled, storage, buffers, samplers, onlySecondSampler) - LSFG4-Android graph.cpp:24-36.
SPECS = [
    (401, 1, 8, 1, 2, True), (402, 1, 3, 0, 2, True), (403, 4, 2, 0, 2, False),
    (404, 13, 1, 1, 2, False), (405, 9, 3, 0, 2, False), (406, 3, 4, 0, 1, False),
    (407, 4, 4, 0, 1, False), (408, 4, 4, 0, 1, False), (409, 4, 4, 0, 1, False),
    (410, 5, 1, 0, 2, False), (411, 9, 4, 0, 2, False), (412, 4, 4, 0, 1, False),
    (413, 4, 4, 0, 1, False), (414, 4, 4, 0, 1, False), (415, 5, 1, 0, 2, False),
    (416, 1, 2, 0, 1, False), (417, 2, 2, 0, 1, False), (418, 4, 2, 0, 1, False),
    (419, 2, 4, 0, 1, False), (420, 6, 4, 0, 1, False), (421, 4, 4, 0, 1, False),
    (422, 10, 2, 0, 2, False), (423, 2, 2, 0, 1, False), (424, 2, 2, 0, 1, False),
    (425, 2, 2, 0, 1, False), (426, 4, 2, 0, 2, False), (427, 4, 2, 0, 1, False),
    (428, 3, 2, 0, 1, False), (429, 2, 2, 0, 1, False), (430, 2, 2, 0, 1, False),
    (431, 2, 2, 0, 1, False), (432, 4, 4, 0, 2, True),
]
FP16_BASE = 0x10000
FP31_BASE = 0x20000
CAPS = {1: "Shader", 9: "Float16", 10: "Float64", 11: "Int64", 22: "Int16", 39: "Int8",
        49: "StorageImageExtendedFormats", 50: "ImageQuery", 51: "DerivativeControl",
        55: "StorageImageReadWithoutFormat", 56: "StorageImageWriteWithoutFormat",
        4433: "StorageBuffer16BitAccess", 4434: "UniformAndStorageBuffer16BitAccess", 4435: "StoragePushConstant16",
        4436: "StorageInputOutput16", 5345: "VulkanMemoryModel", 5346: "VulkanMemoryModelDeviceScope",
        5379: "DemoteToHelperInvocation"}


def read_cache(path):
    b = open(path, "rb").read()
    magic, version, _, _, count, variant = struct.unpack_from("<IIQQII", b, 0)
    assert magic == 0x4C534642, "not an LSFG cache"
    off = 32
    ext = None
    if version >= 2:
        ext = struct.unpack_from("<IIII", b, off)
        off += 16
    mods = {}
    for _ in range(count):
        mid, wc = struct.unpack_from("<II", b, off)
        off += 8
        mods[mid] = list(struct.unpack_from("<%dI" % wc, b, off))
        off += wc * 4
    return version, variant, ext, mods


def reflect(w):
    """[(binding, kind)] in binding order, and the capability list."""
    kinds = {}
    ptr = {}
    var = {}
    bind = {}
    caps = []
    i = 5
    while i < len(w):
        n = w[i] >> 16
        op = w[i] & 0xFFFF
        if op == 17:
            caps.append(CAPS.get(w[i + 1], str(w[i + 1])))
        elif op == 26:
            kinds[w[i + 1]] = "SMP"
        elif op == 25:
            kinds[w[i + 1]] = "STO" if w[i + 7] == 2 else "SAM"
        elif op == 30:
            kinds[w[i + 1]] = "UBO"
        elif op == 32 and n == 4:
            ptr[w[i + 1]] = w[i + 3]
        elif op == 59:
            var[w[i + 2]] = w[i + 1]
        elif op == 71 and n == 4 and w[i + 2] == 33:
            bind[w[i + 1]] = w[i + 3]
        elif op == 54:
            break
        i += n
    out = []
    for vid, b in bind.items():
        out.append((b, kinds.get(ptr.get(var.get(vid)), "?")))
    out.sort()
    return out, caps


def expected(spec):
    _, sam, sto, buf, smp, only2 = spec
    kinds = ["UBO"] * buf + ["SMP"] * (1 if only2 else smp) + ["SAM"] * sam + ["STO"] * sto
    return list(enumerate(kinds))


def main():
    args = sys.argv[1:]
    val = None
    dump = None
    if "--val" in args:
        val = args[args.index("--val") + 1]
    if "--dump" in args:
        dump = args[args.index("--dump") + 1]
        os.makedirs(dump, exist_ok=True)
    version, variant, ext, mods = read_cache(args[0])
    print("cache version %d, 3.1 variant %d, ext %s, %d modules" % (version, variant, ext, len(mods)))
    bad = 0
    for precision, base in (("fp32", 0), ("fp16", FP16_BASE)):
        found = 0
        for spec in SPECS:
            mid = base + spec[0]
            if mid not in mods:
                continue
            found += 1
            w = mods[mid]
            got, caps = reflect(w)
            ok = got == expected(spec)
            line = "%s %d: %d words, spirv %x, bindings %s, caps %s" % (
                precision, spec[0], len(w), w[1], "OK" if ok else "MISMATCH %s" % got, ",".join(caps))
            if val:
                with tempfile.NamedTemporaryFile(suffix=".spv", delete=False) as f:
                    f.write(struct.pack("<%dI" % len(w), *w))
                r = subprocess.run([val, "--target-env", "vulkan1.2", f.name], capture_output=True, text=True)
                os.unlink(f.name)
                line += ", spirv-val %s" % ("ok" if r.returncode == 0 else "FAIL: " + (r.stdout + r.stderr).strip().splitlines()[0])
                if r.returncode != 0:
                    bad += 1
            if dump:
                open(os.path.join(dump, "%s_%d.spv" % (precision, spec[0])), "wb").write(struct.pack("<%dI" % len(w), *w))
            if not ok:
                bad += 1
            print(line)
        print("%s: %d of 32 modules" % (precision, found))
    # Half-precision copies of the 3.1 chain (cache version 3): same bindings as the full-precision
    # module, valid SPIR-V.
    found = 0
    for base_id in [255, 256] + list(range(280, 303)):
        hid = FP31_BASE + base_id
        if hid not in mods:
            continue
        found += 1
        got, caps = reflect(mods[hid])
        want, _ = reflect(mods[base_id])
        ok = got == want
        line = "fp16-3.1 %d: %d words (full %d), spirv %x, bindings %s, caps %s" % (
            base_id, len(mods[hid]), len(mods[base_id]), mods[hid][1], "same as full" if ok else "DIFFER %s vs %s" % (got, want), ",".join(caps))
        if val:
            with tempfile.NamedTemporaryFile(suffix=".spv", delete=False) as f:
                f.write(struct.pack("<%dI" % len(mods[hid]), *mods[hid]))
            r = subprocess.run([val, "--target-env", "vulkan1.2", f.name], capture_output=True, text=True)
            os.unlink(f.name)
            line += ", spirv-val %s" % ("ok" if r.returncode == 0 else "FAIL: " + (r.stdout + r.stderr).strip().splitlines()[0])
            if r.returncode != 0:
                bad += 1
        if not ok:
            bad += 1
        print(line)
    print("fp16-3.1: %d of 25 modules" % found)
    print("problems: %d" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
