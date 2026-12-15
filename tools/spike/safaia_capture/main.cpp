// nl_spike_safaia_capture：记录 dev 版游戏通过 Safaia 发来的全部事件，用于回答：
//   §12-2  MCDevLink 在不同进程/宿主形态下连接游戏是否稳定（会话断开次数与时间）；
//   §12-6  Safaia 除日志（协议 4）外还有哪些消息（按 protocol_id 统计并保存原始载荷）；
//   §12.1  直连不稳定的排查（诊断事件带时间戳，可与抓包、ping 对齐）。
//
// 输出：每个事件一行 JSON（JSONL）写入 --out；结束时向 stdout 打印一份 JSON 摘要。
// 运行中可在 stdin 输入：
//   send <protocol_id> <text>   向所有已就绪会话发送一帧（用于试探游戏对其他消息的反应）
//   quit                        结束
//
// 注意：MCDevLink 自己处理心跳与握手，这两类帧不会出现在记录里。

#include <MCDevLink/Protocol/Safaia.hpp>
#include <MCDevLink/Runtime.hpp>

#include "netherlink/common/bytes.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxRecordedPayload = 64U * 1024U;

std::atomic<bool> gRunning = true;

void onSignal(int) {
    gRunning.store(false);
}

struct Options {
    std::string              bindAddress = "127.0.0.1";
    std::uint16_t            bindPort    = 0;
    std::string              advertise   = "127.0.0.1";
    std::vector<std::string> targets;
    std::uint32_t            pid             = 0;
    std::string              outPath;
    int                      durationSeconds = 0;
    int                      idleTimeoutMs   = 0;
    bool                     quiet           = false;
};

void printUsage() {
    std::cerr << "Usage: nl_spike_safaia_capture [options]\n"
                 "  --bind <addr[:port]>     TCP listen endpoint (default 127.0.0.1:0)\n"
                 "  --advertise <addr>       Address announced to the game (default 127.0.0.1)\n"
                 "  --target <addr>          Discovery target IPv4, repeatable (default: every local IPv4)\n"
                 "  --pid <pid>              Windows only: only probe ports owned by this Minecraft PID\n"
                 "  --idle-timeout <ms>      Override MCDevLink idle timeout (default 10000)\n"
                 "  --duration <seconds>     Stop after this long (default: until Ctrl+C or 'quit')\n"
                 "  --out <file.jsonl>       Event log (default safaia-capture-<time>.jsonl)\n"
                 "  --quiet                  Do not echo game logs to stderr\n";
}

template <class T>
std::optional<T> parseNumber(const std::string_view text) {
    T value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::optional<Options> parseOptions(const int argc, char** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view arg = argv[index];
        const auto             next = [&]() -> std::optional<std::string_view> {
            if (index + 1 >= argc) {
                std::cerr << "missing value for " << arg << '\n';
                return std::nullopt;
            }
            return std::string_view(argv[++index]);
        };
        if (arg == "--quiet") {
            options.quiet = true;
            continue;
        }
        if (arg == "-h" || arg == "--help") {
            return std::nullopt;
        }
        const auto value = next();
        if (!value) {
            return std::nullopt;
        }
        if (arg == "--bind") {
            const auto colon    = value->rfind(':');
            options.bindAddress = std::string(value->substr(0, colon));
            if (colon != std::string_view::npos) {
                const auto port = parseNumber<std::uint16_t>(value->substr(colon + 1));
                if (!port) {
                    std::cerr << "invalid port in --bind\n";
                    return std::nullopt;
                }
                options.bindPort = *port;
            }
        } else if (arg == "--advertise") {
            options.advertise = std::string(*value);
        } else if (arg == "--target") {
            options.targets.emplace_back(*value);
        } else if (arg == "--pid") {
            const auto pid = parseNumber<std::uint32_t>(*value);
            if (!pid) {
                std::cerr << "invalid --pid\n";
                return std::nullopt;
            }
            options.pid = *pid;
        } else if (arg == "--idle-timeout") {
            const auto ms = parseNumber<int>(*value);
            if (!ms || *ms <= 0) {
                std::cerr << "invalid --idle-timeout\n";
                return std::nullopt;
            }
            options.idleTimeoutMs = *ms;
        } else if (arg == "--duration") {
            const auto seconds = parseNumber<int>(*value);
            if (!seconds || *seconds < 0) {
                std::cerr << "invalid --duration\n";
                return std::nullopt;
            }
            options.durationSeconds = *seconds;
        } else if (arg == "--out") {
            options.outPath = std::string(*value);
        } else {
            std::cerr << "unknown option " << arg << '\n';
            return std::nullopt;
        }
    }
    if (options.outPath.empty()) {
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch()
        )
                             .count();
        options.outPath = "safaia-capture-" + std::to_string(now) + ".jsonl";
    }
    return options;
}

