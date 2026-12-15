// libnetherlink_agent.so：:agent 进程的原生核心。
// 持有一个 io 线程与 RuntimeHub（游戏内运行时接入点）；Java 侧经 JNI 调用，所有工作都投递到 io 线程执行。
// M1 起链路（PC ↔ agent）也运行在同一个 io 线程上。

#include "netherlink/agent/runtime_hub.hpp"
#include "netherlink/common/error.hpp"

#include <android/log.h>
#include <asio.hpp>
#include <jni.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <future>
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

class Agent {
public:
    static Agent& instance() {
        static Agent agent;
        return agent;
    }

    // 幂等：首次调用时启动 io 线程与运行时接入点，返回监听端口；失败返回 0。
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
        port_   = started.value();
        thread_ = std::thread([this] {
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

    std::string status() {
        return call([this] {
            json value  = hub_->status();
            value["ok"] = true;
            return value.dump();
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

private:
    Agent() : work_(asio::make_work_guard(io_)) {}

    asio::io_context                                             io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::shared_ptr<nl::agent::RuntimeHub>                      hub_;
    std::thread                                                 thread_;
    std::mutex                                                  mutex_;
    int                                                         port_ = 0;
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

jstring notStarted(JNIEnv* env) {
    return toJava(env, json{{"ok", false}, {"error", {{"code", "internal_error"}, {"message", "agent is not started"}}}}.dump());
}

} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM*, void*) {
    __android_log_print(ANDROID_LOG_INFO, kTag, "libnetherlink_agent %s loaded", NETHERLINK_VERSION);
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
