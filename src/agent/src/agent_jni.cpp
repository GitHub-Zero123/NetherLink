// libnetherlink_agent.so：:agent 进程的原生核心。
// 持有一个 io 线程、RuntimeHub（游戏内运行时接入点）与 PcLink（到 PC 的链路）；
// Java 侧经 JNI 调用，所有工作都投递到 io 线程执行。

#include "netherlink/agent/game_methods.hpp"
#include "netherlink/agent/game_session.hpp"
#include "netherlink/agent/mod_store.hpp"
#include "netherlink/agent/pc_link.hpp"
#include "netherlink/agent/runtime_hub.hpp"
#include "netherlink/agent/safaia_bridge.hpp"
#include "netherlink/common/error.hpp"
#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/transport_registry.hpp"

#include <android/log.h>
#include <asio.hpp>
#include <jni.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <vector>
#include <chrono>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

using json = nlohmann::json;

constexpr const char* kTag = "NetherLink";

json errorJson(const nl::Error& error) {
    json object{{"code", std::string(nl::toString(error.code))}, {"message", error.message}};
    if (!error.hint.empty()) {
        object["hint"] = error.hint;
    }
    return object;
}

nl::agent::SafaiaBridge& safaia();

// Java 侧（AgentBridge.onPcRequest）的入口，JNI_OnLoad 时缓存。
JavaVM*   gVm             = nullptr;
jclass    gBridge         = nullptr;
jmethodID gOnRequest      = nullptr;
jmethodID gOnRuntimeEvent = nullptr;

JNIEnv* attachedEnv() {
    JNIEnv* env = nullptr;
    if (gVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
        // io 线程常驻，附加一次即可
        if (gVm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
            return nullptr;
        }
    }
    return env;
}

// 容错取值：缺失或类型不对（例如 null）时用默认值。json::value() 遇到类型不符会抛异常，不能用在外部输入上。
std::string textParam(const json& params, const char* name) {
    const auto found = params.find(name);
    return found != params.end() && found->is_string() ? found->get<std::string>() : std::string();
}

bool boolParam(const json& params, const char* name) {
    const auto found = params.find(name);
    return found != params.end() && found->is_boolean() && found->get<bool>();
}

std::uint64_t unsignedParam(const json& params, const char* name, const std::uint64_t fallback) {
    const auto found = params.find(name);
    if (found == params.end() || !found->is_number_integer() || found->get<std::int64_t>() < 0) {
        return fallback;
    }
    return found->get<std::uint64_t>();
}

class Agent {
public:
    static Agent& instance() {
        static Agent agent;
        return agent;
    }

    // 幂等：首次调用时启动 io 线程与运行时接入点，返回监听端口；失败返回 0。
    // App 私有目录：内部（Context.getFilesDir，Mod 与存档配置）与外部（getExternalFilesDir，引擎放存档的地方）。
    // 须在 start 之前设置。
    void setDataDirs(std::string internal, std::string external) {
        std::lock_guard lock(mutex_);
        filesDir_    = std::move(internal);
        externalDir_ = std::move(external);
    }

