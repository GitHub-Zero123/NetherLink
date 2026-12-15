#include "netherlink/proto/mux_frame.hpp"

namespace nl::proto {

bool isKnownMuxType(const std::uint8_t value) noexcept {
    return value >= static_cast<std::uint8_t>(MuxType::open) && value <= static_cast<std::uint8_t>(MuxType::pong);
}

namespace {

Result<void> validate(const MuxFrame& frame) {
    if (!isKnownMuxType(static_cast<std::uint8_t>(frame.type))) {
        return makeError(ErrorCode::protocol_error, "Unknown mux frame type");
    }
    const bool linkLevel = frame.type == MuxType::ping || frame.type == MuxType::pong;
    if (linkLevel && frame.channel != kControlChannel) {
        return makeError(ErrorCode::protocol_error, "ping/pong frames must use channel 0");
    }
    if (frame.type == MuxType::window && frame.payload.size() != 4) {
        return makeError(ErrorCode::protocol_error, "window frame payload must be a u32");
    }
    return {};
}

} // namespace

Result<Bytes> encodeMuxFrame(const MuxFrame& frame) {
    if (auto valid = validate(frame); !valid) {
        return std::move(valid).error();
    }
    if (frame.payload.size() > kMaxMuxPayload) {
        return makeError(ErrorCode::frame_too_large, "Mux frame payload exceeds 1 MiB");
    }
    Bytes out;
    out.reserve(kLengthPrefixSize + kMuxHeaderSize + frame.payload.size());
    appendU32BE(out, static_cast<std::uint32_t>(kMuxHeaderSize + frame.payload.size()));
    out.push_back(static_cast<std::uint8_t>(frame.type));
    appendU32BE(out, frame.channel);
    out.insert(out.end(), frame.payload.begin(), frame.payload.end());
    return out;
}

MuxFrameDecoder::MuxFrameDecoder(const std::size_t maxPayload) noexcept
    : decoder_(kMuxHeaderSize, kMuxHeaderSize + maxPayload) {}

Result<void> MuxFrameDecoder::push(const std::span<const std::uint8_t> bytes, std::vector<MuxFrame>& frames) {
    if (failure_) {
        return *failure_;
    }
    std::vector<Bytes> bodies;
    auto               result = decoder_.push(bytes, bodies);
    for (const auto& body : bodies) {
        MuxFrame frame;
        if (!isKnownMuxType(body[0])) {
            failure_ = makeError(ErrorCode::protocol_error, "Unknown mux frame type " + std::to_string(body[0]));
            return *failure_;
        }
        frame.type    = static_cast<MuxType>(body[0]);
        frame.channel = readU32BE(std::span<const std::uint8_t>(body).subspan(1, 4));
        frame.payload.assign(body.begin() + kMuxHeaderSize, body.end());
        if (auto valid = validate(frame); !valid) {
            failure_ = valid.error();
            return *failure_;
        }
        frames.push_back(std::move(frame));
    }
    if (!result) {
        failure_ = result.error();
    }
    return result;
}

} // namespace nl::proto
