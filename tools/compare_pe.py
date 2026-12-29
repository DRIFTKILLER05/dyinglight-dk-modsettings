"""Compare two MSVC-built PE32/PE32+ DLLs/ASIs while masking only build-time stamps:
COFF TimeDateStamp, PE CheckSum, export/debug directory timestamps, CodeView GUID+age,
POGO/Repro debug records, and optional __DATE__/__TIME__ string literals embedded by
DK_ModSettings's startup log line.

Usage:
  python tools/compare_pe.py bin/version.dll <released>/version.dll
  python tools/compare_pe.py bin/DK_ModSettings.asi <released>/DK_ModSettings.asi
Exit code 0 = same build, 1 = different."""
import re
import struct
import sys

_DATE_RE = re.compile(rb"(?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) [ 123]\d 20\d\d\x00")
_TIME_RE = re.compile(rb"[012]\d:[0-5]\d:[0-5]\d\x00")


def masked(path: str) -> bytes:
    b = bytearray(open(path, "rb").read())
    pe = struct.unpack_from("<I", b, 0x3C)[0]
    nsec, = struct.unpack_from("<H", b, pe + 6)
    opt_size, = struct.unpack_from("<H", b, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from("<H", b, opt)
    dd_off = opt + (112 if magic == 0x20B else 96)  # PE32+ vs PE32
    sec_off = opt + opt_size
    secs = [
        struct.unpack_from("<IIII", b, sec_off + 40 * i + 8)
        for i in range(nsec)
    ]  # vsize, va, rawsize, raw

    def off(rva: int):
        for vs, va, rs, raw in secs:
            if va <= rva < va + max(vs, rs):
                return raw + rva - va
        return None

    # COFF TimeDateStamp & PE OptionalHeader CheckSum
    b[pe + 8 : pe + 12] = bytes(4)
    b[opt + 64 : opt + 68] = bytes(4)

    # Export directory TimeDateStamp
    exp_rva, = struct.unpack_from("<I", b, dd_off)
    if exp_rva and off(exp_rva) is not None:
        eo = off(exp_rva)
        b[eo + 4 : eo + 8] = bytes(4)

    # Debug directory entries (timestamps, RSDS GUID/age, POGO, Repro)
    dbg_rva, dbg_size = struct.unpack_from("<II", b, dd_off + 6 * 8)
    if dbg_rva and off(dbg_rva) is not None:
        d = off(dbg_rva)
        for i in range(dbg_size // 28):
            e = d + 28 * i
            b[e + 4 : e + 8] = bytes(4)
            typ, size, _, raw = struct.unpack_from("<IIII", b, e + 12)
            if typ == 2 and raw and b[raw : raw + 4] == b"RSDS":
                b[raw + 4 : raw + 24] = bytes(20)
            elif typ in (13, 16) and raw and size:
                b[raw : raw + size] = bytes(size)

    # Mask MSVC __DATE__ / __TIME__ string literals inside .rdata
    raw_bytes = bytes(b)
    for m in _DATE_RE.finditer(raw_bytes):
        b[m.start() : m.end() - 1] = b"MMM DD YYYY"
    for m in _TIME_RE.finditer(raw_bytes):
        b[m.start() : m.end() - 1] = b"HH:MM:SS"

    return bytes(b)


def main(a_path: str, b_path: str) -> int:
    a, b = masked(a_path), masked(b_path)
    diff = [i for i in range(min(len(a), len(b))) if a[i] != b[i]]
    if len(a) == len(b) and not diff:
        print(f"SAME BUILD: {a_path} == {b_path} ({len(a)} bytes; only build stamps differ)")
        return 0
    first = f", first at file offset 0x{diff[0]:x}" if diff else ""
    print(f"DIFFERENT: {a_path} ({len(a)} bytes) vs {b_path} ({len(b)} bytes), {len(diff)} bytes differ{first}")
    return 1


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1], sys.argv[2]))
