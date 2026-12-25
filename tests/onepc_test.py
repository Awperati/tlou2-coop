"""Game-free tests of tools/live/onepc.py:  python tests/onepc_test.py"""
import json, struct, sys, tempfile, time, unittest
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
        self.cfg = {'version': 'v', 'pe_timestamp': '67ed75f7', 'game_dir': str(g), 'exe': 'g.exe', 'simulator': 'sim.exe',
                    'work_dir': str(self.t / 'work'), 'restore': [str(self.save), str(self.ini)],
                    'limits': {'focus': 0.6}, 'menu': []}
        self.win = Win()

    def batch(self, run, names=('ready',)):
        return onepc.batch(self.cfg, list(names), self.win, run, lambda *_: None)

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
        self.assertEqual(self.batch(lambda *_: todo.pop(0))[0][1], 'PASS')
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
            return onepc.run_one(self.cfg, self.win, self.t / 'out', test)
        finally:
            onepc.Session.start = old

    def test_pass_closes_the_game(self):
        self.assertEqual(self.one(lambda s: None), ('PASS', '', True))
        self.assertEqual(self.win.closed, [77])

    def test_check_failed(self):
        def t(s): raise Fail('no')
        self.assertEqual(self.one(t)[:2], ('FAIL', 'no'))

    def test_crash_in_the_test_fails(self):
        self.win.game = Proc(dies_after=0.3)
        self.assertEqual(self.one(lambda s: s.sleep(5))[:2], ('FAIL', 'the game is gone'))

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

    def test_focus_lost_for_good(self):
        def t(s):
            self.win.pid = 5
            s.sleep(3)
        self.assertEqual(self.one(t)[::2], ('BLOCKED', False))

    def test_standby(self):
        self.win.sleeps = True
        self.assertEqual(self.one(lambda s: None)[0], 'NOT RUN')


class LogTest(Base):
    def test_ready_needs_a_real_player(self):
        gone, here, done = 'spawnplayer: index 1 out 0000000000000000', 'spawnplayer: index 1 out 00000011B5', 'clone: player 1 ready'
        self.assertFalse(onepc.second_player_ready([gone, done]))
        self.assertFalse(onepc.second_player_ready([done, here]))
        self.assertTrue(onepc.second_player_ready([gone, done, here, done]))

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
