#include "profile.hpp"
#include <cstdio>

namespace nl::cli {
namespace {

// Python 2.7. The profiler object is parked in __builtin__ between the two executions.
constexpr const char* kStart = R"PY(
def _nl_profile_start(key, side, limit):
    import cProfile, time, __builtin__
    old = __builtin__.__dict__.pop(key, None)
    if old is not None:
        old[0].disable()
    profile = cProfile.Profile()
    state = [profile, time.time(), None]
    setattr(__builtin__, key, state)
    def expire():
        # A caller that never comes back must not leave the profiler slowing the game.
        if __builtin__.__dict__.get(key) is state:
            profile.disable()
            state[2] = time.time()
    try:
        if side == 'server':
            import mod.server.extraServerApi as api
        else:
            import mod.client.extraClientApi as api
        api.GetEngineCompFactory().CreateGame(api.GetLevelId()).AddTimer(limit, expire)
        guarded = True
    except Exception:
        guarded = False
    profile.enable()
    return {'started': True, 'side': side, 'auto_stop': limit if guarded else None}
)PY";

constexpr const char* kStop = R"PY(
def _nl_profile_stop(key, side, top, everything, order):
    import time, __builtin__
    state = __builtin__.__dict__.pop(key, None)
    if state is None:
        return None
    profile, since, until = state
    profile.disable()
    seconds = (until or time.time()) - since
    profile.create_stats()
    mods = set()
    try:
        import common.minecraftMod as Mod
        instance = Mod.instance()
        mods.update(instance.clientScriptNameList)
        mods.update(instance.serverScriptNameList)
    except Exception:
        pass
    def place(path):
        # Mod scripts live under behavior_packs/<pack>/, or are imported by their folder name.
        path = path.replace('\\', '/')
        at = path.find('/behavior_packs/')
        if at >= 0:
            rest = path[at + len('/behavior_packs/'):].split('/', 1)
            return rest[-1], True
        return path, path.split('/', 1)[0] in mods
    rows, calls, own_all, own_mod = [], 0, 0.0, 0.0
    for (path, line, name), (cc, nc, tt, ct, callers) in profile.stats.iteritems():
        # NetherLink's own runtime and this script are not part of the game.
        if '/files/sessions/' in path or path.startswith('<netherlink') or '_lsprof' in name:
            continue
        shown, mine = place(path)
        calls += nc
        own_all += tt
        if mine:
            own_mod += tt
        if everything or mine:
            rows.append(({'own': tt, 'total': ct, 'calls': nc}[order], shown, line, name, nc, tt, ct, mine, callers))
    rows.sort(key=lambda row: row[0], reverse=True)
    result = []
    for _, shown, line, name, nc, tt, ct, mine, callers in rows[:top]:
        heaviest = sorted(callers.items(), key=lambda item: item[1][1], reverse=True)[:3]
        result.append({
            'file': shown, 'line': line, 'name': name, 'calls': nc, 'mod': mine,
            'own_ms': round(tt * 1000, 3), 'total_ms': round(ct * 1000, 3),
            'callers': [{'file': place(k[0])[0], 'line': k[1], 'name': k[2], 'calls': v[1]} for k, v in heaviest],
        })
    return {
        'side': side, 'seconds': round(seconds, 2), 'mods': sorted(mods),
        'calls': calls, 'functions': len(rows), 'python_ms': round(own_all * 1000, 1),
        'mod_ms': round(own_mod * 1000, 1), 'sort': order, 'rows': result,
    }
)PY";

std::string key(const std::string& side) { return "_nl_profile_" + side; }

} // namespace

std::string profileStartScript(const std::string& side, int autoStopSeconds) {
    return std::string(kStart) + "_result = _nl_profile_start('" + key(side) + "', '" + side + "', "
         + std::to_string(autoStopSeconds) + ")\ndel _nl_profile_start\n";
}

std::string profileStopScript(const std::string& side, int top, bool everything, const std::string& sort) {
    return std::string(kStop) + "_result = _nl_profile_stop('" + key(side) + "', '" + side + "', " + std::to_string(top)
         + (everything ? ", True, '" : ", False, '") + sort + "')\ndel _nl_profile_stop\n";
}

std::string fpsScript() {
    return "import mod.client.extraClientApi as _api\n"
           "_result = _api.GetEngineCompFactory().CreateGame(_api.GetLevelId()).GetFps()\n"
           "del _api\n";
}

void humanProfile(const nlohmann::json& data, std::ostream& out) {
    if (data.value("started", false)) {
        out << "Profiling the " << data.value("side", "") << "; read it with `nlk profile stop --side "
            << data.value("side", "") << "`\n";
        return;
    }
    const auto seconds = data.value("seconds", 0.0);
    char       line[512];
    std::snprintf(
        line, sizeof(line), "%s  %.1f s   Python %.0f ms, of which mods %.0f ms   %lld calls\n",
        data.value("side", "").c_str(), seconds, data.value("python_ms", 0.0), data.value("mod_ms", 0.0),
        static_cast<long long>(data.value("calls", 0LL))
    );
    out << line << "   own ms  total ms    calls  function\n";
    for (const auto& row : data.value("rows", nlohmann::json::array())) {
        std::snprintf(
            line, sizeof(line), "%9.2f %9.2f %8lld  %s  %s:%d\n", row.value("own_ms", 0.0), row.value("total_ms", 0.0),
            static_cast<long long>(row.value("calls", 0LL)), row.value("name", "").c_str(), row.value("file", "").c_str(),
            row.value("line", 0)
        );
        out << line;
    }
}

void humanFps(const nlohmann::json& data, std::ostream& out) {
    char line[96];
    std::snprintf(line, sizeof(line), "%.1f fps\n", data.value("fps", 0.0));
    out << line;
    if (data.contains("samples")) {
        std::snprintf(
            line, sizeof(line), "average %.1f, lowest %.1f over %zu readings\n", data.value("average", 0.0),
            data.value("min", 0.0), data["samples"].size()
        );
        out << line;
    }
}

} // namespace nl::cli
