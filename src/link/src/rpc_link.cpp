#include "netherlink/link/rpc_link.hpp"

#include "netherlink/proto/mux_frame.hpp"

#include <utility>

namespace nl::link {

RpcLink openRpcLink(
    asio::io_context& io, std::unique_ptr<IByteStream> stream, std::shared_ptr<const RpcMethodTable> methods,
    std::function<void(const Error& reason)> onClosed, const MuxSessionOptions options, ChannelAcceptor onOpen
) {
    RpcLink link;
    link.mux = MuxSession::create(io, std::move(stream), options);
    link.rpc = RpcPeer::create(
        io,
        [weak = std::weak_ptr<MuxSession>(link.mux)](const std::string_view text) -> Result<void> {
            auto mux = weak.lock();
            if (!mux) {
                return makeError(ErrorCode::device_offline, "The link is closed");
            }
            return mux->sendText(proto::kControlChannel, text);
        },
        std::move(methods)
    );

    // mux 的回调持有 rpc；mux 关闭并回调 onClosed 后释放回调，引用环随之断开。
    MuxSessionHandlers handlers;
    handlers.onData = [rpc = link.rpc, weak = std::weak_ptr<MuxSession>(link.mux)](std::uint32_t, Bytes payload) {
        if (auto received = rpc->receive(asText(payload)); !received) {
            if (auto mux = weak.lock()) {
                mux->close(std::move(received).error());
            }
        }
    };
    handlers.onClosed = [rpc = link.rpc, onClosed = std::move(onClosed)](const Error& reason) {
        rpc->shutdown(reason);
        if (onClosed) {
            onClosed(reason);
        }
    };
    handlers.onOpen = std::move(onOpen);
    link.mux->start(std::move(handlers));
    return link;
}

bool constantTimeEquals(const std::string_view left, const std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t index = 0; index < left.size(); ++index) {
        difference |= static_cast<unsigned char>(left[index] ^ right[index]);
    }
    return difference == 0;
}

} // namespace nl::link
