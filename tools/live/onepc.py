"""One-PC multiplayer test runner: one real game, the second player is coop_lan_sim.

    python tools/live/onepc.py CONFIG.json [TEST ...]      run these tests; also: host, client (default: all)
    python tools/live/onepc.py CONFIG.json --restore       only put the saves back after an aborted run

    --fresh   every test gets a game start of its own. Slow, but no test can influence another one
    --find    after a failure behind other tests: is it the test itself, or which earlier test causes it?

Windows Python 3.9+, no packages. Copy onepc.example.json and fill in your paths. Tests with the same settings share
one game, in a fixed order, restarts last. After anything but a PASS the rest goes on in a new game.
The game must stay in front: this never takes the focus and never works around the game's focus check.
Results: PASS, FAIL (a check failed or the game crashed), BLOCKED (cannot be judged), NOT RUN.
"""
import contextlib, hashlib, json, math, os, re, shutil, struct, subprocess, sys, threading, time
from pathlib import Path


class Fail(Exception): pass
class Blocked(Exception): pass


NOTICE = 3      # s. The mod looks every 2 s whether the partner is there; a faster return leaves no 'partner back' line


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
        self.mark = 0       # lines() starts here

    def lines(self):
        for tries in range(26):     # right after a game start another program can hold the new file for a moment
            try:
                return self.read()
            except FileNotFoundError:
                return []
            except PermissionError:
                if tries == 25:
                    raise
                time.sleep(0.2)

    def read(self):
        st = self.path.stat()
        if st.st_ino != self.file or st.st_size < self.start:
            self.file, self.start = st.st_ino, 0
        with open(self.path, 'rb') as f:
            f.seek(self.start)
            return f.read().decode('utf-8', 'replace').splitlines()[self.mark:]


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
    """What a test gets: game, log, commands and the simulated player. Several tests can use one after another."""

    def __init__(self, cfg, win, out):
        self.cfg, self.win, self.out, self.dir_out = cfg, win, Path(out), Path(out)      # of the test, of the game
        self.dir = Path(cfg['game_dir'])
        self.limit = cfg['limits']
        self.game = self.focus = self.log = None
        self.sims, self.notes, self.settings = [], [], {}
        self.old_crashes = self.crash_files()
        self.loaded = self.body = self.had_body = False     # level loaded, second player exists, existed before this test

    def begin(self, out):
        """The next test in this game: the last partner is gone, log and files start anew."""
        if self.sims:
            self.end_sims()
            self.until('the last partner is gone', lambda: self.count(self.gone) >= self.count(self.joined), 20, Blocked)
            self.sleep(NOTICE)
        self.out, self.notes, self.had_body, self.sims = Path(out), [], self.body, []
        self.out.mkdir(parents=True)
        if self.log:
            self.log.mark += len(self.log.lines())

    def crash_files(self):
        return set(Path(self.cfg['crash_dir']).glob('*.mdmp'))

    def dead(self):
        """Why the game is over, or ''. The crash file is there at once; the report window can come much later."""
        new = self.crash_files() - self.old_crashes
        if new:
            return 'the game crashed: ' + ', '.join(sorted(f.name for f in new))
        return 'the game is gone' if self.game.poll() is not None else ''

    def check(self):
        """Every wait and every command goes through here."""
        dead = self.dead()
        if dead:
            raise Fail(dead)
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

    def sim(self, *args, seconds, go=True):
        """Start the simulated player. It always gets an end of its own. go=False: its schedule waits for the file go-N."""
        path, starts = self.out / f'sim-{len(self.sims)}.txt', self.out / f'go-{len(self.sims)}'
        if go:
            starts.touch()
        with open(path, 'wb') as f:
            p = self.win.start([self.cfg['simulator'], *args, '--seconds', str(seconds), '--go', str(starts)], str(self.out), f)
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
        """Menu input from the configuration, then the level. Nothing to do if an earlier test did it."""
        if self.loaded:
            return
        for step in self.cfg['menu']:
            self.do(*step['do'])
            self.sleep(step['wait'])
        self.until('level loaded', lambda: any('local game resumed' in l for l in self.log.lines()), self.limit['load'], Blocked)
        self.sleep(self.cfg.get('settle', 6))
        self.loaded = True

    def join(self, *args, seconds):
        """The simulated player joins. Its schedule starts when the second player is ready."""
        out = self.sim(*args, seconds=seconds, go=False)
        if self.body:
            self.until('second player driven again', lambda: self.count(self.joined) and self.count('partner back, clone drive on'), 30, Blocked)
        else:
            self.until('second player ready', lambda: second_player_ready(self.log.lines()), self.limit['ready'], Blocked)
            self.body = True
        (self.out / f'go-{len(self.sims) - 1}').touch()
        return out

    @property
    def client(self):
        return self.settings.get('Mode') == 'client'

    @property
    def joined(self):
        return 'joined as slot 1' if self.client else 'player 1 joined'

    @property
    def gone(self):
        return 'player 0 left' if self.client else 'player 1 left'

    def partner(self, mode, *numbers):
        """Arguments for the simulated player in the other role."""
        return ('host' + mode, *numbers) if self.client else (mode, *numbers, '127.0.0.1')

    def count(self, text, start=0):
        return sum(text in line for line in self.log.lines()[start:])

    def expect(self, text, n):
        got = self.count(text)
        if got != n:
            raise Fail(f"'{text}' is in the log {got} times instead of {n}")

    def expect_one_body(self):
        """She was created once. The game sometimes refuses the first try (out 0); the mod then tries again."""
        made = [not re.search(r'\bout 0+\b', line) for line in self.log.lines() if 'spawnplayer: index 1' in line]
        if made.count(False):
            self.note(f'{made.count(False)} refused creations')
        if made.count(True) != (0 if self.had_body else 1):
            raise Fail(f'she was created {made.count(True)} times')

    def leave(self):
        """The simulated player disappears without a goodbye, like after a crash."""
        start = len(self.log.lines())
        self.sims[-1].terminate()
        self.sims[-1].wait(10)
        self.until('the mod notices that the partner left', lambda: self.count(self.gone, start) == 1, 20)
        self.sleep(NOTICE)

    def native(self, name, *args):
        """Calls a script function of the game (address from 'natives' in the configuration), returns its raw result."""
        rva = self.cfg['natives'][name].lower()     # as the mod prints it
        start = len(self.log.lines())
        self.do(' '.join(['native !' + rva, *map(str, args)]))
        found = lambda: next((l for l in self.log.lines()[start:] if f'native {rva}(' in l), '')
        self.until(f'answer of {name}', found, 10, Blocked)
        m = re.search(r'-> 0x([0-9a-f]+)', found())
        if not m:
            raise Blocked(f'{name} failed: {found()}')
        return int(m[1], 16)

    def health(self, npc):
        return struct.unpack('<f', struct.pack('<I', self.native('health', 'sid:' + npc) & 0xFFFFFFFF))[0]

    def yes(self, name, npc):
        """alive or in_combat of this enemy, asked from the game itself."""
        return bool(self.native(name, 'sid:' + npc) & 0xFF)

    def said(self, out, pattern, seconds):
        """Waits until the simulated player printed this."""
        self.until(f"simulated player: '{pattern}'", lambda: re.search(pattern, out.read_text()), seconds)

    def not_yet(self, out, text):
        """The schedule of the simulated player starts with this. It must still lie ahead."""
        if text in out.read_text():
            raise Blocked('she was ready too late for the schedule')

    def note(self, text):
        """Measured values, for the report."""
        self.notes.append(text)

    def end_sims(self):
        """With a goodbye, so that the mod need not wait 10 s for a lost partner."""
        for f in self.out.glob('go-*'):
            f.unlink()
        for p in self.sims:
            with contextlib.suppress(subprocess.TimeoutExpired):
                p.wait(3)
            if p.poll() is None:
                p.terminate()
                p.wait(10)

    def stop(self):
        """Ends only what this session started. Returns a problem or ''."""
        problem = ''
        self.end_sims()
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
            self.log.mark = 0
            (self.dir_out / 'mod.log').write_text('\n'.join(self.log.lines()), encoding='utf-8')
        return problem


