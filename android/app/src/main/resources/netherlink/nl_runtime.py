# coding: utf-8
"""NetherLink 游戏内运行时（Python 2，dev 版游戏自带的解释器）。

由宿主在引擎就绪、进入任何世界之前，经 nativeJsCall execfile 一次性安装到 sys.modules['_netherlink']。
Python 虚拟机在进程内全局存在，模块不随世界的加载与卸载而回收；它不是 Mod，不进入任何行为包。

通信：模块作为客户端连接 agent 的本机回环端口（NL_RUNTIME_CONFIG.port），首条消息携带会话令牌。
分帧：u32 大端长度 + UTF-8 JSON；消息为 JSON-RPC 2.0（与 NetherLink 的 nl_proto 一致）。

线程模型（依据 ModSDK 3.10.100 源码与实测）：
- socket 线程只负责收发和入队，从不调用游戏 API，也不会因为某个请求而阻塞；
- 客户端任务由原生全局事件 notify 'on_tick_update' 在客户端主线程消费。该事件在启动器阶段（没有世界）就在触发，
  且从不注销；注册失败时退回由宿主经 nativeJsCall 周期性调用 pump()；
- 服务端任务由安装时注册的永久处理器 eventUtil.ListenForEngineServer('OnScriptTickServer') 在服务端线程消费。
  永久处理器挂在全局事件总线上，卸载世界时不会被清除，加载新世界后自动生效；不依赖 safaia 系统。
  注册失败时退回 Safaia 的 RunInServer；
- 游戏状态（是否在世界中）只在客户端 tick 中采集并缓存；socket 线程只读缓存；
- 世界卸载时，服务端队列中尚未执行的任务立即以 game_world_not_ready 失败，绝不留到下一个世界执行；
- 不从非游戏线程调用 AddTimer（TimerManager 是无锁的 heapq）。
"""
import collections
import json
import os
import socket
import struct
import sys
import threading
import time
import traceback
import types

VERSION = 1
_MAX_FRAME = 16 * 1024 * 1024
_MAX_CAPTURE = 256 * 1024
_MAX_TASKS_PER_PUMP = 16

try:
    _TEXT = unicode
    _LONG = long
except NameError:  # pragma: no cover - 只运行在 Python 2
    _TEXT = str
    _LONG = int


# ---------------------------------------------------------------------------
# 执行语义（参考 MCDevTool IPCSystem 的值转换与 eval/exec 处理，修正其共享 globals 的问题）

def _safe_repr(value):
    try:
        return repr(value)
    except Exception:
        return '<repr failed>'


def _type_name(value):
    try:
        return type(value).__name__
    except Exception:
        return 'unknown'


def _json_safe(value, depth=0):
    if depth > 8:
        return {'__type__': _type_name(value), '__repr__': _safe_repr(value)}
    if value is None or isinstance(value, (bool, int, _LONG, float)):
        return value
    if isinstance(value, _TEXT):
        return value
    if isinstance(value, str):
        try:
            return value.decode('utf-8')
        except UnicodeDecodeError:
            return {'__type__': 'bytes', '__repr__': _safe_repr(value)}
    if isinstance(value, (list, tuple, set, frozenset)):
        return [_json_safe(item, depth + 1) for item in value]
    if isinstance(value, dict):
        result = {}
        for key, item in value.items():
            if not isinstance(key, _TEXT):
                key = _safe_repr(key) if not isinstance(key, str) else key.decode('utf-8', 'replace')
            result[key] = _json_safe(item, depth + 1)
        return result
    return {'__type__': _type_name(value), '__repr__': _safe_repr(value)}


def _code_text(code):
    if isinstance(code, _TEXT):
        return code
    try:
        return code.decode('utf-8')
    except Exception:
        return code


def _compile(code, mode, filename):
    try:
        return compile(code, filename, mode)
    except SyntaxError as error:
        # 带编码声明的源码不能以 unicode 编译，退回 UTF-8 字节串
        if 'encoding declaration' not in str(error) or not isinstance(code, _TEXT):
            raise
        return compile(code.encode('utf-8'), filename, mode)


class _Capture(object):
    def __init__(self, outer=None):
        self.outer = outer  # 被捕获之前的流（游戏日志）：捕获的同时照样写给它
        self.parts = []
        self.size = 0
        self.truncated = False

    def write(self, text):
        # 输出既随结果返回给调用方，也照常进游戏日志，在工作台和 nlk logs 里看得到
        if self.outer is not None and self.size < _MAX_CAPTURE:
            try:
                self.outer.write(text)
            except Exception:
                pass
        if not isinstance(text, _TEXT):
            text = str(text).decode('utf-8', 'replace')
        if self.size >= _MAX_CAPTURE:
            self.truncated = True
            return
        remaining = _MAX_CAPTURE - self.size
        if len(text) > remaining:
            text = text[:remaining]
            self.truncated = True
        self.parts.append(text)
        self.size += len(text)

    def flush(self):
        pass

    def value(self):
        return u''.join(self.parts)


