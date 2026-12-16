#pragma once

// SafaiaBridge：agent 内的 Safaia 接入（design.md §8、§16）。
// 在本机与游戏（原版 dev 应用或自建宿主中的游戏）建立 Safaia 连接，把日志按行整理进带序号的环形缓冲，
// 并能经 Safaia 原生的 run_client / run_server（protocol 22/23）在客户端或服务端执行代码。
// 自带一个轮询线程驱动 MCDevLink；所有公开方法都是线程安全的。

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace nl::agent {

struct SafaiaBridgeOptions {
    std::size_t               capacity     = 4000;                       // 环形缓冲最多保留的行数
    std::chrono::milliseconds flushPartial = std::chrono::milliseconds(150); // 不带换行的片段多久后单独成行
};

class SafaiaBridge {
public:
    static std::shared_ptr<SafaiaBridge> create(SafaiaBridgeOptions options = {});
    virtual ~SafaiaBridge() = default;

    /** 幂等。启动失败（例如端口不可用）返回 false，原因见 status().last_error。 */
    virtual bool start() = 0;
    /** 幂等；保留已收到的日志。 */
    virtual void stop() = 0;

    /** {"running", "listen", "sessions":[{id, client, remote, ready}], "last_seq", "errors", "last_error"} */
    [[nodiscard]] virtual nlohmann::json status() const = 0;

    /**
     * 序号大于 after 的日志行，最多 limit 条：
     * {"next": <下一次的 after>, "dropped": <因缓冲满而丢失的条数>, "lines":[{seq, t, level, session, text}]}。
     * level 为 "error" / "warning" / "info"，以及 "input"（本端发出的执行请求）、"system"（连接、断开等提示）。
     */
    [[nodiscard]] virtual nlohmann::json logs(std::uint64_t after, std::size_t limit) const = 0;

    /** 清空缓冲（序号继续递增）。 */
    virtual void clear() = 0;

    /**
     * 在 side（"client" / "server"）执行 code，发给所有已就绪的会话。返回发出的会话数；
     * 没有已连接的游戏时返回 0。输出与 traceback 经日志回传，没有结构化结果。
     */
    virtual int run(const std::string& side, const std::string& code) = 0;
};

} // namespace nl::agent