# ---- reading the log -------------------------------------------------------------------------------------------
def own_spot(lines):
    """(x, y, z, yaw) of the local player from the newest 'player pos' line, or None."""
    for line in reversed(lines):
        m = re.search(r'player pos (\S+) (\S+) (\S+) yaw (\S+)', line)
        if m:
            return tuple(map(float, m.groups()))
    return None


def body_spots(lines):
    """Where the second player's body really is: [(x, y, z)]. The mod writes it while she is within 5 m."""
    found = (re.search(r'clonepos: .* partner \((\S+) (\S+) (\S+)\)', line) for line in lines)
    return [tuple(map(float, m.groups())) for m in found if m]


def along(spot, start, heading):
    """(way along the line, distance beside it) in metres."""
    dx, dz = spot[0] - start[0], spot[2] - start[2]
    s, c = math.sin(heading), math.cos(heading)
    return dx * s + dz * c, abs(dx * c - dz * s)


def hands(lines):
    """[(weapon id, rounds in the clip, reloading)] of the second player, each time the game changed it."""
    found = (re.search(r'combat: clone weapon ([0-9a-f]{16}) clip (-?\d+)/-?\d+(.*) grenade', line) for line in lines)
    return [(int(m[1], 16), int(m[2]), 'reloading' in m[3]) for m in found if m]


def put_away(held, start):
    """Where in hands() she first has no weapon, from start on. The game can draw it again 0.3 s later."""
    return next((i for i in range(start, len(held)) if not held[i][0]), None)