def _execute(code, namespace, side, request_id):
    """在当前线程执行代码，返回结构化结果。先尝试按表达式求值，失败再按语句执行并读取 _result。"""
    code = _code_text(code)
    filename = '<netherlink:%s:%s>' % (side, request_id)
    previous = sys.stdout, sys.stderr
    stdout, stderr = _Capture(previous[0]), _Capture(previous[1])
    started = time.time()
    value, exception = None, None
    try:
        sys.stdout, sys.stderr = stdout, stderr
        try:
            compiled = _compile(code, 'eval', filename)
        except SyntaxError:
            compiled = _compile(code, 'exec', filename)
            namespace.pop('_result', None)
            exec compiled in namespace
            value = namespace.pop('_result', None)
        else:
            value = eval(compiled, namespace)
    except BaseException as error:  # 包括 SystemExit / KeyboardInterrupt：绝不能让测试代码结束游戏线程
        exception = {
            'type': _type_name(error),
            'message': _safe_repr(error.args[0]) if len(getattr(error, 'args', ())) == 1 else _safe_repr(error),
            'traceback': traceback.format_exc(),
        }
        try:
            previous[1].write(traceback.format_exc())
        except Exception:
            pass
    finally:
        sys.stdout, sys.stderr = previous
    return {
        'side': side,
        'ok': exception is None,
        'value': _json_safe(value),
        'repr': _safe_repr(value),
        'type': _type_name(value),
        'stdout': stdout.value(),
        'stderr': stderr.value(),
        'echoed': True,  # stdout 里的内容也写进了游戏日志，读日志的一方据此去重
        'output_truncated': stdout.truncated or stderr.truncated,
        'exception': exception,
        'duration_ms': int((time.time() - started) * 1000),
    }


# ---------------------------------------------------------------------------
# 运行时

class _Task(object):
    __slots__ = ('request_id', 'side', 'code', 'received_at', 'kind', 'params', 'connection')

    def __init__(self, request_id, side, code, kind='exec', params=None):
        self.request_id = request_id
        self.side = side
        self.code = code
        self.received_at = time.time()
        self.kind = kind          # exec | reload_python | reload_world | automation
        self.connection = None
        self.params = params or {}


class _TickBinder(object):
    """原生 notify 与事件总线按方法名回调，处理器必须是长期存活对象上的具名方法。"""

    def __init__(self, runtime):
        self.runtime = runtime

    def on_tick_update(self):
        try:
            self.runtime.pump()
        except Exception:
            pass  # 绝不让异常打断引擎的 tick

    def on_server_tick(self, *args):
        try:
            self.runtime.pump_server()
        except Exception:
            pass


