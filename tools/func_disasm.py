"""Disassemble the function(s) containing given RVAs, using .pdata for bounds and MSVC dumpbin.
Usage: python func_disasm.py <exe> <dumpbin.exe> <rva_hex> [<rva_hex> ...]
"""
import sys, bisect, subprocess, pefile

exe, dumpbin, rvas = sys.argv[1], sys.argv[2], [int(x, 16) for x in sys.argv[3:]]
pe = pefile.PE(exe, fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXCEPTION']])
funcs = sorted((e.struct.BeginAddress, e.struct.EndAddress) for e in pe.DIRECTORY_ENTRY_EXCEPTION)
starts = [f[0] for f in funcs]
base = pe.OPTIONAL_HEADER.ImageBase
done = set()
for rva in rvas:
    i = bisect.bisect_right(starts, rva) - 1
    b, e = funcs[i]
    # chained unwind info splits functions into fragments; extend to the next fragment boundary
    if (b, e) in done:
        continue
    done.add((b, e))
    print(f"==== RVA {rva:#x} in function {b:#x}-{e:#x} (size {e-b})")
    out = subprocess.run([dumpbin, "/nologo", "/disasm:nobytes", f"/range:{base+b:#x},{base+e:#x}", exe],
                         capture_output=True, text=True).stdout
    for line in out.splitlines():
        if line.strip().startswith("0000"):
            print(line.strip())
