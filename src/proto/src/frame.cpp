#include "netherlink/proto/frame.hpp"

#include <algorithm>
#include <limits>

namespace nl::proto {

LengthPrefixedDecoder::LengthPrefixedDecoder(const std::size_t minBody, const std::size_t maxBody) noexcept
    : minBody_(minBody), maxBody_(std::min<std::size_t>(maxBody, std::numeric_limits<std::uint32_t>::max())) {}

Result<void> LengthPrefixedDecoder::push(const std::span<const std::uint8_t> bytes, std::vector<Bytes>& bodies) {
    if (failure_) {
        return *failure_;
    }
    buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());

    while (buffer_.size() - consumed_ >= kLengthPrefixSize) {
        const auto        pending = std::span<const std::uint8_t>(buffer_).subspan(consumed_);
        const std::size_t length  = readU32BE(pending);
        if (length < minBody_ || length > maxBody_) {
            failure_ = makeError(
                length > maxBody_ ? ErrorCode::frame_too_large : ErrorCode::protocol_error,
                "Invalid frame length " + std::to_string(length) + " (allowed " + std::to_string(minBody_) + ".."
                    + std::to_string(maxBody_) + ")"
            );
            return *failure_;
        }
        if (pending.size() < kLengthPrefixSize + length) {
            break;
        }
        const auto body = pending.subspan(kLengthPrefixSize, length);
        bodies.emplace_back(body.begin(), body.end());
        consumed_ += kLengthPrefixSize + length;
    }

    // 已消费的前缀超过缓冲一半时再压缩，避免每帧都搬移内存。
    if (consumed_ > 0 && consumed_ * 2 >= buffer_.size()) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(consumed_));
        consumed_ = 0;
    }
    return {};
}

Result<Bytes> encodeJsonFrame(const std::string_view json) {
    if (json.empty()) {
        return makeError(ErrorCode::protocol_error, "JSON frame payload must not be empty");
    }
    if (json.size() > kMaxJsonFramePayload) {
        return makeError(ErrorCode::frame_too_large, "JSON frame payload exceeds 16 MiB");
    }
    Bytes frame;
    frame.reserve(kLengthPrefixSize + json.size());
    appendU32BE(frame, static_cast<std::uint32_t>(json.size()));
    const auto payload = asBytes(json);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

JsonFrameDecoder::JsonFrameDecoder(const std::size_t maxPayload) noexcept : decoder_(1, maxPayload) {}

Result<void> JsonFrameDecoder::push(const std::span<const std::uint8_t> bytes, std::vector<std::string>& frames) {
    if (failure_) {
        return *failure_;
    }
    std::vector<Bytes> bodies;
    auto               result = decoder_.push(bytes, bodies);
    // 先交付失败之前已经完整收到的帧。
    for (auto& body : bodies) {
        std::string text(asText(body));
        if (!isValidUtf8(text)) {
            failure_ = makeError(ErrorCode::protocol_error, "JSON frame payload is not valid UTF-8");
            return *failure_;
        }
        frames.push_back(std::move(text));
    }
    if (!result) {
        failure_ = result.error();
    }
    return result;
}

} // namespace nl::proto