class Runtime(object):
    def __init__(self, config):
        self.port = int(config['port'])
        self.token = config['token']
        self.session = config.get('session')
        self.namespaces = {
            'client': {'__name__': '__netherlink_client__'},
            'server': {'__name__': '__netherlink_server__'},
        }
        self._client_tasks = collections.deque()
        self._automation_script = config.get('automation_script')
        self._automation = None
        self._action = None
        self._queue_lock = threading.Lock()
        self._send_lock = threading.Lock()
        self._sock = None
        self._stopped = False
        self._server_tasks = collections.deque()  # 由客户端 tick 转入，服务端 tick 消费
        self._server_pending = {}  # 仅退回 RunInServer 时使用：request_id -> _Task
        self.stats = {'connects': 0, 'received': 0, 'completed': 0, 'pumps': 0, 'server_pumps': 0}
        self.tick_source = None    # 'notify' | 'host'
        self.server_source = None  # 'event_bus' | 'run_in_server'
        self._binder = _TickBinder(self)  # 原生回调按方法名查找绑定对象，必须保持引用
        self.state = {'level_id': None, 'sampled_at': None}  # 只由 pump（游戏主线程）写入
        self._last_in_world = None  # 上次通知 agent 的世界状态（见 pump）
        self._ready_level = None    # 已确认加载完成的世界（见 _world_ready）
        self._level_since = None    # (level_id, 首次看到它的时刻)
        self._client_api = None
        self.data_roots = list(config.get('data_roots') or [])  # 游戏数据目录，用于找到行为包里的脚本
        self.reload_since = time.time()  # 文件修改时间晚于它的已加载模块视为"已改动"（见 _reload_python）
        self.start_world = config.get('start_world')  # {'script', 'globals'}：重新进入世界用（见 _reload_world）
        self._world_reload = None  # 进行中的存档重载：{'phase': leaving|entering, 'addons', 'since', 'left_at'}
        self.launcher_hidden = False  # 网易启动画面是否已被隐藏（见 _sync_launcher_scene）
        self._settings_level = None   # 已检查过通用设置的世界（见 _ensure_offline_general_settings）
        self._thread = threading.Thread(target=self._connection_loop, name='netherlink-runtime')
        self._thread.daemon = True
        self._thread.start()

    # --- socket 线程 ---------------------------------------------------------

    def _connection_loop(self):
        delay = 0.5
        while not self._stopped:
            sock = None
            try:
                sock = socket.create_connection(('127.0.0.1', self.port), timeout=5.0)
                sock.settimeout(None)
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self._sock = sock
                self.stats['connects'] += 1
                delay = 0.5
                self._notify('runtime.hello', {
                    'token': self.token, 'version': VERSION, 'session': self.session,
                    'python': sys.version, 'connects': self.stats['connects'],
                })
                # 重连后补发一次当前的世界状态（agent 可能在此期间重启过）
                level_id = self.state['level_id']
                self._notify('runtime.world', {'in_world': level_id is not None, 'level_id': level_id})
                self._read_loop(sock)
            except Exception:
                pass
            finally:
                self._sock = None
                if sock is not None:
                    try:
                        sock.close()
                    except Exception:
                        pass
            time.sleep(delay)
            delay = min(delay * 2, 5.0)

    def retarget(self, port, token):
        """agent 重启后改连新的接入点：更新地址与令牌并断开当前连接，连接线程随即重连。"""
        self.port = int(port)
        self.token = token
        sock = self._sock
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except Exception:
                pass
        return True

    def _read_loop(self, sock):
        while not self._stopped:
            header = self._recv_exact(sock, 4)
            if header is None:
                return
            length = struct.unpack('>I', header)[0]
            if length == 0 or length > _MAX_FRAME:
                return
            payload = self._recv_exact(sock, length)
            if payload is None:
                return
            try:
                message = json.loads(payload.decode('utf-8'))
            except Exception:
                return
            self._on_message(message)

    @staticmethod
    def _recv_exact(sock, length):
        chunks, received = [], 0
        while received < length:
            chunk = sock.recv(length - received)
            if not chunk:
                return None
            chunks.append(chunk)
            received += len(chunk)
        return ''.join(chunks)

    def _on_message(self, message):
        request_id = message.get('id')
        method = message.get('method')
        params = message.get('params') or {}
        if request_id is None or not method:
            return  # 运行时不接收通知
        self.stats['received'] += 1
        if method == 'runtime.ping':
            state = dict(self.state)
            self._reply(request_id, result={'pong': True, 'stats': dict(self.stats), 'in_world': state['level_id'] is not None,
                                            'level_id': state['level_id'], 'sampled_at': state['sampled_at'],
                                            'server_queue': len(self._server_tasks),
                                            'tick_source': self.tick_source, 'server_source': self.server_source})
        elif method == 'py.exec':
            side = params.get('side', 'client')
            code = params.get('code')
            if side not in ('client', 'server') or not isinstance(code, basestring):
                self._reply(request_id, error=(-32602, 'py.exec requires side client|server and code', 'invalid_argument'))
                return
            with self._queue_lock:
                self._client_tasks.append(_Task(request_id, side, code))  # 服务端任务也先在主线程 pump 中投递
        elif method == 'gesture.done':
            with self._queue_lock:
                self._client_tasks.append(_Task(request_id, 'client', None, 'gesture_done', params))
            self._reply(request_id, result={})
        elif method == 'game.automation':
            task = _Task(request_id, 'client', None, 'automation', params)
            task.connection = self._sock
            with self._queue_lock:
                self._client_tasks.append(task)
        elif method == 'py.reload':
            modules = params.get('modules') or []
            if not isinstance(modules, list) or not all(isinstance(name, basestring) for name in modules):
                self._reply(request_id, error=(-32602, 'py.reload modules must be a list of module names', 'invalid_argument'))
                return
            with self._queue_lock:
                self._client_tasks.append(_Task(request_id, 'client', None, 'reload_python', {'modules': modules}))
        elif method == 'world.reload':
            with self._queue_lock:
                self._client_tasks.append(_Task(request_id, 'client', None, 'reload_world',
                                                {'addons': bool(params.get('addons'))}))
        else:
            self._reply(request_id, error=(-32601, 'unknown method %s' % method, 'not_implemented'))

    def _notify(self, method, params):
        return self._send({'jsonrpc': '2.0', 'method': method, 'params': params})

    def _reply(self, request_id, result=None, error=None):
        message = {'jsonrpc': '2.0', 'id': request_id}
        if error is not None:
            code, text, symbol = error
            message['error'] = {'code': code, 'message': text, 'data': {'code': symbol}}
        else:
            message['result'] = result
        self._send(message)

    def _send(self, message):
        sock = self._sock
        if sock is None:
            return False
        try:
            data = json.dumps(message, ensure_ascii=False)
            if isinstance(data, _TEXT):
                data = data.encode('utf-8')
            with self._send_lock:
                sock.sendall(struct.pack('>I', len(data)) + data)
            return True
        except Exception:
            return False

    # --- 游戏线程 -------------------------------------------------------------

    def pump(self):
        """由宿主在游戏的 Python 主线程上周期性调用。返回本次处理的任务数。"""
        self.stats['pumps'] += 1
        level = self._level_id()
        ready = self._world_ready(level)
        self.state = {'level_id': level, 'ready': ready, 'sampled_at': time.time()}
        if level is None:
            self._fail_server_queue('world unloaded before the server task ran')
        in_world = level is not None  # 引擎层面已有世界（地形与界面可能还在加载）
        self._sync_launcher_scene(in_world)
        if ready and level != self._settings_level:
            self._settings_level = level
            _ensure_offline_general_settings()
        if ready != self._last_in_world:
            # 进出世界（包括重载存档）都通知 agent：它据此更新游戏阶段与 world_epoch。
            # "进入"以玩家加载完成为准，这时截图、测试才有意义
            self._last_in_world = ready
            self._notify('runtime.world', {'in_world': ready, 'level_id': level})
        if self._world_reload is not None:
            self._advance_world_reload(in_world)
        processed = 0
        while processed < _MAX_TASKS_PER_PUMP:
            with self._queue_lock:
                if not self._client_tasks:
                    break
                task = self._client_tasks.popleft()
            processed += 1
            if task.kind == 'reload_python':
                self._complete(task, self._reload_python(task.params.get('modules')))
            elif task.kind == 'reload_world':
                self._cancel_action('World reload', 'game_world_not_ready')
                self._reload_world(task)
            elif task.kind == 'automation':
                self._automation_request(task)
            elif task.kind == 'gesture_done':
                if self._action:
                    self._action[1].gesture_done(task.params)
            elif task.side == 'client':
                self._complete(task, _execute(task.code, self.namespaces['client'], 'client', task.request_id))
            else:
                self._dispatch_server(task)
        if self._action:
            task, job = self._action
            if self._sock is not task.connection or not ready or job.engine.level != level or self._world_reload:
                self._cancel_action('Session or world ended', 'game_world_not_ready')
            else:
                result = job.tick(time.time())
                if result is not None:
                    self._action = None
                    if task.params.get('observe'):
                        result['observation'] = self._automation.optional(job.engine.observe)
                    self._answer_action(task, result)
        return processed

    def _answer_action(self, task, result):
        # 新连接的 RPC id 可能重新从 1 开始，旧任务不能在新连接上回复。
        if self._sock is task.connection:
            self.stats['completed'] += 1
            result['elapsed_ms'] = int((time.time() - task.received_at) * 1000)
            self._reply(task.request_id, result=_json_safe(result))

    def _cancel_action(self, reason, code):
        if not self._action:
            return False
        task, job = self._action
        self._action = None
        self._answer_action(task, job.finish({'code': code, 'message': reason}))
        return True

    def _automation_request(self, task):
        if task.connection is not self._sock:
            return
        params = task.params
        op = params.get('op')
        if op == 'cancel':
            code = params.get('reason')
            if code not in ('device_offline', 'game_world_not_ready'):
                code = 'invalid_argument'
            cancelled = self._cancel_action('Action cancelled', code)
            self._answer_action(task, {'cancelled': cancelled})
            return
        if not self.state.get('ready') or self._world_reload:
            self._reply(task.request_id, error=(-32000, 'Wait for the game world', 'game_world_not_ready'))
            return
        try:
            if self._automation is None:
                module = types.ModuleType('_nl_automation')
                execfile(self._automation_script, module.__dict__)
                self._automation = module
            api = self._automation
            deadline = task.received_at + params['timeout_ms'] / 1000.0
            if time.time() >= deadline:
                raise api.ActionError('Expired before execution', 'timeout')
            engine = api.Engine()
            engine.runtime = self
            if op in ('observe', 'list', 'tree', 'find', 'inspect'):
                result = api.query(engine, params)
                result['busy'] = bool(self._action)
                self._answer_action(task, result)
            elif op == 'act':
                if self._action:
                    raise api.ActionError('Another sequence is active; use nlk act --cancel')
                self._action = (task, api.Job(engine, params.get('actions'), deadline))
            else:
                raise api.ActionError('Unknown automation operation')
        except Exception as exc:
            if self._automation is None:
                self._reply(task.request_id, error=(-32000, 'Cannot load automation: ' + str(exc), 'not_implemented'))
            else:
                error = self._automation.failure(exc)
                result = {'error': error}
                if 'index' in error:
                    result.update(completed=0, index=error.pop('index'), steps=[])
                self._answer_action(task, result)

    # --- 重载（游戏主线程） ------------------------------------------------------

    def _pack_dirs(self):
        """行为包目录（每个包一个子目录）：全局的 behavior_packs 与各存档自带的 behavior_packs。
        引擎的数据布局在 <根>/games/com.netease 与 <根> 两处都出现过（存档实测在 <根>/minecraftWorlds），两处都找。"""
        dirs = []
        for root in self.data_roots:
            for base in (os.path.join(root, 'games', 'com.netease'), root):
                parents = [os.path.join(base, 'behavior_packs'), os.path.join(base, 'development_behavior_packs')]
                worlds = os.path.join(base, 'minecraftWorlds')
                if os.path.isdir(worlds):
                    for world in os.listdir(worlds):
                        parents.append(os.path.join(worlds, world, 'behavior_packs'))
                for parent in parents:
                    if os.path.isdir(parent):
                        for name in os.listdir(parent):
                            path = os.path.join(parent, name)
                            if os.path.isdir(path) and path not in dirs:
                                dirs.append(path)
        return dirs

    @staticmethod
    def _module_source(name, module, pack_dirs):
        """模块的源文件。网易 Mod 的模块 __file__ 是点分形式（在包目录下拼出 .py），普通模块是真实路径。"""
        path = getattr(module, '__file__', None)
        if not path:
            return None
        if path.endswith(('.pyc', '.pyo')):
            path = path[:-1]
        if os.path.isabs(path):
            return path if os.path.isfile(path) else None
        relative = path if path.endswith('.py') else path.replace('.', '/') + '.py'
        for candidate in (relative, name.replace('.', '/') + '.py'):
            for pack in pack_dirs:
                full = os.path.join(pack, candidate)
                if os.path.isfile(full):
                    return full
        return None

    def _reload_python(self, modules):
        """热更 Python 模块（NetEase 的 xupdate.update：原地替换函数与类，已有对象随之更新）。
        给出 modules 时只更新这些；否则更新源文件修改时间晚于上次重载的已加载模块。逐个捕获异常。"""
        started = time.time()
        try:
            from common.utils import xupdate
        except Exception:
            xupdate = None
        pack_dirs = self._pack_dirs()
        targets, not_loaded = [], []
        latest = self.reload_since
        if modules:
            for name in modules:
                module = sys.modules.get(name)
                if module is None:
                    not_loaded.append(name)
                else:
                    targets.append((name, self._module_source(name, module, pack_dirs)))
        else:
            for name, module in list(sys.modules.items()):
                if module is None or name in ('__main__', '_netherlink'):
                    continue
                path = self._module_source(name, module, pack_dirs)
                if path is None:
                    continue
                try:
                    mtime = os.stat(path).st_mtime
                except OSError:
                    continue
                if mtime > self.reload_since:
                    targets.append((name, path))
                    latest = max(latest, mtime)
        updated, failed = [], []
        for name, path in sorted(targets):
            try:
                if xupdate is not None:
                    xupdate.update(name)
                else:
                    reload(sys.modules[name])
                updated.append({'module': name, 'file': path})
            except BaseException as error:
                failed.append({'module': name, 'file': path, 'type': _type_name(error), 'message': _safe_repr(error),
                               'traceback': traceback.format_exc()})
        self.reload_since = max(latest, started)
        return {
            'kind': 'python', 'mode': 'modules' if modules else 'changed', 'ok': not failed,
            'updated': updated, 'failed': failed, 'not_loaded': not_loaded,
            'engine': 'xupdate' if xupdate is not None else 'reload',
            'pack_dirs': len(pack_dirs), 'duration_ms': int((time.time() - started) * 1000),
        }

    def _reload_world(self, task):
        """重载存档（addons 时先重载资源）。安卓版的引擎没有 restart_local_game，所以拆成：先回复调用方，
        退出世界（quit_local_game），离开后刷新资源（addons），再执行一次离线进世界脚本。之后由每个 tick 推进
        （_advance_world_reload）。重新进入世界由 runtime.world 通知体现，agent 据此把 world_epoch 加一。"""
        addons = task.params.get('addons')
        level_id = self.state['level_id']
        if level_id is None:
            self._reply(task.request_id, error=(-32000, 'no world is loaded', 'game_world_not_ready'))
            return
        if self._world_reload is not None:
            self._reply(task.request_id, error=(-32000, 'a world reload is already in progress', 'game_world_not_ready'))
            return
        try:
            native = __import__('_clientlevel')
            needed = ('quit_local_game', 'refresh_addons') if addons else ('quit_local_game',)
            missing = [name for name in needed if not hasattr(native, name)]
        except Exception:
            missing = ['_clientlevel']
        script = (self.start_world or {}).get('script')
        if not script or not os.path.isfile(script):
            missing.append('the world start script')
        if missing:
            self._reply(task.request_id, error=(-32000, 'cannot reload the world: missing ' + ', '.join(missing), 'not_implemented'))
            return
        self._reply(task.request_id, result={'kind': 'addons' if addons else 'world', 'restarting': True, 'level_id': level_id})
        self.stats['completed'] += 1
        self._world_reload = {'phase': 'leaving', 'addons': addons, 'since': time.time(), 'left_at': None}
        try:
            __import__('clientlevel').quit_local_game()
        except Exception:
            traceback.print_exc()
            self._world_reload = None

    def _advance_world_reload(self, in_world):
        """每个 tick 推进存档重载。离开世界后稍等 1 秒让引擎回到主菜单，再进入；每段都有超时，失败写进游戏日志。"""
        reload_state = self._world_reload
        now = time.time()
        if reload_state['phase'] == 'leaving':
            if in_world:
                if now - reload_state['since'] > 60:
                    print('[NetherLink] world reload: the world did not unload within 60s')
                    self._world_reload = None
                return
            if reload_state['left_at'] is None:
                reload_state['left_at'] = now
                reload_state['next_try'] = now + 1.0
                return
            if now < reload_state['next_try']:
                return
            # 刚离开世界时引擎还在收尾，play_world 会返回 False（不产生任何副作用）：每 2 秒重试，最多 60 秒
            try:
                if reload_state['addons'] and not reload_state.get('refreshed'):
                    __import__('clientlevel').refresh_addons()
                    reload_state['refreshed'] = True
                start = self.start_world
                scope = dict(start.get('globals') or {})
                execfile(start['script'], scope)
                reload_state['phase'] = 'entering'
                reload_state['since'] = now
            except Exception:
                reload_state['attempts'] = reload_state.get('attempts', 0) + 1
                if now - reload_state['left_at'] > 60:
                    traceback.print_exc()
                    print('[NetherLink] world reload: could not enter the world again after %d attempts' % reload_state['attempts'])
                    self._world_reload = None
                else:
                    reload_state['next_try'] = now + 2.0
        elif in_world or now - reload_state['since'] > 180:
            if not in_world:
                print('[NetherLink] world reload: the world was not entered again within 180s')
            self._world_reload = None

    def _complete(self, task, result):
        result['queued_ms'] = int((time.time() - task.received_at) * 1000) - result['duration_ms']
        self.stats['completed'] += 1
        self._reply(task.request_id, result=result)

    def _sync_launcher_scene(self, in_world):
        """网易的启动画面（launcher_scene，显示"检查资源更新中…"）原本由 SDK 登录后关闭；离线进世界跳过了 SDK，
        需要我们关闭它，否则它一直盖在游戏画面上。只在世界中隐藏，离开世界后恢复（主菜单就是它），
        这样加载过程与退出世界后都不会黑屏。只在状态变化时操作一次。"""
        if in_world == self.launcher_hidden:
            return
        try:
            module = sys.modules.get('launcher.launcher')
            scene = getattr(module, 'base_scene', None)
            if scene is None or scene.getName() != 'launcher_scene':
                return
            scene.setVisible(not in_world)
            self.launcher_hidden = in_world
        except Exception:
            self.launcher_hidden = in_world  # 失败不重试，避免每帧报错

    def _world_ready(self, level):
        """世界里的玩家是否已加载完成（加载界面已经关闭）。

        level_id 在地形和界面加载之前就有效了（实测比加载完成早 10–15 秒）。加载期间最上层界面是 '-1'，
        加载完成后变成 in_game_play_screen / hud_screen。判定为完成后锁定到离开这个世界为止，
        中途打开、关闭界面不会来回跳。取不到界面信息时按已加载处理（与原先只看 level_id 相同）；
        level_id 有效后 120 秒仍未完成也按已加载处理，避免 launch / reload 一直等下去。
        """
        if level is None:
            self._ready_level = None
            self._level_since = None
            return False
        if self._ready_level == level:
            return True
        now = time.time()
        if self._level_since is None or self._level_since[0] != level:
            self._level_since = (level, now)
        try:
            if self._client_api is None:
                self._client_api = __import__('mod.client.extraClientApi', fromlist=['GetTopUI'])
            top = self._client_api.GetTopUI()
            loading = top in (None, -1, '-1', '')
        except Exception:
            loading = False
        if loading and now - self._level_since[1] < 120:
            return False
        if loading:
            print('[NetherLink] the loading screen is still up 120 s after entering the world; treating the world as loaded')
        self._ready_level = level
        return True

    @staticmethod
    def _level_id():
        """只能在游戏主线程调用。clientlevel 是引擎模块，离线进世界流程已验证其可靠。"""
        try:
            level = __import__('clientlevel').get_level_id()
            return level if level not in (None, -1, '-1', '') else None
        except Exception:
            return None

    def _dispatch_server(self, task):
        """在客户端 tick 中调用：把服务端任务交给服务端线程。"""
        if self.state['level_id'] is None:
            self._reply(task.request_id, error=(-32000, 'server side is not running (no world loaded)', 'game_world_not_ready'))
            return
        if self.server_source == 'event_bus':
            with self._queue_lock:
                self._server_tasks.append(task)
            return
        self._server_pending[task.request_id] = task
        try:
            import mod.client.extraClientApi as client_api
            system = client_api.GetSystem('Minecraft', 'safaia')  # 每次重新获取：系统对象随世界重建
            if system is None:
                raise RuntimeError('safaia client system is not available')
            system.RunInServer("__import__('_netherlink').RUNTIME._run_server_task(%r)" % (task.request_id,))
        except Exception:
            self._server_pending.pop(task.request_id, None)
            self._reply(task.request_id, error=(-32000, 'cannot schedule on server: ' + traceback.format_exc(),
                                                 'internal_error'))

    def pump_server(self):
        """由 OnScriptTickServer 在服务端线程调用。"""
        self.stats['server_pumps'] += 1
        for _ in range(_MAX_TASKS_PER_PUMP):
            with self._queue_lock:
                if not self._server_tasks:
                    return
                task = self._server_tasks.popleft()
            self._complete(task, _execute(task.code, self.namespaces['server'], 'server', task.request_id))

    def _fail_server_queue(self, reason):
        with self._queue_lock:
            dropped = list(self._server_tasks)
            self._server_tasks.clear()
        for task in dropped:
            self._reply(task.request_id, error=(-32000, reason, 'game_world_not_ready'))

    def register_ticks(self):
        """安装时在客户端主线程调用一次。返回实际采用的调度来源。"""
        try:
            notify = __import__('notify')
            notify.register_handle('on_tick_update', self._binder, self._binder.on_tick_update)
            self.tick_source = 'notify'
        except Exception:
            self.tick_source = 'host'
        try:
            event_util = __import__('common.eventUtil', fromlist=['instance'])
            event_util.instance.ListenForEngineServer('OnScriptTickServer', self._binder, self._binder.on_server_tick)
            self.server_source = 'event_bus'
        except Exception:
            self.server_source = 'run_in_server'
        return {'tick_source': self.tick_source, 'server_source': self.server_source}

    def _run_server_task(self, request_id):
        pending = self._server_pending.pop(request_id, None)
        if pending is not None:
            self._complete(pending, _execute(pending.code, self.namespaces['server'], 'server', request_id))


