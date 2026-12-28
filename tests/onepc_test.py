"""Game-free tests of tools/live/onepc.py:  python tests/onepc_test.py"""
import json, struct, sys, tempfile, threading, time, unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools' / 'live'))
import onepc
from onepc import Blocked, Fail


class Proc:
    def __init__(self, dies_after=None):
        self.pid, self.code, self.born, self.dies = 77, None, time.time(), dies_after

    def poll(self):
        if self.code is None and self.dies is not None and time.time() - self.born > self.dies:
            self.code = 1
        return self.code

    def wait(self, _=None): return self.code
    def kill(self): self.code = 9
    terminate = kill


class Win:
    """A PC where everything works unless told otherwise."""
    def __init__(self): self.busy, self.pid, self.sleeps, self.game, self.closed = [], 77, False, Proc(), []
    def front(self): return self.pid
    def running(self, names): return self.busy
    def name(self, pid): return 'firefox'
    def crash_windows(self, pid): return []
    def slept_since(self, t): return self.sleeps
    def close_windows(self, pid):
        self.closed.append(pid)
        self.game.code = 0


class Base(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.t = Path(t.name)
        g = self.t / 'game'
        (g / 'tlou2-coop').mkdir(parents=True)
        (g / 'tlou2-coop' / 'coop.dll').write_bytes(b'mod')
        exe = bytearray(512)
        exe[:2] = b'MZ'
        struct.pack_into('<I', exe, 0x3C, 128)
        exe[128:132] = b'PE\0\0'
        struct.pack_into('<I', exe, 136, 0x67ED75F7)
        (g / 'g.exe').write_bytes(exe)
        self.save = self.t / 'savedata'
        (self.save / 'sub').mkdir(parents=True)
        (self.save / 'a.save').write_text('mine')
        (self.save / 'sub' / 'b').write_text('b')
        self.ini = self.t / 'coop.ini'
        self.ini.write_text('x=1')
        self.cfg = {'version': 'v', 'pe_timestamp': '67ed75f7', 'game_dir': str(g), 'exe': 'g.exe', 'crash_dir': str(self.t), 'simulator': 'sim.exe',
                    'work_dir': str(self.t / 'work'), 'restore': [str(self.save), str(self.ini)],
                    'limits': {'focus': 0.6}, 'menu': []}
        self.win = Win()

    def batch(self, run, names=('ready',), **options):
        """run returns (result, reason, focus came back) of the one test in this game."""
        game = run and (lambda cfg, win, out, tests: (lambda r: ([(tests[0], *r[:2])], r[2]))(run()))
        return onepc.batch(self.cfg, list(names), self.win, game, lambda *_: None, **options)

    def unchanged(self):
        self.assertEqual(sorted(p.name for p in self.save.rglob('*') if p.is_file()), ['a.save', 'b'])
        self.assertEqual((self.save / 'a.save').read_text(), 'mine')
        self.assertEqual(self.ini.read_text(), 'x=1')

    def spoil(self):
        (self.save / 'a.save').write_text('test')
        (self.save / 'new.save').write_text('left behind')
        (self.save / 'sub' / 'b').unlink()
        self.ini.write_text('x=2')


class SavesTest(Base):
    def test_restored_after_a_test(self):
        def run(*_):
            self.spoil()
            return 'PASS', '', True
        self.assertEqual(self.batch(run), [('ready', 'PASS', '')])
        self.unchanged()
        self.assertEqual([p.read_text() for p in (self.t / 'work' / 'replaced').rglob('new.save')], ['left behind'])

    def test_restored_when_the_runner_breaks(self):
        def run(*_):
            self.spoil()
            raise KeyboardInterrupt
        with self.assertRaises(KeyboardInterrupt):
            self.batch(run)
        self.unchanged()

    def test_killed_runner_is_repaired_later(self):
        s = onepc.Saves(self.cfg['restore'], self.t / 'work')
        s.backup()
        self.spoil()
        again = onepc.Saves(self.cfg['restore'], self.t / 'work')
        self.assertTrue(again.pending())
        with self.assertRaises(Blocked):    # must not take the test's state as the owner's
            again.backup()
        again.restore()
        self.unchanged()
        self.assertFalse(again.pending())

    def test_damaged_backup_touches_nothing(self):
        s = onepc.Saves(self.cfg['restore'], self.t / 'work')
        s.backup()
        (s.copy / '0' / 'a.save').write_text('broken')
        (self.save / 'a.save').write_text('test')
        with self.assertRaises(RuntimeError):
            s.restore()
        self.assertEqual((self.save / 'a.save').read_text(), 'test')
        self.assertTrue(s.pending())

    def test_missing_save_is_blocked(self):
        self.cfg['restore'].append(str(self.t / 'nowhere'))
        self.assertEqual(self.batch(None)[0][1], 'BLOCKED')


class BatchTest(Base):
    def test_other_version_is_blocked(self):
        self.cfg['pe_timestamp'] = '00000001'
        r = self.batch(None)
        self.assertEqual(r[0][1], 'BLOCKED')
        self.assertIn('67ED75F7', r[0][2])

    def test_running_game_is_blocked(self):
        self.win.busy = ['g']
        self.assertEqual(self.batch(None)[0][1], 'BLOCKED')

    def test_focus_loss_repeats_once(self):
        todo = [('BLOCKED', 'focus lost at 1', True), ('PASS', '', True)]
        self.assertEqual(self.batch(lambda *_: todo.pop(0))[0][1:], ('PASS', 'second try, first: focus lost at 1'))
        todo = [('BLOCKED', 'focus lost at 1', True)] * 3
        self.assertEqual(self.batch(lambda *_: todo.pop(0))[0][1], 'BLOCKED')
        self.assertEqual(len(todo), 1)

    def test_failure_is_not_repeated(self):
        todo = [('FAIL', 'x', True)]
        self.assertEqual(self.batch(lambda *_: todo.pop(0))[0][1], 'FAIL')

    def test_focus_gone_stops_the_rest(self):
        r = self.batch(lambda *_: ('BLOCKED', 'focus lost at 1', False), ('ready', 'ready'))
        self.assertEqual([x[1] for x in r], ['BLOCKED', 'NOT RUN'])

    def test_result_names_the_version(self):
        self.batch(lambda *_: ('PASS', '', True))
        f = next((self.t / 'work').glob('run-*/result.json'))
        self.assertEqual(json.loads(f.read_text())['pe_timestamp'], '67ED75F7')


class RunTest(Base):
    def one(self, test, start=None):
        def begin(s):
            s.game = self.win.game
            if start:
                start()
            s.focus = onepc.Focus(self.win, 77)
            s.focus.start()
        old, onepc.Session.start = onepc.Session.start, begin
        try:
            onepc.TESTS['t'] = test
            (done,), back = onepc.run_game(self.cfg, self.win, onepc.fresh(self.t / 'out'), ['t'])
            return (*done[1:], back)
        finally:
            onepc.Session.start = old
            del onepc.TESTS['t']

    def test_pass_closes_the_game(self):
        self.assertEqual(self.one(lambda s: None), ('PASS', '', True))
        self.assertEqual(self.win.closed, [77])

    def test_check_failed(self):
        def t(s): raise Fail('no')
        self.assertEqual(self.one(t)[:2], ('FAIL', 'no'))

    def test_crash_in_the_test_fails(self):
        self.win.game = Proc(dies_after=0.3)
        self.assertEqual(self.one(lambda s: s.sleep(5))[:2], ('FAIL', 'the game is gone'))

    def test_crash_file_beats_focus_loss(self):
        def t(s):       # as seen: crash file first, another window in front later, the process still there
            (self.t / 'x.mdmp').write_text('')
            self.win.pid = 5
            time.sleep(0.6)
            s.sleep(3)
        self.assertEqual(self.one(t), ('FAIL', 'the game crashed: x.mdmp', True))

    def test_crash_during_the_focus_wait(self):
        self.cfg['limits']['focus'] = 5
        def t(s):
            self.win.pid = 5
            threading.Timer(1.5, lambda: (self.t / 'x.mdmp').write_text('')).start()
            s.sleep(4)
        r = self.one(t)
        self.assertEqual((r[0], r[2]), ('FAIL', True))
        self.assertRegex(r[1], r'^the game crashed: x.mdmp; focus lost')

    def test_old_crash_file_does_not_count(self):
        (self.t / 'old.mdmp').write_text('')
        self.assertEqual(self.one(lambda s: s.check())[0], 'PASS')

    def test_crash_before_the_test_is_blocked(self):
        def boom(): raise Fail('the game is gone')
        self.assertEqual(self.one(None, boom)[0], 'BLOCKED')

    def test_focus_lost_and_back(self):
        def t(s):
            self.win.pid = 5
            time.sleep(0.6)
            self.win.pid = 77
            s.sleep(3)
        r = self.one(t)
        self.assertEqual((r[0], r[2]), ('BLOCKED', True))
        self.assertRegex(r[1], r'^focus lost at .* \(firefox\)$')

    def test_focus_loss_is_measured_to_its_end(self):
        self.cfg['limits']['focus'] = 5
        def t(s):
            self.win.pid = 5
            threading.Timer(2.2, lambda: setattr(self.win, 'pid', 77)).start()
            s.sleep(4)
        self.assertRegex(self.one(t)[1], r' for [23] s ')

    def test_focus_lost_for_good(self):
        def t(s):
            self.win.pid = 5
            s.sleep(3)
        self.assertEqual(self.one(t)[::2], ('BLOCKED', False))

    def test_standby(self):
        self.win.sleeps = True
        self.assertEqual(self.one(lambda s: None)[0], 'NOT RUN')


    def test_notes_are_in_the_result(self):
        self.assertEqual(self.one(lambda s: s.note('way 2 m')), ('PASS', 'way 2 m', True))

    def test_settings_only_during_the_test(self):
        ini = self.t / 'game' / 'tlou2-coop' / 'coop.ini'
        old = b'; Mode = x\r\nMode = host\r\nHostAddress =\r\nAutoUpdateFromHost = true\r\n'
        ini.write_bytes(old)
        seen = []
        def t(s):
            seen.append(ini.read_bytes())
            raise Fail('no')
        self.assertEqual(self.one(onepc.as_client(t))[:2], ('FAIL', 'no'))
        self.assertEqual(seen, [b'; Mode = x\r\nMode = client\r\nHostAddress = 127.0.0.1\r\nAutoUpdateFromHost = false\r\n'])
        self.assertEqual(ini.read_bytes(), old)
        ini.write_bytes(b'Mode = host\r\n')
        self.assertEqual(self.one(onepc.as_client(t))[0], 'BLOCKED')
        self.assertEqual(ini.read_bytes(), b'Mode = host\r\n')


class SharedGameTest(Base):
    """Several tests in one game. broken(tests) says which one of them fails."""
    def go(self, names, broken, **options):
        self.games = []
        def game(cfg, win, out, tests):
            self.games.append(list(tests))
            done = []
            for i, n in enumerate(tests):
                r = broken(n, tests[:i])
                done.append((n, *(r if r else ('PASS', ''))))
                if r:
                    break
            return done, True
        self.said = []
        return onepc.batch(self.cfg, names, self.win, game, self.said.append, **options)

    def test_one_game_per_role(self):
        r = self.go(['pause', 'pause-client', 'weapon'], lambda *_: None)
        self.assertEqual(self.games, [['pause', 'weapon'], ['pause-client']])
        self.assertEqual([x[1] for x in r], ['PASS'] * 3)
        self.go(['pause', 'weapon'], lambda *_: None, fresh_games=True)
        self.assertEqual(self.games, [['pause'], ['weapon']])

    def test_new_game_after_a_failure(self):
        r = self.go(['stance', 'pause', 'weapon'], lambda n, _: ('FAIL', 'x') if n == 'pause' else None)
        self.assertEqual(self.games, [['stance', 'pause', 'weapon'], ['weapon']])
        self.assertEqual(r, [('stance', 'PASS', ''), ('pause', 'FAIL', 'x; in one game after stance'), ('weapon', 'PASS', '')])

    def test_focus_loss_repeats_only_that_test(self):
        todo = [('BLOCKED', 'focus lost at 1')]
        r = self.go(['stance', 'pause', 'weapon'], lambda n, _: todo.pop() if n == 'pause' and todo else None)
        self.assertEqual(self.games, [['stance', 'pause', 'weapon'], ['pause', 'weapon']])
        self.assertEqual(r[1], ('pause', 'PASS', 'second try, first: focus lost at 1'))
        self.assertEqual(len(r), 3)

    def find(self, bad, names=('connection', 'movement', 'stance', 'pause', 'weapon')):
        self.go(list(names), lambda n, before: ('FAIL', 'x') if n == 'weapon' and bad(before) else None, find=True)
        return self.said[-2]    # the last line is about the saves

    def test_find(self):
        self.assertIn('fails alone', self.find(lambda b: True))
        self.assertEqual(len(self.games), 2)
        for guilty in ('connection', 'movement', 'stance', 'pause'):
            self.assertEqual(self.find(lambda b: guilty in b), f'weapon: it fails only after {guilty}')
        self.assertIn('more than one of these before it: connection, movement, stance, pause', self.find(lambda b: {'movement', 'pause'} <= set(b)))
        once = [1]
        self.assertIn('not repeatable', self.find(lambda b: once and once.pop()))

    def test_find_without_an_answer(self):
        def broken(n, before):
            if n == 'weapon' and before and len(self.games) == 1: return 'FAIL', 'x'
            if n == 'stance' and len(self.games) > 1: return 'FAIL', 'y'
        self.go(['stance', 'pause', 'weapon'], broken, find=True)
        self.assertIn('no answer, stance was FAIL', self.said[-2])

    def test_second_test_starts_clean(self):
        log = self.t / 'game' / 'tlou2-coop.log'
        seen = []
        def write(*lines):
            with open(log, 'a') as f: f.write(''.join(l + '\n' for l in lines))
        def begin(s):
            s.game, s.log = self.win.game, onepc.Log(log)
        def a(s):
            s.loaded = s.body = True
            write('player 1 joined: x')
            s.sims.append(Proc())
            (s.out / 'go-0').touch()
            threading.Timer(0.7, lambda: write('player 1 left')).start()
            s.note('a')
        def b(s):
            seen.extend([s.log.lines(), s.sims, s.had_body, s.notes[:]])
            s.load()        # nothing to do
            write('new')
        old, onepc.Session.start = onepc.Session.start, begin
        onepc.TESTS.update(a=a, b=b)
        try:
            done, _ = onepc.run_game(self.cfg, self.win, self.t / 'out', ['a', 'b'])
        finally:
            onepc.Session.start = old
            del onepc.TESTS['a'], onepc.TESTS['b']
        self.assertEqual(done, [('a', 'PASS', 'a'), ('b', 'PASS', '')])
        self.assertEqual(seen, [[], [], True, []])
        self.assertEqual((self.t / 'out' / 'b' / 'mod.log').read_text(), 'new')
        self.assertIn('player 1 left', (self.t / 'out' / 'mod.log').read_text())
        self.assertFalse((self.t / 'out' / 'a' / 'go-0').exists())      # her sign to say goodbye


class LogTest(Base):
    def test_a_file_held_by_another_program_is_read_again(self):
        f = self.t / 'l'
        log = onepc.Log(f)
        f.write_text('one\n')
        read, tries = log.read, []

        def held():
            tries.append(1)
            if len(tries) < 3:
                raise PermissionError
            return read()
        log.read = held
        self.assertEqual((log.lines(), len(tries)), (['one'], 3))

    def test_ready_needs_a_real_player(self):
        gone, here, done = 'spawnplayer: index 1 out 0000000000000000', 'spawnplayer: index 1 out 00000011B5', 'clone: player 1 ready'
        self.assertFalse(onepc.second_player_ready([gone, done]))
        self.assertFalse(onepc.second_player_ready([done, here]))
        self.assertTrue(onepc.second_player_ready([gone, done, here, done]))

    def test_spots_and_stances(self):
        lines = ['[1] player pos 1.00 -2.00 3.00 yaw 1.50', '[2] player pos 10.00 0.00 20.00 yaw 0.00',
                 '[3] clonepos: own (10.00 0.00 20.00) partner (10.30 0.10 18.00) dist 2.02',
                 '[4] clonestance: clone 0, other player 2: holding B 1000 ms']
        self.assertEqual(onepc.own_spot(lines), (10, 0, 20, 0))
        self.assertIsNone(onepc.own_spot([]))
        self.assertEqual(onepc.body_spots(lines), [(10.3, 0.1, 18)])
        way, beside = onepc.along((10.3, 0.1, 17), (10, 0, 18), 3.14159265)
        self.assertAlmostEqual(way, 1, 3)
        self.assertAlmostEqual(beside, 0.3, 3)
        self.assertEqual(onepc.stance_steps(lines), [(0, 2)])

    def test_weapon_and_enemy_lines(self):
        lines = ['[1] combat: clone weapon 0000000000000000 clip -1/-1 grenade 0000000000000000 state 379c18aec5654894',
                 '[2] combat: clone weapon 70ba08b56a9b22dd clip 3/20 reloading grenade 0000000000000000 state 379c18aec5654894',
                 '[3] combat: clone now holds 70ba08b56a9b22dd, 94 ms after the draw was asked']
        self.assertEqual(onepc.hands(lines), [(0, -1, False), (0x70ba08b56a9b22dd, 3, True)])
        self.assertEqual(onepc.network_id('a'), 'af63dc4c8601ec8c')

    def test_put_away(self):
        gun = (0x70ba08b56a9b22dd, 6, False)
        self.assertEqual(onepc.put_away([gun, (0, -1, False), gun], 1), 1)      # drawn again before anyone looked
        self.assertIsNone(onepc.put_away([(0, -1, False), gun], 1))             # that was before the request
        self.assertIsNone(onepc.put_away([gun, gun], 1))

    def test_only_new_lines(self):
        f = self.t / 'l'
        f.write_text('old\n')
        log = onepc.Log(f)
        with open(f, 'a') as h: h.write('new\n')
        self.assertEqual(log.lines(), ['new'])
        f.write_text('x\n')
        self.assertEqual(log.lines(), ['x'])

    def test_renamed_log(self):
        f = self.t / 'l'
        f.write_text('old\n')
        log = onepc.Log(f)
        f.rename(self.t / 'l.prev1')
        self.assertEqual(log.lines(), [])
        f.write_text('longer than the old one\n')
        self.assertEqual(log.lines(), ['longer than the old one'])


if __name__ == '__main__':
    unittest.main()
