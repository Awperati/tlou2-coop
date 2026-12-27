"""After the mod source changed: follow the lines named in data/positions.json by their text. Takes out and lists what is gone; add new uses by hand."""
import json, sys
from pathlib import Path
D = Path(__file__).resolve().parent.parent / 'data/positions.json'; S = D.parents[3] / 'src'; J = json.loads(D.read_text()); moved = 0; gone = []
L = {p.name: p.read_text(errors='replace').split('\n') for p in [*S.glob('mod/*.cpp'), *S.glob('vm/*.cpp')]}
for k, v in J.items():
    keep = []; used = set()
    for f, i, b, t in v:
        hit = [n for n, l in enumerate(L[f], 1) if l.strip()[:len(t)] == t and n not in used]
        if not hit: gone.append((k, f, i, t)); continue
        n = min(hit, key=lambda n: abs(n - i)); moved += n != i; keep.append([f, n, b, t])
        used.add(n) if sum(x[3] == t and x[2] == b for x in v) > 1 else None
    J[k] = keep
D.write_text(json.dumps(J, indent=1)); print(moved, 'moved,', len(gone), 'gone', *gone, sep='\n'); sys.exit(bool(gone))
