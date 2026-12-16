# coding: utf-8
"""Game-thread automation for the Android dev runtime (Python 2.7).
No sleeps, timers or callbacks into a mod. A job advances once per client pump.
"""
import json
import math
import re

try:
    STRING = basestring
    NUMBER = (int, long, float)
except NameError:  # portable tests
    STRING = str
    NUMBER = (int, float)

PRESSABLE = ('Button', 'Toggle', 'EditBox', 'MulLinesEdit', 'Dropdown', 'Combox',
             'Slider', 'SliderBox', 'ScrollView', 'SelectionWheel')
DIRECTIONS = {'forward': (0., 1.), 'back': (0., -1.), 'left': (1., 0.), 'right': (-1., 0.)}
MAX_NODES = 3000
MAX_DEPTH = 36
MAX_BYTES = 8192


def text(value):
    return value.decode('utf-8', 'replace') if isinstance(value, bytes) else value


def caption(value):
    return re.sub(u'\u00a7.', '', value).strip()


class ActionError(Exception):
    def __init__(self, message, code='invalid_argument', **info):
        Exception.__init__(self, message)
        self.detail = dict(info, code=code, message=message)


def number(value, low, high, field):
    if isinstance(value, bool) or not isinstance(value, NUMBER) or not low <= value <= high:
        raise ActionError('%s must be a number in [%s, %s]' % (field, low, high))
    return value


def optional(call):
    try:
        return call()
    except Exception:
        return None


def check_string(value, field):
    if not isinstance(value, STRING) or not value.strip() or len(value) > 1024:
        raise ActionError('%s must be a non-empty string (max 1024)' % field)


def suffix(path, target):
    return path == target or path.endswith('/' + target)


class Engine(object):
    def __init__(self):
        import _gui
        import mod.client.extraClientApi as client
        from mod.client.ui.controls.UIControlType import UIControlType
        self.gui = _gui
        self.client = client
        self.types = {v: k for k, v in vars(UIControlType).items() if isinstance(v, int) and not k.startswith('_')}
        self.factory = client.GetEngineCompFactory()
        self.player = client.GetLocalPlayerId()
        self.level = client.GetLevelId()
        self.game = self.factory.CreateGame(self.level)

    def stack(self):
        return [text(name) for name in self.gui.get_all_screen_fullnames() or []]

    def sizes(self):
        canvas = list(self.game.GetScreenSize()[:2])
        pixels = list(self.game.GetScreenViewInfo()[:2])
        if len(canvas) != 2 or len(pixels) != 2 or min(canvas + pixels) <= 0:
            raise ActionError('Game viewport is unavailable', 'game_world_not_ready')
        return canvas, pixels

    def observe(self):
        pid, factory = self.player, self.factory
        stack = self.stack()
        canvas, pixels = self.sizes()
        return {
            'world': self.level, 'screen': stack[-1] if stack else None, 'stack': stack[-16:],
            'canvas': canvas, 'pixels': pixels,
            'player': {
                'id': pid,
                'position': optional(lambda: factory.CreatePos(pid).GetFootPos()),
                'rotation': optional(lambda: factory.CreateRot(pid).GetRot()),
                'health': optional(lambda: factory.CreateAttr(pid).GetAttrValue(self.client.GetMinecraftEnum().AttrType.HEALTH)),
                'dimension': optional(lambda: self.game.GetCurrentDimension()),
                'input_vector': optional(lambda: factory.CreateActorMotion(pid).GetInputVector()),
                'mode': optional(lambda: self.game.GetPlayerGameType(pid))
            },
            'input': [key for key in ('simulate_ui_click', 'simulate_button_event', 'simulate_keyboard_event')
                      if callable(getattr(self.gui, key, None))]
        }

    def point(self, step):
        canvas, pixels = self.sizes()
        scale = {'relative': [1, 1], 'px': pixels, 'ui': canvas}[step.get('unit', 'relative')]
        point = []
        for i, key in enumerate(('x', 'y')):
            value = number(step.get(key), 0, scale[i], key)
            if value == scale[i] and scale[i] != 1:
                raise ActionError('Coordinate outside viewport: ' + key)
            point.append(min(int(canvas[i])-1, int(value * float(canvas[i]) / scale[i])))
        return point

    def press(self, point):
        gui = self.gui
        if callable(getattr(gui, 'simulate_ui_click', None)):
            send, x, y, down, up = gui.simulate_ui_click, point[0], point[1], 0, 1
            method = 'simulate_ui_click'
        elif callable(getattr(gui, 'simulate_button_event', None)):
            canvas, pixels = self.sizes()
            x, y = [int(point[i] * pixels[i] / float(canvas[i])) for i in (0, 1)]
            send, down, up = gui.simulate_button_event, 1, 0
            method = 'simulate_button_event'
        else:
            raise ActionError('No engine touch API on this build', 'not_implemented')
        return method, lambda: send(x, y, down), lambda: send(x, y, up)

    def key_code(self, name):
        layout = optional(lambda: self.factory.CreatePlayerView(self.level).GetControllerLayout(0)) or {}
        for action, code in layout.items():
            if text(action).lower() == name.lower() and isinstance(code, int):
                return code
        if re.match(r'^-?[0-9]{1,3}$', name):
            return int(number(int(name), -99, 255, 'key'))
        try:
            import common.KeyBoardType as keys
        except ImportError:
            raise ActionError('Cannot resolve key on this build', 'not_implemented')
        for key, value in vars(keys.KeyBoardType).items():
            if key.lower() == 'key_' + name.lower() and isinstance(value, int):
                return value
        raise ActionError('Unknown key or controller binding', key=name[:64])