# ---------------------------------------------------------------------------
# 普通 .py 的导入器
#
# 安卓版只有网易的 McpImporter（sys.path_hooks），它只加载 .mcs（加密的字节码），
# 所以 PC 同步来的、未打包的 Mod 脚本需要这个导入器。它只在行为包目录（sys.path 里
# 含 behavior_packs 的条目，进世界时由引擎加入）中找 .py，找不到时交还给原有机制，
# .mcs 照常由 McpImporter 加载。热更（xupdate / reload）会再次调用 load_module，
# 在原模块对象上重新执行。

# ---------------------------------------------------------------------------
# 通用设置（Mod 设置界面）的离线兼容
#
# GeneralSettingsClientSystem（Minecraft/GeneralSetting）有两套实现，由 common.gameConfig.B_COCOS_ENABLED 决定：
# - cocos（dev 版默认）：用云端下发的 itemId（_getItemId → GetIIDByMcp）区分 Mod，界面是网易大厅的 cocos 资源窗口。
#   离线启动没有登录，拿不到 itemId，大厅的事件分发器也是空的：RegisterSettingInst 返回 None、OpenSettingUI 打不开；
# - 非 cocos：用 Mod 自己的 modNamespace 区分设置页，界面是引擎自带的 Python 版 SettingScreen，不需要登录。
# 离线时让这个系统走非 cocos 实现：每个 Mod 仍然各自一页（不伪造 itemId，否则所有 Mod 会挤进同一个设置实例），
# 不改全局的 B_COCOS_ENABLED（大厅的其他部分依赖它）。系统随世界创建，所以补丁打在类上，之后每个世界都生效。

