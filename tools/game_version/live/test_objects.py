"""Starts fake_game with the known layout of 1.0, for tests."""
import contextlib, os, subprocess
import discover as d
from exe import MOD, copy_to, exe_path


@contextlib.contextmanager
def start(tmp):
    fake = tmp / 'fake_game'; subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-O1', f'-I{MOD}/src', str(d.ROOT / 'live/fake_game.cpp'), '-o', str(fake)], check=True)
    o = dict(name=40, crouch=5232, jump=656, parents=60, handle=8, spawner=48, id=148, components=d.ExeInfo('1.0').components, players=0x411a510, nameFn=0x1000, crouchFn=0x1000, jumpFn=0x1000)
    g = subprocess.Popen([str(fake), exe_path('1.0'), *(f'{k}={v}' for k, v in o.items())], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try: yield g.pid, g.stdout.readline().strip()
    finally: g.stdin.close(); g.wait()
