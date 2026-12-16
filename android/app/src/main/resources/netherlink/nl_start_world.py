# coding: utf-8
# NetherLink：离线进入一个存档。宿主经 nativeJsCall execfile 在游戏的 Python 2 里执行，重载存档时运行时再执行一次。
#
# 全局变量（由宿主传入）：
#   DATA_ROOTS   引擎可能放存档的数据根目录（外部、内部私有目录）
#   SESSION_DIR  本次游戏会话的目录，失败时写 start_world.error.txt
#   WORLDS_DIR   存档配置目录（agent 维护，<id>.json：名称、创建选项、启用的包）
#   NL_CONFIG    {world_id, world_name, behavior_packs, resource_packs}：启动参数与固定启用的包
#
# 存档不存在时按配置创建；已存在且有配置时写入配置里的游戏规则。每次执行都重新读取配置，
# 所以同步 Mod 后重进存档就会带上新的包列表，改了 .mcdev.json 的规则下次进入就生效。
import json
import os
import traceback

_GENERATOR = {'old': 0, 'infinite': 1, 'flat': 2}
_GAME_MODE = {'survival': 0, 'creative': 1, 'adventure': 2}
_DIFFICULTY = {'peaceful': 0, 'easy': 1, 'normal': 2, 'hard': 3}


def _utf8(text):
    return text.encode('utf-8') if isinstance(text, unicode) else str(text)


def _load_world_config(level_id):
    path = os.path.join(WORLDS_DIR, level_id + '.json')
    if not os.path.isfile(path):
        return {}
    with open(path, 'rb') as f:
        config = json.load(f)
    return config if isinstance(config, dict) else {}


try:
    import world
    import application
    import engine_notify_handler

    _cfg = NL_CONFIG
    _level_id = str(_cfg['world_id'])
    _world = _load_world_config(_level_id)

    def _opt(key, default):
        value = _world.get(key)
        return default if value is None else value

    _level_name = _utf8(_opt('name', None) or _cfg['world_name'])
    # 世界目录由引擎决定（实测在外部私有目录），内部与外部都检查
    _exists = any(os.path.isfile(os.path.join(r, 'minecraftWorlds', _level_id, 'level.dat')) for r in DATA_ROOTS)
    _rules = {
        'basic_info': {
            'game_type': _GAME_MODE.get(_opt('game_mode', 'creative'), 1),
            'difficulty': _DIFFICULTY.get(_opt('difficulty', 'peaceful'), 0),
            'level_name': _level_name,
            'player_permission_level': 1,
        },
        'option_info': {},
        'cheat_info': {
            'enable': bool(_opt('cheats', True)),
            'keep_inventory': bool(_opt('keep_inventory', True)),
            'daylight_cycle': bool(_opt('daylight_cycle', True)),
            'weather_cycle': bool(_opt('weather_cycle', True)),
            'mob_spawn': bool(_opt('mob_spawn', True)),
        },
    }
    if not _exists:
        # 种子与地形类型只在生成存档时生效
        if world.create_world(_level_id, _GENERATOR.get(_opt('type', 'flat'), 2), False, False,
                              _utf8(_opt('seed', '20261216'))):
            world.set_world_info(_level_id, _rules)
    elif _world:
        # 有存档配置时每次进入都写入游戏规则（与 MCDevTool 每次启动更新 level.dat 相同）；
        # set_world_info 只改给出的字段，其他设置保留
        world.set_world_info(_level_id, _rules)
    application.instance.InitOfflinePlayer(0, 'NetherLink')
    engine_notify_handler.instance.set_offline_start('1')
    # 启用的包：NL_CONFIG 里固定的 + 这个存档配置里的（按包名在 games/com.netease 的行为包 / 资源包目录里找）
    _bps = [_utf8(p) for p in list(_cfg['behavior_packs']) + list(_opt('behavior_packs', []))]
    _rps = [_utf8(p) for p in list(_cfg['resource_packs']) + list(_opt('resource_packs', []))]
    _played = world.play_world(_level_id, _level_name, _rps, _bps,
                               {'user_name': 'NetherLink', 'user_id': '0'}, None, {'multiplayer_game_type': 0}, None)
    if not _played:
        raise RuntimeError('world.play_world returned %r (existing=%r)' % (_played, _exists))
except BaseException:
    with open(os.path.join(SESSION_DIR, 'start_world.error.txt'), 'w') as _f:
        _f.write(traceback.format_exc())
    raise
