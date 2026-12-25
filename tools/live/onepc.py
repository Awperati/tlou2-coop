"""One-PC multiplayer test runner: one real game, the second player is coop_lan_sim.

    python tools/live/onepc.py CONFIG.json [TEST ...]      run the named tests (default: all)
    python tools/live/onepc.py CONFIG.json --restore       only put the saves back after an aborted run

Windows Python 3.9+, no packages. Copy onepc.example.json and fill in your paths. Every test gets a fresh game
process. The game must stay in front: this never takes the focus and never works around the game's focus check.
Results: PASS, FAIL (a check failed or the game crashed), BLOCKED (cannot be judged), NOT RUN.
"""
import contextlib, hashlib, json, os, re, shutil, struct, subprocess, sys, threading, time
from pathlib import Path


class Fail(Exception): pass
class Blocked(Exception): pass


# ---- files -----------------------------------------------------------------------------------------------------
def pe_timestamp(exe):
    with open(exe, 'rb') as f:
        head = f.read(4096)
    if head[:2] != b'MZ':
        raise Blocked(f'{exe} is not a program')
    at = struct.unpack_from('<I', head, 0x3C)[0]
    if head[at:at + 4] != b'PE\0\0':
        raise Blocked(f'{exe} has no PE header')
    return '%08X' % struct.unpack_from('<I', head, at + 8)[0]


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def fresh(path):
    """path, or path-2, path-3 ... if that exists."""
    path, n = Path(path), 1
    out = path
    while out.exists():
        n += 1
        out = path.with_name(f'{path.name}-{n}')
    return out


def files_of(root):
    root = Path(root)
    if root.is_file():
        return {'.': digest(root)}
    return {p.relative_to(root).as_posix(): digest(p) for p in sorted(root.rglob('*')) if p.is_file()}


class Saves:
    """Copies the configured files and folders before the batch and puts them back after it. The copy carries a
    marker until the restore is verified, so a killed runner is repaired by the next start or by --restore.
    Files a test left behind are moved to <work>/replaced, never deleted."""

    def __init__(self, paths, work):
        self.paths, self.work = [Path(p) for p in paths], Path(work)
        self.copy, self.marker = self.work / 'backup', self.work / 'restore-pending.json'

    def pending(self):
        return self.marker.exists()

    def backup(self):
        if self.pending():
            raise Blocked('an earlier run was not restored, use --restore')
        for p in self.paths:
            if not p.exists():
                raise Blocked(f'nothing to back up at {p}')
        if self.copy.exists():
            self.copy.rename(fresh(self.work / time.strftime('backup-until-%Y%m%d-%H%M%S')))
        self.copy.mkdir(parents=True)
        state = []
        for i, p in enumerate(self.paths):
            (shutil.copytree if p.is_dir() else shutil.copy2)(p, self.copy / str(i))
            want = files_of(p)
            if files_of(self.copy / str(i)) != want:
                raise Blocked(f'the copy of {p} differs')
            state.append({'path': str(p), 'files': want})
        tmp = self.marker.with_suffix('.tmp')
        tmp.write_text(json.dumps(state))
        tmp.replace(self.marker)

    def restore(self):
        if not self.pending():
            return
        aside = fresh(self.work / 'replaced' / time.strftime('%Y%m%d-%H%M%S'))
        for i, s in enumerate(json.loads(self.marker.read_text())):
            root, copy = Path(s['path']), self.copy / str(i)
            if files_of(copy) != s['files']:
                raise RuntimeError(f'backup {copy} is damaged, {root} left alone')
            now = files_of(root) if root.exists() else {}
            for name in now.keys() | s['files'].keys():
                if now.get(name) == s['files'].get(name):
                    continue
                target = root if name == '.' else root / name
                if name in now:
                    old = aside / str(i) / (root.name if name == '.' else name)
                    old.parent.mkdir(parents=True, exist_ok=True)
                    shutil.move(str(target), str(old))
                if name in s['files']:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(copy if name == '.' else copy / name, target)
            if files_of(root) != s['files']:
                raise RuntimeError(f'{root} is not identical after the restore')
        self.marker.unlink()


class Log:
    """The mod's log from the moment this was created. A game start renames the old log and opens a new file."""

    def __init__(self, path):
        self.path = Path(path)
        st = self.path.stat() if self.path.exists() else None
        self.file, self.start = (st.st_ino, st.st_size) if st else (None, 0)

    def lines(self):
        try:
            st = self.path.stat()
        except FileNotFoundError:
            return []
        if st.st_ino != self.file or st.st_size < self.start:
            self.file, self.start = st.st_ino, 0
        with open(self.path, 'rb') as f:
            f.seek(self.start)
            return f.read().decode('utf-8', 'replace').splitlines()


