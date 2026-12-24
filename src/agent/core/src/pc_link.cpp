#include "netherlink/agent/pc_link.hpp"

#include "netherlink/link/rpc_link.hpp"

#include "netherlink/link/route_auth.hpp"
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

    void testRoute(link::Endpoint endpoint, std::function<void(int)> done) override {
        auto transport = registry_.find(endpoint);
        if (!transport || !options_.verifyRoutes || endpoint.scheme != link::EndpointScheme::tcp) {
            done(-1);
            return;
        }
        transport.value()->asyncDial(endpoint,
            [weak = weak_from_this(), start = Clock::now(), done = std::move(done)]
            (Result<std::unique_ptr<link::IByteStream>> stream) {
                auto self = weak.lock();
                if (!self || !stream || self->state_ == State::stopped) {
                    done(-1);
                    return;
                }
                auto probe = link::openRpcLink(self->io_, std::move(stream).value(), nullptr, [](const Error&) {});
                self->verify(probe.rpc, [probe, start, done](Result<std::string> proof) {
                    probe.close(makeError(ErrorCode::device_offline, "Route test completed"));
                    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
                    done(!proof ? -1 : static_cast<int>(ms.count()));
                });
            });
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
        closeProbe();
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
            {"state", options_.verifyRoutes && state_ == State::backoff && lastError_ &&
                lastError_->code == ErrorCode::not_implemented
                ? "upgrade_required" : stateName(state_)},
            {"endpoint", options_.endpoints.empty() ? json(nullptr) : json(link::toUri(current()))},
            {"endpoints", std::move(endpoints)},
            {"discovered", discovered_},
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

    void beginRound() {
        roundSize_ = 0;
        authFailure_.reset();
    }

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
        // 对端通过认证前，不能执行游戏方法，也不能发起上传。
        auto gated = std::make_shared<link::RpcMethodTable>();
        link_ = link::openRpcLink(
            io_, std::move(stream), gated,
            [weak = weak_from_this(), generation = generation_, serial](const Error& reason) {
                auto self = weak.lock();
                if (self && generation == self->generation_ && serial == self->linkSerial_) {
                    self->onLinkClosed(reason);
                }
            },
            options_.mux, [weak = weak_from_this(), serial](auto mux, auto channel, const json& meta)
                -> std::optional<link::ChannelHandlers> {
                auto self = weak.lock();
                if (!self || self->linkSerial_ != serial || !self->online_ || !self->options_.acceptChannel)
                    return std::nullopt;
                return self->options_.acceptChannel(mux, channel, meta);
            }
        );
        if (!options_.verifyRoutes) {
            hello(gated, {});
            return;
        }
        verify(link_->rpc, [weak = weak_from_this(), serial, gated](Result<std::string> proof) {
            auto self = weak.lock();
            if (!self || self->linkSerial_ != serial || self->state_ != State::handshaking || !self->link_) return;
            if (!proof) {
                self->link_->close(proof.error());
            } else {
                self->hello(gated, proof.value());
            }
        });
    }

    void verify(const std::shared_ptr<link::RpcPeer>& rpc, std::function<void(Result<std::string>)> done) {
        auto nonce = link::routeNonce();
        const auto& id = options_.deviceId;
        rpc->call("link.challenge", json{{"id", id}, {"nonce", nonce}}, options_.helloTimeout,
            [nonce, id, key = options_.token, done = std::move(done)](Result<json> result) {
                if (!result) {
                    done(result.error());
                    return;
                }
                if (key.size() == 32 && result.value().is_object()) {
                    const auto& data = result.value();
                    if (data.contains("nonce") && data["nonce"].is_string() && data.contains("proof") && data["proof"].is_string()) {
                        auto salt = data["nonce"].get<std::string>();
                        if (salt.size() == 32 && link::constantTimeEquals(data["proof"].get<std::string>(),
                                link::routeProof(key, "pc", id, nonce, salt))) {
                            done(link::routeProof(key, "phone", id, nonce, salt));
                            return;
                        }
                    }
                }
                done(makeError(ErrorCode::protocol_error, "Invalid PC identity proof"));
            });
    }

    void hello(const std::shared_ptr<link::RpcMethodTable>& gated, const std::string& proof) {
        const auto serial = linkSerial_;
        json params{
            {"protocol", link::kLinkProtocolVersion},
            {options_.verifyRoutes ? "proof" : "token", options_.verifyRoutes ? proof : options_.token},
            {"device", {{"id", options_.deviceId}, {"name", options_.deviceName}}},
            {"agent_version", options_.agentVersion},
            {"endpoint", link::toUri(current())}, // PC 据此显示路线（USB / 局域网）
        };
        link_->rpc->call(
            std::string(link::kHelloMethod), std::move(params), options_.helloTimeout,
            [weak = weak_from_this(), generation = generation_, serial, gated](Result<json> result) {
                auto self = weak.lock();
                if (!self || generation != self->generation_ || serial != self->linkSerial_) {
                    return;
                }
                if (result && (!result.value().is_object() || !result.value().contains("pc") || !result.value()["pc"].is_object())) {
                    result = makeError(ErrorCode::protocol_error, "Invalid PC response");
                }
                if (result && self->methods_) *gated = *self->methods_;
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
                if (options_.verifyRoutes || (options_.endpoints.size() > 1 && isLoopbackHost(current().host))) {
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
        if (const auto issued = result.value().find("token"); !options_.verifyRoutes && issued != result.value().end() && issued->is_string()
            && !issued->get<std::string>().empty()) {
            options_.token = issued->get<std::string>();
            issuedToken_   = options_.token;
            // 即使签发凭据的旧电脑未上报地址，后续重连也必须验证身份。
            options_.verifyRoutes = options_.token.size() == 32;
        }
        discovered_ = json::array();
        if (options_.verifyRoutes && result.value().contains("routes") && result.value()["routes"].is_array()) {
            collectDiscovered(result.value()["routes"]);
        }
        backoff_ = options_.minBackoff;
        lastError_.reset();
        ++connects_;
        online_    = true;
        switching_ = false;
        scheduleProbe();
    }

    // 电脑可能同时上报 WSL、虚拟机等不可达地址。只展示候选，不改变拨号列表或触发凭据写回。
    void collectDiscovered(const json& advertised) {
        for (const auto& item : advertised) {
            if (discovered_.size() >= 12) break;
            if (!item.is_string()) continue;
            auto parsed = link::parseEndpoint(item.get<std::string>());
            if (!parsed || parsed.value().scheme != link::EndpointScheme::tcp ||
                parsed.value().port != current().port || !link::isRouteAddress(parsed.value().host)) continue;
            const auto uri = link::toUri(parsed.value());
            if (std::find(discovered_.begin(), discovered_.end(), uri) == discovered_.end())
                discovered_.push_back(uri);
        }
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

    // 自动模式轮询更高优先级的地址。探测只验证电脑，不发送 hello 或触发设备替换。
    void scheduleProbe() {
        if (!options_.automatic || options_.probeInterval.count() <= 0 || index_ == 0) return;
        probeTimer_.expires_after(options_.probeInterval);
        probeTimer_.async_wait([weak = weak_from_this(), serial = linkSerial_](const asio::error_code& error) {
            auto self = weak.lock();
            if (!error && self && self->state_ == State::online && serial == self->linkSerial_) self->probe();
        });
    }

    void probe() {
        if (Clock::now() < probeSuppressedUntil_) {
            scheduleProbe();
            return;
        }
        const auto candidate = probeIndex_++ % index_;
        const auto endpoint = options_.endpoints[candidate];
        if (!options_.verifyRoutes && !isLoopbackHost(endpoint.host)) {
            scheduleProbe();
            return;
        }
        auto transport = registry_.find(endpoint);
        if (!transport) {
            scheduleProbe();
            return;
        }
        transport.value()->asyncDial(endpoint,
            [weak = weak_from_this(), serial = linkSerial_, candidate](Result<std::unique_ptr<link::IByteStream>> stream) {
                auto self = weak.lock();
                if (!self || serial != self->linkSerial_ || self->state_ != State::online) return;
                if (!stream) {
                    self->scheduleProbe();
                    return;
                }
                if (!self->options_.verifyRoutes) {
                    stream.value()->close();
                    self->promote(candidate);
                    return;
                }
                self->probeLink_ = link::openRpcLink(self->io_, std::move(stream).value(), nullptr, [](const Error&) {});
                self->verify(self->probeLink_->rpc, [weak, serial, candidate](Result<std::string> proof) {
                    if (auto owner = weak.lock()) asio::post(owner->io_, [weak, serial, candidate, ok = proof.ok()] {
                        auto live = weak.lock();
                        if (!live || serial != live->linkSerial_ || live->state_ != State::online) return;
                        live->closeProbe();
                        if (ok) live->promote(candidate);
                        else live->scheduleProbe();
                    });
                });
            });
    }

    void closeProbe() {
        if (probeLink_) {
            auto probe = std::move(*probeLink_);
            probeLink_.reset();
            probe.close(makeError(ErrorCode::device_offline, "Route probe completed"));
        }
    }

    void promote(std::size_t candidate) {
        // 探测期间仍可能开始同步或执行测试，断开前再检查一次，并避开连续命令间的短暂停顿。
        const auto stats = link_->mux->stats();
        if (stats.activeChannels || stats.queuedBytes || link_->rpc->pending() ||
            Clock::now() - stats.lastActivity < options_.probeInterval) {
            scheduleProbe();
            return;
        }
        switching_ = true;
        preferred_ = candidate;
        link_->close(makeError(ErrorCode::device_offline, "Switching to a preferred route"));
    }

    void onLinkClosed(const Error& reason) {
        probeTimer_.cancel();
        closeProbe();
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
            index_ = switching_ ? preferred_ : 0;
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
        if (switching_) {
            // 改走 USB 没成功（例如别的电脑的 adb reverse）：回到局域网，一段时间内不再试
            switching_            = false;
            probeSuppressedUntil_ = Clock::now() + std::chrono::seconds(60);
        }
        // 可能碰到别的电脑的 USB 转发。先尝试所有地址，保留明确的认证错误，不让超时覆盖它。
        if (options_.verifyRoutes && (reason.code == ErrorCode::device_not_paired ||
            (reason.code == ErrorCode::not_implemented && !authFailure_))) {
            authFailure_ = reason;
        }
        ++roundSize_;
        lastError_ = reason;
        if (roundSize_ < options_.endpoints.size()) {
            index_ = (index_ + 1) % options_.endpoints.size();
            dial();
            return;
        }
        index_ = 0;
        if (authFailure_) {
            if (authFailure_->code == ErrorCode::device_not_paired) {
                lastError_ = authFailure_;
                state_ = State::rejected;
                return;
            }
            reason = makeError(ErrorCode::not_implemented, "PC does not support link.challenge", "Upgrade nlk on the PC");
        }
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
    std::optional<link::RpcLink>               probeLink_;
    std::size_t                                probeIndex_ = 0;
    std::size_t                                preferred_ = 0;
    bool                                       switching_ = false;
    std::optional<link::RpcLink>               link_;
    State                                      state_      = State::idle;
    std::uint64_t                              generation_ = 0;
    std::uint64_t                              linkSerial_ = 0;
    std::chrono::milliseconds                  backoff_{};
    std::uint64_t                              attempts_ = 0;
    std::uint64_t                              connects_ = 0;
    std::optional<Error>                       authFailure_;
    std::optional<Error>                       lastError_;
    json                                       discovered_ = json::array();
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
