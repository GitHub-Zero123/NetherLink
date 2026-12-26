#include "runtime.hpp"
#include "graphics.hpp"
#include "launch.hpp"
#include <nlohmann/json.hpp>
#include <iostream>
namespace apk {
    using Json = nlohmann::json;
    namespace {
        constexpr auto callback   = "com/facebook/react/bridge/Callback";
        constexpr auto session    = "/data/files/nl/win64";
        constexpr auto script     = "/data/files/nl/win64/start_world.py";
        constexpr auto levelQuery = "__import__('clientlevel').get_level_id() not in (None, -1, '-1', '')";
        constexpr auto sceneQuery =
            "(lambda s: s is not None and s.getName()=='launcher_scene' and s.setVisible(False) is "
            "None)(getattr(__import__('sys').modules.get('launcher.launcher'),'base_scene',None))";
        constexpr auto hudQuery = "[__import__('clientlevel').get_level_id(), "
                                  "__import__('mod.client.extraClientApi',fromlist=['GetTopUI']).GetTopUI()]";
    } // namespace
    void Host::message(const string& data) {
        auto msg = Json::parse(data, nullptr, false);
        if (!msg.is_object()) return;
        if (msg.contains("top_screen") && msg["top_screen"].is_string()) {
            screen = msg["top_screen"];
            setGameplay(screen == "hud_screen" || screen == "in_game_play_screen");
        }
        if (!ready && msg.contains("native_call_rn") && msg["native_call_rn"] == "event:engineIsReady()") {
            ready = true;
            std::cout << "engine ready tick=" << ticks << std::endl;
        }
    }
    string Host::report() const {
        static const char* phases[] = {"idle", "probe", "start", "level", "hide", "hud", "frame", "done"};
        return Json{
            {"phase", phases[int(stage)]},
            {"ticks", ticks},
            {"screen", screen},
            {"level", levelId},
            {"assets", assetCount}
        }.dump();
    }

    Addr Host::tick() {
        ++ticks;
        if (ticks % 100 == 0) std::cout << report() << std::endl;
        if (stage == Stage::frame && graphics->swaps >= graphics->finishSwap) stage = Stage::done;
        if (!ready || rpcCallback || gameTime.read() < nextRequest || stage == Stage::idle || stage == Stage::done
            || stage == Stage::frame)
            return 0;
        Json   args      = Json::array();
        string operation = "eval";
        if (stage == Stage::startWorld) {
            for (auto path : {"/data/files/nl", session})
                if (!storage->find(path) && !storage->create(path, true))
                    throw std::runtime_error("guest session directory unavailable");
            auto f = storage->create(script, false);
            if (!f) throw std::runtime_error("world script path occupied");
            f->data.assign(worldScript, worldScript + sizeof(worldScript) - 1);
            f->flush();
            Json worldConfig = {
                {"world_id", "win64_test"},
                {"world_name", "NetherLink Win64"},
                {"behavior_packs", Json::array()},
                {"resource_packs", Json::array()}
            };
            operation = "execfile";
            args.push_back(script);
            args.push_back(
                Json{
                    {"DATA_ROOTS", {"/sdcard/files", "/data/files"}},
                    {"SESSION_DIR", session},
                    {"WORLDS_DIR", "/data/files/nl/worlds"},
                    {"NL_CONFIG", worldConfig}
                }
            );
        } else if (stage == Stage::probe) args.push_back("[6*7,__import__('sys').version.split()[0]]");
        else if (stage == Stage::level) args.push_back(levelQuery);
        else if (stage == Stage::hide) args.push_back(sceneQuery);
        else args.push_back(hudQuery);
        Json  msg = {{"module_name", "__builtin__"}, {"func_name", operation}, {"args", args}, {"use_instance", false}};
        auto& x   = state().x;
        ++attempts;
        x[1] = activity;
        x[2] = makeString(msg.dump());
        x[3] = rpcCallback = object(callback);
        state().pc         = rpcEntry;
        return env;
    }
    void Host::later() {
        if (stage == Stage::startWorld || attempts >= (stage == Stage::probe ? 60u : 300u))
            throw std::runtime_error("guest RPC rejected or retry budget exhausted");
        rpcCallback = 0;
        nextRequest = gameTime.read() + 1000000000;
    }
    void Host::reply(Addr receiver, const Method& m, Addr va) {
        if (!rpcCallback || receiver != rpcCallback) throw std::runtime_error("stale guest callback");
        int32_t code = int32_t(argument(va));
        if (m.name == "Reject" && m.signature == "(I)V" && code == -1) {
            later();
            return;
        }
        if (m.name != "Result" || m.signature != "(ILjava/lang/String;)V" || code != 0)
            throw std::runtime_error("guest RPC failure " + std::to_string(code));
        auto result = Json::parse(strings.at(arguments(va, 2)[1])).at("ret");
        if (stage == Stage::probe) {
            if (!result.is_array() || result.size() != 2 || result[0] != 42 || !result[1].is_string()
                || result[1].get<string>().empty())
                throw std::runtime_error("unexpected probe result");
            std::cout << "game RPC=" << result.dump() << std::endl;
            stage = Stage::startWorld;
        } else if (stage == Stage::startWorld) {
            if (!result.is_null()) throw std::runtime_error("bad execfile result");
            stage = Stage::level;
        } else if (stage == Stage::level) {
            if (!result.is_boolean()) throw std::runtime_error("bad level response");
            if (!result.get<bool>()) {
                later();
                return;
            }
            stage = Stage::hide;
        } else if (stage == Stage::hide) {
            if (!result.is_boolean()) throw std::runtime_error("bad launcher response");
            stage = Stage::hud;
        } else if (stage == Stage::hud) {
            if (!result.is_array() || result.size() != 2 || result[0].is_null() || result[0] == -1 || result[0] == "-1"
                || result[0] == "")
                throw std::runtime_error("lost level before HUD");
            levelId = result[0].is_string() ? result[0].get<string>() : result[0].dump();
            if (!result[1].is_string()) {
                later();
                return;
            }
            string topUi  = result[1];
            auto   suffix = topUi.substr(topUi.rfind('.') + 1);
            if (suffix != "hud_screen" && suffix != "in_game_play_screen") {
                later();
                return;
            }
            setGameplay(true);
            gameTime.startRealtime();
            nl_dyn_realtime(cpu.get());
            if (laneLimit > 1) enableWorkers();
            graphics->beginHud();
            stage              = Stage::frame;
            const auto elapsed = std::chrono::steady_clock::now() - launchTime;
            std::cout << "hud_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                      << std::endl;
        } else throw std::runtime_error("unexpected callback stage");
        std::cout << report() << std::endl;
        rpcCallback = 0;
        nextRequest = 0;
        attempts    = 0;
    }
} // namespace apk