def second_player_ready(lines):
    """'player 1 ready' alone is not enough: the mod also prints it when the game returned no player (out 0)."""
    there = False
    for line in lines:
        if 'spawnplayer: index 1' in line:
            there = not re.search(r'\bout 0+\b', line)
        elif there and 'player 1 ready' in line:
            return True
    return False


# ---- Windows ---------------------------------------------------------------------------------------------------
class Windows:
    def __init__(self):
        import ctypes
        from ctypes import wintypes
        self.c, self.w = ctypes, wintypes
        self.u = ctypes.WinDLL('user32')
        self.u.GetForegroundWindow.restype = wintypes.HWND
        self.u.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
        self.u.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
        self.u.IsWindowVisible.argtypes = [wintypes.HWND]

    def pid_of(self, hwnd):
        pid = self.w.DWORD()
        self.u.GetWindowThreadProcessId(hwnd, self.c.byref(pid))
        return pid.value

    def front(self):
        return self.pid_of(self.u.GetForegroundWindow())

    def windows(self, pid):
        """Visible windows of this process."""
        found = []
        proc = self.c.WINFUNCTYPE(self.w.BOOL, self.w.HWND, self.w.LPARAM)

        def each(hwnd, _):
            if self.pid_of(hwnd) == pid and self.u.IsWindowVisible(hwnd):
                found.append(hwnd)
            return True
        self.u.EnumWindows(proc(each), 0)
        return found

    def close_windows(self, pid):
        """The X of each of them. In the crash report this does not send anything."""
        for hwnd in self.windows(pid):
            self.u.PostMessageW(hwnd, 0x10, 0, 0)

    def ps(self, command):
        r = subprocess.run(['powershell', '-NoProfile', '-Command', command], capture_output=True, text=True, timeout=60)
        if r.returncode:
            raise RuntimeError(r.stderr.strip()[:300])
        return r.stdout.strip()

    def running(self, names):
        return [n for n in self.ps('(Get-Process).Name').split() if n.lower() in {Path(x).stem.lower() for x in names}]

    def name(self, pid):
        return self.ps(f'(Get-Process -Id {int(pid)} -ErrorAction SilentlyContinue).Name; exit 0') or f'process {pid}'

    def crash_windows(self, game_pid):
        """Crash reporters of this game that show a window. The reporter itself always runs beside the game."""
        out = self.ps(f"Get-CimInstance Win32_Process -Filter \"ParentProcessId={int(game_pid)}\" | % {{ \"$($_.ProcessId) $($_.Name)\" }}")
        return [p for p in (int(l.split()[0]) for l in out.splitlines() if 'crs-handler' in l) if self.windows(p)]

    def slept_since(self, t):
        """Windows went to standby (event 42), for example because of heat."""
        return self.ps("@(Get-WinEvent -FilterHashtable @{LogName='System';Id=42;ProviderName='Microsoft-Windows-Kernel-Power';"
                       f"StartTime=(Get-Date '1970-01-01Z').AddSeconds({int(t)})}} -ErrorAction SilentlyContinue).Count; exit 0") not in ('', '0')

    def start(self, args, cwd, out=None):
        return subprocess.Popen(args, cwd=cwd, stdout=out, stderr=subprocess.STDOUT if out else None,
                                env={**os.environ, '__COMPAT_LAYER': 'RunAsInvoker'})


class Focus(threading.Thread):
    """Records when another program is in front of the game."""

    def __init__(self, win, pid):
        super().__init__(daemon=True)
        self.win, self.pid, self.lost, self.end = win, pid, None, threading.Event()
        self.first = None    # (clock time, program) of the first loss
        self.seconds = 0.0

    def run(self):
        while not self.end.wait(0.25):
            front, now = self.win.front(), time.time()
            if front != self.pid and self.lost is None:
                self.lost = now
                if self.first is None:
                    self.first = (time.strftime('%H:%M:%S'), front)
            elif front == self.pid and self.lost is not None:
                self.seconds += now - self.lost
                self.lost = None

    def text(self):
        if self.first is None:
            return ''
        s = self.seconds + (time.time() - self.lost if self.lost else 0)
        return f'focus lost at {self.first[0]} for {s:.0f} s ({self.win.name(self.first[1])})'