std::int64_t unixMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

const char* stateName(const MCDevLink::SessionState state) {
    switch (state) {
        case MCDevLink::SessionState::connected: return "connected";
        case MCDevLink::SessionState::ready: return "ready";
        case MCDevLink::SessionState::disconnected: return "disconnected";
    }
    return "unknown";
}

const char* levelName(const MCDevLink::DiagnosticLevel level) {
    switch (level) {
        case MCDevLink::DiagnosticLevel::info: return "info";
        case MCDevLink::DiagnosticLevel::warning: return "warning";
        case MCDevLink::DiagnosticLevel::error: return "error";
    }
    return "unknown";
}

json describePayload(const std::span<const std::uint8_t> payload) {
    const bool truncated = payload.size() > kMaxRecordedPayload;
    const auto kept      = payload.first(std::min(payload.size(), kMaxRecordedPayload));
    json       out{{"size", payload.size()}, {"truncated", truncated}};
    const auto text = nl::asText(kept);
    if (nl::isValidUtf8(text)) {
        out["text"] = std::string(text);
    } else {
        out["base64"] = nl::toBase64(kept);
    }
    return out;
}

class Recorder {
public:
    explicit Recorder(const std::string& path) : file_(path, std::ios::binary | std::ios::trunc), started_(Clock::now()) {}

    [[nodiscard]] bool good() const { return file_.good(); }

    void write(json event) {
        event["t"]       = unixMillis();
        event["mono_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_).count();
        file_ << event.dump(-1, ' ', false, json::error_handler_t::replace) << '\n';
        file_.flush();
    }

private:
    std::ofstream     file_;
    Clock::time_point started_;
};

struct SessionRecord {
    std::string                 remote;
    std::string                 clientName;
    std::string                 connectId;
    std::int64_t                connectedAt    = 0;
    std::optional<std::int64_t> readyAt;
    std::optional<std::int64_t> disconnectedAt;
};

struct PendingSend {
    std::int32_t protocolId = 0;
    std::string  text;
};

// 放在静态存储期：分离的 stdin 线程可能比 main 的局部变量活得更久。
std::mutex              gPendingMutex;
std::deque<PendingSend> gPending;

} // namespace

