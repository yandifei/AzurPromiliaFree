import os, re, struct, sys

DLL = r"A:\AzurPromilia\AzurPromilia_Game\GameAssembly.dll"
DUMP = r"B:\AzurPromiliaFree\docs\科技强国\.temp\hudtrack-old-dumps\probe_full.txt"
IMAGE_BASE = 0x180000000


def pe(data):
    e = struct.unpack_from("<I", data, 0x3C)[0]
    n = struct.unpack_from("<H", data, e + 6)[0]
    optsz = struct.unpack_from("<H", data, e + 20)[0]
    opt = e + 24
    base = struct.unpack_from("<Q", data, opt + 24)[0]
    sec = opt + optsz
    out = []
    for i in range(n):
        o = sec + i * 40
        name = data[o:o + 8].rstrip(b"\0").decode(errors="replace")
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        out.append((name, vaddr, vsize, rawptr, rawsize))
    return base, out


def main():
    target_rva = int(sys.argv[1], 0)
    data = open(DLL, "rb").read()
    base, secs = pe(data)
    target_va = base + target_rva
    hits = []
    for name, vaddr, vsize, rawptr, rawsize in secs:
        if name not in (".text", "il2cpp"):
            continue
        code = data[rawptr:rawptr + rawsize]
        for i in range(len(code) - 5):
            if code[i] != 0xE8:
                continue
            rel = struct.unpack_from("<i", code, i + 1)[0]
            src_va = base + vaddr + i
            if src_va + 5 + rel == target_va:
                hits.append(vaddr + i)
    print("calls to RVA 0x%X: %d" % (target_rva, len(hits)))
    # method map from dump
    methods = []
    names = {}
    if os.path.exists(DUMP):
        rx = re.compile(r"// RVA: 0x([0-9A-Fa-f]+) ")
        with open(DUMP, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = rx.search(line)
                if m:
                    rva = int(m.group(1), 16)
                    methods.append(rva)
                    head = line.split(";")[0].strip()
                    head = head[head.find(" ") + 1:] if " " in head else head
                    paren = head.find("(")
                    if paren > 0:
                        head = head[:paren]
                    parts = head.split(".")
                    names.setdefault(rva, ".".join(parts[-2:]) if len(parts) >= 2 else head)
    methods = sorted(set(methods))
    import bisect
    for rva in sorted(hits):
        idx = bisect.bisect_right(methods, rva) - 1
        start = methods[idx] if idx >= 0 else 0
        print("  caller RVA 0x%X  (method 0x%X %s +0x%X)" %
            (rva, start, names.get(start, "?"), rva - start))


main()
