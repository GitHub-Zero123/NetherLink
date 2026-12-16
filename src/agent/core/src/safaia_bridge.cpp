#include "netherlink/agent/safaia_bridge.hpp"

#include <MCDevLink/Protocol/Safaia.hpp>
#include <MCDevLink/Runtime.hpp>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace nl::agent {
namespace {

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;

// run_client / run_server（spike-results #6）
constexpr std::int32_t kRunClient = 22;
constexpr std::int32_t kRunServer = 23;

// 单行与整个缓冲的上限：游戏打印一个巨大的字典或刷屏时，内存和界面都不能被拖垮
constexpr std::size_t kMaxLineBytes   = 16U * 1024U;
constexpr std::size_t kMaxBufferBytes = 4U * 1024U * 1024U;

std::int64_t unixMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

bool blank(const std::string& text) {
    return text.find_first_not_of(" \t\r\n") == std::string::npos;
}

struct Line {
    std::uint64_t seq = 0;
    std::int64_t  t   = 0;
    const char*   level = "info";
    std::uint64_t session = 0;
    std::string   text;
};

// 每个会话一份：把零碎的日志片段拼成整行，并跟踪 traceback 以便整段标成错误。
struct Assembler {
    std::string        partial;
    Clock::time_point  partialSince{};
    bool               inTraceback = false;
    std::string        client;
    std::string        remote;
    bool               ready = false;
};

class Bridge final : public SafaiaBridge, public std::enable_shared_from_this<Bridge> {
public:
    explicit Bridge(SafaiaBridgeOptions options) : options_(options) {}

    ~Bridge() override { stop(); }

    bool start() override {
        std::unique_lock lock(mutex_);
        if (thread_.joinable()) {
            return running_;
        }
        lastError_.clear();
        startResult_.reset();
        stopping_ = false;
        thread_   = std::thread([this] { loop(); });
        // 等轮询线程完成监听，才能如实返回成败
        started_.wait(lock, [this] { return startResult_.has_value(); });
        if (!*startResult_) {
            lock.unlock();
            thread_.join();
            return false;
        }
        return true;
    }

    void stop() override {
        {
            const std::lock_guard lock(mutex_);
            if (!thread_.joinable()) {
                return;
            }
            stopping_ = true;
        }
        thread_.join();
        const std::lock_guard lock(mutex_);
        running_ = false;
        sessions_.clear();
    }

    json status() const override {
        const std::lock_guard lock(mutex_);
        json sessions = json::array();
        for (const auto& [id, session] : sessions_) {
            sessions.push_back({{"id", id}, {"client", session.client}, {"remote", session.remote}, {"ready", session.ready}});
        }
        return {
            {"running", running_},
            {"listen", listen_},
            {"sessions", std::move(sessions)},
            {"last_seq", nextSeq_ - 1},
            {"errors", errorCount_},
            {"last_error", lastError_.empty() ? json(nullptr) : json(lastError_)},
        };
    }

    json logs(const std::uint64_t after, const std::size_t limit) const override {
        const std::lock_guard lock(mutex_);
        json lines = json::array();
        std::uint64_t next = after;
        std::uint64_t dropped = 0;
        if (!lines_.empty() && after + 1 < lines_.front().seq) {
            dropped = lines_.front().seq - 1 - after; // 读得太慢，中间的行已被挤出缓冲（或被清空）
        }
        // 序号连续：直接算出起点，不必从头遍历
        std::size_t begin = 0;
        if (!lines_.empty() && after >= lines_.front().seq) {
            begin = static_cast<std::size_t>(std::min<std::uint64_t>(after - lines_.front().seq + 1, lines_.size()));
        }
        for (auto it = lines_.begin() + static_cast<std::ptrdiff_t>(begin); it != lines_.end(); ++it) {
            const auto& line = *it;
            if (lines.size() >= limit) {
                break;
            }
            lines.push_back({{"seq", line.seq}, {"t", line.t}, {"level", line.level}, {"session", line.session},
                             {"text", line.text}});
            next = line.seq;
        }
        if (lines.empty() && nextSeq_ - 1 > next) {
            next = nextSeq_ - 1; // 中间的行已被清空或丢弃：直接跳到最新
        }
        return {{"next", next}, {"dropped", dropped}, {"lines", std::move(lines)}};
    }

