"""Attach trace.exe to busy.exe again and again; the program must survive every time. Run with Windows Python: test_trace_windows.py [ROUNDS] [TRACE]"""
import subprocess, sys, threading
from pathlib import Path
out = Path(__file__).resolve().parent / 'out'; rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 10; trace = sys.argv[2] if len(sys.argv) > 2 else str(out / 'trace.exe')
bad = right = stuck = 0; codes = set()
for _ in range(rounds):
    p = subprocess.Popen([str(out / 'busy.exe'), '6'], stdout=subprocess.PIPE, text=True); pid, base, at = p.stdout.readline().split()
    t = subprocess.Popen([trace, pid, base, str(out / 'busy.exe'), '1', at + ',4'], stdout=subprocess.PIPE, text=True)
    try: r = t.communicate(timeout=40)[0]
    except subprocess.TimeoutExpired: stuck += 1; p.kill(); r = t.communicate()[0]
    right += '[rcx+0x30]' in r; rest = p.communicate()[0]
    if 'alive' not in rest: bad += 1; codes.add(hex(p.returncode & 0xFFFFFFFF))
print(f'{rounds} rounds: {right} found the instruction, {bad} ended the program {sorted(codes)}, {stuck} got stuck'); print(r[:300]); sys.exit(bad + stuck > 0 or right < rounds)
