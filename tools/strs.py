import sys, re
path = sys.argv[1]
pats = [p.lower() for p in sys.argv[2:]]
data = open(path, 'rb').read()
seen = set()
for m in re.finditer(rb'[\x20-\x7e]{5,200}', data):
    s = m.group().decode()
    sl = s.lower()
    if any(p in sl for p in pats) and s not in seen:
        seen.add(s); print(s)
for m in re.finditer(rb'(?:[\x20-\x7e]\x00){5,200}', data):
    s = m.group().decode('utf-16le')
    sl = s.lower()
    if any(p in sl for p in pats) and s not in seen:
        seen.add(s); print("W:", s)
