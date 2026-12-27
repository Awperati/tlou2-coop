"""Test the debugger against fake_code (small functions of the real 1.0 exe on invented objects) and trace.py against a temporary copy. No real game."""
import os, shutil, signal, subprocess, sys, tempfile, time
from pathlib import Path
from discover import ROOT
from exe import MOD, copy_to, exe_path

fails = 0
def check(ok, what, more=''):
    global fails; fails += not ok; print('  PASS ' if ok else '  FAIL ', what, '' if ok else more)
exe = exe_path('1.0'); out = ROOT / 'live/out'; T = str(out / 'trace')
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp); fake = tmp / 'fake_code'; CXX = os.environ.get('CXX', 'clang++')
    subprocess.run([CXX, '-std=c++20', '-O1', '-Wall', '-Wextra', f'-I{MOD}/src', str(ROOT / 'live/fake_code.cpp'), '-o', str(fake), '-pthread'], check=True)
    g = subprocess.Popen([str(fake), exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True); base, *at = g.stdout.readline().split()
    def count(): g.stdin.write('\n'); g.stdin.flush(); return int(g.stdout.readline())
    def alive(): time.sleep(.2); a = count(); time.sleep(.2); return g.poll() is None and count() > a
    def run(*a): return [l.split('\t') for l in subprocess.run([T, *map(str, a)], capture_output=True, text=True).stdout.splitlines()]
    try:
        r = run(g.pid, base, exe, 2, *(x + ',4' for x in at)); hit = {x[1]: x[3:7] for x in r if x[0] == 'hit'}; done = r[-1]
        check(len(hit) == len([x for x in r if x[0] == 'hit']) == 3 and hit.get('0') == ['0x148481d', '40', 'sure', 'read'], 'compare in a loop: right instruction and number', r)
        check(hit.get('1') == ['0x133d6c4', '16', 'likely', 'read'], 'an instruction that overwrites its own address is found', r)
        check(hit.get('2') == ['0x2a8fbb', '32', 'sure', 'read'], 'a call through a class table is found', r)
        check(int(done[3]) > 0 and done[2] == '0', 'a block copy outside the game code is only counted', r)
        check(alive(), 'the program keeps running after the watch, with threads that come and go')
        p = subprocess.Popen([T, str(g.pid), base, exe, '60', at[0] + ',4'], stdout=subprocess.PIPE, text=True); p.stdout.readline(); time.sleep(.3); p.send_signal(signal.SIGINT)
        check(p.communicate(timeout=10)[0].rstrip().endswith('stopped') and alive(), 'stopping early removes the watchpoints')
        bad = [run(g.pid, base, exe, 2, f'{int(at[0], 16) + 1:x},4'), run(g.pid, base, '/dev/null', 2, at[0] + ',4'), run(2**22 + 1, base, exe, 2, at[0] + ',4'), run(g.pid, base, exe, 999, at[0] + ',4')]
        check(all(b[0][0] == 'error' for b in bad) and alive(), 'wrong address, exe, process or time is refused', bad)
        work = copy_to(tmp / 'copy'); places = work / 'data/found-places.tsv'; before = places.read_text()
        def script(*a, pid=g.pid, b=base): return subprocess.run([sys.executable, str(work / 'live/trace.py'), '--pid', str(pid), '--base', b, '--seconds', '1', *a], capture_output=True, text=True, env={**os.environ, 'MEMREAD': str(out / 'memread'), 'TRACE': T})
        r = script('--at', at[1], '--id', 'StateMachine+16'); check(r.returncode == 0 and 'FOUND  0x133d6c4' in r.stdout and places.read_text() == before, 'trace.py shows the place and writes nothing without --write', r)
        r = script('--at', at[1], '--id', 'StateMachine+16', '--write'); check(places.read_text() == before + 'StateMachine+16\t0x133d6b0\t0x133d6c4\tdebugger\n', 'with --write the place is stored once', r)
        r = script('--at', at[1], '--id', 'StateMachine+16', '--write'); check(places.read_text().count('0x133d6c4') == 1, 'a known place is not stored again', r)
        r = script('--at', at[0], '--id', 'MeshEntry+24', '--write'); check(r.returncode == 1 and 'other  0x148481d' in r.stdout and 'MeshEntry' not in places.read_text(), 'code that uses another number is not accepted', r)
    finally:
        if g.poll() is not None: check(False, f'the program ended with {g.returncode}')
        g.stdin.close(); g.wait(10)
    # finding the objects by itself: the fake game holds spawners, but no code uses them
    from test_objects import start
    table = tmp / 'copy/src/version/table.txt'; table.write_text(table.read_text() + 'T\tEntitySpawner+48\t48' + '\t48?' * (table.read_text().count('\nV\t') - 1) + '\n')   # as if it had no rule
    with start(tmp) as (pid, b):
        r = script('--only', 'EntitySpawner+48', pid=pid, b=b); check(r.returncode == 1 and 'watching 4 objects' in r.stdout and '0 accesses' in r.stdout, 'trace.py finds the objects by itself; no use means still open', r)
print('TRACE TEST', 'FAILED' if fails else 'PASSED'); sys.exit(fails != 0)