def network_id(name):
    """How the mod names an enemy on the network: FNV-1a of its spawner name."""
    h = 0xcbf29ce484222325
    for c in name.encode():
        h = (h ^ c) * 0x100000001b3 % 2 ** 64
    return f'{h:016x}'


def stance_steps(lines):
    """[(her stance, wanted stance)] each time the mod presses a button to change it. 0 stand, 1 crouch, 2 prone."""
    found = (re.search(r'clonestance: clone (\d), other player (\d)', line) for line in lines)
    return [(int(m[1]), int(m[2])) for m in found if m]


# ---- tests -----------------------------------------------------------------------------------------------------
def ready(s):
    """Load, let the simulated player join, stay 10 s."""
    s.load()
    s.join('follow', '127.0.0.1', seconds=120)
    s.sleep(10)


def connection(s):
    """Join, leave, join again. The second player must exist once, not twice."""
    s.load()
    s.join(*s.partner('follow'), seconds=200)
    s.expect(s.joined, 1)
    s.leave()
    start = len(s.log.lines())
    s.sim(*s.partner('follow'), seconds=100)
    s.until('second join', lambda: s.count(s.joined, start) == 1, 20)
    s.until('she is driven again', lambda: s.count('partner back, clone drive on', start) == 1, 20)
    s.sleep(10)
    if not body_spots(s.log.lines()[start:]):
        raise Fail('no position of the second player after the second join')
    s.expect_one_body()
    s.expect(s.gone, 1)


def movement(s):
    """The partner walks 2.5 m up and down. Her body must do the same without being moved by a correction."""
    s.load()
    s.until('own position', lambda: own_spot(s.log.lines()), 15, Blocked)
    x, y, z, yaw = own_spot(s.log.lines())
    first, way = (x + 2 * math.sin(yaw), y - s.cfg['line_drop'], z + 2 * math.cos(yaw)), yaw    # ahead of us, free ground
    line = [f'{v:.2f}' for v in (*first, way, 2.5, 1.25)]     # 8 s for both ways
    s.join(*s.partner('line', *line), '--at', '0.5', 'stand', seconds=150)
    s.sleep(8)      # she is put on her spot first
    start = len(s.log.lines())
    s.sleep(26)
    lines = s.log.lines()[start:]
    spots = [along(p, first, way) for p in body_spots(lines)]
    if not spots:
        raise Fail('no position of the second player')
    low, high, beside = min(p[0] for p in spots), max(p[0] for p in spots), max(p[1] for p in spots)
    turns = sum(1 for a, b in zip(spots, spots[1:]) if (a[0] < 1.25) != (b[0] < 1.25))
    snaps = sum('snapped' in line for line in lines)
    s.note(f'way {low:.2f} to {high:.2f} m, beside {beside:.2f} m, passes {turns}, corrections {snaps}, {len(spots)} positions')
    limit = s.cfg['limits']
    if max(abs(low), abs(high - 2.5)) > limit['line_end'] or beside > limit['line_beside'] or turns < 4 or snaps:
        raise Fail('she did not walk the line')


def stance(s):
    """Crouch, stand, prone, stand. Each step shows the stance she really had when the next one began."""
    s.load()
    s.join(*s.partner('follow'), '--at', '3', 'crouch', '--at', '9', 'stand', '--at', '15', 'prone', '--at', '23', 'stand', seconds=130)
    out = s.out / 'sim-0.txt'
    s.not_yet(out, ' crouch')
    start = len(s.log.lines())
    s.until('schedule done', lambda: out.read_text().count(' stand') == 2, 90, Blocked)
    s.sleep(8)
    steps = stance_steps(s.log.lines()[start:])
    s.note(f'steps {steps}')
    if steps != [(0, 1), (1, 0), (0, 2), (2, 0), (1, 0)]:     # from prone the game goes through crouch
        raise Fail('she did not take every stance at the first try')


def near(what, got, want):
    if abs(got - want) > 1:
        raise Fail(f'{what} is {got:.1f} instead of {want:.1f}')


def enemies(s):
    """The game is host: hits, a kill and an alert reported by the partner reach the enemies and go back to the partner."""
    a, b = s.cfg['enemies'][:2]
    s.load()
    out = s.join(*s.partner('follow'), '--hit', a, '30', '5', '--hit', a, '500', '13', '--alert', b, '21', seconds=140)
    s.not_yet(out, 'reported a')
    full = s.health(a)
    if not s.yes('alive', a) or s.yes('in_combat', b):
        raise Blocked('the enemies are not in the state this test needs')
    s.said(out, r'reported a 30\.0 hit', 60)
    s.sleep(3)
    left = s.health(a)
    s.note(f'health {full:.0f} to {left:.0f}')
    near('health after a hit for 30', left, full - 30)
    s.said(out, rf'enemy {network_id(a)} health {left:.1f}', 5)
    s.said(out, r'reported a 500\.0 hit', 30)
    s.sleep(3)
    if s.yes('alive', a):
        raise Fail('the enemy survived a deadly hit of the partner')
    s.said(out, rf'enemy {network_id(a)} health 0\.0 dead', 5)
    s.said(out, r'reported a 0\.0 hit', 30)
    s.until('the enemy is in combat', lambda: s.yes('in_combat', b), 10)


