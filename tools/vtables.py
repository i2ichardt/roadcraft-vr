"""Find 8-byte absolute pointers to target RVAs in data sections (vtable entries), then dump
the surrounding vtable (contiguous pointers into .text).
Usage: python vtables.py <exe> <rva_hex> [...]"""
import sys, struct, pefile
exe = sys.argv[1]; targets = [int(x, 16) for x in sys.argv[2:]]
pe = pefile.PE(exe, fast_load=True)
base = pe.OPTIONAL_HEADER.ImageBase
raw = open(exe, 'rb').read()
text = next(s for s in pe.sections if s.Name.startswith(b'.text'))
tlo, thi = base + text.VirtualAddress, base + text.VirtualAddress + text.Misc_VirtualSize
def is_code(v): return tlo <= v < thi
for s in pe.sections:
    name = s.Name.rstrip(b'\0').decode()
    if name not in ('.rdata', '.data'): continue
    d = raw[s.PointerToRawData:s.PointerToRawData + s.SizeOfRawData]
    for t in targets:
        needle = struct.pack('<Q', base + t)
        i = d.find(needle)
        while i >= 0:
            if i % 8 == 0:
                # walk back/forward over contiguous code pointers to get vtable bounds
                b = i
                while b >= 8 and is_code(struct.unpack_from('<Q', d, b - 8)[0]): b -= 8
                e = i
                while e + 8 <= len(d) and is_code(struct.unpack_from('<Q', d, e)[0]): e += 8
                vt_rva = s.VirtualAddress + b
                print(f"target {t:#x} in {name} vtable @RVA {vt_rva:#x}, slot {(i-b)//8}, {(e-b)//8} entries")
                # RTTI locator precedes the vtable (may be absent)
                for k in range(b, e, 8):
                    v = struct.unpack_from('<Q', d, k)[0]
                    print(f"   [{(k-b)//8:3d}] {v-base:#x}" + ("   <== target" if v == base + t else ""))
            i = d.find(needle, i + 1)