class Tree(object):
    """Walk the visible engine tree only. Never probe arbitrary user-provided native paths."""
    def __init__(self, engine, screen):
        self.engine = engine
        self.screen = screen
        self.nodes = []
        self.truncated = False
        self.visited = 0
        width, height = engine.sizes()[0]
        self._walk('', 0, None, (0, 0, width, height))

    def _walk(self, parent, depth, owner, clip):
        gui, screen = self.engine.gui, self.screen
        children = (gui.get_children_name_from_parent(screen, parent) if parent
                    else gui.get_root_children_names(screen)) or []
        for child in children:
            if self.visited >= MAX_NODES or depth >= MAX_DEPTH:
                self.truncated = True
                return
            self.visited += 1
            path = parent + '/' + child if parent else child
            if not gui.get_visible(screen, path):
                continue
            kind = self.engine.types.get(gui.get_control_def_type(screen, path), 'Unknown')
            # get_visible remains true for off-page controls in a scrolling list.
            # Test the center before treating a control as actionable (or matching a wait).
            bounds = clip
            if kind in PRESSABLE or kind == 'Label':
                pos, size = gui.get_global_position(screen, path), gui.get_size(screen, path)
                if not pos or not size or min(size[:2]) <= 0:
                    continue
                x, y = pos[:2]
                w, h = size[:2]
                if kind == 'ScrollView':
                    bounds = (max(clip[0], x), max(clip[1], y), min(clip[2], x+w), min(clip[3], y+h))
                    if bounds[0] >= bounds[2] or bounds[1] >= bounds[3]:
                        continue
                elif not (clip[0] <= x+w/2.0 < clip[2] and clip[1] <= y+h/2.0 < clip[3]):
                    continue
            row = {'path': text(path), 'type': kind, 'depth': depth, '_path': path, '_clip': clip}
            self.nodes.append(row)
            if kind == 'Label':
                label = caption(text(gui.get_text(screen, path) or ''))[:200]
                if label:
                    row['text'] = label
                    if owner is not None:
                        owner['text'] = (owner.get('text', '') + ' ' + label).strip()[:200]
            elif kind == 'Toggle':
                row['checked'] = optional(lambda: gui.get_toggle_state(screen, path))
            # Do not include the contents of edit boxes, or attribute list text to a scroller.
            next_owner = row if kind in ('Button', 'Toggle', 'Dropdown', 'Combox') else owner
            self._walk(path, depth+1, next_owner, bounds)

    def matches(self, spec, clickable=False):
        path, label = spec.get('path'), spec.get('text')
        if path:
            path = path.strip('/')
        rows = [row for row in self.nodes if (not clickable or row['type'] in PRESSABLE)
                and (not path or suffix(row['path'], path))
                and (not label or label.lower() in row.get('text', '').lower())]
        if path:
            rows = [r for r in rows if r['path'] == path] or rows
        if label:
            rows = [r for r in rows if r.get('text', '').lower() == label.lower()] or rows
            if not path:
                # A button and its label describe the same target. Keep independent labels.
                parents = {r['path'] for r in rows if r['type'] in PRESSABLE}
                rows = [r for r in rows if r['type'] != 'Label' or
                        not any(r['path'][:i] in parents for i, c in enumerate(r['path']) if c == '/')]
        return rows

    def describe(self, row):
        name, path = self.screen, row['_path']
        g = self.engine.gui
        pos, size = g.get_global_position(name, path), g.get_size(name, path)
        item = {k: v for k, v in row.items() if not k.startswith('_')}
        if pos and size:
            item['box'] = [round(v, 2) for v in (pos[0], pos[1], size[0], size[1])]
            item['center'] = [int(pos[i] + size[i] * 0.5) for i in (0, 1)]
            x, y = item['center']
            left, top, right, bottom = row['_clip']
            if not (left <= x < right and top <= y < bottom):
                item.pop('center')
        return item

    def unique(self, spec, clickable=False):
        rows = self.matches(spec, clickable)
        if self.truncated:
            raise ActionError('Incomplete UI tree; cannot establish uniqueness')
        if len(rows) > 1:
            raise ActionError('Ambiguous UI target; use a longer path',
                              candidates=[r['path'][-320:] for r in rows[:5]])
        return self.describe(rows[0]) if rows else None