def enemies_client(s):
    """The game is client: health, alert and death come from the host, own hits go to the host."""
    a = s.cfg['enemies'][0]
    s.load()
    out = s.join(*s.partner('follow'), '--enemy', a, '60', '35', '--combat', '20', '35', seconds=140)
    s.sleep(2)
    near('health the host sent', s.health(a), 60)
    if s.yes('in_combat', a):
        raise Blocked('the enemy is in combat already')
    s.native('set_health', 'sid:' + a, hex(struct.unpack('<I', struct.pack('<f', 40.0))[0]))
    s.said(out, rf'hit {network_id(a)} for 20\.0', 10)
    s.sleep(3)
    near("health after the host's answer", s.health(a), 60)
    s.until('the enemy is in combat', lambda: s.yes('in_combat', a), 60)
    s.until('the enemy is dead', lambda: not s.yes('alive', a), 40)


def pause(s):
    """The partner pauses for 10 s, then we do. Each side must follow the other, and nothing may bounce back."""
    s.load()
    out = s.join(*s.partner('follow'), '--pause', '3', '13', seconds=130)
    s.not_yet(out, 'sent pause')
    told = len(re.findall(r'slot \d resumed', out.read_text()))    # at the join the game says once how it stands
    start = len(s.log.lines())
    s.said(out, 'sent pause', 60)
    s.until('our game pauses', lambda: s.count('m7: local game paused', start) == 1, 5)
    s.said(out, 'sent resume', 20)
    s.until('our game goes on', lambda: s.count('m7: local game resumed', start) == 1, 5)
    s.sleep(3)
    if re.search(r'slot \d paused', out.read_text()):
        raise Fail("the partner's own pause was sent back")
    if len(re.findall(r'slot \d resumed', out.read_text())) != told:
        raise Fail("the partner's own resume was sent back")
    before = out.read_text()
    s.do('press start')
    s.said(out, r'slot \d paused', 10)
    s.sleep(3)
    s.do('press b')
    s.until('the partner hears that we go on', lambda: re.search(r'slot \d resumed', out.read_text()[len(before):]), 10)


def pause_all(s):
    """[sync] Pause = all: the game goes on behind our menu and stops only while the partner's menu is open too."""
    s.load()
    out = s.join(*s.partner('follow'), '--pause', '8', '16', '--pausemode', '2', seconds=130)
    s.not_yet(out, 'sent pause')
    start = len(s.log.lines())
    s.do('press start')
    s.until('the game goes on behind our menu', lambda: s.count('behind our menu the game goes on', start) == 1, 5)
    s.said(out, 'sent pause', 60)
    s.until('both paused: the game stops', lambda: s.count('behind our menu the game stands still', start) == 1, 5)
    s.said(out, 'sent resume', 20)
    s.until('the partner goes on, so do we', lambda: s.count('behind our menu the game goes on', start) == 2, 5)
    s.do('press b')
    s.until('our menu is closed', lambda: s.count('our pause menu is closed', start) == 1, 5)


class Fight:
    """For the tests with [sync] Pause = all: enemies that really attack our player, and a partner who acts when the test says so."""
    def __init__(self, s, *extra):
        self.s, self.names = s, s.cfg['enemies']
        self.path = s.out / f'orders-{len(s.sims)}.txt'
        self.path.touch()
        s.load()
        self.out = s.join(*s.partner('follow'), '--orders', str(self.path), '--pausemode', '2', *extra, seconds=600)
        self.living = [n for n in self.names if s.yes('alive', n)]
        if s.client:
            self.partner(*(f'enemy {n} 100' for n in self.living))
        s.sleep(2)

    def partner(self, *orders):
        with self.path.open('a', newline='\n') as f:
            f.write(''.join(o + '\n' for o in orders))

    def kill(self, *names):
        """The partner kills these on their PC."""
        self.partner(*(f'enemy {n} 0' if self.s.client else f'hit {n} 1000' for n in names))

    def dead(self, *names):
        return not any(self.s.yes('alive', n) for n in names)

    def hp(self):
        return self.s.health('player')

    def attack(self, name):
        """Puts our player 5 m in front of this enemy and makes it hunt them."""
        s, start = self.s, len(self.s.log.lines())
        s.do('npcstate ' + name)
        spot = lambda: next((m for l in s.log.lines()[start:] if (m := re.search(r'npcstate: .* pos (\S+) (\S+) (\S+)', l))), None)
        s.until('position of the enemy', spot, 10, Blocked)
        x, y, z = map(float, spot().groups())
        s.until('own position', lambda: own_spot(s.log.lines()), 15, Blocked)
        ox, _, oz, _ = own_spot(s.log.lines())
        way = math.atan2(x - ox, z - oz)
        s.do(f'goto {x - 5 * math.sin(way):.2f} {y + 0.3:.2f} {z - 5 * math.cos(way):.2f} {way:.2f}')
        s.sleep(2)
        s.do(f'native !63DDD0 sid:{name} sid:player 3')
        s.until('the enemy is in combat', lambda: s.yes('in_combat', name), 20, Blocked)

    def menu(self):
        start = len(self.s.log.lines())
        self.s.do('press start')
        self.s.until('our menu is open', lambda: self.s.count('our pause menu is open', start), 6)

    def hurt(self, seconds, most=None):
        """Health lost in this time, or until it is this much."""
        lost, last, end = 0, self.hp(), time.time() + seconds
        while time.time() < end and (most is None or lost < most):
            self.s.sleep(0.5)
            now = self.hp()
            lost, last = lost + max(0, last - now), now
        return lost