    void clear() override {
        const std::lock_guard lock(mutex_);
        lines_.clear();
        bufferBytes_ = 0;
        errorCount_  = 0;
    }

    int run(const std::string& side, const std::string& code) override {
        const std::int32_t protocol = side == "server" ? kRunServer : kRunClient;
        int targets = 0;
        {
            const std::lock_guard lock(mutex_);
            if (!running_) {
                return 0;
            }
            for (const auto& [id, session] : sessions_) {
                if (session.ready) {
                    ++targets;
                }
            }
            if (targets == 0) {
                return 0;
            }
            // 输入也进日志流，方便对照输出
            std::string first = code.substr(0, code.find('\n'));
            if (first.size() < code.size()) {
                first += " …";
            }
            appendLocked("input", 0, std::string(side == "server" ? "[服务端] " : "[客户端] ") + first);
            commands_.push_back([protocol, code](MCDevLink::Protocol::SafaiaService& safaia,
                                                 const std::map<MCDevLink::SessionId, Assembler>& sessions) {
                for (const auto& [id, session] : sessions) {
                    if (session.ready) {
                        (void)safaia.send(id, protocol, code);
                    }
                }
            });
        }
        return targets;
    }

private:
    using Command = std::function<void(MCDevLink::Protocol::SafaiaService&, const std::map<MCDevLink::SessionId, Assembler>&)>;

    // 轮询线程：MCDevLink 的对象只在这里创建、使用和销毁。
    void loop() {
        MCDevLink::Runtime                 runtime;
        MCDevLink::Protocol::SafaiaOptions safaiaOptions; // 与实测稳定的配置一致（design.md §8）：127.0.0.1:0，枚举本机 IPv4
        MCDevLink::Protocol::SafaiaService safaia(runtime, safaiaOptions);
        std::map<MCDevLink::SessionId, Assembler> sessions;

        safaia.setSessionHandler([&](const MCDevLink::SessionEvent& event) {
            auto& session = sessions[event.sessionId];
            switch (event.state) {
                case MCDevLink::SessionState::connected:
                    session.remote = event.remote.address + ":" + std::to_string(event.remote.port);
                    break;
                case MCDevLink::SessionState::ready:
                    session.ready  = true;
                    session.client = event.clientName;
                    note(event.sessionId, "已连接游戏" + (event.clientName.empty() ? std::string() : "（" + event.clientName + "）"));
                    break;
                case MCDevLink::SessionState::disconnected:
                    flush(event.sessionId, session);
                    note(event.sessionId, "游戏连接已断开");
                    sessions.erase(event.sessionId);
                    break;
            }
            publishSessions(sessions);
        });
        safaia.setLogHandler([&](const MCDevLink::LogEvent& event) {
            auto& session = sessions[event.sessionId];
            if (session.partial.empty()) {
                session.partialSince = Clock::now();
            }
            session.partial += event.message;
            std::size_t newline;
            while ((newline = session.partial.find('\n')) != std::string::npos) {
                std::string line = session.partial.substr(0, newline);
                session.partial.erase(0, newline + 1);
                emit(event.sessionId, session, std::move(line));
            }
            if (session.partial.size() > kMaxLineBytes) {
                flush(event.sessionId, session); // 一直没有换行的超长片段：先成行，避免无限增长
            } else if (!session.partial.empty()) {
                session.partialSince = Clock::now();
            }
        });
        safaia.setDiagnosticHandler([&](const MCDevLink::DiagnosticEvent& event) {
            if (event.level == MCDevLink::DiagnosticLevel::error) {
                const std::lock_guard lock(mutex_);
                lastError_ = event.message;
            }
        });

        if (const auto error = safaia.start()) {
            const std::lock_guard lock(mutex_);
            lastError_   = error.message();
            startResult_ = false;
            started_.notify_all();
            return;
        }
        {
            const std::lock_guard lock(mutex_);
            const auto local = safaia.localEndpoint();
            listen_      = local.address + ":" + std::to_string(local.port);
            running_     = true;
            startResult_ = true;
            started_.notify_all();
        }

        for (;;) {
            (void)runtime.poll();
            std::deque<Command> commands;
            {
                const std::lock_guard lock(mutex_);
                if (stopping_) {
                    break;
                }
                commands.swap(commands_);
            }
            for (auto& command : commands) {
                command(safaia, sessions);
            }
            // 不带换行的片段（例如 print 的内容先到、换行后到）：等一会儿仍没有换行就单独成行
            const auto now = Clock::now();
            for (auto& [id, session] : sessions) {
                if (!session.partial.empty() && now - session.partialSince >= options_.flushPartial) {
                    flush(id, session);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
        safaia.stop();
    }

    void flush(const MCDevLink::SessionId id, Assembler& session) {
        if (!session.partial.empty()) {
            std::string line = std::move(session.partial);
            session.partial.clear();
            emit(id, session, std::move(line));
        }
    }

    void emit(const MCDevLink::SessionId id, Assembler& session, std::string line) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (blank(line)) {
            return;
        }
        if (line.size() > kMaxLineBytes) {
            const auto dropped = line.size() - kMaxLineBytes;
            std::size_t cut = kMaxLineBytes;
            while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0U) == 0x80U) {
                --cut; // 不把 UTF-8 字符截成两半
            }
            line.resize(cut);
            line += " …（已截断 " + std::to_string(dropped) + " 字节）";
        }
        const char* level = "info";
        if (contains(line, "Traceback (most recent call last)")) {
            session.inTraceback = true;
            level               = "error";
        } else if (session.inTraceback) {
            level = "error";
            // traceback 的正文是缩进的 File/代码行；第一行不缩进的是异常本身，到此结束
            if (line[0] != ' ' && line[0] != '\t') {
                session.inTraceback = false;
            }
        } else if (contains(line, "[ERROR]") || contains(line, "[CRITICAL]") || contains(line, "[FATAL]")
                   || contains(line, "[error]")) {
            level = "error";
        } else if (contains(line, "[WARN") || contains(line, "[warn")) {
            level = "warning";
        }
        const std::lock_guard lock(mutex_);
        appendLocked(level, id, std::move(line));
    }

