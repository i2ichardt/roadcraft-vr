"""Find code locations that reference given strings via RIP-relative LEA (x64)."""
import sys, pefile, re, struct
path = sys.argv[1]; targets = sys.argv[2:]
pe = pefile.PE(path, fast_load=True)
base = pe.OPTIONAL_HEADER.ImageBase
data = open(path, 'rb').read()
text = next(s for s in pe.sections if s.Name.startswith(b'.text'))
tb = data[text.PointerToRawData:text.PointerToRawData + text.SizeOfRawData]
def off2rva(off):
    for s in pe.sections:
        if s.PointerToRawData <= off < s.PointerToRawData + s.SizeOfRawData:
            return off - s.PointerToRawData + s.VirtualAddress
for t in targets:
    i = data.find(t.encode() + b'\0')
    if i < 0: print(t, "not found"); continue
    srva = off2rva(i)
    print(f"'{t}' at RVA {srva:#x}")
    # scan for lea r64, [rip+rel32]: (48|4C) 8D modrm(00 xxx 101) rel32
    for m in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]', tb):
        p = m.start()
        rel = struct.unpack_from('<i', tb, p + 3)[0]
        insn_rva = text.VirtualAddress + p
        if insn_rva + 7 + rel == srva:
            print(f"   xref at RVA {insn_rva:#x} (VA {base+insn_rva:#x})")