    int start() {
        std::lock_guard lock(mutex_);
        if (thread_.joinable()) {
            return port_;
        }
        hub_ = nl::agent::RuntimeHub::create(io_);
        auto started = hub_->start();
        if (!started) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "runtime hub failed: %s", started.error().message.c_str());
            return 0;
        }
        port_     = started.value();
        // 运行时的进出世界通知交给 Java（AgentController 更新游戏阶段与 world_epoch）
        // 游戏会话状态机（原在 Java AgentController，见 game_session.hpp）；保存在 <filesDir>/agent/session.json，与原来相同
        sessions_ = std::make_unique<nl::agent::GameSessions>(std::filesystem::path(filesDir_) / "agent" / "session.json");
        sessions_->setOnChanged([this] { onSessionChanged(); });
        // 运行时的进出世界通知直接更新会话（不再绕道 Java）；其他通知交给 Java
        hub_->setNotificationHandler([this](const std::string& method, const json& params) {
            // 引擎没有连续指针移动接口。只转发运行时生成的有界滑动，完成后回到同一动作。
            if (method == "runtime.gesture") {
                const auto id = textParam(params, "id");
                forwardToJava(method, params, [this, id, cancel = boolParam(params, "cancel")](nl::Result<json> result) {
                    if (cancel) return;
                    json response{{"id", id}, {"ok", result.ok()}};
                    if (!result) response["message"] = result.error().message;
                    hub_->request("gesture.done", std::move(response), std::chrono::seconds(2), [](nl::Result<json>) {});
                });
                return;
            }
            if (method == "runtime.world") {
                try {
                    // 离开世界时 level_id 是 null
                    sessions_->runtimeWorld(boolParam(params, "in_world"), textParam(params, "level_id"));
                } catch (const std::exception& error) {
                    __android_log_print(ANDROID_LOG_ERROR, kTag, "runtime.world failed: %s", error.what());
                }
                return;
            }
            forwardEventToJava(method, params);
        });
        registry_ = std::make_unique<nl::link::TransportRegistry>(
            nl::link::makeDefaultTransportRegistry(io_, {std::chrono::seconds(3)}));
        auto methods = std::make_shared<nl::link::RpcMethodTable>();
        nl::agent::addGameMethods(*methods, hub_, [this] { return statusOnIo(); });
        // 游戏生命周期由 Java 的 AgentController 负责（启动 :game、会话记录、保活锁）；
        // 截图要在 :game 进程里用 PixelCopy 抓窗口，也经 Java 转过去（结果写到 nl/outbox，PC 用 file.fetch 取回）
        for (const char* method : {"game.launch", "game.stop", "game.shot"}) {
            (*methods)[method] = [this, name = std::string(method)](const json& params, const nl::link::RpcReply& reply) {
                forwardToJava(name, params, reply);
            };
        }
        // Mod 同步与存档管理（design.md §10）：方法在 io 线程执行，与 appState_ 同线程
        if (!filesDir_.empty()) {
            nl::agent::StoreOptions store;
            store.filesDir = filesDir_;
            if (!externalDir_.empty()) {
                store.worldRoots.emplace_back(externalDir_);
            }
            store.worldRoots.emplace_back(filesDir_);
            store.gameState = [this] { return sessions_->snapshot(false); };
            // 上传进度交给 Java 显示同步提示悬浮窗（游戏里、NetherLink 界面上都能看到）
            store.onUploadProgress = [this](const json& event) { forwardEventToJava("sync.progress", event); };
            acceptChannel_ = nl::agent::addStoreMethods(*methods, std::move(store));
        } else {
            __android_log_print(ANDROID_LOG_WARN, kTag, "data dirs not set: sync and world methods are unavailable");
        }
        // 日志：agent 内 Safaia 的环形缓冲（AI 路线的游戏会话期间与悬浮控制台开启时运行）
        (*methods)["logs"] = [](const json& params, const nl::link::RpcReply& reply) {
            auto&       bridge = safaia();
            const auto  status = bridge.status();
            std::uint64_t after = unsignedParam(params, "after", 0);
            const auto  limit = std::clamp<std::uint64_t>(unsignedParam(params, "limit", 500), 1, 2000);
            if (params.contains("tail")) {
                const auto last = status.value("last_seq", std::uint64_t{0});
                const auto tail = unsignedParam(params, "tail", 100);
                after           = last > tail ? last - tail : 0;
            }
            json result       = bridge.logs(after, static_cast<std::size_t>(limit));
            result["running"]  = status.value("running", false);
            result["last_seq"] = status.value("last_seq", std::uint64_t{0});
            int ready          = 0;
            for (const auto& session : status.value("sessions", json::array())) {
                ready += session.value("ready", false) ? 1 : 0;
            }
            result["connected"] = ready > 0;
            reply(std::move(result));
        };
        methods_ = std::move(methods);
        thread_  = std::thread([this] {
            __android_log_print(ANDROID_LOG_INFO, kTag, "agent io thread started, runtime port %d", port_);
            io_.run();
        });
        return port_;
    }

    template <class F>
    auto call(F function) {
        using R = decltype(function());
        auto promise = std::make_shared<std::promise<R>>();
        auto future  = promise->get_future();
        asio::post(io_, [promise, function = std::move(function)]() mutable { promise->set_value(function()); });
        return future.get();
    }

    std::string openSession() {
        return call([this] { return hub_->openSession(); });
    }

    // 兼容既有字段：运行时接入点的状态平铺在顶层，链路状态在 link 下。
    std::string status() {
        return call([this] {
            json value  = statusOnIo();
            value["ok"] = true;
            return value.dump();
        });
    }

    // 连接（或改连）PC。uri 可以是逗号分隔的多个端点，按优先顺序（USB 的回环端点在前）。
    // 返回 {"ok":true,"link":{...}} 或 {"ok":false,"error":{...}}。
    std::string connectPc(const std::string& uri, std::string token, std::string deviceId, std::string deviceName, bool pairing, bool automatic, bool discover) {
        std::vector<nl::link::Endpoint> endpoints;
        std::size_t                     begin = 0;
        while (begin <= uri.size()) {
            const auto end  = std::min(uri.find(',', begin), uri.size());
            auto       item = uri.substr(begin, end - begin);
            item.erase(0, item.find_first_not_of(" \t"));
            item.erase(item.find_last_not_of(" \t") + 1);
            if (!item.empty()) {
                auto endpoint = nl::link::parseEndpoint(item);
                if (!endpoint) {
                    return json{{"ok", false}, {"error", errorJson(endpoint.error())}}.dump();
                }
                if (std::find(endpoints.begin(), endpoints.end(), endpoint.value()) == endpoints.end()) {
                    endpoints.push_back(std::move(endpoint).value());
                }
            }
            begin = end + 1;
        }
        if (endpoints.empty()) {
            return json{{"ok", false}, {"error", {{"code", "invalid_argument"}, {"message", "No PC endpoint"}}}}.dump();
        }
        return call([&] {
            if (link_) {
                link_->stop();
            }
            nl::agent::PcLinkOptions options;
            options.automatic = automatic;
            options.discover = discover;
            options.verifyRoutes = !pairing && token.size() == 32;
            options.endpoints    = std::move(endpoints);
            options.token        = std::move(token);
            options.deviceId     = std::move(deviceId);
            options.deviceName   = std::move(deviceName);
            options.agentVersion = NETHERLINK_VERSION;
            options.helloTimeout = std::chrono::seconds(4);
            if (pairing) {
                options.pairingTimeout = std::chrono::seconds(15);
            }
            options.acceptChannel = acceptChannel_; // Mod 上传的数据通道
            options.onOffline = [this] { cancelAutomation("device_offline"); };
            link_ = nl::agent::PcLink::create(io_, *registry_, std::move(options), methods_);
            link_->start();
            __android_log_print(ANDROID_LOG_INFO, kTag, "pc link started: %s", uri.c_str());
            return json{{"ok", true}, {"link", link_->status()}}.dump();
        });
    }

    int testRoute(const std::string& uri) {
        auto endpoint = nl::link::parseEndpoint(uri);
        if (!endpoint) return -1;
        auto result = std::make_shared<std::promise<int>>();
        auto future = result->get_future();
        asio::post(io_, [this, endpoint = endpoint.value(), result] {
            if (!link_) result->set_value(-1);
            else link_->testRoute(endpoint, [result](int ms) { result->set_value(ms); });
        });
        return future.wait_for(std::chrono::seconds(8)) == std::future_status::ready ? future.get() : -1;
    }

    void retryPcIfWaiting() {
        asio::post(io_, [this] {
            if (link_) {
                link_->retryIfWaiting();
            }
        });
    }

    // 同一次握手选定的地址和长期凭据一起取走；不得写入日志。
    std::string takeIssuedPairing() {
        return call([this] {
            if (!link_) {
                return std::string();
            }
            auto token = link_->takeIssuedToken();
            if (!token) {
                return std::string();
            }
            std::string uri;
            const auto status = link_->status();
            for (const auto& endpoint : status.at("endpoints")) {
                if (!uri.empty()) {
                    uri += ',';
                }
                uri += endpoint.get<std::string>();
            }
            return json{{"endpoint", uri}, {"token", *token}}.dump();
        });
    }

    void disconnectPc() {
        call([this] {
            if (link_) {
                link_->stop();
                link_.reset();
            }
            return 0;
        });
    }

    // 阻塞直到运行时回复、超时或断线；返回 {"ok":true,"result":...} 或 {"ok":false,"error":{...}}。
    std::string request(std::string method, json params, const std::chrono::milliseconds timeout) {
        auto promise = std::make_shared<std::promise<std::string>>();
        auto future  = promise->get_future();
        asio::post(io_, [this, method = std::move(method), params = std::move(params), timeout, promise]() mutable {
            hub_->request(std::move(method), std::move(params), timeout, [promise](nl::Result<json> result) {
                const json envelope = result ? json{{"ok", true}, {"result", result.value()}}
                                             : json{{"ok", false}, {"error", errorJson(result.error())}};
                promise->set_value(envelope.dump(-1, ' ', false, json::error_handler_t::replace));
            });
        });
        return future.get();
    }

    [[nodiscard]] bool started() {
        std::lock_guard lock(mutex_);
        return thread_.joinable();
    }

    // Java 完成了一个由 PC 发起的请求（见 forwardToJava）。text：{"ok":true,...} 或 {"ok":false,"error":{code,message}}
    void completeJavaRequest(const std::uint64_t id, std::string text) {
        asio::post(io_, [this, id, text = std::move(text)] {
            const auto found = javaPending_.find(id);
            if (found == javaPending_.end()) {
                return;
            }
            auto reply = std::move(found->second);
            javaPending_.erase(found);
            json value = json::parse(text, nullptr, false);
            if (!value.is_object()) {
                reply(nl::makeError(nl::ErrorCode::internal_error, "The agent returned malformed JSON"));
                return;
            }
            if (!value.value("ok", false)) {
                const auto error   = value.value("error", json::object());
                const auto code    = nl::errorCodeFromString(error.value("code", "internal_error"));
                reply(nl::makeError(code.value_or(nl::ErrorCode::internal_error), error.value("message", "Request failed"),
                                    error.value("hint", "")));
                return;
            }
            value.erase("ok");
            reply(std::move(value));
        });
    }

    // Java 推送的应用状态（dev 运行时、就绪条件），加上本地的游戏会话，保存供 agent.status 使用，并通知 PC。
    void publishState(std::string text) {
        asio::post(io_, [this, text = std::move(text)] {
            json value = json::parse(text, nullptr, false);
            if (!value.is_object()) {
                return;
            }
            value.erase("game"); // 游戏会话以原生状态机为准
            appState_ = std::move(value);
            publishOnIo();
        });
    }

    // 游戏会话的操作（Java AgentController 经 NativeAgent.session 调用）。返回 JSON 文本。
    std::string session(std::string op, std::string argsText) {
        return call([this, op = std::move(op), argsText = std::move(argsText)] {
            const json args = json::parse(argsText.empty() ? std::string("{}") : argsText, nullptr, false);
            if (!sessions_ || !args.is_object()) {
                return json{{"ok", false}, {"error", {{"code", "internal_error"}, {"message", "agent is not started"}}}}.dump();
            }
            try {
                return sessionOnIo(op, args).dump(-1, ' ', false, json::error_handler_t::replace);
            } catch (const std::exception& error) { // 绝不让会话操作的意外结束 agent 进程
                __android_log_print(ANDROID_LOG_ERROR, kTag, "session %s failed: %s", op.c_str(), error.what());
                return json{{"ok", false}, {"error", {{"code", "internal_error"}, {"message", error.what()}}}}.dump();
            }
        });
    }