def query(engine, params):
    op = params['op']
    if op == 'observe':
        return engine.observe()
    stack = engine.stack()
    top = stack[-1] if stack else None
    if op == 'list':
        return {'stack': stack[-32:], 'screen': top, 'count': len(stack)}
    screen = params.get('screen', top)
    if not screen or screen not in stack:
        raise ActionError('Screen is not present', stack=stack[-4:])
    validate_selector(params, op in ('find', 'inspect'))
    tree = Tree(engine, screen)
    if op == 'inspect':
        node = tree.unique(params)
        if not node:
            raise ActionError('No visible control matches')
        return {'screen': screen, 'control': node}
    limit = number(params.get('limit', 30), 1, 100, 'limit')
    offset = number(params.get('offset', 0), 0, MAX_NODES, 'offset')
    depth = number(params.get('depth', MAX_DEPTH), 0, MAX_DEPTH, 'depth')
    if not all(isinstance(v, int) for v in (limit, offset, depth)):
        raise ActionError('limit, offset and depth must be integers')
    rows = [r for r in tree.matches(params) if r['depth'] <= depth and
            (op == 'find' or params.get('all') or r['type'] in PRESSABLE)]
    items, used = [], 0
    for row in rows[offset:offset+limit]:
        item = tree.describe(row)
        used += len(json.dumps(item, ensure_ascii=False).encode('utf-8'))
        if used > MAX_BYTES:
            if not items:
                raise ActionError('Control path exceeds response budget')
            break
        items.append(item)
    end = offset + len(items)
    return {'screen': screen, 'canvas': engine.sizes()[0], 'count': len(rows), 'controls': items,
            'next': end if end < len(rows) else None, 'truncated': tree.truncated}


def validate_selector(step, required):
    for key in ('screen', 'path', 'text'):
        if key in step:
            check_string(step[key], key)
    if 'path' in step and not step['path'].strip('/'):
        raise ActionError('Invalid path')
    if required and not (step.get('path') or step.get('text')):
        raise ActionError('Specify a control path or text')


FIELDS = {
    'tap': ('x', 'y', 'unit'), 'hold': ('x', 'y', 'unit', 'duration_ms'),
    'swipe': ('x', 'y', 'to_x', 'to_y', 'second', 'duration_ms'),
    'key': ('key', 'duration_ms'), 'back': (), 'jump': (),
    'move': ('direction', 'duration_ms'), 'look': ('pitch', 'yaw'), 'walk_to': ('x', 'z'),
    'click': ('path', 'text'), 'wait_ui': ('path', 'text'), 'wait': ('duration_ms',)
}


def validate(step):
    if not isinstance(step, dict) or not isinstance(step.get('type'), STRING) or step['type'] not in FIELDS:
        raise ActionError('Unknown action type')
    kind = step['type']
    if set(step) - set(FIELDS[kind]) - {'type', 'screen'}:
        raise ActionError('Unexpected parameter for ' + kind)
    validate_selector(step, kind == 'click' or (kind == 'wait_ui' and 'screen' not in step))
    if kind in ('tap', 'hold'):
        unit = step.get('unit', 'relative')
        if unit not in ('relative', 'px', 'ui'):
            raise ActionError('unit must be relative, px or ui')
        for key in ('x', 'y'):
            number(step.get(key), 0, 1 if unit == 'relative' else 65535, key)
    elif kind == 'swipe':
        for key in ('x', 'y', 'to_x', 'to_y'):
            number(step.get(key), 0, 1, key)
        if 'second' in step:
            if not isinstance(step['second'], list) or len(step['second']) != 4:
                raise ActionError('second must be [x,y,to_x,to_y]')
            for value in step['second']:
                number(value, 0, 1, 'second')
        number(step.get('duration_ms', 300), 16, 3000, 'duration_ms')
    elif kind == 'key':
        check_string(step.get('key'), 'key')
    elif kind == 'look':
        number(step.get('pitch'), -90, 90, 'pitch')
        number(step.get('yaw'), -180, 180, 'yaw')
    elif kind == 'walk_to':
        for key in ('x', 'z'):
            number(step.get(key), -30000000, 30000000, key)
    elif kind == 'move' and step.get('direction') not in tuple(DIRECTIONS):
        raise ActionError('direction must be forward, back, left or right')
    if 'duration_ms' in step or kind == 'wait':
        number(step.get('duration_ms'), 1, 5000, 'duration_ms')


