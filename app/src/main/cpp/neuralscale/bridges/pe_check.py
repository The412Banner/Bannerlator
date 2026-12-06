"""Check a built bridge DLL (bridges/build.sh). Reads the PE file itself, so it works with any toolchain.

pe_check.py DLL DEF SRC   x86-64 PE; its export names must be exactly the .def names plus SRC's
                          __declspec(dllexport) names; no import of a toolchain runtime DLL

Name rules follow the DroidDeck port's tools/upscale/bridges/pe.py (Droid-Deck/DroidDeck, GPL-3.0).
"""
import re
import struct
import sys
from pathlib import Path

# Toolchain runtime DLLs a Wine prefix does not have.
FORBIDDEN_IMPORTS = ('libunwind', 'libc++', 'libgcc_s', 'libwinpthread', 'libstdc++')


def def_names(path):
    names, exports = set(), False
    for line in Path(path).read_text().splitlines():
        line = line.split(';', 1)[0].strip()
        if not line:
            continue
        if line.upper() == 'EXPORTS':
            exports = True
        elif exports:
            names.add(line.split()[0].split('=', 1)[0])
    return names


def source_names(path):
    text = Path(path).read_text()
    return {re.findall(r'\w+', head)[-1] for head in re.findall(r'__declspec\(dllexport\)([^(;{]*)\(', text)}


def fail(msg):
    sys.exit(f'pe_check: {msg}')


def parse(dll):
    data = Path(dll).read_bytes()
    if data[:2] != b'MZ':
        fail(f'{dll}: not a PE file')
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    if data[pe:pe + 4] != b'PE\0\0':
        fail(f'{dll}: no PE signature')
    machine, nsect, _, _, _, opt_size, chars = struct.unpack_from('<HHIIIHH', data, pe + 4)
    if machine != 0x8664:
        fail(f'{dll}: machine {machine:#x}, want 0x8664 (x86-64)')
    if not chars & 0x2000:
        fail(f'{dll}: not a DLL image')
    opt = pe + 24
    if struct.unpack_from('<H', data, opt)[0] != 0x20b:
        fail(f'{dll}: not PE32+')
    ndirs = struct.unpack_from('<I', data, opt + 108)[0]
    dirs = [struct.unpack_from('<II', data, opt + 112 + 8 * i) for i in range(min(ndirs, 16))]
    sections = []
    for i in range(nsect):
        off = opt + opt_size + 40 * i
        vsize, va, rsize, rptr = struct.unpack_from('<IIII', data, off + 8)
        sections.append((va, max(vsize, rsize), rptr))

    def at(rva):
        for va, size, rptr in sections:
            if va <= rva < va + size:
                return rva - va + rptr
        fail(f'{dll}: RVA {rva:#x} outside every section')

    def cstr(rva):
        o = at(rva)
        return data[o:data.index(b'\0', o)].decode('ascii')

    exports = []
    if dirs and dirs[0][0]:
        e = at(dirs[0][0])
        # IMAGE_EXPORT_DIRECTORY: NumberOfNames at +24, AddressOfNames at +32
        nnames = struct.unpack_from('<I', data, e + 24)[0]
        names_rva = struct.unpack_from('<I', data, e + 32)[0]
        exports =[cstr(struct.unpack_from('<I', data, at(names_rva) + 4 * i)[0]) for i in range(nnames)]
    imports = []
    if len(dirs) > 1 and dirs[1][0]:
        o = at(dirs[1][0])
        while True:
            name_rva = struct.unpack_from('<I', data, o + 12)[0]
            if not name_rva:
                break
            imports.append(cstr(name_rva))
            o += 20
    return exports, imports


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    dll, definition, source = sys.argv[1:]
    exports, imports = parse(dll)
    if len(exports) != len(set(exports)):
        fail(f'{dll}: duplicate exports')
    found = set(exports)
    expected = def_names(definition) | source_names(source)
    missing, extra = sorted(expected - found), sorted(found - expected)
    if missing or extra:
        fail(f'{dll}: exports do not match {Path(definition).name}: missing {missing}, unexpected {extra}')
    bad = [i for i in imports if i.lower().startswith(FORBIDDEN_IMPORTS)]
    if bad:
        fail(f'{dll}: imports toolchain runtime DLLs {bad}')
    print(f'{Path(dll).name}: {len(found)} exports match {Path(definition).name}; imports {", ".join(imports)}')


if __name__ == '__main__':
    main()