private:
    Agent() : work_(asio::make_work_guard(io_)) {}

    json sessionOnIo(const std::string& op, const json& args) {
        const auto id = textParam(args, "session");
        if (op == "restore") {
            const bool reattach = sessions_->restore(boolParam(args, "game_alive"));
            return json{{"reattach", reattach}, {"session", sessions_->sessionId()}};
        }
        if (op == "reattach_timeout") {
            sessions_->reattachTimeout(id);
        } else if (op == "reusable") {
            auto reuse = sessions_->reusable(textParam(args, "world"));
            return reuse ? *reuse : json(nullptr);
        } else if (op == "replace_live") {
            const auto reason = textParam(args, "reason");
            return json{{"replaced", sessions_->replaceLive(reason.empty() ? std::string("replaced") : reason, textParam(args, "message"))}};
        } else if (op == "launched") {
            sessions_->launched(args);
        } else if (op == "launch_check") {
            sessions_->launchCheck(id, boolParam(args, "game_alive"));
        } else if (op == "stop") {
            return sessions_->stop(boolParam(args, "has_client"));
        } else if (op == "stop_fallback") {
            sessions_->stopFallback(id);
        } else if (op == "attach") {
            const auto pid = args.find("pid");
            return sessions_->attach(id, pid != args.end() && pid->is_number_integer() ? pid->get<int>() : 0,
                                     [this] { return hub_->openSession(); });
        } else if (op == "attach_failed") {
            sessions_->attachFailed(id);
        } else if (op == "game_event") {
            const auto detail = args.find("detail");
            const auto stage = textParam(args, "stage");
            if (stage == "on_pause" && id == sessions_->sessionId()) {
                cancelAutomation("game_world_not_ready");
            }
            sessions_->gameEvent(id, stage, detail != args.end() ? *detail : json());
        } else if (op == "game_died") {
            sessions_->gameDied(id);
        } else if (op == "exit_details") {
            const auto info = args.find("info");
            sessions_->exitDetails(id, info != args.end() ? *info : json::object());
        } else if (op == "state") {
            return sessions_->snapshot(true);
        } else if (op == "live") {
            return json{{"live", sessions_->live()}, {"session", sessions_->sessionId()}};
        } else {
            return json{{"ok", false}, {"error", {{"code", "invalid_argument"}, {"message", "unknown session op " + op}}}};
        }
        return json::object();
    }

    void cancelAutomation(const std::string& reason) {
        hub_->request("game.automation", {{"op", "cancel"}, {"reason", reason}},
                      std::chrono::seconds(2), [](nl::Result<json>) {});
    }

    // 会话变化：更新给 PC 的状态并推送；通知 Java 刷新界面与通知栏、保活锁（AgentBridge 立即返回）。
    void onSessionChanged() {
        publishOnIo();
        forwardEventToJava("session.changed", json::object());
    }

    void publishOnIo() {
        appState_["game"] = sessions_ ? sessions_->snapshot(true) : json{{"phase", "none"}};
        if (link_) {
            (void)link_->notify("agent.state", appState_); // 不在线时丢弃：PC 上线时会读 agent.status
        }
    }

    json statusOnIo() const {
        json value      = hub_->status();
        value["version"] = NETHERLINK_VERSION;
        value["link"]    = link_ ? link_->status() : json{{"state", "idle"}};
        value["state"]   = appState_;
        return value;
    }

    // io 线程：运行时的通知交给 Java（AgentBridge.onRuntimeEvent 立即返回）。
    void forwardEventToJava(const std::string& method, const json& params) {
        JNIEnv* env = gOnRuntimeEvent != nullptr ? attachedEnv() : nullptr;
        if (env == nullptr) {
            return;
        }
        jstring jMethod = env->NewStringUTF(method.c_str());
        jstring jParams = env->NewStringUTF(params.dump(-1, ' ', true, json::error_handler_t::replace).c_str());
        env->CallStaticVoidMethod(gBridge, gOnRuntimeEvent, jMethod, jParams);
        env->DeleteLocalRef(jMethod);
        env->DeleteLocalRef(jParams);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
    }

    // io 线程：把请求交给 Java（AgentBridge.onPcRequest 立即返回，处理完后调用 completeJavaRequest）。
    void forwardToJava(const std::string& method, const json& params, const nl::link::RpcReply& reply) {
        JNIEnv* env = gOnRequest != nullptr ? attachedEnv() : nullptr;
        if (env == nullptr) {
            reply(nl::makeError(nl::ErrorCode::internal_error, "The agent's Java side is not available"));
            return;
        }
        const auto id    = ++nextJavaRequest_;
        javaPending_[id] = reply;
        jstring jMethod  = env->NewStringUTF(method.c_str());
        jstring jParams  = env->NewStringUTF(params.dump(-1, ' ', true, json::error_handler_t::replace).c_str());
        env->CallStaticVoidMethod(gBridge, gOnRequest, static_cast<jlong>(id), jMethod, jParams);
        env->DeleteLocalRef(jMethod);
        env->DeleteLocalRef(jParams);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            javaPending_.erase(id);
            reply(nl::makeError(nl::ErrorCode::internal_error, "The agent's Java side threw while handling " + method));
        }
    }

    asio::io_context                                             io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::shared_ptr<nl::agent::RuntimeHub>                      hub_;
    std::unique_ptr<nl::link::TransportRegistry>                registry_;
    std::shared_ptr<const nl::link::RpcMethodTable>             methods_;
    std::shared_ptr<nl::agent::PcLink>                          link_;
    std::thread                                                 thread_;
    std::mutex                                                  mutex_;
    int                                                         port_ = 0;
    std::string                                                 filesDir_;
    std::unique_ptr<nl::agent::GameSessions>                    sessions_;
    std::string                                                 externalDir_;
    nl::link::ChannelAcceptor                                   acceptChannel_;
    json                                                        appState_ = json::object();
    std::map<std::uint64_t, nl::link::RpcReply>                 javaPending_;
    std::uint64_t                                               nextJavaRequest_ = 0;
};

