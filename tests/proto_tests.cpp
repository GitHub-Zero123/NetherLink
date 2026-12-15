#include "netherlink/proto/frame.hpp"
#include "netherlink/proto/jsonrpc.hpp"
#include "netherlink/proto/mux_frame.hpp"
#include "test_support.hpp"

#include <string>
#include <vector>

namespace {

using nl::ErrorCode;

// 规范测试向量：其他语言的实现（如 Python 2 的 nl_probe）应得到相同字节。
void jsonFrameVector() {
    const std::string json = R"({"jsonrpc":"2.0","id":1,"method":"nl/ping","params":{}})";
    CHECK(json.size() == 55);
    const auto frame = nl::proto::encodeJsonFrame(json);
    CHECK(frame.ok());
    const auto& bytes = frame.value();
    CHECK(bytes.size() == 59);
    CHECK(bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x00 && bytes[3] == 0x37);
    CHECK(nl::asText(std::span(bytes).subspan(4)) == json);
}

void jsonFrameFragmentation() {
    const auto first  = nl::proto::encodeJsonFrame(R"({"a":1})").value();
    const auto second = nl::proto::encodeJsonFrame(R"({"b":"中文"})").value();
    nl::Bytes  stream = first;
    stream.insert(stream.end(), second.begin(), second.end());

    // 逐字节推送：覆盖半包、头部被拆分、粘包
    nl::proto::JsonFrameDecoder decoder;
    std::vector<std::string>    frames;
    for (const auto byte : stream) {
        CHECK(decoder.push(std::span(&byte, 1), frames).ok());
    }
    CHECK(frames.size() == 2);
    CHECK(frames[0] == R"({"a":1})");
    CHECK(frames[1] == R"({"b":"中文"})");
    CHECK(decoder.buffered() == 0);

    // 一次性推送整个流
    nl::proto::JsonFrameDecoder whole;
    std::vector<std::string>    all;
    CHECK(whole.push(stream, all).ok());
    CHECK(all.size() == 2);
}

void jsonFrameRejectsBadInput() {
    CHECK(!nl::proto::encodeJsonFrame("").ok());

    nl::proto::JsonFrameDecoder zero;
    std::vector<std::string>    frames;
    const nl::Bytes             zeroLength{0, 0, 0, 0};
    const auto                  zeroResult = zero.push(zeroLength, frames);
    CHECK(!zeroResult.ok());
    CHECK(zeroResult.error().code == ErrorCode::protocol_error);
    CHECK(!zero.push(nl::asBytes("x"), frames).ok()); // 失败状态保持

    nl::proto::JsonFrameDecoder small(8);
    const nl::Bytes             tooLong{0, 0, 0, 9};
    const auto                  tooLongResult = small.push(tooLong, frames);
    CHECK(!tooLongResult.ok());
    CHECK(tooLongResult.error().code == ErrorCode::frame_too_large);

    nl::proto::JsonFrameDecoder utf8;
    const nl::Bytes             badUtf8{0, 0, 0, 1, 0xFF};
    CHECK(!utf8.push(badUtf8, frames).ok());

    // 失败前已完整到达的帧仍会交付
    nl::proto::JsonFrameDecoder partial;
    std::vector<std::string>    delivered;
    nl::Bytes                   mixed = nl::proto::encodeJsonFrame("{}").value();
    mixed.insert(mixed.end(), {0, 0, 0, 0});
    CHECK(!partial.push(mixed, delivered).ok());
    CHECK(delivered.size() == 1);
}

void muxFrames() {
    nl::proto::MuxFrame open;
    open.type    = nl::proto::MuxType::open;
    open.channel = 7;
    open.payload = nl::Bytes{'{', '}'};
    const auto encoded = nl::proto::encodeMuxFrame(open).value();
    CHECK(encoded.size() == 4 + 5 + 2);
    CHECK(nl::readU32BE(encoded) == 7);
    CHECK(encoded[4] == 1);

    nl::proto::MuxFrame ping;
    ping.type = nl::proto::MuxType::ping;
    nl::Bytes stream = encoded;
    const auto pingBytes = nl::proto::encodeMuxFrame(ping).value();
    stream.insert(stream.end(), pingBytes.begin(), pingBytes.end());

    nl::proto::MuxFrameDecoder        decoder;
    std::vector<nl::proto::MuxFrame> frames;
    for (const auto byte : stream) {
        CHECK(decoder.push(std::span(&byte, 1), frames).ok());
    }
    CHECK(frames.size() == 2);
    CHECK(frames[0] == open);
    CHECK(frames[1] == ping);

    // ping 只能在 0 号通道；window 载荷必须是 u32；未知类型拒绝
    nl::proto::MuxFrame badPing;
    badPing.type    = nl::proto::MuxType::ping;
    badPing.channel = 3;
    CHECK(!nl::proto::encodeMuxFrame(badPing).ok());

    nl::proto::MuxFrame badWindow;
    badWindow.type    = nl::proto::MuxType::window;
    badWindow.payload = nl::Bytes{1, 2};
    CHECK(!nl::proto::encodeMuxFrame(badWindow).ok());

    nl::proto::MuxFrameDecoder unknown;
    const nl::Bytes            unknownType{0, 0, 0, 5, 99, 0, 0, 0, 0};
    CHECK(!unknown.push(unknownType, frames).ok());

    nl::proto::MuxFrameDecoder tooShort;
    const nl::Bytes            shortBody{0, 0, 0, 4, 1, 0, 0, 0};
    CHECK(!tooShort.push(shortBody, frames).ok());
}

void rpcParse() {
    using namespace nl::proto;

    auto request = parseRpcMessage(R"({"jsonrpc":"2.0","id":"host:1","method":"game.exec","params":{"side":"server"}})");
    CHECK(request.ok());
    const auto* asRequest = std::get_if<RpcRequest>(&request.value());
    CHECK(asRequest != nullptr);
    CHECK(std::get<std::string>(asRequest->id) == "host:1");
    CHECK(asRequest->params["side"] == "server");

    auto defaultParams = parseRpcMessage(R"({"jsonrpc":"2.0","id":5,"method":"device.ping"})");
    CHECK(defaultParams.ok());
    CHECK(std::get<RpcRequest>(defaultParams.value()).params.is_object());

    auto notification = parseRpcMessage(R"({"jsonrpc":"2.0","method":"logs.event","params":{"seq":1}})");
    CHECK(notification.ok());
    CHECK(std::holds_alternative<RpcNotification>(notification.value()));

    auto response = parseRpcMessage(R"({"jsonrpc":"2.0","id":9223372036854775807,"result":{"ok":true}})");
    CHECK(response.ok());
    CHECK(std::get<std::int64_t>(std::get<RpcResponse>(response.value()).id) == 9223372036854775807LL);

    auto errorResponse = parseRpcMessage(
        R"({"jsonrpc":"2.0","id":2,"error":{"code":-32000,"message":"offline","data":{"code":"device_offline"}}})"
    );
    CHECK(errorResponse.ok());
    const auto& rpcError = std::get<RpcResponse>(errorResponse.value()).error;
    CHECK(rpcError.has_value());
    CHECK(fromRpcError(*rpcError).code == ErrorCode::device_offline);

    // 非法消息
    CHECK(!parseRpcMessage("not json").ok());
    CHECK(!parseRpcMessage("[]").ok());
    CHECK(!parseRpcMessage(R"({"id":1,"method":"x"})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":null,"method":"x"})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":1.5,"method":"x"})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":"","method":"x"})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":18446744073709551615,"method":"x"})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":1,"method":""})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":1})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":1,"result":1,"error":{"code":1,"message":"m"}})").ok());
    CHECK(!parseRpcMessage(R"({"jsonrpc":"2.0","id":1,"error":{"message":"m"}})").ok());
}

