#include "netherlink/agent/pc_link.hpp"

#include "netherlink/link/rpc_link.hpp"

#include <asio.hpp>

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>

namespace nl::agent {

namespace {

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;

json errorJson(const Error& error) {
    json object{{"code", std::string(toString(error.code))}, {"message", error.message}};
    if (!error.hint.empty()) {
        object["hint"] = error.hint;
    }
    return object;
}

class PcLinkImpl final : public PcLink, public std::enable_shared_from_this<PcLinkImpl> {
public:
    PcLinkImpl(
        asio::io_context& io, link::TransportRegistry& registry, PcLinkOptions options,
        std::shared_ptr<const link::RpcMethodTable> methods
    )
        : io_(io), registry_(registry), options_(std::move(options)), methods_(std::move(methods)), timer_(io) {}

    void start() override {
        if (state_ != State::idle && state_ != State::stopped) {
            return;
        }
        backoff_ = options_.minBackoff;
        dial();
    }

    void stop() override {
        ++generation_; // 让所有在途回调失效
        state_ = State::stopped;
        timer_.cancel();
        if (link_) {
            auto previous = std::move(*link_);
            link_.reset();
            previous.close(makeError(ErrorCode::device_offline, "The agent closed the link"));
        }
    }

    std::optional<std::string> takeIssuedToken() override {
        auto token = std::move(issuedToken_);
        issuedToken_.reset();
        return token;
    }

    Result<void> notify(std::string method, json params) override {
        if (state_ != State::online || !link_) {
            return makeError(ErrorCode::device_offline, "The PC link is not online");
        }
        return link_->rpc->notify(std::move(method), std::move(params));
    }

    [[nodiscard]] json status() const override {
        json value{
            {"state", stateName(state_)},
            {"endpoint", link::toUri(options_.endpoint)},
            {"device_id", options_.deviceId},
            {"attempts", attempts_},
            {"connects", connects_},
        };
        value["last_error"] = lastError_ ? errorJson(*lastError_) : json(nullptr);
        value["pc"]         = pc_;
        if (state_ == State::online && link_) {
            const auto info  = link_->mux->info();
            const auto stats = link_->mux->stats();
            value["connected_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since_).count();
            value["transport"]    = {{"kind", info.kind}, {"local", info.localAddress}, {"remote", info.remoteAddress}};
            value["rtt_ms"]       = stats.rtt ? json(stats.rtt->count()) : json(nullptr);
        }
        return value;
    }

private:
    enum class State { idle, connecting, handshaking, online, backoff, rejected, stopped };

    static std::string_view stateName(const State state) noexcept {
        switch (state) {
            case State::idle: return "idle";
            case State::connecting: return "connecting";
            case State::handshaking: return "handshaking";
            case State::online: return "online";
            case State::backoff: return "backoff";
            case State::rejected: return "rejected";
            case State::stopped: return "stopped";
        }
        return "idle";
    }

    void dial() {
        auto transport = registry_.find(options_.endpoint);
        if (!transport) {
            lastError_ = transport.error();
            state_     = State::rejected; // 本构建没有这种传输：重试也没有意义
            return;
        }
        state_ = State::connecting;
        ++attempts_;
        transport.value()->asyncDial(
            options_.endpoint,
            [weak = weak_from_this(), generation = generation_](Result<std::unique_ptr<link::IByteStream>> stream) {
                auto self = weak.lock();
                if (!self || generation != self->generation_) {
                    return;
                }
                if (!stream) {
                    self->retryLater(std::move(stream).error());
                    return;
                }
                self->handshake(std::move(stream).value());
            }
        );
    }

    void handshake(std::unique_ptr<link::IByteStream> stream) {
        state_            = State::handshaking;
        const auto serial = ++linkSerial_;
        link_             = link::openRpcLink(
            io_, std::move(stream), methods_,
            [weak = weak_from_this(), generation = generation_, serial](const Error& reason) {
                auto self = weak.lock();
                if (self && generation == self->generation_ && serial == self->linkSerial_) {
                    self->onLinkClosed(reason);
                }
            },
            options_.mux, options_.acceptChannel
        );
        json params{
            {"protocol", link::kLinkProtocolVersion},
            {"token", options_.token},
            {"device", {{"id", options_.deviceId}, {"name", options_.deviceName}}},
            {"agent_version", options_.agentVersion},
        };
        link_->rpc->call(
            std::string(link::kHelloMethod), std::move(params), options_.helloTimeout,
            [weak = weak_from_this(), generation = generation_, serial](Result<json> result) {
                auto self = weak.lock();
                if (!self || generation != self->generation_ || serial != self->linkSerial_) {
                    return;
                }
                self->onHello(std::move(result));
            }
        );
    }

    void onHello(Result<json> result) {
        if (!result) {
            auto error = std::move(result).error();
            if (error.code == ErrorCode::device_not_paired || error.code == ErrorCode::protocol_error) {
                lastError_ = error;
                state_     = State::rejected;
                ++generation_;
                if (link_) {
                    auto previous = std::move(*link_);
                    link_.reset();
                    previous.close(error);
                }
                return;
            }
            if (link_) {
                link_->close(error); // onLinkClosed 负责退避重连
            }
            return;
        }
        state_   = State::online;
        since_   = Clock::now();
        pc_      = result.value().value("pc", json::object());
        // 配对成功：PC 发放了长期凭据，之后都用它重连（配对码只在 PC 的配对窗口内有效）
        if (const auto issued = result.value().find("token"); issued != result.value().end() && issued->is_string()
            && !issued->get<std::string>().empty()) {
            options_.token = issued->get<std::string>();
            issuedToken_   = options_.token;
        }
        backoff_ = options_.minBackoff;
        lastError_.reset();
        ++connects_;
    }

    void onLinkClosed(const Error& reason) {
        link_.reset();
        if (state_ == State::stopped || state_ == State::rejected) {
            return;
        }
        retryLater(reason);
    }

    void retryLater(Error reason) {
        lastError_ = std::move(reason);
        state_     = State::backoff;
        timer_.expires_after(backoff_);
        backoff_ = std::min(backoff_ * 2, options_.maxBackoff);
        timer_.async_wait([weak = weak_from_this(), generation = generation_](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self || generation != self->generation_) {
                return;
            }
            self->dial();
        });
    }

    asio::io_context&                          io_;
    link::TransportRegistry&                   registry_;
    PcLinkOptions                              options_;
    std::shared_ptr<const link::RpcMethodTable> methods_;
    asio::steady_timer                         timer_;
    std::optional<link::RpcLink>               link_;
    State                                      state_      = State::idle;
    std::uint64_t                              generation_ = 0;
    std::uint64_t                              linkSerial_ = 0;
    std::chrono::milliseconds                  backoff_{};
    std::uint64_t                              attempts_ = 0;
    std::uint64_t                              connects_ = 0;
    std::optional<Error>                       lastError_;
    json                                       pc_ = nullptr;
    std::optional<std::string>                 issuedToken_;
    Clock::time_point                          since_{};
};

} // namespace

std::shared_ptr<PcLink> PcLink::create(
    asio::io_context& io, link::TransportRegistry& registry, PcLinkOptions options,
    std::shared_ptr<const link::RpcMethodTable> methods
) {
    return std::make_shared<PcLinkImpl>(io, registry, std::move(options), std::move(methods));
}

} // namespace nl::agent
