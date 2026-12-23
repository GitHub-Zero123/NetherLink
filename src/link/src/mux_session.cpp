#include "netherlink/link/mux_session.hpp"

#include "netherlink/proto/mux_frame.hpp"

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <deque>
#include <map>
#include <utility>

namespace nl::link {

namespace {

using Clock = std::chrono::steady_clock;

Bytes encodeTimestamp(const Clock::time_point when) {
    const auto ticks = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(when.time_since_epoch()).count()
    );
    Bytes out;
    appendU32BE(out, static_cast<std::uint32_t>(ticks >> 32U));
    appendU32BE(out, static_cast<std::uint32_t>(ticks & 0xFFFF'FFFFU));
    return out;
}

std::optional<Clock::time_point> decodeTimestamp(const Bytes& payload) {
    if (payload.size() != 8) {
        return std::nullopt;
    }
    const std::span<const std::uint8_t> bytes(payload);
    const auto ticks = (static_cast<std::uint64_t>(readU32BE(bytes.first(4))) << 32U) | readU32BE(bytes.subspan(4));
    return Clock::time_point(std::chrono::microseconds(static_cast<std::int64_t>(ticks)));
}

Bytes closePayload(const ErrorCode code, const std::string_view message) {
    const auto text = nlohmann::json{{"code", std::string(toString(code))}, {"message", message}}.dump();
    return Bytes(text.begin(), text.end());
}

class MuxSessionImpl final : public MuxSession, public std::enable_shared_from_this<MuxSessionImpl> {
public:
    MuxSessionImpl(asio::io_context& io, std::unique_ptr<IByteStream> stream, const MuxSessionOptions options)
        : io_(io), stream_(std::move(stream)), heartbeat_(io), options_(options) {}

    void start(MuxSessionHandlers handlers) override {
        handlers_    = std::move(handlers);
        lastInbound_ = Clock::now();
        doRead();
        scheduleHeartbeat();
    }

    Result<void> send(const std::uint32_t channel, const std::span<const std::uint8_t> payload) override {
        if (closed_) {
            return makeError(ErrorCode::device_offline, "The link is closed");
        }
        if (channel != proto::kControlChannel) {
            const auto found = channels_.find(channel);
            if (found == channels_.end() || found->second.localClosed) {
                return makeError(ErrorCode::protocol_error, "Channel " + std::to_string(channel) + " is not open");
            }
            if (payload.size() > found->second.credit) {
                return makeError(ErrorCode::protocol_error, "Channel " + std::to_string(channel) + " has no credit for this frame");
            }
            found->second.credit -= payload.size();
        }
        return enqueue({proto::MuxType::data, channel, Bytes(payload.begin(), payload.end())});
    }

    Result<std::uint32_t> openChannel(const nlohmann::json& meta, ChannelHandlers handlers) override {
        if (closed_) {
            return makeError(ErrorCode::device_offline, "The link is closed");
        }
        const auto channel = nextChannel_;
        nextChannel_ += 2;
        const auto text = meta.dump();
        if (auto sent = enqueue({proto::MuxType::open, channel, Bytes(text.begin(), text.end())}); !sent) {
            return std::move(sent).error();
        }
        channels_[channel] = Channel{std::move(handlers)};
        return channel;
    }

    [[nodiscard]] std::size_t credit(const std::uint32_t channel) const override {
        const auto found = channels_.find(channel);
        return found == channels_.end() || found->second.localClosed || closed_ ? 0 : found->second.credit;
    }

    void closeChannel(const std::uint32_t channel, const nlohmann::json& info) override {
        const auto found = channels_.find(channel);
        if (found == channels_.end() || found->second.localClosed) {
            return;
        }
        found->second.localClosed = true;
        const auto text = info.dump();
        (void)enqueue({proto::MuxType::close, channel, Bytes(text.begin(), text.end())});
        if (found->second.peerClosed) {
            channels_.erase(found);
        }
    }

    void close(Error reason) override {
        if (closed_) {
            return;
        }
        closed_ = true;
        heartbeat_.cancel();
        stream_->close(); // 未完成的写仍引用 writes_ 中的缓冲：保留到对象析构，不在这里清空
        asio::post(io_, [self = shared_from_this(), reason = std::move(reason)] {
            // 尚未被对方关闭的数据通道：以断开原因结束
            auto channels = std::move(self->channels_);
            self->channels_.clear();
            const nlohmann::json info{{"code", std::string(toString(reason.code))}, {"message", reason.message}};
            for (auto& [id, channel] : channels) {
                if (!channel.peerClosed && channel.handlers.onClosed) {
                    channel.handlers.onClosed(info);
                }
            }
            auto handlers = std::move(self->handlers_);
            self->handlers_ = {};
            if (handlers.onClosed) {
                handlers.onClosed(reason);
            }
        });
    }

    [[nodiscard]] bool            closed() const noexcept override { return closed_; }
    [[nodiscard]] TransportInfo   info() const override { return stream_->info(); }
    [[nodiscard]] MuxSessionStats stats() const override {
        auto snapshot = stats_;
        snapshot.activeChannels = channels_.size();
        snapshot.queuedBytes = queuedBytes_;
        return snapshot;
    }

private:
    Result<void> enqueue(const proto::MuxFrame& frame) {
        if (closed_) {
            return makeError(ErrorCode::device_offline, "The link is closed");
        }
        auto encoded = proto::encodeMuxFrame(frame);
        if (!encoded) {
            return std::move(encoded).error();
        }
        auto bytes = std::move(encoded).value();
        if (queuedBytes_ + bytes.size() > options_.maxQueuedBytes) {
            auto error = makeError(ErrorCode::device_offline, "The peer is not reading; the send queue is full");
            close(error);
            return error;
        }
        queuedBytes_ += bytes.size();
        writes_.push_back(std::move(bytes));
        ++stats_.framesOut;
        if (frame.type != proto::MuxType::ping && frame.type != proto::MuxType::pong) stats_.lastActivity = Clock::now();
        if (writes_.size() == 1) {
            doWrite();
        }
        return {};
    }

    void doWrite() {
        const auto& front = writes_.front();
        stream_->asyncWrite(
            std::as_bytes(std::span<const std::uint8_t>(front)),
            [self = shared_from_this()](const std::error_code& error, const std::size_t written) {
                if (self->closed_) {
                    return;
                }
                if (error) {
                    self->close(lost("write failed: " + error.message()));
                    return;
                }
                self->stats_.bytesOut += written;
                self->queuedBytes_ -= self->writes_.front().size();
                self->writes_.pop_front();
                if (!self->writes_.empty()) {
                    self->doWrite();
                }
            }
        );
    }

    void doRead() {
        stream_->asyncReadSome(
            std::as_writable_bytes(std::span<std::uint8_t>(buffer_)),
            [self = shared_from_this()](const std::error_code& error, const std::size_t read) {
                if (self->closed_) {
                    return;
                }
                if (error) {
                    self->close(lost(
                        error == asio::error::eof ? std::string("the peer closed the connection")
                                                  : "read failed: " + error.message()
                    ));
                    return;
                }
                self->stats_.bytesIn += read;
                self->lastInbound_ = Clock::now();
                std::vector<proto::MuxFrame> frames;
                auto pushed = self->decoder_.push(std::span<const std::uint8_t>(self->buffer_.data(), read), frames);
                for (auto& frame : frames) {
                    if (self->closed_) {
                        return;
                    }
                    self->onFrame(std::move(frame));
                }
                if (!pushed) {
                    self->close(std::move(pushed).error());
                    return;
                }
                if (!self->closed_) {
                    self->doRead();
                }
            }
        );
    }

    void onFrame(proto::MuxFrame frame) {
        ++stats_.framesIn;
        if (frame.type != proto::MuxType::ping && frame.type != proto::MuxType::pong) stats_.lastActivity = Clock::now();
        switch (frame.type) {
            case proto::MuxType::ping:
                (void)enqueue({proto::MuxType::pong, proto::kControlChannel, std::move(frame.payload)});
                return;
            case proto::MuxType::pong:
                if (const auto sent = decodeTimestamp(frame.payload)) {
                    stats_.rtt = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *sent);
                }
                return;
            case proto::MuxType::data:
                if (frame.channel == proto::kControlChannel) {
                    if (handlers_.onData) {
                        handlers_.onData(frame.channel, std::move(frame.payload));
                    }
                    return;
                }
                onChannelData(frame.channel, std::move(frame.payload));
                return;
            case proto::MuxType::open:
                onChannelOpen(frame.channel, frame.payload);
                return;
            case proto::MuxType::close:
                if (frame.channel == proto::kControlChannel) {
                    close(lost("the peer closed the control channel"));
                    return;
                }
                onChannelClose(frame.channel, frame.payload);
                return;
            case proto::MuxType::window:
                onChannelWindow(frame.channel, frame.payload);
                return;
        }
    }

    void onChannelOpen(const std::uint32_t channel, const Bytes& payload) {
        if (channel == proto::kControlChannel || channels_.contains(channel)) {
            (void)enqueue({proto::MuxType::close, channel, closePayload(ErrorCode::protocol_error, "channel id is already in use")});
            return;
        }
        const auto meta = nlohmann::json::parse(asText(payload), nullptr, false);
        std::optional<ChannelHandlers> accepted;
        if (meta.is_object() && handlers_.onOpen) {
            accepted = handlers_.onOpen(weak_from_this(), channel, meta);
        }
        if (!accepted) {
            (void)enqueue({proto::MuxType::close, channel, closePayload(ErrorCode::not_implemented, "channel kind is not supported")});
            return;
        }
        // 对方随后关闭时，我们的 CLOSE 回复让它释放通道；这里也登记，直到双方都关闭
        auto writable = accepted->onWritable;
        channels_[channel] = Channel{std::move(*accepted)};
        // 本端初始就有信用：需要回传数据的通道（例如下载）立即开始发送
        if (writable) {
            writable();
        }
    }

    void onChannelData(const std::uint32_t channel, Bytes payload) {
        const auto found = channels_.find(channel);
        if (found == channels_.end() || found->second.peerClosed) {
            return; // 已经关闭的通道上迟到的数据：丢弃
        }
        const auto size    = static_cast<std::uint32_t>(payload.size());
        auto       handler = found->second.handlers.onData; // 回调里可能关闭通道，先取出
        if (handler) {
            handler(std::move(payload));
        }
        if (const auto still = channels_.find(channel); still != channels_.end() && !still->second.localClosed && size > 0) {
            Bytes credit;
            appendU32BE(credit, size);
            (void)enqueue({proto::MuxType::window, channel, std::move(credit)});
        }
    }

    void onChannelWindow(const std::uint32_t channel, const Bytes& payload) {
        const auto found = channels_.find(channel);
        if (found == channels_.end() || payload.size() != 4) {
            return;
        }
        found->second.credit += readU32BE(payload);
        if (!found->second.localClosed && found->second.handlers.onWritable) {
            auto handler = found->second.handlers.onWritable;
            handler();
        }
    }

    void onChannelClose(const std::uint32_t channel, const Bytes& payload) {
        const auto found = channels_.find(channel);
        if (found == channels_.end() || found->second.peerClosed) {
            return;
        }
        found->second.peerClosed = true;
        auto info    = payload.empty() ? nlohmann::json::object() : nlohmann::json::parse(asText(payload), nullptr, false);
        auto handler = found->second.handlers.onClosed;
        if (found->second.localClosed) {
            channels_.erase(found);
        }
        if (handler) {
            handler(info.is_discarded() ? nlohmann::json::object() : info);
        }
    }

    void scheduleHeartbeat() {
        heartbeat_.expires_after(options_.heartbeatInterval);
        heartbeat_.async_wait([weak = weak_from_this()](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self || self->closed_) {
                return;
            }
            const auto idle = Clock::now() - self->lastInbound_;
            if (idle >= self->options_.idleTimeout) {
                auto timedOut      = makeError(
                    ErrorCode::timeout,
                    "No traffic from the peer for "
                        + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(idle).count()) + " s"
                );
                timedOut.retryable = true;
                self->close(std::move(timedOut));
                return;
            }
            (void)self->enqueue({proto::MuxType::ping, proto::kControlChannel, encodeTimestamp(Clock::now())});
            self->scheduleHeartbeat();
        });
    }

