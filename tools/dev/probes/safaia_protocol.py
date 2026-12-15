# coding: utf-8
# 开发用探针（Python 2，在游戏内执行）：导出 Safaia 协议常量，并反汇编关键处理函数，
# 用于确定代码执行（run）与文件服务的消息格式。结果写入 OUT。
import sys
import json
import dis
import types
import StringIO

result = {'constants': {}, 'disassembly': {}, 'errors': []}


def _constants(cls):
    values = {}
    for name, value in cls.__dict__.items():
        if name.startswith('__') or callable(value) or isinstance(value, (staticmethod, classmethod)):
            continue
        values[name] = value if isinstance(value, (int, long, float, basestring, bool, list, tuple, dict, type(None))) else repr(value)
    return values


def _disassemble(func):
    func = getattr(func, 'im_func', func)
    buffer = StringIO.StringIO()
    previous = sys.stdout
    sys.stdout = buffer
    try:
        dis.dis(func)
    finally:
        sys.stdout = previous
    return buffer.getvalue()


try:
    protocol = sys.modules['safaia.editor_safaia_common.protocol']
    for name in ('CMD', 'ConstPort', 'FileCMD', 'FileProtocol', 'MCProtocol', 'Mode', 'Platform'):
        cls = getattr(protocol, name, None)
        if cls is not None:
            result['constants'][name] = _constants(cls)
except Exception as error:
    result['errors'].append('protocol: %r' % (error,))

targets = [
    ('safaia.editor_safaia_client.mcs_safaia', 'MCSSafaia', ('tcp_client_concurrency', '_run', '_format_script', '_run_tick', 'send', 'connect', 'receive_server_addr', 'file_server_start')),
    ('safaia.safaia_base', 'SafaiaBase', ('on_packet', 'on_protocol', 'on_script', 'on_main_script', 'send')),
    ('client.system.safaiaSysClient', 'SafaiaSysClient', ('Run', 'RunInServer', 'OnRunScriptResult')),
    ('server.system.safaiaSysServer', 'SafaiaSysServer', ('OnRunScript',)),
    ('safaia.editor_safaia_client.file_server', 'FileServerHandle', ('_handle_cmd', 'handle', '_handle_upload', '_handle_unzip_pack')),
]
for module_name, class_name, methods in targets:
    module = sys.modules.get(module_name)
    cls = getattr(module, class_name, None) if module else None
    if cls is None:
        result['errors'].append('missing %s.%s' % (module_name, class_name))
        continue
    for method_name in methods:
        method = cls.__dict__.get(method_name)
        if method is None:
            for base in cls.__mro__[1:]:
                method = base.__dict__.get(method_name)
                if method is not None:
                    break
        if method is None:
            result['errors'].append('missing %s.%s.%s' % (module_name, class_name, method_name))
            continue
        try:
            result['disassembly']['%s.%s' % (class_name, method_name)] = _disassemble(method)
        except Exception as error:
            result['errors'].append('dis %s.%s: %r' % (class_name, method_name, error))

with open(OUT, 'w') as stream:
    json.dump(result, stream, indent=1, sort_keys=True, default=repr)