void rpcRoundTrip() {
    using namespace nl::proto;
    const RpcMessage request = RpcRequest{std::int64_t{3}, "files.put", {{"path", "a.py"}}};
    const auto       text    = serialize(request);
    auto             parsed  = parseRpcMessage(text);
    CHECK(parsed.ok());
    CHECK(std::get<RpcRequest>(parsed.value()).method == "files.put");

    auto error            = nl::makeError(ErrorCode::needs_user_action, "Unlock the phone", "Ask the user");
    const auto rpcError   = toRpcError(error);
    const auto roundTrip  = fromRpcError(rpcError);
    CHECK(roundTrip.code == ErrorCode::needs_user_action);
    CHECK(roundTrip.hint == "Ask the user");
    CHECK(roundTrip.needsUserAction);

    RpcResponse response;
    response.id    = std::string("r1");
    response.error = rpcError;
    auto reparsed  = parseRpcMessage(serialize(response));
    CHECK(reparsed.ok());
    CHECK(fromRpcError(*std::get<RpcResponse>(reparsed.value()).error).code == ErrorCode::needs_user_action);
}

} // namespace

int main() {
    jsonFrameVector();
    jsonFrameFragmentation();
    jsonFrameRejectsBadInput();
    muxFrames();
    rpcParse();
    rpcRoundTrip();
    return nl::test::finish("proto_tests");
}