def menu_fight(s):
    """[sync] Pause = all: an enemy attacks us while we are in the pause menu and the partner kills it. It must be dead here too and stop."""
    f = Fight(s)
    if len(f.living) < 2:
        raise Blocked('not enough living enemies')
    f.attack(f.living[0])
    f.menu()
    before = f.hurt(60, 1)
    if not before:
        raise Blocked('nobody hit us behind the menu')
    s.note(f'lost {before:.0f} health behind the menu')
    f.kill(*f.living)
    s.until('they are dead here too', lambda: f.dead(*f.living), 5)
    s.sleep(2)                                      # bullets already in the air
    start = len(s.log.lines())
    after = f.hurt(10)
    hits = re.findall(r"attack: player, '([^']+)' \(player -1\) -> 'Player'", '\n'.join(s.log.lines()[start:]))
    s.note(f"{after:.0f} in 10 s after the kill, attacks by {', '.join(sorted(set(hits))) or 'nobody'}")
    if set(hits) & set(f.living):
        raise Fail('a killed enemy still attacks us')
    if after and not hits:
        raise Fail(f'{after:.0f} health lost and the log names no attacker')
    s.do('press b')
    s.sleep(3)
    if not f.dead(*f.living):
        raise Fail('an enemy is alive again after the menu')


def menu_stopped(s):
    """[sync] Pause = all: what the partner reports while both games stand still counts, at the latest when the game goes on."""
    f = Fight(s)
    if not f.living:
        raise Blocked('no living enemy')
    hit, *rest = f.living
    f.menu()
    start = len(s.log.lines())
    f.partner('pause 1')
    s.until('the game stands still', lambda: s.count('behind our menu the game stands still', start), 5)
    if rest:
        f.kill(rest[0])
    f.partner(f'enemy {hit} 60' if s.client else f'hit {hit} 40')
    s.sleep(3)
    f.partner('pause 0')
    s.until('the game goes on', lambda: s.count('behind our menu the game goes on', start), 5)
    s.sleep(2)
    near('health after a hit during the stop', s.health(hit), 60)
    if rest and not f.dead(rest[0]):
        raise Fail('an enemy killed during the stop lives on')
    s.note(f"hit counted, kill {'counted' if rest else 'NOT TESTED'}")
    s.do('press b')
    s.sleep(1)


def menu_downed(s):
    """[sync] Pause = all: knocked down while in the pause menu; the partner can help us up."""
    f = Fight(s, '--downed', '--show')
    f.menu()
    start = len(s.log.lines())
    s.do(f'hurt {s.cfg["enemies"][0]} 500')
    s.until('we are knocked down', lambda: s.count('downed: knocked down', start) == 1, 5)
    s.said(f.out, r'got.* down=1', 5)
    f.partner('help')
    s.until('the partner helps us up', lambda: s.count('downed: picked up by the partner', start) == 1, 12)
    f.partner('help-off')
    s.do('press b')
    s.sleep(4)


def menu_restart(s):
    """[sync] Pause = all: the partner's side restarts from the checkpoint while we are in the pause menu. We must restart too."""
    f = Fight(s)
    f.menu()
    start = len(s.log.lines())
    f.partner(f'restart {0 if s.client else 1}')
    s.until('the game restarts', lambda: s.count('checkpoint: restart', start) == 1, 10)
    s.until('second player ready again', lambda: second_player_ready(s.log.lines()[start:]), s.limit['ready'])
    s.until('our menu is closed', lambda: s.count('our pause menu is closed', start), 5)
    b = len(s.log.lines())
    s.until('the game runs', lambda: own_spot(s.log.lines()[b:]), 15)


