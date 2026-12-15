# coding: utf-8
# 开发用探针（Python 2，在游戏内经 nativeJsCall execfile 执行）：导出 Safaia 相关模块的结构，
# 从函数代码对象的常量与引用名中找出命令名（cmd）和执行入口。结果写入全局变量 OUT 指定的 JSON 文件。
import sys
import json
import types

KEYWORDS = ('safaia', 'debug', 'hotfix', 'reload', 'devtool', 'remote')
MAX_STRINGS = 400


def _code_strings(code, seen, strings, names, depth=0):
    if code is None or id(code) in seen or depth > 6:
        return
    seen.add(id(code))
    for const in code.co_consts:
        if isinstance(const, basestring):
            if 0 < len(const) <= 120 and len(strings) < MAX_STRINGS:
                strings.add(const)
        elif isinstance(const, types.CodeType):
            _code_strings(const, seen, strings, names, depth + 1)
    for name in code.co_names:
        names.add(name)


def _describe_callable(obj):
    func = getattr(obj, 'im_func', obj)
    code = getattr(func, 'func_code', None)
    if code is None:
        return None
    return {
        'args': list(code.co_varnames[:code.co_argcount]),
        'file': code.co_filename,
        'line': code.co_firstlineno,
    }


def _describe_module(module):
    info = {'file': getattr(module, '__file__', None), 'functions': {}, 'classes': {}}
    seen, strings, names = set(), set(), set()
    for attr in dir(module):
        try:
            value = getattr(module, attr)
        except Exception:
            continue
        if isinstance(value, types.FunctionType):
            info['functions'][attr] = _describe_callable(value)
            _code_strings(value.func_code, seen, strings, names)
        elif isinstance(value, (type, types.ClassType)) and getattr(value, '__module__', None) == module.__name__:
            methods = {}
            for method_name, method in value.__dict__.items():
                if isinstance(method, (types.FunctionType, staticmethod, classmethod)):
                    target = getattr(method, '__func__', method)
                    methods[method_name] = _describe_callable(target)
                    if hasattr(target, 'func_code'):
                        _code_strings(target.func_code, seen, strings, names)
            info['classes'][attr] = {'bases': [b.__name__ for b in value.__bases__], 'methods': methods}
    info['strings'] = sorted(strings)
    info['names'] = sorted(names)
    return info


result = {'python': sys.version, 'modules': {}, 'errors': []}
try:
    matched = sorted(name for name, module in sys.modules.items()
                     if module is not None and any(k in name.lower() for k in KEYWORDS))
    result['matched_modules'] = matched
    for name in matched:
        try:
            result['modules'][name] = _describe_module(sys.modules[name])
        except Exception as error:
            result['errors'].append('%s: %r' % (name, error))
    # 客户端与服务端的 safaia 系统对象（mcpywrap 用过 GetSystem('Minecraft', 'safaia').RunInServer）
    for side, api_name in (('client', 'mod.client.extraClientApi'), ('server', 'mod.server.extraServerApi')):
        try:
            api = __import__(api_name, fromlist=['GetSystem'])
            system = api.GetSystem('Minecraft', 'safaia')
            if system is None:
                result['%s_system' % side] = None
                continue
            cls = type(system)
            methods = {}
            for klass in cls.__mro__:
                for method_name, method in klass.__dict__.items():
                    if isinstance(method, types.FunctionType) and method_name not in methods:
                        methods[method_name] = _describe_callable(method)
            seen, strings, names = set(), set(), set()
            for klass in cls.__mro__:
                for method in klass.__dict__.values():
                    if isinstance(method, types.FunctionType):
                        _code_strings(method.func_code, seen, strings, names)
            result['%s_system' % side] = {
                'class': '%s.%s' % (cls.__module__, cls.__name__),
                'mro': [k.__name__ for k in cls.__mro__],
                'methods': methods,
                'strings': sorted(strings),
            }
        except Exception as error:
            result['errors'].append('%s system: %r' % (side, error))
except Exception as error:
    result['errors'].append('fatal: %r' % (error,))

with open(OUT, 'w') as stream:
    json.dump(result, stream, indent=1, sort_keys=True, default=repr)