std::string toString(JNIEnv* env, jstring text) {
    if (text == nullptr) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(text, nullptr);
    std::string value(chars);
    env->ReleaseStringUTFChars(text, chars);
    return value;
}

jstring toJava(JNIEnv* env, const std::string& text) {
    return env->NewStringUTF(text.c_str());
}

/** Java 字符串按 UTF-16 正确转成 UTF-8（GetStringUTFChars 给的是"修改版 UTF-8"，emoji 会被拆坏）。 */
std::string toUtf8(JNIEnv* env, jstring text) {
    if (text == nullptr) {
        return {};
    }
    const jsize   length = env->GetStringLength(text);
    const jchar*  chars  = env->GetStringChars(text, nullptr);
    std::string   out;
    out.reserve(static_cast<std::size_t>(length));
    for (jsize index = 0; index < length; ++index) {
        std::uint32_t code = chars[index];
        if (code >= 0xD800 && code <= 0xDBFF && index + 1 < length && chars[index + 1] >= 0xDC00 && chars[index + 1] <= 0xDFFF) {
            code = 0x10000 + ((code - 0xD800) << 10) + (chars[index + 1] - 0xDC00);
            ++index;
        } else if (code >= 0xD800 && code <= 0xDFFF) {
            code = 0xFFFD;
        }
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }
    env->ReleaseStringChars(text, chars);
    return out;
}