class Job(object):
    """Only one writer. Each tick performs at most one input transition."""
    def __init__(self, engine, actions, deadline):
        if not isinstance(actions, list) or not 1 <= len(actions) <= 32:
            raise ActionError('Expected 1..32 actions')
        for index, step in enumerate(actions):
            try:
                validate(step)
                if step['type'] in ('tap', 'hold'):
                    engine.point(step)
                if step['type'] == 'key':
                    engine.key_code(step['key'])
            except ActionError as error:
                error.detail['index'] = index
                raise
        self.engine, self.actions, self.deadline = engine, actions, deadline
        self.results = []
        self.release = None
        self.phase = 'start'
        self.previous = None
        self.not_before = 0
        self.gesture_id = None
        self.gesture_result = None
        self.initial_stack = engine.stack()

    def gesture_done(self, result):
        if self.gesture_id and result.get('id') == self.gesture_id:
            self.gesture_result = result

    def walk(self, step, now, top):
        # Short, line-of-sight movement only: no teleporting or automatic obstacle removal.
        eng = self.engine
        position = eng.factory.CreatePos(eng.player).GetFootPos()
        if not position:
            raise ActionError('Player position unavailable', 'game_world_not_ready')
        dx, dz = step['x'] - position[0], step['z'] - position[2]
        distance = math.hypot(dx, dz)
        if self.phase != 'walk':
            if distance > 16:
                raise ActionError('walk_to is limited to 16 blocks')
            self.motion = eng.factory.CreateActorMotion(eng.player)
            self.dimension = eng.game.GetCurrentDimension()
            self.best, self.progress_at = distance, now
            self.phase = 'walk'
        if top != self.detail['screen'] or self.dimension != eng.game.GetCurrentDimension():
            raise ActionError('Screen or dimension changed while walking', 'game_world_not_ready')
        if distance <= 0.65:
            self.cleanup()
            self.detail['distance'] = round(distance, 3)
            self.phase, self.not_before = 'after', now + 0.15
            return
        if distance < self.best - 0.10:
            self.best, self.progress_at = distance, now
        if now - self.progress_at >= 1.5:
            raise ActionError('No progress towards target', 'timeout', distance=round(distance, 3))
        yaw = eng.factory.CreateRot(eng.player).GetRot()[1]
        delta = math.atan2(-dx, dz) - math.radians(yaw)
        self.release = self.motion.UnlockInputVector
        if self.motion.LockInputVector((-math.sin(delta), math.cos(delta))) is False:
            raise ActionError('Engine rejected movement')

    def cleanup(self):
        if self.release:
            release, self.release = self.release, None
            if release() is False:
                raise ActionError('Engine rejected input release', 'internal_error')

    def finish(self, error=None):
        try:
            self.cleanup()
        except Exception as exc:
            error = failure(exc)
        result = {'completed': len(self.results), 'steps': self.results,
                  'before': self.initial_stack[-4:], 'after': (optional(self.engine.stack) or [])[-4:]}
        if error:
            result['error'] = error
            result['index'] = len(self.results)
        return result

    def tick(self, now):
        try:
            if now >= self.deadline:
                raise ActionError('Action deadline exceeded', 'timeout')
            return self.advance(now)
        except Exception as exc:
            return self.finish(failure(exc))

    def advance(self, now):
        step = self.actions[len(self.results)]
        kind = step['type']
        eng = self.engine
        if self.phase == 'gesture':
            if self.gesture_result is None:
                return
            self.release = None
            self.gesture_id = None
            if not self.gesture_result.get('ok'):
                raise ActionError(self.gesture_result.get('message', 'Gesture failed'), 'game_world_not_ready')
            self.phase, self.not_before = 'after', now + 0.1
            return
        if self.phase == 'release':
            if kind == 'move' and eng.stack()[-1:] != [self.detail['screen']]:
                raise ActionError('Screen changed during movement', 'game_world_not_ready')
            if now < self.not_before:
                return
            self.cleanup()
            self.phase = 'after'
            self.not_before = now + 0.10
            return
        if self.phase == 'after':
            if now < self.not_before:
                return
            self.results.append(self.detail)
            if len(self.results) == len(self.actions):
                return self.finish()
            self.phase, self.previous = 'start', None
            return

        stack = eng.stack()
        top = stack[-1] if stack else None
        if not top and kind == 'wait_ui':
            return
        if not top and kind != 'wait':
            raise ActionError('No active screen', 'game_world_not_ready')
        if 'screen' in step and top != step['screen']:
            if kind == 'wait_ui':
                return
            raise ActionError('Top screen changed', actual=top)
        if self.phase == 'walk':
            return self.walk(step, now, top)
        self.detail = {'type': kind, 'screen': top}
        accepted = None
        duration = step.get('duration_ms', 500 if kind in ('move', 'hold') else 60) / 1000.0
        point = None
        if kind == 'swipe':
            tracks = [[step[k] for k in ('x', 'y', 'to_x', 'to_y')]]
            if 'second' in step:
                tracks.append(step['second'])
            runtime = eng.runtime
            self.gesture_id = '%s:%s:%s' % (runtime.session, runtime.stats['pumps'], runtime.stats['connects'])
            self.gesture_result = None
            gesture = {'id': self.gesture_id, 'session': runtime.session}
            millis = int(step.get('duration_ms', 300))
            if now + millis / 1000.0 >= self.deadline:
                raise ActionError('Insufficient time for swipe', 'timeout')
            if not runtime._notify('runtime.gesture', dict(gesture, tracks=tracks, duration_ms=millis,
                                                           deadline_ms=int(self.deadline * 1000))):
                raise ActionError('Cannot dispatch gesture', 'device_offline')
            self.release = lambda: runtime._notify('runtime.gesture', dict(gesture, cancel=True))
            self.phase = 'gesture'
            self.detail.update(method='android_touch', pointers=len(tracks))
            return
        if kind == 'wait_ui':
            if step.get('path') or step.get('text'):
                if now < self.not_before:
                    return
                self.not_before = now + 0.1
                if not Tree(eng, top).matches(step):
                    return
        elif kind == 'click':
            target = Tree(eng, top).unique(step, True)
            if target is None:
                raise ActionError('No matching visible button; use wait_ui before click')
            if not target.get('center') or min(target['box'][2:]) <= 0:
                raise ActionError('Control has no area')
            point = target['center']
            signature = (top, target['path'], point)
            if signature != self.previous:
                self.previous = signature
                return
            self.detail['path'] = target['path'][-160:]
        elif kind in ('tap', 'hold'):
            point = eng.point(step)
        elif kind == 'wait':
            self.phase, self.not_before = 'after', now + duration
            return
        elif kind == 'key':
            code = eng.key_code(step['key'])
            self.detail['code'] = code
            send = getattr(eng.gui, 'simulate_keyboard_event', None)
            if not send:
                raise ActionError('Keyboard input is not supported', 'not_implemented')
            self.release = lambda: send(code, 0)
            accepted = send(code, 1)
        elif kind == 'back':
            if len(stack) < 2:
                raise ActionError('Cannot pop the base game screen')
            accepted = eng.client.PopTopUI()
        elif kind in ('move', 'look', 'jump', 'walk_to'):
            if len(stack) != 1 or not top.endswith(('hud_screen', 'in_game_play_screen')):
                raise ActionError('Close the active screen before moving')
            if kind == 'walk_to':
                return self.walk(step, now, top)
            if kind == 'jump':
                accepted = eng.client.SimulateJump()
            elif kind == 'look':
                accepted = eng.factory.CreateRot(eng.player).SetRot((step['pitch'], step['yaw']))
            else:
                motion = eng.factory.CreateActorMotion(eng.player)
                self.release = motion.UnlockInputVector
                accepted = motion.LockInputVector(DIRECTIONS[step['direction']])
        if point is not None:
            if not all(0 <= value < size for value, size in zip(point, eng.sizes()[0])):
                raise ActionError('Control center is outside the screen')
            method, press, self.release = eng.press(point)
            self.detail.update(method=method, point=point)
            accepted = press()
        if accepted is False:
            raise ActionError('Engine rejected ' + kind)
        self.phase = 'release' if self.release else 'after'
        self.not_before = now + (duration if self.release else 0.1)


def failure(exc):
    if isinstance(exc, ActionError):
        return exc.detail
    return {'code': 'internal_error', 'message': type(exc).__name__ + ': ' + text(str(exc))[:240]}
