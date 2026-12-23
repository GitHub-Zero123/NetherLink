#include "netherlink/link/rpc_peer.hpp"

#include <asio.hpp>

#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace nl::link {

namespace {

using json = nlohmann::json;

class RpcPeerImpl final : public RpcPeer, public std::enable_shared_from_this<RpcPeerImpl> {
public:
    RpcPeerImpl(asio::io_context& io, Sender sender, std::shared_ptr<const RpcMethodTable> methods)
        : io_(io), sender_(std::move(sender)), methods_(std::move(methods)) {}

    Result<void> receive(const std::string_view text) override {
        if (shutdown_) {
            return {};
        }
        auto parsed = proto::parseRpcMessage(text);
        if (!parsed) {
            return std::move(parsed).error();
        }
        auto& message = parsed.value();
        if (auto* request = std::get_if<proto::RpcRequest>(&message)) {
            dispatch(std::move(*request));
        } else if (auto* response = std::get_if<proto::RpcResponse>(&message)) {
            const auto* id = std::get_if<std::int64_t>(&response->id);
            if (id == nullptr) {
                return makeError(ErrorCode::protocol_error, "Response id was not issued by this peer");
            }
            if (response->error) {
                finish(*id, proto::fromRpcError(*response->error));
            } else {
                finish(*id, response->result.value_or(json(nullptr)));
            }
        } else if (auto* note = std::get_if<proto::RpcNotification>(&message)) {
            if (notifyHandler_) {
                notifyHandler_(*note);
            }
        }
        return {};
    }

    void call(std::string method, json params, const std::chrono::milliseconds timeout, RpcReply reply) override {
        if (shutdown_) {
            reply(*shutdown_);
            return;
        }
        const std::int64_t id    = nextId_++;
        auto               timer = std::make_shared<asio::steady_timer>(io_, timeout);
        pending_.emplace(id, Pending{std::move(reply), timer});
        if (auto sent = sender_(proto::serialize(proto::RpcRequest{id, std::move(method), std::move(params)})); !sent) {
            finish(id, std::move(sent).error());
            return;
        }
        timer->async_wait([weak = weak_from_this(), id, timeout](const asio::error_code& error) {
            if (error) {
                return;
            }
            if (auto self = weak.lock()) {
                auto timedOut = makeError(
                    ErrorCode::timeout,
                    "No answer within " + std::to_string(timeout.count()) + " ms",
                    "The request may still be running on the other side"
                );
                self->finish(id, std::move(timedOut));
            }
        });
    }

    Result<void> notify(std::string method, json params) override {
        if (shutdown_) {
            return *shutdown_;
        }
        return sender_(proto::serialize(proto::RpcNotification{std::move(method), std::move(params)}));
    }

    void setNotificationHandler(RpcNotifyHandler handler) override { notifyHandler_ = std::move(handler); }

    void shutdown(const Error& reason) override {
        if (shutdown_) {
            return;
        }
        shutdown_ = reason;
        std::vector<std::int64_t> ids;
        ids.reserve(pending_.size());
        for (const auto& [id, entry] : pending_) {
            ids.push_back(id);
        }
        for (const auto id : ids) {
            finish(id, reason);
        }
        notifyHandler_ = {};
    }

    [[nodiscard]] std::size_t pending() const noexcept override { return pending_.size() + handling_; }

private:
    struct Pending {
        RpcReply                            reply;
        std::shared_ptr<asio::steady_timer> timer;
    };

    void dispatch(proto::RpcRequest request) {
        const auto found = methods_ ? methods_->find(request.method) : RpcMethodTable::const_iterator{};
        if (!methods_ || found == methods_->end()) {
            respond(
                request.id,
                request.method,
                makeError(ErrorCode::not_implemented, "Unknown method '" + request.method + "'")
            );
            return;
        }
        // reply 只生效一次，peer 关闭后调用无效果
        ++handling_;
        auto answered = std::make_shared<bool>(false);
        RpcReply reply =
            [weak = weak_from_this(), id = request.id, method = request.method, answered](Result<json> outcome) {
                if (*answered) {
                    return;
                }
                *answered = true;
                if (auto self = weak.lock(); self && !self->shutdown_) {
                    --self->handling_;
                    self->respond(id, method, std::move(outcome));
                }
            };
        try {
            found->second(request.params, reply);
        } catch (const std::exception& error) {
            reply(makeError(ErrorCode::internal_error, std::string("Handler failed: ") + error.what()));
        }
    }

    void respond(const proto::RpcId& id, const std::string& method, Result<json> outcome) {
        proto::RpcResponse response{id, std::nullopt, std::nullopt};
        if (outcome) {
            response.result = std::move(outcome).value();
        } else {
            response.error = proto::toRpcError(outcome.error());
        }
        const auto text = proto::serialize(response);
        if (auto sent = sender_(text); !sent && sent.error().code == ErrorCode::frame_too_large) {
            // 回复超过单帧上限、发不出去：改回一个小的错误，让对方立即失败，而不是一直等到超时
            response.result.reset();
            response.error = proto::toRpcError(makeError(
                ErrorCode::frame_too_large,
                "The reply to '" + method + "' is " + std::to_string(text.size())
                    + " bytes, more than one link frame can carry",
                "Request less data at a time"
            ));
            (void)sender_(proto::serialize(response));
        }
    }

    void finish(const std::int64_t id, Result<json> outcome) {
        const auto found = pending_.find(id);
        if (found == pending_.end()) {
            return; // 已超时或已结束
        }
        auto entry = std::move(found->second);
        pending_.erase(found);
        entry.timer->cancel();
        entry.reply(std::move(outcome));
    }

    asio::io_context&                          io_;
    Sender                                     sender_;
    std::shared_ptr<const RpcMethodTable>      methods_;
    RpcNotifyHandler                           notifyHandler_;
    std::unordered_map<std::int64_t, Pending> pending_;
    std::size_t                                handling_ = 0;
    std::int64_t                               nextId_ = 1;
    std::optional<Error>                       shutdown_;
};

} // namespace

std::shared_ptr<RpcPeer> RpcPeer::create(
    asio::io_context& io, Sender sender, std::shared_ptr<const RpcMethodTable> methods
) {
    return std::make_shared<RpcPeerImpl>(io, std::move(sender), std::move(methods));
}

} // namespace nl::link
