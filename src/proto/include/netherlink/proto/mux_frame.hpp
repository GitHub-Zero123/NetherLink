#pragma once

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/error.hpp"
#include "netherlink/proto/frame.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace nl::proto {

// L3 多路复用帧，运行在 L2 安全会话解密后的字节流之上：
//   [u32 BE body_length][u8 type][u32 BE channel][payload]
// body_length = 5 + payload.size()。
enum class MuxType : std::uint8_t {
    open   = 1, // payload: JSON {"kind": "...", ...}
    data   = 2, // payload: 通道数据
    window = 3, // payload: u32 BE 追加的信用字节数
    close  = 4, // payload: 可选 JSON {"code": "...", "message": "..."}
    ping   = 5, // payload: 任意回显数据，channel 必须为 0
    pong   = 6,
};

inline constexpr std::uint32_t kControlChannel = 0;
inline constexpr std::size_t   kMuxHeaderSize  = 5;
inline constexpr std::size_t   kMaxMuxPayload  = 1U * 1024U * 1024U;
inline constexpr std::size_t   kDefaultChannelWindow = 2U * 1024U * 1024U; // 数据通道初始信用；局域网 RTT 下足够跑满带宽

struct MuxFrame {
    MuxType       type    = MuxType::data;
    std::uint32_t channel = kControlChannel;
    Bytes         payload;

    friend bool operator==(const MuxFrame&, const MuxFrame&) = default;
};

[[nodiscard]] bool isKnownMuxType(std::uint8_t value) noexcept;

[[nodiscard]] Result<Bytes> encodeMuxFrame(const MuxFrame& frame);

class MuxFrameDecoder {
public:
    explicit MuxFrameDecoder(std::size_t maxPayload = kMaxMuxPayload) noexcept;

    Result<void> push(std::span<const std::uint8_t> bytes, std::vector<MuxFrame>& frames);

    [[nodiscard]] std::size_t buffered() const noexcept { return decoder_.buffered(); }

private:
    LengthPrefixedDecoder decoder_;
    std::optional<Error>  failure_;
};

} // namespace nl::proto
