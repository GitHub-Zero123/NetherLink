#!/usr/bin/env python3
"""NetherLink 端到端回归：用真实的手机（或模拟器）跑一遍 AI 工作流的主要命令，逐项判定。

    python tools/dev/e2e_smoke.py --nlk build/x64-msvc-release/src/host/cli/nlk.exe [--adb <adb> --serial emulator-5554]

用一个专用存档 nl_smoke 与脚本自己生成的小 Mod（不生成任何实体），结束时删除存档，Mod 随之回收。
给了 --adb 时还会验证"agent 进程被杀后游戏重新登记、会话继续"（需要 su，只用于开发环境）。
重构 agent（例如把 Java 逻辑下沉到 C++）前后各跑一次，对比结果。退出码：0 全部通过，1 有失败。
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

WORLD = 'nl_smoke'


class Smoke:
    def __init__(self, nlk, adb, serial):
        self.nlk = nlk
        self.adb = adb
        self.serial = serial
        self.results = []

    # ---- 调用 ------------------------------------------------------------------

    def run(self, *args, timeout=240):
        started = time.time()
        proc = subprocess.run([self.nlk, '--json'] + list(args), capture_output=True, timeout=timeout)
        text = proc.stdout.decode('utf-8', 'replace').strip()
        try:
            payload = json.loads(text) if text else {}
        except ValueError:
            payload = {'raw': text}
        payload['_exit'] = proc.returncode
        payload['_seconds'] = round(time.time() - started, 1)
        return payload

    def adb_shell(self, command):
        proc = subprocess.run([self.adb, '-s', self.serial, 'shell', command], capture_output=True, timeout=60)
        return proc.stdout.decode('utf-8', 'replace').strip()

    def check(self, name, ok, detail=None):
        self.results.append({'name': name, 'ok': bool(ok), 'detail': detail})
        mark = 'PASS' if ok else 'FAIL'
        print('%s  %s%s' % (mark, name, '' if ok or detail is None else '  ' + json.dumps(detail, ensure_ascii=False)[:600]))
        sys.stdout.flush()
        return ok

    def state(self):
        status = self.run('status')
        return status.get('data', {})

    @staticmethod
    def stages(data):
        return [event.get('stage') for event in data.get('timeline', [])]

    # ---- 场景 ------------------------------------------------------------------

    def scenario(self):
        online = self.run('wait', 'device', '--timeout', '60')
        if not self.check('device online', online['_exit'] == 0, online):
            return

        self.run('stop', '--timeout', '30')
        worlds = self.run('world', 'list').get('data', {}).get('worlds', [])
        if any(world.get('id') == WORLD for world in worlds):
            self.run('world', 'remove', WORLD)
        created = self.run('world', 'create', WORLD, '--name', 'NetherLink Smoke', '--type', 'flat', '--mode', 'creative')
        self.check('world create', created['_exit'] == 0, created)

        # 小 Mod：一个行为包，脚本里一个 value()
        mod_dir = tempfile.mkdtemp(prefix='nl-smoke-')
        try:
            self.mod_steps(mod_dir)
        finally:
            shutil.rmtree(mod_dir, ignore_errors=True)

        stopped = self.run('stop', '--timeout', '30')
        data = stopped.get('data', {})
        self.check('stop', stopped['_exit'] == 0 and data.get('phase') == 'exited'
                   and data.get('exit', {}).get('reason') == 'stopped', stopped)
        removed = self.run('world', 'remove', WORLD)
        self.check('world remove (collects the smoke mod)', removed['_exit'] == 0
                   and len(removed.get('data', {}).get('removed_packs', [])) >= 1, removed)

    def write_mod(self, mod_dir, value):
        pack = os.path.join(mod_dir, 'smoke_bp')
        scripts = os.path.join(pack, 'nlSmokeScripts')
        os.makedirs(scripts, exist_ok=True)
        if not os.path.exists(os.path.join(pack, 'manifest.json')):
            with open(os.path.join(pack, 'manifest.json'), 'w') as f:
                json.dump({'format_version': 1,
                           'header': {'name': 'NL Smoke', 'uuid': str(uuid.uuid4()), 'version': [0, 0, 1]},
                           'modules': [{'type': 'data', 'uuid': str(uuid.uuid4()), 'version': [0, 0, 1]}]}, f)
            with open(os.path.join(scripts, '__init__.py'), 'w') as f:
                f.write('')
        with open(os.path.join(scripts, 'modMain.py'), 'w') as f:
            f.write('# -*- coding: utf-8 -*-\nfrom mod.common.mod import Mod\n\n\n'
                    'def value():\n    return %d\n\n\n'
                    '@Mod.Binding(name="NLSmoke", version="0.0.1")\nclass NLSmoke(object):\n'
                    '    @Mod.InitClient()\n    def init(self):\n        pass\n' % value)

    def mod_steps(self, mod_dir):
        self.write_mod(mod_dir, 1)
        synced = self.run('sync', mod_dir, '--world', WORLD)
        data = synced.get('data', {})
        self.check('sync before launch (skips reload)', synced['_exit'] == 0 and data.get('reload', {}).get('skipped'), synced)

        launched = self.run('launch', '--world', WORLD, '--fresh', '--timeout', '150', timeout=200)
        data = launched.get('data', {})
        self.check('launch --fresh', launched['_exit'] == 0 and data.get('phase') == 'in_world'
                   and data.get('world_id') == WORLD and data.get('world_epoch', 0) >= 1, launched)
        session = data.get('session')
        epoch = data.get('world_epoch', 0)

        state = self.state()
        readiness = state.get('readiness', [])
        self.check('autostart is not a readiness condition',
                   readiness and all(item.get('id') != 'autostart' for item in readiness), readiness)
        stages = self.stages(state)
        self.check('timeline', all(stage in stages for stage in ('launch_requested', 'game_attached', 'runtime_installed', 'world_entered')),
                   stages)

        client = self.run('exec', '-c', '1 + 1')
        self.check('exec client', client['_exit'] == 0 and client.get('data', {}).get('value') == 2, client)
        server = self.run('exec', '--side', 'server', '-c', "__import__('mod.server.extraServerApi', fromlist=['x']).GetLevelId() is not None")
        self.check('exec server', server['_exit'] == 0 and server.get('data', {}).get('value') is True, server)
        failing = self.run('exec', '-c', '1/0')
        self.check('exec exception exits 6', failing['_exit'] == 6, failing)
        loaded = self.run('exec', '-c', "__import__('nlSmokeScripts.modMain', fromlist=['x']).value()")
        self.check('synced mod loaded', loaded.get('data', {}).get('value') == 1, loaded)

        cursor = self.run('logs', '--limit', '1').get('data', {}).get('next', 0)
        marker = 'NL_SMOKE_%d' % int(time.time())
        self.run('exec', '-c', "import sys; sys.stdout.outer.write('%s\\n') if hasattr(sys.stdout, 'outer') else None" % marker)
        waited = self.run('logs', '--since', str(cursor), '--wait-for', marker, '--timeout', '15')
        self.check('logs --wait-for', waited['_exit'] == 0, waited)

        reused = self.run('launch', '--reuse', '--world', WORLD)
        self.check('launch --reuse', reused['_exit'] == 0 and reused.get('data', {}).get('reused')
                   and reused.get('data', {}).get('session') == session, reused)

        self.write_mod(mod_dir, 2)
        hot = self.run('sync', mod_dir, '--world', WORLD)
        reload_data = hot.get('data', {}).get('reload', {})
        self.check('sync .py -> python reload', hot['_exit'] == 0 and reload_data.get('kind') == 'python'
                   and len(reload_data.get('updated', [])) == 1, hot)
        value = self.run('exec', '-c', "__import__('nlSmokeScripts.modMain', fromlist=['x']).value()")
        self.check('hot reloaded value', value.get('data', {}).get('value') == 2, value)

        reloaded = self.run('reload', 'world', '--timeout', '150', timeout=200)
        new_epoch = reloaded.get('data', {}).get('world_epoch', 0)
        self.check('reload world bumps epoch', reloaded['_exit'] == 0 and new_epoch > epoch, reloaded)
        epoch = new_epoch

        shot_path = os.path.join(mod_dir, 'shot.png')
        shot = self.run('shot', '-o', shot_path, '--max-edge', '320')
        self.check('shot', shot['_exit'] == 0 and shot.get('data', {}).get('width') == 320 and os.path.isfile(shot_path), shot)

        test = self.run('test', '-c', "import _netherlink as nl; nl.test('smoke', True); nl.test_done()")
        self.check('test', test['_exit'] == 0 and test.get('data', {}).get('summary', {}).get('passed') == 1, test)

        if self.adb:
            self.agent_restart(session, epoch)

    def agent_restart(self, session, epoch):
        pid = self.adb_shell('pidof dev.netherlink:agent')
        if not self.check('agent pid', pid.isdigit(), pid):
            return
        self.adb_shell('su 0 kill -9 %s' % pid)
        deadline = time.time() + 60
        data = {}
        while time.time() < deadline:
            time.sleep(2)
            data = self.state()
            if data.get('device', {}).get('online') and data.get('phase') == 'in_world' and data.get('session') == session:
                break
        stages = self.stages(data)
        self.check('agent restart: session continues', data.get('phase') == 'in_world' and data.get('session') == session
                   and data.get('world_epoch') == epoch and 'agent_restarted' in stages and 'game_reattached' in stages,
                   {'phase': data.get('phase'), 'epoch': data.get('world_epoch'), 'stages': stages[-6:]})
        after = self.run('exec', '-c', '40 + 2')
        self.check('agent restart: exec works', after.get('data', {}).get('value') == 42, after)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--nlk', required=True)
    parser.add_argument('--adb')
    parser.add_argument('--serial', default='emulator-5554')
    parser.add_argument('--out', help='write the results as JSON')
    args = parser.parse_args()
    smoke = Smoke(args.nlk, args.adb, args.serial)
    try:
        smoke.scenario()
    except subprocess.TimeoutExpired as error:
        smoke.check('no command hangs', False, str(error))
    failed = [result for result in smoke.results if not result['ok']]
    print('\n%d passed, %d failed' % (len(smoke.results) - len(failed), len(failed)))
    if args.out:
        with open(args.out, 'w', encoding='utf-8') as f:
            json.dump(smoke.results, f, ensure_ascii=False, indent=2)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
