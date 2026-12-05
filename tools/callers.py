"""Find direct call (E8) and jmp (E9 / 0F 8x) references to target RVAs in .text.
Usage: python callers.py <exe> <rva_hex> [...]"""
import sys, re, struct, pefile, bisect
exe = sys.argv[1]; targets = {int(x, 16) for x in sys.argv[2:]}
pe = pefile.PE(exe, fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXCEPTION']])
funcs = sorted((e.struct.BeginAddress, e.struct.EndAddress) for e in pe.DIRECTORY_ENTRY_EXCEPTION)
starts = [f[0] for f in funcs]
text = next(s for s in pe.sections if s.Name.startswith(b'.text'))
data = open(exe, 'rb').read()[text.PointerToRawData:text.PointerToRawData + text.SizeOfRawData]
va = text.VirtualAddress
def func_of(r):
    i = bisect.bisect_right(starts, r) - 1
    return funcs[i] if i >= 0 and funcs[i][0] <= r < funcs[i][1] else None
for m in re.finditer(rb'[\xe8\xe9]', data):
    p = m.start()
    if p + 5 > len(data): break
    dst = va + p + 5 + struct.unpack_from('<i', data, p + 1)[0]
    if dst in targets:
        r = va + p
        f = func_of(r)
        print(f"{'call' if data[p]==0xe8 else 'jmp '} at {r:#x} -> {dst:#x}  (in func {f[0]:#x}-{f[1]:#x})" if f else f"at {r:#x} -> {dst:#x}")
for m in re.finditer(rb'\x0f[\x80-\x8f]', data):
    p = m.start()
    if p + 6 > len(data): break
    dst = va + p + 6 + struct.unpack_from('<i', data, p + 2)[0]
    if dst in targets:
        r = va + p; f = func_of(r)
        print(f"jcc  at {r:#x} -> {dst:#x}  (in func {f[0]:#x}-{f[1]:#x})" if f else f"jcc at {r:#x}")