_GENERAL_SETTINGS = 'mod.client.plugin.generalSetting.generalSettingsClientSystem'


def _offline_general_settings(system, ui_ready):
    """把一个按 cocos 创建的通用设置系统切到非 cocos 实现。ui_ready：界面已初始化（UiInitFinished 已经过去）。"""
    if not getattr(system, '_hasCocos', False):
        return False
    import mod.client.extraClientApi as client_api
    system._hasCocos = False
    system._RegisterProxy()  # 暂停界面里的"设置"入口
    if ui_ready:
        system._RegisterUI()
    else:
        system.ListenForEvent(client_api.GetEngineNamespace(), client_api.GetEngineSystemName(),
                              'UiInitFinished', system, system._RegisterUI)
    return True


def _patch_general_settings():
    try:
        module = __import__(_GENERAL_SETTINGS, fromlist=['GeneralSettingsClientSystem'])
        cls = module.GeneralSettingsClientSystem
    except Exception as error:
        return 'unavailable: %s' % _safe_repr(error)
    if getattr(cls, '_netherlink_offline', False):
        return 'patched'
    original_init = cls.__init__

    def __init__(self, namespace, system_name):
        original_init(self, namespace, system_name)
        try:
            _offline_general_settings(self, False)
        except Exception:
            traceback.print_exc()

    cls.__init__ = __init__
    cls._netherlink_offline = True
    return 'patched'