    static Error lost(std::string message) {
        auto error      = makeError(ErrorCode::device_offline, "Link lost: " + std::move(message));
        error.retryable = true;
        return error;
    }

    struct Channel {
        ChannelHandlers handlers;
        std::size_t     credit      = proto::kDefaultChannelWindow;
        bool            localClosed = false;
        bool            peerClosed  = false;
    };

    asio::io_context&               io_;
    std::unique_ptr<IByteStream>    stream_;
    asio::steady_timer              heartbeat_;
    MuxSessionOptions               options_;
    MuxSessionHandlers              handlers_;
    proto::MuxFrameDecoder          decoder_;
    std::array<std::uint8_t, 65536> buffer_{};
    std::deque<Bytes>               writes_;
    std::size_t                     queuedBytes_ = 0;
    Clock::time_point               lastInbound_{};
    MuxSessionStats                 stats_;
    bool                            closed_ = false;
    std::map<std::uint32_t, Channel> channels_;
    std::uint32_t                   nextChannel_ = options_.firstChannelId;
};

} // namespace

std::shared_ptr<MuxSession> MuxSession::create(
    asio::io_context& io, std::unique_ptr<IByteStream> stream, const MuxSessionOptions options
) {
    return std::make_shared<MuxSessionImpl>(io, std::move(stream), options);
}

} // namespace nl::link