int main(int argc, char** argv) {
    const auto options = parseOptions(argc, argv);
    if (!options) {
        printUsage();
        return 2;
    }

    Recorder recorder(options->outPath);
    if (!recorder.good()) {
        std::cerr << "cannot open " << options->outPath << '\n';
        return 1;
    }

    std::signal(SIGINT, onSignal);
#if defined(SIGTERM)
    std::signal(SIGTERM, onSignal);
#endif

    MCDevLink::Runtime                     runtime;
    MCDevLink::Protocol::SafaiaOptions     safaiaOptions;
    safaiaOptions.bindEndpoint     = {options->bindAddress, options->bindPort};
    safaiaOptions.advertiseAddress = options->advertise;
    safaiaOptions.discoveryTargets = options->targets;
    safaiaOptions.targetProcessId  = options->pid;
    if (options->idleTimeoutMs > 0) {
        safaiaOptions.idleTimeout = std::chrono::milliseconds(options->idleTimeoutMs);
    }

    MCDevLink::Protocol::SafaiaService safaia(runtime, safaiaOptions);

    std::map<MCDevLink::SessionId, SessionRecord> sessions;
    std::map<std::int32_t, std::size_t>           framesByProtocol;
    std::size_t                                   logCount        = 0;
    std::size_t                                   diagnosticCount = 0;
    std::size_t                                   disconnects     = 0;

    safaia.setSessionHandler([&](const MCDevLink::SessionEvent& event) {
        auto& record = sessions[event.sessionId];
        const auto now = unixMillis();
        switch (event.state) {
            case MCDevLink::SessionState::connected:
                record.remote      = event.remote.address + ":" + std::to_string(event.remote.port);
                record.connectedAt = now;
                break;
            case MCDevLink::SessionState::ready:
                record.readyAt    = now;
                record.clientName = event.clientName;
                record.connectId  = event.connectId;
                break;
            case MCDevLink::SessionState::disconnected:
                record.disconnectedAt = now;
                ++disconnects;
                break;
        }
        recorder.write({
            {"kind", "session"},
            {"session", event.sessionId},
            {"state", stateName(event.state)},
            {"remote", event.remote.address + ":" + std::to_string(event.remote.port)},
            {"client_name", event.clientName},
            {"connect_id", event.connectId},
        });
        std::cerr << "[session " << event.sessionId << "] " << stateName(event.state) << " "
                  << event.remote.address << ":" << event.remote.port << '\n';
    });

    safaia.setLogHandler([&](const MCDevLink::LogEvent& event) {
        ++logCount;
        recorder.write({
            {"kind", "log"},
            {"session", event.sessionId},
            {"source", event.source},
            {"payload", describePayload(nl::asBytes(event.message))},
        });
        if (!options->quiet) {
            std::cerr << event.message;
            if (!event.message.empty() && event.message.back() != '\n') {
                std::cerr << '\n';
            }
        }
    });

    safaia.setFrameHandler([&](const MCDevLink::ProtocolFrameEvent& event) {
        ++framesByProtocol[event.protocolId];
        if (event.protocolId == MCDevLink::Protocol::SafaiaMessage::message) {
            return; // 日志帧已由 log 事件记录，这里只计数
        }
        recorder.write({
            {"kind", "frame"},
            {"session", event.sessionId},
            {"protocol_id", event.protocolId},
            {"payload", describePayload(event.payload)},
        });
        std::cerr << "[frame] protocol " << event.protocolId << " (" << event.payload.size() << " bytes)\n";
    });

    safaia.setDiagnosticHandler([&](const MCDevLink::DiagnosticEvent& event) {
        ++diagnosticCount;
        recorder.write({{"kind", "diagnostic"}, {"level", levelName(event.level)}, {"message", event.message}});
        if (event.level != MCDevLink::DiagnosticLevel::info) {
            std::cerr << "[diagnostic:" << levelName(event.level) << "] " << event.message << '\n';
        }
    });

    if (const auto error = safaia.start()) {
        std::cerr << "failed to start Safaia service: " << error.message() << '\n';
        return 1;
    }
    const auto local = safaia.localEndpoint();
    recorder.write({{"kind", "started"}, {"listen", local.address + ":" + std::to_string(local.port)}});
    std::cerr << "listening on " << local.address << ":" << local.port << ", writing " << options->outPath << '\n';

    std::thread input([] {
        std::string line;
        while (gRunning.load() && std::getline(std::cin, line)) {
            if (line == "quit") {
                gRunning.store(false);
                break;
            }
            if (line.rfind("send ", 0) == 0) {
                const auto rest  = std::string_view(line).substr(5);
                const auto space = rest.find(' ');
                const auto id    = parseNumber<std::int32_t>(rest.substr(0, space));
                if (!id) {
                    std::cerr << "usage: send <protocol_id> <text>\n";
                    continue;
                }
                const std::lock_guard lock(gPendingMutex);
                gPending.push_back({*id, space == std::string_view::npos ? "" : std::string(rest.substr(space + 1))});
            } else if (!line.empty()) {
                std::cerr << "commands: send <protocol_id> <text> | quit\n";
            }
        }
    });
    input.detach(); // getline 会一直阻塞，进程结束时随之退出

    const auto started = Clock::now();
    while (gRunning.load()) {
        (void)runtime.poll();

        std::deque<PendingSend> toSend;
        {
            const std::lock_guard lock(gPendingMutex);
            toSend.swap(gPending);
        }
        for (const auto& item : toSend) {
            for (const auto& [id, record] : sessions) {
                if (!record.readyAt || record.disconnectedAt) {
                    continue;
                }
                const bool queued = safaia.send(id, item.protocolId, item.text);
                recorder.write({
                    {"kind", "sent"},
                    {"session", id},
                    {"protocol_id", item.protocolId},
                    {"queued", queued},
                    {"payload", describePayload(nl::asBytes(item.text))},
                });
            }
        }

        if (options->durationSeconds > 0 && Clock::now() - started >= std::chrono::seconds(options->durationSeconds)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }

    safaia.stop();
    (void)runtime.poll();

    json sessionList = json::array();
    for (const auto& [id, record] : sessions) {
        json item{
            {"session", id},
            {"remote", record.remote},
            {"client_name", record.clientName},
            {"connect_id", record.connectId},
            {"connected_at", record.connectedAt},
        };
        item["ready_at"]        = record.readyAt ? json(*record.readyAt) : json(nullptr);
        item["disconnected_at"] = record.disconnectedAt ? json(*record.disconnectedAt) : json(nullptr);
        sessionList.push_back(std::move(item));
    }
    json frames = json::object();
    for (const auto& [protocolId, count] : framesByProtocol) {
        frames[std::to_string(protocolId)] = count;
    }
    const json summary{
        {"output", options->outPath},
        {"duration_ms",
         std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()},
        {"sessions", std::move(sessionList)},
        {"disconnects", disconnects},
        {"frames_by_protocol", std::move(frames)},
        {"logs", logCount},
        {"diagnostics", diagnosticCount},
    };
    recorder.write({{"kind", "summary"}, {"summary", summary}});
    std::cout << summary.dump(2) << '\n';
    return 0;
}