def own_kill(s):
    """The game is client: an enemy that dies here is reported to the host and stays dead."""
    a = s.cfg['enemies'][3]     # not touched by the tests before
    s.load()
    out = s.join(*s.partner('follow'), '--enemy', a, '100', '999', seconds=100)
    s.sleep(3)
    if not s.yes('alive', a):
        raise Blocked('the enemy is not alive')
    s.native('set_health', 'sid:' + a, 0)       # a death, unlike npc-kill, which only takes the enemy away
    s.sleep(5)
    alive, told = s.yes('alive', a), len(re.findall(rf'hit {network_id(a)} for [1-9]', out.read_text()))
    if alive or told != 1:
        raise Fail(f"after the kill the enemy is {'alive again' if alive else 'dead'}, the host was told {told} times")


def kill_after_restart(s):
    """The game is client: the host's kill also counts for an enemy that had died before a restart."""
    a = s.cfg['enemies'][1]     # must not have been killed by the host before
    s.load()
    s.join(*s.partner('follow'), '--enemy', a, '100', '5', seconds=140)      # from then on the host says: dead
    s.until('the enemy is dead', lambda: not s.yes('alive', a), 60)
    start = len(s.log.lines())
    s.native('restart')
    s.until('the game goes on', lambda: s.count('m7: local game resumed', start) == 1, 20)
    s.sleep(10)
    if s.yes('alive', a):
        raise Fail('after the restart the enemy lives on, although the host says it is dead')


def spawning(s):
    """An enemy that is alive only on the other side appears here too."""
    c = s.cfg['enemies'][2]
    s.load()
    if s.yes('alive', c):
        raise Blocked('this enemy is there already')
    s.join(*s.partner('follow'), *(('--enemy', c, '100', '999') if s.client else ('--spawned', c, '5')), seconds=110)
    s.until('the enemy appears', lambda: s.yes('alive', c), 40)
    s.sleep(10)
    if not s.yes('alive', c):
        raise Fail('the enemy did not stay alive for 10 s')


def weapon(s):
    """Draw with 3 rounds in the clip, hold, reload, put away. Read from what the second player really holds."""
    gun = int(s.cfg['weapon'], 16)
    s.load()
    s.do('combatlog on')
    out = s.join(*s.partner('follow'), '--at', '3', f'weapon={gun:#x}', '--at', '3', 'clip=3', '--at', '13', 'reload',
                 '--at', '23', 'weapon=none', seconds=130)
    s.not_yet(out, ' weapon=')
    start = len(s.log.lines())
    seen = lambda: hands(s.log.lines()[start:])
    s.said(out, ' weapon=0x', 60)
    s.until('she draws, with 3 rounds', lambda: seen() and seen()[-1][:2] == (gun, 3), 5)      # 3 only comes from the partner
    s.sleep(3)      # a request to put it away, sent just before, may still be on its way
    held = len(seen())
    s.said(out, ' reload', 20)
    s.until('she reloads with 3 rounds left', lambda: (gun, 3, True) in seen()[held:], 5)
    s.until('her clip is filled', lambda: seen()[-1][1] > 3 and not seen()[-1][2], 6)
    s.sleep(2)
    if any(h[0] != gun for h in seen()[held:]):
        raise Fail('she put the weapon away while the partner held it')
    s.not_yet(out, ' weapon=none')
    held = len(seen())
    s.said(out, ' weapon=none', 20)
    s.until('she puts it away', lambda: put_away(seen(), held) is not None, 5)
    s.sleep(5)
    after = [h[0] for h in seen()[put_away(seen(), held):]]
    again = sum(1 for x, y in zip(after, after[1:]) if not x and y)
    if again:     # the game does that itself while enemies are near
        s.note(f'the game drew it again {again} times in 5 s')


def restart(s):
    """A restart on either side restarts the other one once, and the second player comes back."""
    s.load()
    out = s.join(*s.partner('follow'), '--restart', '3', '0' if s.client else '1', seconds=220)
    s.not_yet(out, 'sent restart')
    reports = lambda: len(re.findall(r'slot \d restart #', out.read_text()))

    def back(start):
        s.until('the game restarts', lambda: s.count('checkpoint: restart', start) == 1, 10)
        s.until('second player ready again', lambda: second_player_ready(s.log.lines()[start:]), s.limit['ready'])
        s.sleep(8)
        if not body_spots(s.log.lines()[start:]):
            raise Fail('no position of the second player after the restart')
    start = len(s.log.lines())
    s.said(out, 'sent restart', 60)
    back(start)
    # As host the game tells its partner to restart too. As client it only did what the host asked.
    if reports() != (0 if s.client else 1):
        raise Fail(f'{reports()} restarts reported after the first one')
    start = len(s.log.lines())
    s.native('restart')
    back(start)
    if reports() != (1 if s.client else 2):
        raise Fail(f'{reports()} restarts reported after both')
    s.expect('checkpoint: restart', 2)