    void note(const MCDevLink::SessionId id, const std::string& text) {
        const std::lock_guard lock(mutex_);
        appendLocked("system", id, text);
    }

    void appendLocked(const char* level, const std::uint64_t session, std::string text) {
        if (std::string_view(level) == "error") {
            ++errorCount_;
        }
        bufferBytes_ += text.size();
        lines_.push_back({nextSeq_++, unixMillis(), level, session, std::move(text)});
        // 按块回收：超过行数或字节上限时，一次回收到上限的 80%，而不是每进一行出一行
        if (lines_.size() > options_.capacity || bufferBytes_ > kMaxBufferBytes) {
            const std::size_t keepLines = options_.capacity - options_.capacity / 5;
            const std::size_t keepBytes = kMaxBufferBytes - kMaxBufferBytes / 5;
            while (lines_.size() > 1 && (lines_.size() > keepLines || bufferBytes_ > keepBytes)) {
                bufferBytes_ -= lines_.front().text.size();
                lines_.pop_front();
            }
        }
    }

    void publishSessions(const std::map<MCDevLink::SessionId, Assembler>& sessions) {
        const std::lock_guard lock(mutex_);
        sessions_.clear();
        for (const auto& [id, session] : sessions) {
            Assembler copy;
            copy.client = session.client;
            copy.remote = session.remote;
            copy.ready  = session.ready;
            sessions_.emplace(id, std::move(copy));
        }
    }

    const SafaiaBridgeOptions options_;

    mutable std::mutex                          mutex_;
    std::condition_variable                     started_;
    std::optional<bool>                         startResult_;
    std::thread                                 thread_;
    bool                                        running_  = false;
    bool                                        stopping_ = false;
    std::string                                 listen_;
    std::string                                 lastError_;
    std::map<MCDevLink::SessionId, Assembler>   sessions_;
    std::deque<Line>                            lines_;
    std::uint64_t                               nextSeq_     = 1;
    std::size_t                                 bufferBytes_ = 0;
    std::uint64_t                               errorCount_  = 0;
    std::deque<Command>                         commands_;
};

} // namespace

std::shared_ptr<SafaiaBridge> SafaiaBridge::create(SafaiaBridgeOptions options) {
    return std::make_shared<Bridge>(options);
}

} // namespace nl::agent
