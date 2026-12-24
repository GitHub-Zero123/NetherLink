#include "profile.hpp"
#include <algorithm>
#include <cstdio>
#include <set>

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

nlohmann::json mergeProfiles(
    const std::vector<std::pair<std::string, nlohmann::json>>& results, const std::string& sort
) {
    nlohmann::json        sides = nlohmann::json::object();
    std::vector<nlohmann::json> rows;
    std::set<std::string> mods;
    double                seconds = 0;
    for (const auto& [side, data] : results) {
        // The two threads run side by side, so their times are never added up.
        sides[side] = {{"seconds", data.value("seconds", 0.0)},
                       {"calls", data.value("calls", 0LL)},
                       {"functions", data.value("functions", 0LL)},
                       {"python_ms", data.value("python_ms", 0.0)},
                       {"mod_ms", data.value("mod_ms", 0.0)}};
        seconds = std::max(seconds, data.value("seconds", 0.0));
        for (const auto& mod : data.value("mods", nlohmann::json::array())) mods.insert(mod.get<std::string>());
        for (auto row : data.value("rows", nlohmann::json::array())) {
            row["side"] = side;
            rows.push_back(std::move(row));
        }
    }
    const char* key = sort == "total" ? "total_ms" : sort == "calls" ? "calls" : "own_ms";
    std::stable_sort(rows.begin(), rows.end(), [key](const nlohmann::json& a, const nlohmann::json& b) {
        return a.value(key, 0.0) > b.value(key, 0.0);
    });
    return {{"side", "both"}, {"sort", sort}, {"seconds", seconds}, {"mods", mods}, {"sides", sides}, {"rows", rows}};
}

void humanProfile(const nlohmann::json& data, std::ostream& out) {
    if (data.value("started", false)) {
        const auto side = data.value("side", "");
        out << "Profiling " << (side == "both" ? "both sides" : "the " + side) << "; read it with `nlk profile stop --side "
            << side << "`\n";
        return;
    }
    char       line[512];
    const bool both    = data.contains("sides");
    const auto summary = [&](const std::string& side, const nlohmann::json& figures) {
        std::snprintf(
            line, sizeof(line), "%s  %.1f s   Python %.0f ms, of which mods %.0f ms   %lld calls\n", side.c_str(),
            figures.value("seconds", 0.0), figures.value("python_ms", 0.0), figures.value("mod_ms", 0.0),
            static_cast<long long>(figures.value("calls", 0LL))
        );
        out << line;
    };
    if (both) {
        for (const auto& [side, figures] : data["sides"].items()) summary(side, figures);
    } else summary(data.value("side", ""), data);
    out << "   own ms  total ms    calls  " << (both ? "side    " : "") << "function\n";
    for (const auto& row : data.value("rows", nlohmann::json::array())) {
        const auto side = both ? row.value("side", "") + "  " : std::string();
        std::snprintf(
            line, sizeof(line), "%9.2f %9.2f %8lld  %s%s  %s:%d\n", row.value("own_ms", 0.0), row.value("total_ms", 0.0),
            static_cast<long long>(row.value("calls", 0LL)), side.c_str(), row.value("name", "").c_str(),
            row.value("file", "").c_str(), row.value("line", 0)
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
