#pragma once

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/error.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nl::proto {

// 长度前缀帧：[u32 BE body_length][body]。
// 同时用于：CLI ↔ daemon 命名管道、L4 control 通道、游戏内 nl_probe ↔ agent。
inline constexpr std::size_t kLengthPrefixSize = 4;
inline constexpr std::size_t kMaxJsonFramePayload = 16U * 1024U * 1024U;

// 增量解码器：正确处理半包、粘包和任意切分。一旦遇到非法长度即进入失败状态，
// 之后的 push 都返回同一错误；调用方应关闭连接，不尝试重新同步。
class LengthPrefixedDecoder {
public:
    LengthPrefixedDecoder(std::size_t minBody, std::size_t maxBody) noexcept;

    Result<void> push(std::span<const std::uint8_t> bytes, std::vector<Bytes>& bodies);

    [[nodiscard]] std::size_t buffered() const noexcept { return buffer_.size() - consumed_; }
    [[nodiscard]] bool        failed() const noexcept { return failure_.has_value(); }

private:
    std::size_t          minBody_;
    std::size_t          maxBody_;
    Bytes                buffer_;
    std::size_t          consumed_ = 0;
    std::optional<Error> failure_;
};

// JSON 帧：body 是一个 UTF-8 JSON 文本，长度 1..kMaxJsonFramePayload。
[[nodiscard]] Result<Bytes> encodeJsonFrame(std::string_view json);

class JsonFrameDecoder {
public:
    explicit JsonFrameDecoder(std::size_t maxPayload = kMaxJsonFramePayload) noexcept;

    // 完整的帧以字符串形式追加到 frames。非法 UTF-8 视为协议错误。
    Result<void> push(std::span<const std::uint8_t> bytes, std::vector<std::string>& frames);

    [[nodiscard]] std::size_t buffered() const noexcept { return decoder_.buffered(); }

private:
    LengthPrefixedDecoder decoder_;
    std::optional<Error>  failure_;
};

} // namespace nl::proto
