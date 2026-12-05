import sys, pefile, math, collections

def entropy(b):
    if not b: return 0
    c = collections.Counter(b); n = len(b)
    return -sum(v/n*math.log2(v/n) for v in c.values())

for path in sys.argv[1:]:
    print("=" * 80); print(path)
    pe = pefile.PE(path, fast_load=True)
    pe.parse_data_directories(directories=[
        pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_IMPORT'],
        pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT'],
        pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_TLS']])
    oh = pe.OPTIONAL_HEADER
    print(f"ImageBase {oh.ImageBase:#x} Entry {oh.AddressOfEntryPoint:#x} DllChars {oh.DllCharacteristics:#x}")
    sec_dir = oh.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_SECURITY']]
    print(f"Authenticode signature size: {sec_dir.Size}")
    for s in pe.sections:
        name = s.Name.rstrip(b'\0').decode(errors='replace')
        data = s.get_data()
        print(f"  {name:10} VA {s.VirtualAddress:#10x} VSz {s.Misc_VirtualSize:#10x} RawSz {s.SizeOfRawData:#10x} ent {entropy(data[:4_000_000]):.2f} flags {s.Characteristics:#x}")
    if hasattr(pe, 'DIRECTORY_ENTRY_TLS'):
        print("  TLS callbacks present")
    for attr in ('DIRECTORY_ENTRY_IMPORT', 'DIRECTORY_ENTRY_DELAY_IMPORT'):
        for e in getattr(pe, attr, []):
            dll = e.dll.decode()
            funcs = [i.name.decode() if i.name else f"#{i.ordinal}" for i in e.imports]
            interesting = [f for f in funcs if any(k in f for k in ('D3D12','DXGI','CreateDevice','Factory','OpenXR','xr','Debugger','LoadLibrary'))]
            print(f"  [{attr[16:]}] {dll} ({len(funcs)}) {interesting[:12]}")
