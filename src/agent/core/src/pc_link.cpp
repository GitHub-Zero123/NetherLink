#include "netherlink/agent/pc_link.hpp"

#include "netherlink/link/rpc_link.hpp"

#include <asio.hpp>

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>

namespace nl::agent {

bool isLoopbackHost(const std::string_view host) noexcept {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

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
        : io_(io), registry_(registry), options_(std::move(options)), methods_(std::move(methods)),
          timer_(io), probeTimer_(io), pairingTimer_(io) {}

    void start() override {
        if (state_ != State::idle && state_ != State::stopped) {
            return;
        }
        backoff_ = options_.minBackoff;
        index_   = 0;
        if (options_.endpoints.empty()) {
            lastError_ = makeError(ErrorCode::invalid_argument, "No PC endpoint to connect to");
            state_     = State::rejected;
            return;
        }
        if (options_.pairingTimeout.count() > 0) {
            pairingTimer_.expires_after(options_.pairingTimeout);
            pairingTimer_.async_wait([weak = weak_from_this()](const asio::error_code& error) {
                auto self = weak.lock();
                if (error || !self || self->options_.pairingTimeout.count() == 0 ||
                    self->state_ == State::rejected || self->state_ == State::stopped) {
                    return;
                }
                self->stop(); // 使在途的拨号、握手和退避回调失效
                self->state_ = State::timedOut;
                if (!self->lastError_) {
                    self->lastError_ = makeError(ErrorCode::timeout, "PC pairing timed out");
                }
            });
        }
        beginRound();
        dial();
    }

    void retryIfWaiting() override {
        if (state_ == State::backoff) {
            timer_.cancel();
            backoff_ = options_.minBackoff;
            dial();
        }
    }

    void stop() override {
        ++generation_; // 让所有在途回调失效
        state_ = State::stopped;
        timer_.cancel();
        probeTimer_.cancel();
        pairingTimer_.cancel();
        if (online_ && options_.onOffline) {
            options_.onOffline();
        }
        online_ = switching_ = false;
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
        json endpoints = json::array();
        for (const auto& endpoint : options_.endpoints) {
            endpoints.push_back(link::toUri(endpoint));
        }
        json value{
            {"state", stateName(state_)},
            {"endpoint", options_.endpoints.empty() ? json(nullptr) : json(link::toUri(current()))},
            {"endpoints", std::move(endpoints)},
            {"route", options_.endpoints.empty() ? json(nullptr) : json(routeOf(current()))},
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
    enum class State { idle, connecting, handshaking, online, backoff, rejected, timedOut, stopped };

    static std::string_view stateName(const State state) noexcept {
        switch (state) {
            case State::idle: return "idle";
            case State::connecting: return "connecting";
            case State::handshaking: return "handshaking";
            case State::online: return "online";
            case State::backoff: return "backoff";
            case State::rejected: return "rejected";
            case State::timedOut: return "timed_out";
            case State::stopped: return "stopped";
        }
        return "idle";
    }

    static std::string routeOf(const link::Endpoint& endpoint) {
        return isLoopbackHost(endpoint.host) ? "usb" : "lan";
    }

    const link::Endpoint& current() const { return options_.endpoints[index_ % options_.endpoints.size()]; }

    void beginRound() { roundSize_ = 0; }

    void dial() {
        const auto& endpoint = current();
        auto transport = registry_.find(endpoint);
        if (!transport) {
            // 本构建没有这种传输：这个端点重试也没有意义
            nextEndpoint(transport.error());
            return;
        }
        state_ = State::connecting;
        ++attempts_;
        transport.value()->asyncDial(
            endpoint,
            [weak = weak_from_this(), generation = generation_](Result<std::unique_ptr<link::IByteStream>> stream) {
                auto self = weak.lock();
                if (!self || generation != self->generation_) {
                    return;
                }
                if (!stream) {
                    self->nextEndpoint(std::move(stream).error());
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
            {"endpoint", link::toUri(current())}, // PC 据此显示路线（USB / 局域网）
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
                ++generation_;
                if (link_) {
                    auto previous = std::move(*link_);
                    link_.reset();
                    previous.close(error);
                }
                // 回环端点可能是别的电脑的 adb reverse：只跳过它，换下一个端点；只有一个端点时照旧停止
                if (options_.endpoints.size() > 1 && isLoopbackHost(current().host)) {
                    nextEndpoint(std::move(error));
                    return;
                }
                lastError_ = error;
                pairingTimer_.cancel();
                state_     = State::rejected;
                return;
            }
            if (link_) {
                link_->close(error); // onLinkClosed 负责退避重连
            }
            return;
        }
        if (options_.pairingTimeout.count() > 0) {
            pairingTimer_.cancel();
            options_.pairingTimeout = std::chrono::milliseconds::zero();
            keepPairedRoutes();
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
        online_    = true;
        switching_ = false;
        scheduleUsbProbe();
    }

    // 二维码中的备选地址只在配对时尝试，不把长期凭据轮流发送给所有网卡。
    // 走 USB 时保留手机预选的首个 LAN 地址；走 LAN 时只保留握手成功的地址和 USB。
    void keepPairedRoutes() {
        const auto active = current();
        const bool usb    = isLoopbackHost(active.host);
        std::vector<link::Endpoint> routes;
        if (const auto* loopback = usbEndpoint()) {
            routes.push_back(usb ? active : *loopback);
        }
        index_ = usb ? 0 : routes.size();
        if (!usb) {
            routes.push_back(active);
        } else {
            for (const auto& endpoint : options_.endpoints) {
                if (!isLoopbackHost(endpoint.host)) {
                    routes.push_back(endpoint);
                    break;
                }
            }
        }
        options_.endpoints = std::move(routes);
    }

    // ---- 插上线后改走 USB ----------------------------------------------------------

    const link::Endpoint* usbEndpoint() const {
        for (const auto& endpoint : options_.endpoints) {
            if (isLoopbackHost(endpoint.host)) {
                return &endpoint;
            }
        }
        return nullptr;
    }

    void scheduleUsbProbe() {
        if (options_.usbProbeInterval.count() <= 0 || isLoopbackHost(current().host) || !usbEndpoint()) {
            return;
        }
        probeTimer_.expires_after(options_.usbProbeInterval);
        probeTimer_.async_wait([weak = weak_from_this(), generation = generation_, serial = linkSerial_](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self || generation != self->generation_ || serial != self->linkSerial_) {
                return;
            }
            self->probeUsb();
        });
    }

    void probeUsb() {
        if (state_ != State::online || Clock::now() < probeSuppressedUntil_) {
            scheduleUsbProbe();
            return;
        }
        const auto* endpoint = usbEndpoint();
        if (!endpoint) {
            return;
        }
        auto transport = registry_.find(*endpoint);
        if (!transport) {
            return;
        }
        transport.value()->asyncDial(
            *endpoint,
            [weak = weak_from_this(), generation = generation_, serial = linkSerial_](Result<std::unique_ptr<link::IByteStream>> stream) {
                auto self = weak.lock();
                if (!self || generation != self->generation_ || serial != self->linkSerial_ || self->state_ != State::online) {
                    if (stream) {
                        stream.value()->close();
                    }
                    return;
                }
                if (!stream) {
                    self->scheduleUsbProbe(); // 线没插或电脑没开 USB 路线
                    return;
                }
                stream.value()->close();
                // 回环端点有人监听：断开局域网连接，下一轮从回环端点开始（PC 端看到同一设备的新连接会替换旧的）
                self->switching_ = true;
                if (self->link_) {
                    self->link_->close(makeError(ErrorCode::device_offline, "Switching to the USB route"));
                }
            }
        );
    }

    void onLinkClosed(const Error& reason) {
        probeTimer_.cancel();
        link_.reset();
        if (state_ == State::stopped || state_ == State::rejected) {
            return;
        }
        if (online_) {
            if (options_.onOffline) {
                options_.onOffline();
            }
            // 在线后断开：下一轮从头开始（优先 USB）；改走 USB 时立即重连，否则先退避一下
            online_ = false;
            index_  = 0;
            beginRound();
            if (switching_) {
                lastError_ = reason;
                dial();
                return;
            }
            retryLater(reason);
            return;
        }
        nextEndpoint(reason); // 握手阶段断开：换下一个端点
    }

    // 当前端点不通（或回环端点拒绝）：换下一个；整轮都试过才退避。
    void nextEndpoint(Error reason) {
        if (switching_ && isLoopbackHost(current().host)) {
            // 改走 USB 没成功（例如别的电脑的 adb reverse）：回到局域网，一段时间内不再试
            switching_            = false;
            probeSuppressedUntil_ = Clock::now() + std::chrono::seconds(60);
        }
        ++roundSize_;
        lastError_ = reason;
        if (roundSize_ < options_.endpoints.size()) {
            ++index_;
            dial();
            return;
        }
        index_ = 0;
        beginRound();
        retryLater(std::move(reason));
    }

    void retryLater(Error reason) {
        lastError_ = std::move(reason);
        state_     = State::backoff;
        timer_.expires_after(backoff_);
        backoff_ = std::min(backoff_ * 2, options_.maxBackoff);
        timer_.async_wait([weak = weak_from_this(), generation = generation_](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self || generation != self->generation_ || self->state_ != State::backoff) {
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
    asio::steady_timer                         probeTimer_;
    asio::steady_timer                         pairingTimer_;
    Clock::time_point                          probeSuppressedUntil_{};
    bool                                       switching_ = false;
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
    std::size_t                                index_         = 0;
    std::size_t                                roundSize_     = 0;
    bool                                       online_        = false;
};

} // namespace

std::shared_ptr<PcLink> PcLink::create(
    asio::io_context& io, link::TransportRegistry& registry, PcLinkOptions options,
    std::shared_ptr<const link::RpcMethodTable> methods
) {
    return std::make_shared<PcLinkImpl>(io, registry, std::move(options), std::move(methods));
}

} // namespace nl::agent
