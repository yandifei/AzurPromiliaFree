import struct, sys
from capstone import Cs, CS_ARCH_X86, CS_MODE_64

DLL = r"A:\AzurPromilia\AzurPromilia_Game\GameAssembly.dll"

def sections(path):
    data = open(path, "rb").read()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    optsz = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    base = struct.unpack_from("<Q", data, opt + 24)[0]
    sec = opt + optsz
    out = []
    for i in range(nsec):
        o = sec + i * 40
        name = data[o:o + 8].rstrip(b"\0").decode(errors="replace")
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        out.append((name, vaddr, vsize, rawptr, rawsize))
    return data, base, out

def rva_to_off(secs, rva):
    for name, vaddr, vsize, rawptr, rawsize in secs:
        if vaddr <= rva < vaddr + max(vsize, rawsize):
            return rawptr + (rva - vaddr)
    raise SystemExit("rva not mapped: 0x%x" % rva)

def main():
    rva = int(sys.argv[1], 0)
    size = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x200
    data, base, secs = sections(DLL)
    off = rva_to_off(secs, rva)
    code = data[off:off + size]
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = False
    print("RVA 0x%X VA 0x%X" % (rva, base + rva))
    for ins in md.disasm(code, base + rva):
        print("0x%X  %-8s %s" % (ins.address, ins.mnemonic, ins.op_str))
        if ins.mnemonic == "ret":
            # stop after a return followed by padding
            pass

main()