/** 含游戏日志的 JSON：非 ASCII 一律转义，非法 UTF-8 替换掉，交给 NewStringUTF 一定安全。 */
jstring asciiJson(JNIEnv* env, const json& value) {
    return toJava(env, value.dump(-1, ' ', true, json::error_handler_t::replace));
}

nl::agent::SafaiaBridge& safaia() {
    static const auto bridge = nl::agent::SafaiaBridge::create();
    return *bridge;
}

jstring notStarted(JNIEnv* env) {
    return toJava(env, json{{"ok", false}, {"error", {{"code", "internal_error"}, {"message", "agent is not started"}}}}.dump());
}

} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*) {
    __android_log_print(ANDROID_LOG_INFO, kTag, "libnetherlink_agent %s loaded", NETHERLINK_VERSION);
    gVm = vm;
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
        // 在加载库的线程上查找（使用应用的类加载器）；io 线程上的 FindClass 找不到应用类
        if (jclass local = env->FindClass("dev/netherlink/agent/AgentBridge"); local != nullptr) {
            gBridge    = static_cast<jclass>(env->NewGlobalRef(local));
            gOnRequest = env->GetStaticMethodID(gBridge, "onPcRequest", "(JLjava/lang/String;Ljava/lang/String;)V");
            gOnRuntimeEvent = env->GetStaticMethodID(gBridge, "onRuntimeEvent", "(Ljava/lang/String;Ljava/lang/String;)V");
            env->DeleteLocalRef(local);
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            gOnRequest      = nullptr;
            gOnRuntimeEvent = nullptr;
        }
    }
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_version(JNIEnv* env, jclass) {
    return toJava(env, NETHERLINK_VERSION);
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_abi(JNIEnv* env, jclass) {
#if defined(__aarch64__)
    return toJava(env, "arm64-v8a");
#elif defined(__x86_64__)
    return toJava(env, "x86_64");
#else
    return toJava(env, "unknown");
#endif
}

extern "C" JNIEXPORT void JNICALL Java_dev_netherlink_agent_NativeAgent_setDataDirs(
    JNIEnv* env, jclass, jstring internal, jstring external
) {
    Agent::instance().setDataDirs(toUtf8(env, internal), external ? toUtf8(env, external) : std::string());
}

extern "C" JNIEXPORT jint JNICALL Java_dev_netherlink_agent_NativeAgent_start(JNIEnv*, jclass) {
    return Agent::instance().start();
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_openRuntimeSession(JNIEnv* env, jclass) {
    if (!Agent::instance().started()) {
        return nullptr;
    }
    return toJava(env, Agent::instance().openSession());
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_status(JNIEnv* env, jclass) {
    if (!Agent::instance().started()) {
        return notStarted(env);
    }
    return toJava(env, Agent::instance().status());
}

// 通用请求：method 与 JSON 形式的 params 原样转发给游戏内运行时。
extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_request(
    JNIEnv* env, jclass, jstring method, jstring paramsJson, jint timeoutMs) {
    if (!Agent::instance().started()) {
        return notStarted(env);
    }
    json params = json::parse(toString(env, paramsJson), nullptr, false);
    if (params.is_discarded() || !params.is_object()) {
        return toJava(env, json{{"ok", false}, {"error", {{"code", "invalid_argument"}, {"message", "params must be a JSON object"}}}}.dump());
    }
    return toJava(env, Agent::instance().request(toString(env, method), std::move(params),
                                                 std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 30'000)));
}

// 连接 PC（配对落地前以令牌认证）。返回 JSON：{"ok":true,"link":{...}} 或 {"ok":false,"error":{...}}。
extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_connectPc(
    JNIEnv* env, jclass, jstring endpoint, jstring token, jstring deviceId, jstring deviceName, jboolean pairing, jboolean automatic, jboolean discover) {
    if (!Agent::instance().started()) {
        return notStarted(env);
    }
    return toJava(env, Agent::instance().connectPc(toString(env, endpoint), toString(env, token),
                                                   toString(env, deviceId), toString(env, deviceName), pairing == JNI_TRUE, automatic == JNI_TRUE, discover == JNI_TRUE));
}

extern "C" JNIEXPORT jint JNICALL Java_dev_netherlink_agent_NativeAgent_testRoute(JNIEnv* env, jclass, jstring endpoint) {
    if (!Agent::instance().started()) return -1;
    return Agent::instance().testRoute(toString(env, endpoint));
}

extern "C" JNIEXPORT void JNICALL Java_dev_netherlink_agent_NativeAgent_retryPcIfWaiting(JNIEnv*, jclass) {
    if (Agent::instance().started()) {
        Agent::instance().retryPcIfWaiting();
    }
}

extern "C" JNIEXPORT void JNICALL Java_dev_netherlink_agent_NativeAgent_disconnectPc(JNIEnv*, jclass) {
    if (Agent::instance().started()) {
        Agent::instance().disconnectPc();
    }
}

// 配对时 PC 发放的长期凭据；没有时返回 null。Java 侧取走后保存，用于之后的自动重连。
extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_takeIssuedPairing(JNIEnv* env, jclass) {
    if (!Agent::instance().started()) {
        return nullptr;
    }
    const auto pairing = Agent::instance().takeIssuedPairing();
    return pairing.empty() ? nullptr : toJava(env, pairing);
}

// ---- Safaia（用户调试路线的日志与执行，design.md §16） ------------------------

extern "C" JNIEXPORT jboolean JNICALL Java_dev_netherlink_agent_NativeAgent_safaiaStart(JNIEnv*, jclass) {
    return safaia().start() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL Java_dev_netherlink_agent_NativeAgent_safaiaStop(JNIEnv*, jclass) {
    safaia().stop();
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_safaiaStatus(JNIEnv* env, jclass) {
    return asciiJson(env, safaia().status());
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_safaiaLogs(
    JNIEnv* env, jclass, jlong after, jint limit
) {
    return asciiJson(env, safaia().logs(static_cast<std::uint64_t>(std::max<jlong>(after, 0)),
                                        static_cast<std::size_t>(std::clamp(limit, 1, 2000))));
}

extern "C" JNIEXPORT void JNICALL Java_dev_netherlink_agent_NativeAgent_safaiaClear(JNIEnv*, jclass) {
    safaia().clear();
}

extern "C" JNIEXPORT jint JNICALL Java_dev_netherlink_agent_NativeAgent_safaiaRun(JNIEnv* env, jclass, jstring side, jstring code) {
    return safaia().run(toString(env, side), toUtf8(env, code));
}

// ---- 由 PC 发起、交给 Java 处理的请求，以及 Java 推送的状态 ------------------

extern "C" JNIEXPORT void JNICALL Java_dev_netherlink_agent_NativeAgent_completeRequest(
    JNIEnv* env, jclass, jlong id, jstring resultJson
) {
    if (Agent::instance().started()) {
        Agent::instance().completeJavaRequest(static_cast<std::uint64_t>(id), toUtf8(env, resultJson));
    }
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_session(JNIEnv* env, jclass, jstring op, jstring args) {
    if (!Agent::instance().started()) {
        return toJava(env, R"({"ok":false,"error":{"code":"internal_error","message":"agent is not started"}})");
    }
    return toJava(env, Agent::instance().session(toUtf8(env, op), args ? toUtf8(env, args) : std::string()));
}

extern "C" JNIEXPORT void JNICALL Java_dev_netherlink_agent_NativeAgent_publishState(JNIEnv* env, jclass, jstring stateJson) {
    if (Agent::instance().started()) {
        Agent::instance().publishState(toUtf8(env, stateJson));
    }
}
