#include "netherlink/host/device_hub.hpp"

#include "netherlink/common/bytes.hpp"
#include "netherlink/link/rpc_link.hpp"

#include "netherlink/link/route_auth.hpp"
#include <asio.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <random>
#include <utility>
#include <vector>

namespace nl::host {

namespace {

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds kRejectLinger{500}; // 回复拒绝原因后再关闭，让错误响应先送达
constexpr std::size_t               kMaxDeviceIdLength = 128;

bool isValidDeviceId(const std::string& id) {
    return !id.empty() && id.size() <= kMaxDeviceIdLength && std::all_of(id.begin(), id.end(), [](const char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

std::string stringField(const json& object, const char* key) {
    if (!object.is_object()) {
        return {};
    }
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
}

std::string randomToken() {
    std::random_device                     device;
    std::uniform_int_distribution<unsigned> byte(0, 255);
    Bytes                                   bytes(16);
    for (auto& value : bytes) {
        value = static_cast<std::uint8_t>(byte(device));
    }
    return toHex(bytes);
}

struct Connection {
    explicit Connection(asio::io_context& io) : timer(io) {}

    std::uint64_t      serial = 0;
    link::RpcLink      link;
    asio::steady_timer timer; // 握手超时；拒绝后的延迟关闭
    std::string        expectedProof;
    std::string        challengeDevice;
    bool               authenticated = false;
    bool               rejected      = false;
    std::string        id;
    std::string        name;
    std::string        agentVersion;
    std::string        route; // usb | tcp；旧版 agent 不报告时为空
    Clock::time_point  since{};
};

// 设备在 link.hello 里报告它拨的端点：回环地址是 adb reverse 转来的 USB 路线。
// 不能看连接的来源地址：模拟器经 10.0.2.2 连进来时来源也是 127.0.0.1。
std::string routeOf(const std::string& endpointUri) {
    if (endpointUri.empty()) {
        return {};
    }
    const auto endpoint = link::parseEndpoint(endpointUri);
    if (!endpoint) {
        return {};
    }
    const auto& host = endpoint.value().host;
    return host == "127.0.0.1" || host == "localhost" || host == "::1" ? "usb" : "tcp";
}

class DeviceHubImpl final : public DeviceHub, public std::enable_shared_from_this<DeviceHubImpl> {
public:
    DeviceHubImpl(asio::io_context& io, link::TransportRegistry& registry, DeviceHubOptions options)
        : io_(io), registry_(registry), options_(std::move(options)), pairingTimer_(io) {}

    ~DeviceHubImpl() override {
        if (transport_ != nullptr) {
            transport_->stopListening();
        }
    }

    Result<link::Endpoint> start() override {
        if (transport_ != nullptr) {
            return makeError(ErrorCode::invalid_argument, "The device hub is already listening");
        }
        auto transport = registry_.find(options_.listen);
        if (!transport) {
            return std::move(transport).error();
        }
        auto listened = transport.value()->listen(
            options_.listen,
            [weak = weak_from_this()](Result<std::unique_ptr<link::IByteStream>> stream) {
                if (auto self = weak.lock(); self && stream) {
                    self->onAccepted(std::move(stream).value());
                }
            }
        );
        if (!listened) {
            return std::move(listened).error();
        }
        transport_ = transport.value();
        endpoint_  = listened.value();
        return endpoint_;
    }

    void stop() override {
        if (transport_ != nullptr) {
            transport_->stopListening();
            transport_ = nullptr;
        }
        auto connections = std::move(connections_);
        connections_.clear();
        online_.clear();
        for (auto& [serial, connection] : connections) {
            connection->timer.cancel();
            connection->link.close(makeError(ErrorCode::device_offline, "The PC stopped listening for devices"));
        }
    }

    void request(
        const std::string_view device, std::string method, json params, const std::chrono::milliseconds timeout,
        link::RpcReply reply
    ) override {
        auto target = resolve(device);
        if (!target) {
            reply(std::move(target).error());
            return;
        }
        target.value()->link.rpc->call(std::move(method), std::move(params), timeout, std::move(reply));
    }

    Result<std::shared_ptr<link::MuxSession>> mux(const std::string_view device) const override {
        auto target = resolve(device);
        if (!target) {
            return std::move(target).error();
        }
        return target.value()->link.mux;
    }

    void setOnDeviceOnline(std::function<void(const json&)> handler) override { onOnline_ = std::move(handler); }

    void setOnDeviceOffline(std::function<void(const std::string&)> handler) override { onOffline_ = std::move(handler); }

    void setOnDeviceNotification(
        std::function<void(const std::string&, const std::string&, const json&)> handler
    ) override {
        onNotification_ = std::move(handler);
    }

    Result<void> openPairing(PairingOffer offer) override {
        if (offer.code.empty() && offer.oneTimeToken.empty()) {
            return makeError(ErrorCode::invalid_argument, "A pairing code or one-time token is required");
        }
        if (offer.maxAttempts <= 0 || offer.duration.count() <= 0) {
            return makeError(ErrorCode::invalid_argument, "Pairing needs a positive duration and attempt limit");
        }
        if (pairing_) {
            finishPairing("cancelled");
        }
        pairing_.emplace(Pairing{std::move(offer), Clock::now(), 0});
        pairingTimer_.expires_after(pairing_->offer.duration);
        pairingTimer_.async_wait([weak = weak_from_this()](const asio::error_code& error) {
            if (auto self = weak.lock(); self && !error && self->pairing_) {
                self->finishPairing("expired");
            }
        });
        return {};
    }

    void closePairing() override {
        if (pairing_) {
            finishPairing("cancelled");
        }
    }

    void setOnPaired(std::function<void(const json&, const std::string&)> handler) override { onPaired_ = std::move(handler); }

    void setOnPairingClosed(std::function<void(const std::string&)> handler) override { onPairingClosed_ = std::move(handler); }

    [[nodiscard]] json devices() const override {
        json list = json::array();
        for (const auto& [id, serial] : online_) {
            if (const auto found = connections_.find(serial); found != connections_.end()) {
                list.push_back(describe(*found->second));
            }
        }
        return list;
    }

    [[nodiscard]] json status() const override {
        return {
            {"listening", transport_ != nullptr},
            {"endpoint", transport_ != nullptr ? json(link::toUri(endpoint_)) : json(nullptr)},
            {"devices", devices()},
            {"accepted_connections", accepted_},
            {"rejected_connections", rejected_},
            {"pairing", pairingStatus()},
        };
    }

private:
    struct Pairing {
        PairingOffer      offer;
        Clock::time_point openedAt;
        int               failures = 0;
    };

    json pairingStatus() const {
        if (!pairing_) {
            return json{{"open", false}};
        }
        const auto left = pairing_->offer.duration - (Clock::now() - pairing_->openedAt);
        return {
            {"open", true},
            {"expires_in_ms", std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(left).count())},
            {"failures", pairing_->failures},
            {"max_attempts", pairing_->offer.maxAttempts},
        };
    }

    void finishPairing(const std::string& reason) {
        pairing_.reset();
        pairingTimer_.cancel();
        if (onPairingClosed_) {
            onPairingClosed_(reason);
        }
    }

    bool isTrusted(const std::string& token) const {
        if (token.empty()) {
            return false;
        }
        if (!options_.token.empty() && link::constantTimeEquals(token, options_.token)) {
            return true;
        }
        return std::any_of(options_.trustedTokens.begin(), options_.trustedTokens.end(),
                           [&token](const std::string& trusted) { return link::constantTimeEquals(token, trusted); });
    }

    static bool looksLikePairingCode(const std::string& token) {
        return token.size() == 6
            && std::all_of(token.begin(), token.end(), [](const char c) { return c >= '0' && c <= '9'; });
    }

    bool matchesPairing(const std::string& token) const {
        if (!pairing_ || token.empty()) {
            return false;
        }
        const auto& offer = pairing_->offer;
        return (!offer.code.empty() && link::constantTimeEquals(token, offer.code))
            || (!offer.oneTimeToken.empty() && link::constantTimeEquals(token, offer.oneTimeToken));
    }

    static json describe(const Connection& connection) {
        const auto stats = connection.link.mux->stats();
        return {
            {"id", connection.id},
            {"name", connection.name},
            {"agent_version", connection.agentVersion},
            {"remote", connection.link.mux->info().remoteAddress},
            {"route", connection.route.empty() ? json(nullptr) : json(connection.route)},
            {"connected_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - connection.since).count()},
            {"rtt_ms", stats.rtt ? json(stats.rtt->count()) : json(nullptr)},
        };
    }

    Result<std::shared_ptr<Connection>> resolve(const std::string_view device) const {
        if (online_.empty()) {
            return makeError(
                ErrorCode::device_offline, "No device is connected",
                "Open NetherLink on the phone and connect it to this PC"
            );
        }
        std::vector<std::shared_ptr<Connection>> matches;
        for (const auto& [id, serial] : online_) {
            const auto& connection = connections_.at(serial);
            if (device.empty() || connection->id == device) {
                matches.push_back(connection);
            }
        }
        if (!device.empty() && matches.empty()) {
            for (const auto& [id, serial] : online_) {
                if (const auto& connection = connections_.at(serial); connection->name == device) {
                    matches.push_back(connection);
                }
            }
        }
        if (matches.empty()) {
            return makeError(ErrorCode::device_offline, "Device '" + std::string(device) + "' is not connected");
        }
        if (matches.size() > 1) {
            return makeError(
                ErrorCode::invalid_argument, std::to_string(matches.size()) + " devices match; choose one by id",
                "Pass -d <device id>"
            );
        }
        return matches.front();
    }

    void onAccepted(std::unique_ptr<link::IByteStream> stream) {
        ++accepted_;
        auto connection    = std::make_shared<Connection>(io_);
        connection->serial = ++serial_;
        const auto serial  = connection->serial;

        auto methods = std::make_shared<link::RpcMethodTable>();
        (*methods)[std::string(link::kHelloMethod)] = [weak = weak_from_this(), serial](const json& params, const link::RpcReply& reply) {
            if (auto self = weak.lock()) {
                self->onHello(serial, params, reply);
            }
        };
        (*methods)["link.challenge"] = [weak = weak_from_this(), serial](const json& params, const link::RpcReply& reply) {
            if (auto self = weak.lock()) self->challenge(serial, params, reply);
        };
        connection->link = link::openRpcLink(
            io_, std::move(stream), std::move(methods),
            [weak = weak_from_this(), serial](const Error&) {
                if (auto self = weak.lock()) {
                    self->onClosed(serial);
                }
            },
            [this] {
                auto options           = options_.mux;
                options.firstChannelId = 2; // PC 打开的通道用偶数，设备用奇数
                return options;
            }()
        );
        connection->timer.expires_after(options_.helloTimeout);
        connection->timer.async_wait([weak = weak_from_this(), serial](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self) {
                return;
            }
            if (const auto found = self->connections_.find(serial); found != self->connections_.end()
                && !found->second->authenticated) {
                ++self->rejected_;
                found->second->link.close(makeError(ErrorCode::protocol_error, "The device did not say hello in time"));
            }
        });
        connections_.emplace(serial, std::move(connection));
    }

    // 每条连接只发一次挑战。只探测路线的手机在这里关闭，不会挤掉正在工作的连接。
    void challenge(std::uint64_t serial, const json& params, const link::RpcReply& reply) {
        auto found = connections_.find(serial);
        if (found == connections_.end()) return;
        auto& c = *found->second;
        auto id = stringField(params, "id");
        auto nonce = stringField(params, "nonce");
        auto key = options_.pairedKeys.find(id);
        if (c.authenticated || c.rejected || !c.expectedProof.empty() || !isValidDeviceId(id)
            || nonce.size() != 32 || key == options_.pairedKeys.end() || key->second.size() != 32) {
            reply(makeError(ErrorCode::device_not_paired, "Unknown paired route"));
            return;
        }
        const auto salt = link::routeNonce();
        c.challengeDevice = id;
        c.expectedProof = link::routeProof(key->second, "phone", id, nonce, salt);
        reply(json{{"nonce", salt}, {"proof", link::routeProof(key->second, "pc", id, nonce, salt)}});
    }

    void onHello(const std::uint64_t serial, const json& params, const link::RpcReply& reply) {
        const auto found = connections_.find(serial);
        if (found == connections_.end()) {
            return;
        }
        auto& connection = *found->second;
        if (connection.authenticated) {
            reply(makeError(ErrorCode::protocol_error, "link.hello was already completed on this connection"));
            return;
        }
        if (connection.rejected) {
            return;
        }
        const auto protocol = params.find("protocol");
        if (protocol == params.end() || !protocol->is_number_integer()
            || protocol->get<std::int64_t>() != link::kLinkProtocolVersion) {
            reject(connection, reply, makeError(
                ErrorCode::protocol_error,
                "Link protocol " + (protocol == params.end() ? std::string("<missing>") : protocol->dump())
                    + " is not supported (PC speaks " + std::to_string(link::kLinkProtocolVersion) + ")",
                "Update NetherLink on the phone and the PC to the same version"
            ));
            return;
        }
        const auto device = params.contains("device") ? params.at("device") : json::object();
        auto       id     = stringField(device, "id");
        if (!isValidDeviceId(id)) {
            reject(connection, reply, makeError(ErrorCode::invalid_argument, "device.id is missing or malformed"));
            return;
        }
        // 认证：已配对设备的长期凭据（或开发用的固定令牌）；配对窗口内也接受配对码或一次性令牌，并发放长期凭据
        const auto  token = stringField(params, "token");
        std::string issued;
        const auto key = options_.pairedKeys.find(id);
        if (!connection.expectedProof.empty()) {
            if (connection.challengeDevice != id ||
                !link::constantTimeEquals(connection.expectedProof, stringField(params, "proof"))) {
                reject(connection, reply, makeError(ErrorCode::device_not_paired, "Route verification failed"));
                return;
            }
        } else if (!isTrusted(token) && !(key != options_.pairedKeys.end() && !token.empty()
                                         && link::constantTimeEquals(token, key->second))) {
            if (!matchesPairing(token)) {
                std::string message = "The link token was not accepted";
                // 只有看起来是配对码（6 位数字）的才算一次输错：手机上残留的旧长期凭据会在后台不停重连，
                // 不能让它把配对窗口的尝试次数耗光（一次性令牌是 16 位十六进制，猜不中，也不必计数）
                if (pairing_ && looksLikePairingCode(token)) {
                    ++pairing_->failures;
                    message = "The pairing code is not correct";
                    if (pairing_->failures >= pairing_->offer.maxAttempts) {
                        finishPairing("too_many_attempts");
                        message = "Too many wrong pairing codes; the pairing window is closed";
                    }
                }
                reject(connection, reply, makeError(ErrorCode::device_not_paired, message, "Start pairing on the PC again"));
                return;
            }
            issued = randomToken();
            options_.pairedKeys[id] = issued;
        }

        connection.authenticated = true;
        connection.timer.cancel();
        connection.id           = std::move(id);
        connection.name         = stringField(device, "name");
        if (connection.name.empty()) {
            connection.name = connection.id;
        }
        connection.agentVersion = stringField(params, "agent_version");
        connection.route        = routeOf(stringField(params, "endpoint"));
        connection.since        = Clock::now();

        if (const auto previous = online_.find(connection.id); previous != online_.end() && previous->second != serial) {
            if (const auto old = connections_.find(previous->second); old != connections_.end()) {
                old->second->link.close(makeError(
                    ErrorCode::device_offline, "The device reconnected", "The request may or may not have run"
                ));
            }
        }
        online_[connection.id] = serial;
        connection.link.rpc->setNotificationHandler([weak = weak_from_this(), serial](const proto::RpcNotification& note) {
            auto self = weak.lock();
            if (!self || !self->onNotification_) {
                return;
            }
            if (const auto found = self->connections_.find(serial); found != self->connections_.end()
                && found->second->authenticated) {
                self->onNotification_(found->second->id, note.method, note.params);
            }
        });
        json result{
            {"protocol", link::kLinkProtocolVersion},
            {"pc", {{"id", options_.pcId}, {"name", options_.pcName}}},
        };
        if (options_.routeHosts) {
            auto& routes = result["routes"] = json::array();
            for (const auto& host : options_.routeHosts()) {
                if (link::isRouteAddress(host)) {
                    routes.push_back(link::toUri({link::EndpointScheme::tcp, host, endpoint_.port, {}}));
                }
            }
        }
        if (!issued.empty()) {
            result["token"] = issued; // 设备保存它，之后用它重连
        }
        reply(result);
        if (!issued.empty()) {
            if (onPaired_) {
                onPaired_(describe(connection), issued);
            }
            finishPairing("paired");
        }
        if (onOnline_) {
            onOnline_(describe(connection));
        }
    }

    void reject(Connection& connection, const link::RpcReply& reply, Error error) {
        ++rejected_;
        connection.rejected = true;
        reply(error);
        connection.timer.expires_after(kRejectLinger);
        connection.timer.async_wait([weak = weak_from_this(), serial = connection.serial, error](const asio::error_code& waitError) {
            auto self = weak.lock();
            if (waitError || !self) {
                return;
            }
            if (const auto found = self->connections_.find(serial); found != self->connections_.end()) {
                found->second->link.close(error);
            }
        });
    }

    void onClosed(const std::uint64_t serial) {
        const auto found = connections_.find(serial);
        if (found == connections_.end()) {
            return;
        }
        const auto connection = found->second;
        connections_.erase(found);
        connection->timer.cancel();
        if (connection->authenticated) {
            if (const auto online = online_.find(connection->id); online != online_.end() && online->second == serial) {
                online_.erase(online);
                if (onOffline_) {
                    onOffline_(connection->id);
                }
            }
        }
    }

    asio::io_context&                                  io_;
    link::TransportRegistry&                           registry_;
    DeviceHubOptions                                   options_;
    link::ITransport*                                  transport_ = nullptr;
    link::Endpoint                                     endpoint_;
    std::map<std::uint64_t, std::shared_ptr<Connection>> connections_;
    std::map<std::string, std::uint64_t>               online_;
    std::function<void(const json&)>                   onOnline_;
    std::function<void(const std::string&)>            onOffline_;
    std::function<void(const std::string&, const std::string&, const json&)> onNotification_;
    std::function<void(const json&, const std::string&)> onPaired_;
    std::function<void(const std::string&)>            onPairingClosed_;
    std::optional<Pairing>                             pairing_;
    asio::steady_timer                                 pairingTimer_;
    std::uint64_t                                      serial_   = 0;
    std::uint64_t                                      accepted_ = 0;
    std::uint64_t                                      rejected_ = 0;
};

} // namespace

std::shared_ptr<DeviceHub> DeviceHub::create(
    asio::io_context& io, link::TransportRegistry& registry, DeviceHubOptions options
) {
    return std::make_shared<DeviceHubImpl>(io, registry, std::move(options));
}

} // namespace nl::host
