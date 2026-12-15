#pragma once

#include "netherlink/link/transport.hpp"

#include <asio/io_context.hpp>

#include <chrono>
#include <memory>

namespace nl::link {

struct TcpTransportOptions {
    // 解析与连接合计的上限；到时返回 timeout，由上层决定是否退避重试。
    std::chrono::milliseconds dialTimeout{10'000};
};

// 局域网 TCP 传输（nl+tcp://）。
// - 拨号：主机名或 IP 字面量均可，解析出的地址依次尝试；
// - 监听：host 必须是 IP 字面量（0.0.0.0 / :: 表示所有网卡），端口 0 由系统分配；
// - 每个连接开启 TCP_NODELAY 与 keep-alive。
// 所有回调在驱动 io 的线程上执行；transport 析构或 stopListening 后不再回调 accept。
[[nodiscard]] std::unique_ptr<ITransport> makeTcpTransport(asio::io_context& io, TcpTransportOptions options = {});

} // namespace nl::link