def _ensure_offline_general_settings():
    """进入世界时检查一次：补丁打晚了、系统已按 cocos 创建时，把现有实例也切过去（Mod 之前注册失败的需要重进世界）。"""
    _patch_general_settings()
    try:
        import mod.client.extraClientApi as client_api
        system = client_api.GetSystem('Minecraft', 'GeneralSetting')
        if system is not None:
            _offline_general_settings(system, True)
    except Exception:
        traceback.print_exc()


class _PyImporter(object):
    netherlink = True

    def _locate(self, fullname):
        relative = fullname.replace('.', '/')
        for base in sys.path:
            if not isinstance(base, basestring) or 'behavior_packs' not in base:
                continue
            package = os.path.join(base, relative, '__init__.py')
            if os.path.isfile(package):
                return package, True
            module = os.path.join(base, relative + '.py')
            if os.path.isfile(module):
                return module, False
        return None, False

    def find_module(self, fullname, path=None):
        return self if self._locate(fullname)[0] else None

    def load_module(self, fullname):
        path, is_package = self._locate(fullname)
        if path is None:
            raise ImportError('No module named %s' % fullname)
        module = sys.modules.get(fullname)
        created = module is None
        if created:
            module = types.ModuleType(fullname)
            sys.modules[fullname] = module
        module.__file__ = path
        module.__loader__ = self
        if is_package:
            module.__path__ = [os.path.dirname(path)]
            module.__package__ = fullname
        else:
            module.__package__ = fullname.rpartition('.')[0]
        try:
            with open(path, 'rb') as source:
                code = compile(source.read(), path, 'exec')
            exec code in module.__dict__
        except BaseException:
            if created:
                sys.modules.pop(fullname, None)
            raise
        return sys.modules.get(fullname, module)


