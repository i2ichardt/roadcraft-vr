"""Analyse camera-finder watch phases in rcvr.log: rank rotation blocks by how much they moved."""
import sys, re, math, collections
log = open(sys.argv[1], encoding='utf-8', errors='replace').read().splitlines()
scan = -1
cur_p = None
series = collections.defaultdict(list)   # (scan, P, addr, Roff) -> [(r0,r1,r2,c3,row3)]
paddr = {}
cams = collections.defaultdict(list)
for line in log:
    if 'Projection scan started' in line:
        scan += 1
    m = re.search(r'  s(\d\d) P(\d+) ([0-9A-F]+) a=', line)
    if m:
        cur_p = (scan, int(m.group(2)), m.group(3)); continue
    m = re.search(r'      R(\d) ([+-]\d+) r0\(([^)]*)\) r1\(([^)]*)\) r2\(([^)]*)\) c3\(([^)]*)\) row3\(([^)]*)\)', line)
    if m and cur_p:
        vals = [list(map(float, m.group(i).split())) for i in range(3, 8)]
        series[cur_p + (int(m.group(2)),)].append(vals)
    m = re.search(r'  s(\d\d) CAM(\d) ([0-9A-F]+) floats\[0..39\]: (.*)', line)
    if m:
        cams[(scan, m.group(3))].append([float(x) for x in m.group(4).split()])

def ang(a, b):  # angle between row vectors
    d = sum(x * y for x, y in zip(a, b)); d = max(-1, min(1, d)); return math.degrees(math.acos(d))
rows = []
for k, s in series.items():
    if len(s) < 5: continue
    rot = max(max(ang(s[0][0], x[0]), ang(s[0][2], x[2])) for x in s)
    tr_c3 = max(math.dist(s[0][3], x[3]) for x in s)
    tr_r3 = max(math.dist(s[0][4][:3], x[4][:3]) for x in s)
    rows.append((rot, tr_c3, tr_r3, k, s))
rows.sort(key=lambda r: -r[0])
print("scan P  addr              Roff  maxRotDeg  maxMove(c3)  maxMove(row3)  first r0 / r2 / row3")
for rot, a, b, k, s in rows[:40]:
    print(f"{k[0]:4d} P{k[1]:<3d}{k[2]} {k[3]:+5d}  {rot:8.1f}  {a:11.2f}  {b:12.2f}   {s[0][0]} / {s[0][2]} / {s[0][4]}")
print("\nCamera objects (SetFov this): floats that changed during watch")
for (sc, addr), smp in cams.items():
    ch = [i for i in range(40) if max(x[i] for x in smp) - min(x[i] for x in smp) > 1e-3]
    print(f"scan {sc} CAM {addr}: {len(smp)} samples; changing indices {ch}")
    print("   first:", smp[0][:40])