def downed(s):
    """A deadly hit knocks us down while the partner stands. They help us up once, the second time nobody comes: then it is a real death."""
    enemy = s.cfg['enemies'][0]
    s.load()
    out = s.join(*s.partner('follow'), '--downed', '--show', '--at', '3', 'help', '--at', '17', 'help-off', seconds=200)
    s.not_yet(out, ' help')
    start = len(s.log.lines())
    lines = lambda text: s.count(text, start)
    s.said(out, r'(?m) help$', 60)
    s.do(f'hurt {enemy} 500')
    s.until('we are knocked down', lambda: lines('downed: knocked down') == 1, 5)
    s.said(out, r'got.* down=1', 5)
    s.until('the partner helps us up', lambda: lines('downed: picked up by the partner') == 1, 12)
    s.said(out, r'got.* down=0', 5)
    s.said(out, r'(?m) help-off$', 30)
    s.sleep(3)                                      # the protection after a pick-up is over
    s.do(f'hurt {enemy} 500')
    s.until('knocked down again', lambda: lines('downed: knocked down') == 2, 5)
    s.sleep(3)
    s.do(f'hurt {enemy} 20')                        # hits on the ground only cost time
    s.sleep(3)
    if lines('load request: mode 1,'):
        raise Fail('a real death although the partner was standing')
    s.until('we die when nobody comes', lambda: lines('downed: bled out') == 1, 30)
    s.until('the game loads the checkpoint', lambda: lines('load request: mode 1,') >= 1, 40)
    loading = len(s.log.lines())
    for _ in range(12):                             # after a death the game waits for a key
        s.sleep(5)
        if s.count('local game resumed', loading):
            break
        s.do('press a')
    s.until('second player ready again', lambda: second_player_ready(s.log.lines()[start:]), s.limit['ready'])


def as_client(test):
    """The same test with the simulated player as host and the game as client."""
    def run(s):
        test(s)
    run.__doc__ = test.__doc__
    run.settings = {'Mode': 'client', 'HostAddress': '127.0.0.1', 'AutoUpdateFromHost': 'false'}
    return run


def both(*tests):
    return {name: t for test in tests for name, t in ((test.__name__, test), (test.__name__ + '-client', as_client(test)))}


pause_all.settings = menu_fight.settings = menu_stopped.settings = menu_downed.settings = menu_restart.settings = {'Pause': 'all'}


# The order inside one game. Enemies late, because they stay dead or in combat; then restarts; then the known failures.
TESTS = {'ready': ready, **both(connection, movement, stance, pause, weapon, spawning), 'enemies': enemies,
         'enemies-client': as_client(enemies_client), **both(restart, downed), 'own-kill-client': as_client(own_kill),
         'kill-after-restart-client': as_client(kill_after_restart), **both(pause_all, menu_stopped, menu_downed, menu_fight, menu_restart)}


def settings_of(name):
    return getattr(TESTS[name], 'settings', {})


@contextlib.contextmanager
def settings(ini, values):
    """coop.ini with these values while a test runs."""
    if not values:
        yield
        return
    old = ini.read_bytes()
    text = old.decode('utf-8')
    for key, value in values.items():
        text, n = re.subn(rf'(?m)^{key}[ \t]*=[^\r\n]*', f'{key} = {value}', text)
        if n != 1:
            raise Blocked(f'{ini.name}: {key} is there {n} times')
    ini.write_bytes(text.encode('utf-8'))
    try:
        yield
    finally:
        ini.write_bytes(old)


def run_game(cfg, win, out, names):
    """These tests one after another in one new game, until one is not PASS.
    Returns ([(name, result, reason)] of those that ran, focus came back)."""
    s, done, back = Session(cfg, win, out), [], True
    s.settings = settings_of(names[0])
    try:
        with settings(s.dir / 'tlou2-coop' / 'coop.ini', s.settings):
            for name in names:
                started, in_test = time.time(), bool(done)
                try:
                    s.begin(Path(out) / name)
                    if not done:
                        s.start()
                        in_test = True
                    TESTS[name](s)
                    s.check()
                    result = ('PASS', '')
                except Fail as e:
                    result = ('FAIL' if in_test else 'BLOCKED', str(e))
                except Blocked as e:
                    result = ('BLOCKED', str(e))
                # A paused game explains every later failure, but not a crash: that takes the focus away itself.
                if s.focus and s.focus.first and result[0] != 'PASS' and not s.dead():
                    end = time.time() + s.limit['focus']
                    while s.focus.lost and time.time() < end and not s.dead():
                        time.sleep(0.5)
                    dead = s.dead()
                    back = s.focus.lost is None or bool(dead)
                    result = ('FAIL', f'{dead}; {s.focus.text()}') if dead else ('BLOCKED', s.focus.text())    # after the wait, so the duration is the whole loss
                if win.slept_since(started):
                    result = ('NOT RUN', 'Windows went to standby during the test')
                if s.log:
                    (s.out / 'mod.log').write_text('\n'.join(s.log.lines()), encoding='utf-8')
                done.append((name, result[0], '; '.join(filter(None, (result[1], *s.notes)))))
                # At once; the caller sums up when the game is closed and may repeat a test.
                print(f"  {time.strftime('%H:%M:%S')} {name} {result[0]} after {time.time() - started:.0f} s: {done[-1][2] or 'ok'}, log {s.out}", flush=True)
                if result[0] != 'PASS':
                    break
    except Blocked as e:        # the settings
        done.append((names[0], 'BLOCKED', str(e)))
    finally:
        problem = s.stop()
    if problem:
        name, result, reason = done[-1]
        done[-1] = (name, result, '; '.join(filter(None, (reason, problem))))
    return done, back