def _install_importer():
    for finder in sys.meta_path:
        if getattr(finder, 'netherlink', False):
            return False
    sys.meta_path.append(_PyImporter())
    return True


# ---------------------------------------------------------------------------
# nlk test 的结果上报：一行 "[NL_TEST] {json}"，经游戏日志回到 PC。
# 写当前的 sys.stdout（网易在游戏初始化时把它接到日志上，晚于运行时安装，所以不能在安装时记下它）；
# 正在 nlk exec 的捕获中时绕过捕获，写到被捕获前的流，所以同步、异步调用都进同一份日志。

def _test_line(payload):
    stream = sys.stdout
    while isinstance(stream, _Capture) and stream.outer is not None:
        stream = stream.outer
    stream.write('[NL_TEST] ' + json.dumps(payload, ensure_ascii=True, default=repr) + '\n')
    try:
        stream.flush()
    except Exception:
        pass


def test(case, ok, **info):
    """上报一个用例的结果：_netherlink.test('spawn_titan', entity_id is not None, entity=entity_id)"""
    info['case'] = case
    info['ok'] = bool(ok)
    _test_line(info)


def test_done(**info):
    """测试结束（nlk test 收到这一行才返回）"""
    info['done'] = True
    _test_line(info)


# ---------------------------------------------------------------------------
# 安装：同一进程只安装一次

def _install(config):
    existing = sys.modules.get('_netherlink')
    if existing is not None and getattr(existing, 'RUNTIME', None) is not None:
        return {'installed': False, 'reason': 'already installed', 'version': existing.VERSION}
    module = types.ModuleType('_netherlink')
    module.VERSION = VERSION
    module.RUNTIME = Runtime(config)
    module.pump = module.RUNTIME.pump
    module.retarget = module.RUNTIME.retarget
    module.execute = _execute
    module.test = test
    module.test_done = test_done
    sys.modules['_netherlink'] = module
    sources = module.RUNTIME.register_ticks()
    module.TICK_SOURCE = sources['tick_source']
    result = {'installed': True, 'version': VERSION, 'py_importer': _install_importer(),
              'general_settings': _patch_general_settings()}
    result.update(sources)
    return result


NL_INSTALL_RESULT = _install(NL_RUNTIME_CONFIG)