# ---- one game --------------------------------------------------------------------------------------------------
class Session:
    """What a test gets: game, log, commands and the simulated player."""

    def __init__(self, cfg, win, out):
        self.cfg, self.win, self.out = cfg, win, Path(out)
        self.dir = Path(cfg['game_dir'])
        self.limit = cfg['limits']
        self.game = self.focus = self.log = None
        self.sims, self.look_at = [], 0

    def check(self):
        """Every wait and every command goes through here."""
        if self.game.poll() is not None:
            raise Fail('the game is gone')
        if time.time() > self.look_at:      # asks PowerShell, so not at every step
            self.look_at = time.time() + 5
            if self.win.crash_windows(self.game.pid):
                raise Fail('the game crashed')
        if self.focus and self.focus.first:
            raise Blocked('focus')

    def sleep(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            self.check()
            time.sleep(min(1, max(0, end - time.time())))

    def until(self, what, test, seconds, error=Fail):
        end = time.time() + seconds
        while not test():
            self.check()
            if time.time() > end:
                raise error(f'{what}: not seen within {seconds} s')
            time.sleep(0.5)

    def do(self, *commands):
        """Commands for the mod (cmd.txt). They are read only while the game is in front."""
        self.check()
        f = self.dir / 'tlou2-coop' / 'cmd.txt'
        self.until('the mod reads commands', lambda: not f.exists(), 10, Blocked)
        tmp = f.with_suffix('.tmp')
        tmp.write_text('\n'.join(commands) + '\n')
        tmp.replace(f)

    def sim(self, *args, seconds):
        """Start the simulated player. It always gets an end of its own."""
        path = self.out / f'sim-{len(self.sims)}.txt'
        with open(path, 'wb') as f:
            p = self.win.start([self.cfg['simulator'], *args, '--seconds', str(seconds)], str(self.out), f)
        self.sims.append(p)
        self.until('the simulated player starts', lambda: path.stat().st_size > 0, 20, Blocked)
        return path

    def start(self):
        self.log = Log(self.dir / 'tlou2-coop.log')
        self.game = self.win.start([str(self.dir / self.cfg['exe']), *self.cfg.get('exe_args', [])], str(self.dir))
        end = time.time() + self.limit['start']
        while self.win.front() != self.game.pid or time.time() < end - self.limit['start'] + self.cfg['menu_after']:
            if self.game.poll() is not None:
                raise Blocked('the game ended while starting')
            if time.time() > end:
                raise Blocked('the game window is not in front')
            time.sleep(0.5)
        r = subprocess.run([str(self.dir / 'tlou2-coop' / 'coop_launcher.exe'), '--once', '--pid', str(self.game.pid)],
                           cwd=self.dir / 'tlou2-coop', capture_output=True, text=True, timeout=self.limit['attach'])
        (self.out / 'launcher.txt').write_text(r.stdout + r.stderr)
        if self.win.front() != self.game.pid:
            raise Blocked('the game window is not in front')
        self.focus = Focus(self.win, self.game.pid)
        self.focus.start()
        self.until('the mod is ready for input', lambda: any('virtual pad 0 connected' in l for l in self.log.lines()), 60, Blocked)
        self.sleep(self.cfg['input_after'])

    def load(self):
        """Menu input from the configuration, then the level and the second player."""
        for step in self.cfg['menu']:
            self.do(*step['do'])
            self.sleep(step['wait'])
        self.until('level loaded', lambda: any('local game resumed' in l for l in self.log.lines()), self.limit['load'], Blocked)
        self.sleep(self.cfg.get('settle', 6))

    def join(self, *args, seconds):
        out = self.sim(*args, seconds=seconds)
        self.until('second player ready', lambda: second_player_ready(self.log.lines()), self.limit['ready'], Blocked)
        return out

    def stop(self):
        """Ends only what this session started. Returns a problem or ''."""
        problem = ''
        for p in self.sims:
            if p.poll() is None:
                p.terminate()
                p.wait(10)
        if self.game:
            for pid in self.win.crash_windows(self.game.pid):
                self.win.close_windows(pid)
            for _ in range(3):
                if self.game.poll() is not None:
                    break
                self.win.close_windows(self.game.pid)
                with contextlib.suppress(subprocess.TimeoutExpired):
                    self.game.wait(12)
            if self.game.poll() is None:
                problem = 'the game did not close and was ended'
                self.game.kill()
                self.game.wait(20)
        if self.focus:
            self.focus.end.set()
        if self.log:
            (self.out / 'mod.log').write_text('\n'.join(self.log.lines()), encoding='utf-8')
        return problem


# ---- tests -----------------------------------------------------------------------------------------------------
def ready(s):
    """Load, let the simulated player join, stay 10 s."""
    s.load()
    s.join('follow', '127.0.0.1', seconds=120)
    s.sleep(10)


TESTS = {'ready': ready}


def run_one(cfg, win, out, test):
    """One test in a fresh game. Returns (result, reason, focus came back)."""
    out.mkdir(parents=True)
    s, started, back = Session(cfg, win, out), time.time(), True
    in_test = False
    try:
        try:
            s.start()
            in_test = True
            test(s)
            s.check()
            result = ('PASS', '')
        except Fail as e:
            result = ('FAIL' if in_test else 'BLOCKED', str(e))
        except Blocked as e:
            result = ('BLOCKED', str(e))
        if s.focus and s.focus.first and result[0] != 'PASS':    # a paused game explains every later failure
            result = ('BLOCKED', s.focus.text())
            end = time.time() + s.limit['focus']
            while s.focus.lost and time.time() < end and s.game.poll() is None:
                time.sleep(0.5)
            back = s.focus.lost is None
    finally:
        problem = s.stop()
    if win.slept_since(started):
        result = ('NOT RUN', 'Windows went to standby during the test')
    if problem:
        result = (result[0], '; '.join(filter(None, (result[1], problem))))
    return (*result, back)


def batch(cfg, names, win, run=run_one, say=print):
    """Preflight, tests, restore. Returns [(name, result, reason)]."""
    work = Path(cfg['work_dir'])
    exe = Path(cfg['game_dir']) / cfg['exe']
    out = fresh(work / time.strftime('run-%Y%m%d-%H%M%S'))
    results = []

    def note(name, result, reason=''):
        results.append((name, result, reason))
        say(f'{name}: {result}' + (f': {reason}' if reason else ''))

    saves = Saves(cfg['restore'], work)
    try:
        stamp = pe_timestamp(exe)
        if stamp != cfg['pe_timestamp'].upper():
            raise Blocked(f"{exe.name} has timestamp {stamp}, configured is {cfg['pe_timestamp']} ({cfg['version']})")
        busy = win.running([cfg['exe'], cfg['simulator'], 'coop_launcher.exe'])
        if busy:
            raise Blocked('already running: ' + ', '.join(busy))
        out.mkdir(parents=True)
        saves.backup()
    except Blocked as e:
        for n in names:
            note(n, 'BLOCKED', str(e))
        return results
    say(f"game {cfg['version']} ({stamp}), mod {digest(Path(cfg['game_dir']) / 'tlou2-coop' / 'coop.dll')[:12]}, output {out}")
    try:
        stopped = ''
        for n in names:
            if stopped:
                note(n, 'NOT RUN', stopped)
                continue
            for attempt in (1, 2):
                result, reason, back = run(cfg, win, out / f'{n}-{attempt}', TESTS[n])
                if not back or not reason.startswith('focus lost') or attempt == 2:
                    break
                say(f'{n}: {result}: {reason}; once more')
            note(n, result, reason)
            if not back:
                stopped = 'the focus did not come back'
            elif result == 'NOT RUN':
                stopped = reason
    finally:
        saves.restore()
        say('saves and configuration restored, identical')
        (out / 'result.json').write_text(json.dumps({'version': cfg['version'], 'pe_timestamp': stamp, 'results': results}, indent=1))
    return results


def main(argv):
    if not argv or argv[0].startswith('-'):
        print(__doc__)
        return 2
    cfg = json.loads(Path(argv[0]).read_text(encoding='utf-8'))
    win, saves = Windows(), Saves(cfg['restore'], cfg['work_dir'])
    if saves.pending() or '--restore' in argv:
        if win.running([cfg['exe']]):
            print('the game is still running, nothing restored')
            return 1
        saves.restore()
        print('saves and configuration restored, identical')
        if '--restore' in argv:
            return 0
    names = argv[1:] or list(TESTS)
    unknown = [n for n in names if n not in TESTS]
    if unknown:
        print('unknown test:', ', '.join(unknown), '- known:', ', '.join(TESTS))
        return 2
    return 0 if all(r == 'PASS' for _, r, _ in batch(cfg, names, win)) else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
