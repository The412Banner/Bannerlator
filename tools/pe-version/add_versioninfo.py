#!/usr/bin/env python3
"""Add a VERSIONINFO resource to an existing, already-linked PE file without relinking it.

For prebuilt Windows binaries we ship but do not build (app/src/main/assets/winhandler.exe):
the code and data sections stay byte for byte as they are; one .rsrc section is appended after
the last section and the resource data directory points at it. The PE checksum is recomputed.

    llvm-objcopy --strip-all in.exe stripped.exe          # debug sections + COFF symbol table
    x86_64-w64-mingw32-windres tools/pe-version/winhandler.rc -O res -o ver.res
    python3 tools/pe-version/add_versioninfo.py stripped.exe ver.res out.exe

Refuses a file that already has resources, still has a COFF symbol table, carries data after its
last section, or has no room in its headers for one more section entry.
"""
import struct
import sys

RT_VERSION = 16


def align(v, a):
    return (v + a - 1) // a * a


def read_res(path):
    """The (language, data) of the single RT_VERSION entry of a .res file."""
    d = open(path, 'rb').read()
    pos, found = 0, []
    while pos + 8 <= len(d):
        data_size, header_size = struct.unpack_from('<II', d, pos)
        h = pos + 8

        def ident(p):
            if struct.unpack_from('<H', d, p)[0] == 0xFFFF:
                return struct.unpack_from('<H', d, p + 2)[0], p + 4
            e = p
            while struct.unpack_from('<H', d, e)[0]:
                e += 2
            return d[p:e].decode('utf-16-le'), e + 2

        rtype, h = ident(h)
        _name, h = ident(h)
        h = align(h, 4)
        _dver, _mflags, lang = struct.unpack_from('<IHH', d, h)
        start = pos + header_size
        if rtype == RT_VERSION:
            found.append((lang, d[start:start + data_size]))
        pos = align(start + data_size, 4)
    if len(found) != 1:
        sys.exit(f"{path}: expected exactly one VERSIONINFO resource, found {len(found)}")
    return found[0]


def rsrc_section(rva, lang, blob):
    """Resource tree type 16 -> name 1 -> lang -> data, laid out for a section at `rva`."""
    def directory(entry_id, offset):
        return struct.pack('<IIHHHH', 0, 0, 0, 0, 0, 1) + struct.pack('<II', entry_id, offset)
    out = directory(RT_VERSION, 0x80000000 | 0x18)    # 0x00 root
    out += directory(1, 0x80000000 | 0x30)             # 0x18 type
    out += directory(lang, 0x48)                       # 0x30 name -> data entry
    out += struct.pack('<IIII', rva + 0x58, len(blob), 0, 0)   # 0x48 data entry
    return out + blob                                  # 0x58 data


def pe_checksum(d, checksum_off):
    total = 0
    for i in range(0, len(d) - len(d) % 2, 2):
        if i in (checksum_off, checksum_off + 2):
            continue
        total += d[i] | (d[i + 1] << 8)
        total = (total & 0xFFFF) + (total >> 16)
    if len(d) % 2:
        total += d[-1]
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + len(d)) & 0xFFFFFFFF


def main(src, res, dst):
    d = bytearray(open(src, 'rb').read())
    pe = struct.unpack_from('<I', d, 0x3C)[0]
    if d[pe:pe + 4] != b'PE\0\0':
        sys.exit(f"{src}: not a PE file")
    nsec, _ts, symptr, nsym, optsz = struct.unpack_from('<HIIIH', d, pe + 6)
    if symptr or nsym:
        sys.exit(f"{src}: still has a COFF symbol table (strip it first)")
    opt = pe + 24
    magic = struct.unpack_from('<H', d, opt)[0]
    if magic not in (0x10B, 0x20B):
        sys.exit(f"{src}: unknown optional header magic {magic:#x}")
    sect_align, file_align = struct.unpack_from('<II', d, opt + 32)
    size_of_headers = struct.unpack_from('<I', d, opt + 60)[0]
    dd = opt + (112 if magic == 0x20B else 96)
    if struct.unpack_from('<II', d, dd + 2 * 8) != (0, 0):
        sys.exit(f"{src}: already has a resource directory")
    table = opt + optsz
    if table + (nsec + 1) * 40 > size_of_headers:
        sys.exit(f"{src}: no room in the headers for another section")
    if any(d[table + nsec * 40:table + (nsec + 1) * 40]):
        sys.exit(f"{src}: the slot after the section table is not empty")

    end_va = end_raw = 0
    for i in range(nsec):
        vs, va, rs, ro = struct.unpack_from('<IIII', d, table + i * 40 + 8)
        end_va = max(end_va, va + max(vs, rs))
        if rs:
            end_raw = max(end_raw, ro + rs)
    if len(d) != end_raw:
        sys.exit(f"{src}: {len(d) - end_raw} bytes after the last section (overlay); refusing")

    lang, blob = read_res(res)
    rva = align(end_va, sect_align)
    data = rsrc_section(rva, lang, blob)
    raw_size = align(len(data), file_align)
    raw_ptr = align(end_raw, file_align)

    struct.pack_into('<8sIIIIIIHHI', d, table + nsec * 40, b'.rsrc', len(data), rva, raw_size, raw_ptr,
                     0, 0, 0, 0, 0x40000040)  # INITIALIZED_DATA | MEM_READ
    struct.pack_into('<H', d, pe + 6, nsec + 1)
    init_data = struct.unpack_from('<I', d, opt + 8)[0]
    struct.pack_into('<I', d, opt + 8, init_data + raw_size)
    struct.pack_into('<I', d, opt + 56, align(rva + len(data), sect_align))  # SizeOfImage
    struct.pack_into('<II', d, dd + 2 * 8, rva, len(data))
    d += b'\0' * (raw_ptr - len(d))
    d += data + b'\0' * (raw_size - len(data))
    struct.pack_into('<I', d, opt + 64, pe_checksum(d, opt + 64))
    open(dst, 'wb').write(d)
    print(f"{dst}: .rsrc at RVA {rva:#x}, {len(data)} bytes (VERSIONINFO lang {lang:#x}), {len(d)} bytes total")


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:])
