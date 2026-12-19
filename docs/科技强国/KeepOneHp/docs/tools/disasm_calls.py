"""Disassemble one function and name every call target via the IL2CPP dump.

Usage: python disasm_calls.py 0x12D8600 0x800
The dump must be a probe_*.txt with lines ending in "// RVA: 0x... ".
"""
import os
import re
import struct
import sys

from capstone import Cs, CS_ARCH_X86, CS_MODE_64

GAME = r"A:\AzurPromilia\AzurPromilia_Game\GameAssembly.dll"
DUMP = r"B:\AzurPromiliaFree\docs\科技强国\.temp\hudtrack-old-dumps\probe_full.txt"


def sections(path):
    data = open(path, "rb").read()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    n = struct.unpack_from("<H", data, pe + 6)[0]
    optsz = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    base = struct.unpack_from("<Q", data, opt + 24)[0]
    sec = opt + optsz
    out = []
    for i in range(n):
        o = sec + i * 40
        name = data[o:o + 8].rstrip(b"\0").decode(errors="replace")
        vs, va, rs, rp = struct.unpack_from("<IIII", data, o + 8)
        out.append((name, va, vs, rp, rs))
    return data, base, out


def load_names(path):
    names = {}
    rx = re.compile(r"// RVA: 0x([0-9A-Fa-f]+) ")
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = rx.search(line)
            if not m:
                continue
            rva = int(m.group(1), 16)
            head = line.split(";")[0].strip()
            head = head[head.find(" ") + 1:] if " " in head else head
            paren = head.find("(")
            if paren > 0:
                head = head[:paren]
            parts = head.split(".")
            names.setdefault(rva, ".".join(parts[-2:]) if len(parts) >= 2 else head)
    return names


def main():
    rva = int(sys.argv[1], 0)
    size = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x400
    data, base, secs = sections(GAME)
    off = None
    for name, va, vs, rp, rs in secs:
        if va <= rva < va + max(vs, rs):
            off = rp + (rva - va)
            break
    if off is None:
        raise SystemExit("rva not mapped")
    names = load_names(DUMP) if os.path.exists(DUMP) else {}
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    code = data[off:off + size]
    print("RVA 0x%X VA 0x%X" % (rva, base + rva))
    for ins in md.disasm(code, base + rva):
        target = None
        if ins.mnemonic in ("call", "jmp") and ins.operands:
            op = ins.operands[0]
            if op.type == 2:  # IMM
                target = op.imm
        if target is not None:
            trva = target - base
            label = names.get(trva, "")
            print("0x%X  %-6s 0x%X  %s" % (ins.address, ins.mnemonic, trva, label))
        else:
            print("0x%X  %-6s %s" % (ins.address, ins.mnemonic, ins.op_str))
        if ins.mnemonic == "ret":
            break


main()