def cause(name, before, fails):
    """Which of the tests before it makes this one fail? fails(names) runs them in a new game."""
    if fails([name]):
        return 'it fails alone as well, so it is this test or what it tests'
    if not fails([*before, name]):
        return 'not repeatable: alone and in the same order it passes'
    while len(before) > 1:
        half = len(before) // 2
        for part in (before[:half], before[half:]):
            if fails([*part, name]):
                before = part
                break
        else:
            return 'it needs more than one of these before it: ' + ', '.join(before)
    return f'it fails only after {before[0]}'


def batch(cfg, names, win, run=run_game, say=print, fresh_games=False, find=False):
    """Preflight, tests, restore. Returns [(name, result, reason)]."""
    work = Path(cfg['work_dir'])
    exe = Path(cfg['game_dir']) / cfg['exe']
    out = fresh(work / time.strftime('run-%Y%m%d-%H%M%S'))
    results, causes, games = [], {}, 0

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
    def game(tests):
        nonlocal games
        games += 1
        return run(cfg, win, out / f'game-{games}', tests)

    def fails(tests):
        for attempt in (1, 2):
            got, back = game(tests)
            name, result, reason = got[-1]
            say(f"  {' '.join(tests)}: {result}" + (f': {reason}' if reason else ''))
            if not back or not reason.startswith('focus lost'):
                break
        if name != tests[-1] or not back or result == 'NOT RUN' or reason.startswith('focus lost'):
            raise Blocked(f'no answer, {name} was {result}: {reason}')
        return result != 'PASS'

    groups = {}
    for n in names:
        groups.setdefault(json.dumps(settings_of(n), sort_keys=True), []).append(n)
    try:
        stopped, failed = '', []
        for rest in groups.values():
            first = ''      # focus loss of the first try
            while rest and not stopped:
                got, back = game(rest[:1] if fresh_games else rest)
                before = [n for n, _, _ in got[:-1]]
                for i, (n, result, reason) in enumerate(got):
                    last = i == len(got) - 1
                    again = last and back and reason.startswith('focus lost') and not (first and i == 0)
                    if again:
                        say(f'{n}: {result}: {reason}; once more')
                    else:
                        if last and before and result != 'PASS':
                            reason = '; '.join(filter(None, (reason, 'in one game after ' + ', '.join(before))))
                        note(n, result, '; '.join(filter(None, (reason, first and i == 0 and f'second try, first: {first}'))))
                rest = rest[len(got) - again:]
                first = got[-1][2] if again else ''
                n, result, reason = got[-1]
                if not back:
                    stopped = 'the focus did not come back'
                elif result == 'NOT RUN':
                    stopped = reason
                elif before and result != 'PASS' and not reason.startswith('focus lost'):
                    failed.append((n, before))
            for n in rest:
                note(n, 'NOT RUN', stopped)
        for n, before in failed if find and not stopped else ():
            say(f'{n}: looking for the cause')
            try:
                causes[n] = cause(n, before, fails)
            except Blocked as e:
                causes[n] = str(e)
            say(f'{n}: {causes[n]}')
    finally:
        saves.restore()
        say('saves and configuration restored, identical')
        (out / 'result.json').write_text(json.dumps({'version': cfg['version'], 'pe_timestamp': stamp, 'results': results, 'causes': causes}, indent=1))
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
    options = {a for a in argv[1:] if a.startswith('-')}
    roles = {'host': [n for n in TESTS if 'Mode' not in settings_of(n)], 'client': [n for n in TESTS if 'Mode' in settings_of(n)]}
    names = [n for a in argv[1:] if a not in options for n in roles.get(a, [a])] or list(TESTS)
    unknown = [n for n in names if n not in TESTS] + sorted(options - {'--fresh', '--find'})
    if unknown:
        print('unknown:', ', '.join(unknown), '- known: --fresh, --find, host, client,', ', '.join(TESTS))
        return 2
    names.sort(key=list(TESTS).index)
    return 0 if all(r == 'PASS' for _, r, _ in batch(cfg, names, win, fresh_games='--fresh' in options, find='--find' in options)) else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
