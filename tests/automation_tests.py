"""Exercise the Android tick state machine without game binaries or a network."""
from pathlib import Path
import sys
import unittest
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'android/app/src/main/resources/netherlink'))
import nl_automation as auto


class Gui:
    def __init__(self):
        self.events = []
        self.roots = ['hidden', 'start', 'quit']
        self.labels = {'start': '§l主线关卡', 'quit': '退出'}
        self.x = 2

    def get_root_children_names(self, screen):
        return self.roots

    def get_children_name_from_parent(self, screen, path):
        if path == 'hidden':
            raise AssertionError('scanned hidden subtree')
        return [] if '/' in path else ['label']

    def get_visible(self, screen, path):
        return path != 'hidden'

    def get_control_def_type(self, screen, path):
        return 9 if '/' in path else 0

    def get_text(self, screen, path):
        return self.labels[path.split('/')[0]].encode('utf-8')

    def get_global_position(self, screen, path):
        return self.x, 10

    def get_size(self, screen, path):
        return 20, 12

    def simulate_ui_click(self, x, y, state):
        self.events.append((x, y, state))
        return True

    def simulate_keyboard_event(self, code, state):
        self.events.append((code, state))


class AutomationTests(unittest.TestCase):
    def setUp(self):
        self.g = Gui()
        self.engine = auto.Engine.__new__(auto.Engine)
        self.engine.gui = self.g
        self.engine.types = {0: 'Button', 9: 'Label'}
        self.engine.stack = lambda: ['hud.hud_screen']
        self.engine.sizes = lambda: ([100, 50], [400, 200])
        self.engine.level = 'test'
        self.engine.player = 'p1'

    def job(self, *steps):
        return auto.Job(self.engine, list(steps), 5.0)

    def test_visible_controls_and_paging(self):
        data = auto.query(self.engine, dict(op='tree', limit=1))
        self.assertEqual((data['count'], data['next']), (2, 1))
        self.assertEqual(data['controls'][0]['text'], '主线关卡')
        found = auto.query(self.engine, dict(op='find', text='主线'))
        self.assertEqual(found['count'], 1)
        self.assertEqual(found['controls'][0]['center'], [12, 16])
        self.assertEqual(auto.query(self.engine, dict(op='tree', offset=1))['controls'][0]['path'], 'quit')

    def test_click_requires_stable_target_and_separate_frames(self):
        job = self.job(dict(type='click', text='主线'))
        self.assertIsNone(job.tick(0))
        self.g.x = 8
        job.tick(0.1)
        self.assertFalse(self.g.events)
        job.tick(0.2)
        self.assertEqual(self.g.events, [(18, 16, 0)])
        job.tick(0.4)
        self.assertEqual(self.g.events[-1], (18, 16, 1))
        self.assertEqual(job.tick(0.6)['completed'], 1)

    def test_scroll_clips_children_that_report_visible(self):
        self.g.roots = ['scroll']
        self.engine.types[14] = 'ScrollView'
        self.g.get_control_def_type = lambda s, p: 14 if p == 'scroll' else 0
        self.g.get_children_name_from_parent = lambda s, p: ['inside', 'outside'] if p == 'scroll' else []
        self.g.get_global_position = lambda s, p: (50 if p.endswith('outside') else 5, 5)
        tree = auto.query(self.engine, dict(op='tree'))
        self.assertEqual([c['path'] for c in tree['controls']], ['scroll', 'scroll/inside'])
        self.assertIn('error', self.job(dict(type='click', path='outside')).tick(0))
        self.assertFalse(self.g.events)

    def test_walk_to_arrival_stall_and_distance_cap(self):
        events = []
        pos = [0, 64, 0]
        motion = SimpleNamespace(LockInputVector=lambda vec: events.append(vec), UnlockInputVector=lambda: events.append(None))
        self.engine.factory = SimpleNamespace(CreateActorMotion=lambda pid: motion,
            CreatePos=lambda pid: SimpleNamespace(GetFootPos=lambda: pos),
            CreateRot=lambda pid: SimpleNamespace(GetRot=lambda: (0, 0)))
        self.engine.game = SimpleNamespace(GetCurrentDimension=lambda: 0)
        self.assertIn('error', self.job(dict(type='walk_to', x=17, z=1)).tick(0))
        self.assertEqual(events, [])
        job = self.job(dict(type='walk_to', x=0, z=3))
        job.tick(0)
        self.assertEqual(events[-1], (0.0, 1.0))
        self.assertEqual(job.tick(1.7)['error']['code'], 'timeout')
        self.assertIsNone(events[-1])
        job = self.job(dict(type='walk_to', x=2, z=0))
        job.tick(0)
        self.assertAlmostEqual(events[-1][0], 1)
        pos[0] = 1.7
        job.tick(1)
        self.assertIsNone(events[-1])
        self.assertEqual(job.tick(1.3)['completed'], 1)

    def test_refuse_ambiguous_and_wrong_screen(self):
        self.g.labels['quit'] = '主线关卡'
        result = self.job(dict(type='click', text='主线关卡')).tick(0)
        self.assertEqual(result['error']['candidates'], ['start', 'quit'])
        self.assertIn('error', self.job(dict(type='tap', x=0, y=0, screen='other')).tick(0))
        self.assertIn('error', self.job(dict(type='back')).tick(0))
        self.assertFalse(self.g.events)

    def test_full_batch_validated_before_first_input(self):
        for step in [dict(type='tap', x=float('nan'), y=0), dict(type='tap', x=100, y=0, unit='ui'),
                     dict(type='move', direction='left', duration_ms=10000), dict(type='wait_ui'),
                     dict(type='swipe', x=0, y=0, to_x=1, to_y=1, second=[1, 2]),
                     dict(type='key', key='a', unexpected=True), dict(type='click', path='/')]:
            with self.assertRaises(auto.ActionError):
                self.job(dict(type='tap', x=0, y=0), step)
        self.assertFalse(self.g.events)

    def test_timeout_and_cleanup(self):
        job = self.job(dict(type='hold', unit='px', x=200, y=100, duration_ms=1000))
        job.tick(4.5)
        result = job.tick(5.1)
        self.assertEqual(result['error']['code'], 'timeout')
        self.assertEqual(result['index'], 0)
        job.cleanup()
        self.assertEqual(self.g.events, [(50, 25, 0), (50, 25, 1)])

    def test_pixel_fallback_reverses_down_and_up(self):
        self.g.simulate_ui_click = None
        self.g.simulate_button_event = lambda x, y, s: self.g.events.append((x, y, s))
        job = self.job(dict(type='tap', x=0.5, y=0.5))
        job.tick(0)
        job.tick(1)
        self.assertEqual(self.g.events, [(200, 100, 1), (200, 100, 0)])

    def test_cancel_releases_motion_and_key(self):
        events = []
        motion = SimpleNamespace(LockInputVector=lambda v: events.append(v), UnlockInputVector=lambda: events.append(None))
        self.engine.factory = SimpleNamespace(CreateActorMotion=lambda p: motion)
        job = self.job(dict(type='move', direction='left'))
        job.tick(0)
        job.finish({'message': 'cancelled'})
        self.assertEqual(events, [(1, 0), None])
        job = self.job(dict(type='key', key='69'))
        job.tick(0)
        job.finish({'message': 'cancelled'})
        self.assertEqual(self.g.events, [(69, 1), (69, 0)])

    def test_sequence_stops_on_first_error(self):
        job = self.job(dict(type='wait', duration_ms=100), dict(type='click', path='missing'),
                       dict(type='tap', x=0.1, y=0.2))
        job.tick(0)
        job.tick(0.2)
        result = job.tick(0.3)
        self.assertEqual((result['completed'], result['index']), (1, 1))
        self.assertFalse(self.g.events)

    def test_wait_is_condition_not_sleep(self):
        job = self.job(dict(type='wait_ui', text='new'))
        job.tick(0)
        self.g.labels['quit'] = 'new'
        job.tick(1)
        self.assertEqual(job.tick(1.5)['completed'], 1)

    def test_swipe_ignores_stale_ack_and_cancels(self):
        sent = []
        self.engine.runtime = SimpleNamespace(session='test', stats={'pumps': 2, 'connects': 1},
                                              _notify=lambda k, p: sent.append(p) is None)
        job = self.job(dict(type='swipe', x=0.2, y=0.2, to_x=0.4, to_y=0.3, second=[0, 0, 1, 1]))
        job.tick(0)
        self.assertEqual(len(sent[0]['tracks']), 2)
        job.gesture_done({'id': 'old', 'ok': True})
        self.assertIsNone(job.tick(1))
        job.finish({'message': 'cancelled'})
        self.assertTrue(sent[-1]['cancel'])


if __name__ == '__main__':
    unittest.main()
