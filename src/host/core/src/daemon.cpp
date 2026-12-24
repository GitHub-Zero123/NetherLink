#include "netherlink/host/daemon.hpp"

#include "netherlink/host/adb.hpp"
#include "netherlink/host/control.hpp"
#include "netherlink/host/device_hub.hpp"
#include "netherlink/host/local_machine.hpp"
#include "netherlink/host/log_filter.hpp"
#include "netherlink/common/bytes.hpp"
#include "netherlink/link/transport_registry.hpp"

#include <asio.hpp>
#include <zstd.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <deque>
#include <fstream>
#include <iomanip>
#include <list>
#include <map>
#include <regex>
#include <sstream>
#include <utility>

namespace nl::host {

namespace {

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr auto           kStatusTimeout         = std::chrono::seconds(10);
constexpr auto           kLogPollInterval       = std::chrono::milliseconds(300);
constexpr auto           kLogPollTimeout        = std::chrono::seconds(10);
constexpr auto           kPairedConfirmFallback = std::chrono::milliseconds(1500);
constexpr std::size_t    kMaxPairingHistory     = 8;
constexpr std::int64_t   kMaxWaitMs             = 24LL * 3600 * 1000;

std::string pathText(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

fs::path pathFromUtf8(const std::string& text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

std::int64_t unixMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// URI 查询参数的百分号编码（电脑名可能是中文）
std::string percentEncode(const std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string           encoded;
    for (const unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += static_cast<char>(c);
        } else {
            encoded += '%';
            encoded += kHex[c >> 4];
            encoded += kHex[c & 15];
        }
    }
    return encoded;
}

json readJsonFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return nullptr;
    }
    std::stringstream text;
    text << in.rdbuf();
    return json::parse(text.str(), nullptr, false);
}

bool writeJsonFile(const fs::path& path, const json& value) {
    std::error_code ignored;
    fs::create_directories(path.parent_path(), ignored);
    const auto temp = fs::path(path).concat(".tmp");
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out << value.dump(2, ' ', false, json::error_handler_t::replace);
    }
    std::error_code error;
    fs::rename(temp, path, error);
    return !error;
}

std::chrono::milliseconds timeoutParam(const json& params, const std::int64_t fallback) {
    const auto found = params.find("timeout_ms");
    if (found == params.end() || !found->is_number_integer()) {
        return std::chrono::milliseconds(fallback);
    }
    return std::chrono::milliseconds(std::clamp<std::int64_t>(found->get<std::int64_t>(), 1, kMaxWaitMs));
}

bool livePhase(const std::string& phase) {
    return phase == "launching" || phase == "loading" || phase == "in_world" || phase == "reattaching";
}

// device.upload：把本机文件经数据通道一次发给设备（Mod 同步，design.md §10）。
// 记录流：一串记录 [u32 BE 头长度][头 JSON {type,name,path,size,hash}][内容]；codec 为 zstd 时整条记录流
// 压成一个 zstd 帧（流式压缩，不必先读完全部文件）。按设备归还的信用发送，发完后关闭本端，
// 等设备处理完回 CLOSE {ok, completed, bytes} 或 {ok:false, code, message}。
class Uploader : public std::enable_shared_from_this<Uploader> {
public:
    struct File {
        fs::path      local;
        json          header;
        std::uint64_t size = 0;
    };

    Uploader(asio::io_context& io, std::shared_ptr<link::MuxSession> mux, std::vector<File> files, std::string codec, ControlRespond respond)
        : mux_(std::move(mux)), files_(std::move(files)), codec_(std::move(codec)), respond_(std::move(respond)), timer_(io) {}

    ~Uploader() {
        if (cctx_ != nullptr) {
            ZSTD_freeCCtx(cctx_);
        }
    }

    void start(json meta, const std::chrono::milliseconds timeout) {
        started_ = Clock::now();
        if (codec_ == "zstd") {
            cctx_ = ZSTD_createCCtx();
            if (cctx_ == nullptr || ZSTD_isError(ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, kZstdLevel))) {
                finish(controlFail(makeError(ErrorCode::internal_error, "Cannot create the zstd compressor")));
                return;
            }
        }
        meta["codec"] = codec_;
        link::ChannelHandlers handlers;
        handlers.onWritable = [weak = weak_from_this()] {
            if (auto self = weak.lock()) {
                self->pump();
            }
        };
        handlers.onClosed = [self = shared_from_this()](const json& info) { self->onPeerClosed(info); };
        auto opened = mux_->openChannel(meta, std::move(handlers));
        if (!opened) {
            finish(controlFail(std::move(opened).error()));
            return;
        }
        channel_ = opened.value();
        timer_.expires_after(timeout);
        timer_.async_wait([weak = weak_from_this()](const asio::error_code& error) {
            auto self = weak.lock();
            if (!error && self && !self->done_) {
                auto timedOut      = makeError(ErrorCode::timeout, "The upload did not finish in time");
                timedOut.retryable = true;
                self->abort(std::move(timedOut));
            }
        });
        pump();
    }

private:
    static constexpr std::size_t kFrameBytes = 64U * 1024U;  // 每个 DATA 帧
    static constexpr std::size_t kReadBytes  = 256U * 1024U; // 每次从文件读多少交给压缩
    static constexpr int         kZstdLevel  = 3;            // 默认级别：速度与压缩率的平衡点，已压缩的 ogg/png 会被原样存入
    static_assert(kZstdLevel <= 3, "Review the trimmed zstd strategies in third_party/zstd before raising the level");

    void pump() {
        while (!done_ && !sentAll_) {
            if (sentPos_ < pending_.size()) {
                const auto credit = mux_->credit(channel_);
                if (credit == 0) {
                    return; // 等设备归还信用（onWritable）
                }
                const auto take = std::min({credit, kFrameBytes, pending_.size() - sentPos_});
                if (auto sent = mux_->send(channel_, std::span<const std::uint8_t>(pending_.data() + sentPos_, take)); !sent) {
                    abort(std::move(sent).error());
                    return;
                }
                sentPos_ += take;
                wireBytes_ += take;
                continue;
            }
            pending_.clear();
            sentPos_ = 0;
            if (streamEnded_) {
                sentAll_ = true;
                mux_->closeChannel(channel_); // 数据发完：等设备回结果
                return;
            }
            if (!produce()) {
                return;
            }
        }
    }

    // 产生下一段记录流，压缩（或原样）放进 pending_；全部文件读完后结束 zstd 帧
    bool produce() {
        raw_.clear();
        if (!inFile_) {
            if (index_ == files_.size()) {
                return encode(true);
            }
            const auto& file   = files_[index_];
            const auto  header = file.header.dump();
            appendU32BE(raw_, static_cast<std::uint32_t>(header.size()));
            raw_.insert(raw_.end(), header.begin(), header.end());
            in_.close();
            in_.clear();
            in_.open(file.local, std::ios::binary);
            if (!in_) {
                abort(makeError(ErrorCode::invalid_argument, "Cannot read " + pathText(file.local)));
                return false;
            }
            remaining_ = file.size;
            inFile_    = true;
        }
        const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(kReadBytes, remaining_));
        if (take > 0) {
            const auto offset = raw_.size();
            raw_.resize(offset + take);
            in_.read(reinterpret_cast<char*>(raw_.data() + offset), static_cast<std::streamsize>(take));
            if (static_cast<std::size_t>(in_.gcount()) != take) {
                abort(makeError(ErrorCode::invalid_argument, pathText(files_[index_].local) + " changed while syncing",
                                "Run nlk sync again once the files are saved"));
                return false;
            }
            remaining_ -= take;
            rawBytes_ += take;
        }
        if (remaining_ == 0) {
            inFile_ = false;
            ++index_;
        }
        return encode(false);
    }

    bool encode(const bool last) {
        if (cctx_ == nullptr) {
            pending_.swap(raw_);
            streamEnded_ = last;
            return true;
        }
        ZSTD_inBuffer input{raw_.data(), raw_.size(), 0};
        const auto    mode = last ? ZSTD_e_end : ZSTD_e_continue;
        std::size_t   left = 0;
        do {
            const auto offset = pending_.size();
            pending_.resize(offset + ZSTD_CStreamOutSize());
            ZSTD_outBuffer output{pending_.data() + offset, ZSTD_CStreamOutSize(), 0};
            left = ZSTD_compressStream2(cctx_, &output, &input, mode);
            pending_.resize(offset + output.pos);
            if (ZSTD_isError(left)) {
                abort(makeError(ErrorCode::internal_error, std::string("zstd compression failed: ") + ZSTD_getErrorName(left)));
                return false;
            }
        } while (last ? left != 0 : input.pos < input.size);
        streamEnded_ = last;
        return true;
    }

    void onPeerClosed(const json& info) {
        if (!sentAll_) {
            mux_->closeChannel(channel_, {{"code", "cancelled"}}); // 设备提前结束：释放本端
        }
        if (info.value("ok", false)) {
            finish(controlOk({{"completed", info.value("completed", 0)}, {"bytes", info.value("bytes", 0)}, {"codec", codec_},
                              {"wire_bytes", wireBytes_},
                              {"ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_).count()}}));
            return;
        }
        const auto code = errorCodeFromString(info.value("code", "")).value_or(ErrorCode::protocol_error);
        finish(controlFail(makeError(code, info.value("message", std::string("The phone rejected the upload")), info.value("hint", ""))));
    }

    void abort(Error error) {
        if (done_) {
            return;
        }
        mux_->closeChannel(channel_, {{"code", std::string(toString(error.code))}, {"message", error.message}});
        finish(controlFail(std::move(error)));
    }

    void finish(ControlResponse response) {
        if (done_) {
            return;
        }
        done_ = true;
        timer_.cancel();
        in_.close();
        respond_(std::move(response));
    }

    std::shared_ptr<link::MuxSession> mux_;
    std::vector<File>                 files_;
    std::string                       codec_;
    ControlRespond                    respond_;
    asio::steady_timer                timer_;
    ZSTD_CCtx*                        cctx_ = nullptr;
    Clock::time_point                 started_{};
    std::uint32_t                     channel_   = 0;
    std::size_t                       index_     = 0;
    bool                              inFile_    = false;
    std::uint64_t                     remaining_ = 0;
    std::uint64_t                     rawBytes_  = 0;
    std::uint64_t                     wireBytes_ = 0;
    std::ifstream                     in_;
    Bytes                             raw_;
    Bytes                             pending_; // 待发送（已压缩）的数据
    std::size_t                       sentPos_     = 0;
    bool                              streamEnded_ = false;
    bool                              sentAll_     = false;
    bool                              done_        = false;
};

// device.fetch：从设备取回一个文件（截图等，在设备的 nl/outbox 里），写到本机 out。
// 数据先写 <out>.part，设备发完回 CLOSE {ok, size, hash}，大小与指纹都对上才改名为 out。
class Fetcher : public std::enable_shared_from_this<Fetcher> {
public:
    Fetcher(asio::io_context& io, std::shared_ptr<link::MuxSession> mux, fs::path out, ControlRespond respond)
        : mux_(std::move(mux)), out_(std::move(out)), respond_(std::move(respond)), timer_(io) {}

    void start(const std::string& name, const std::chrono::milliseconds timeout) {
        started_ = Clock::now();
        part_    = out_;
        part_ += ".part";
        std::error_code error;
        fs::create_directories(out_.parent_path(), error);
        file_.open(part_, std::ios::binary | std::ios::trunc);
        if (!file_) {
            finish(controlFail(makeError(ErrorCode::invalid_argument, "Cannot write " + pathText(part_))));
            return;
        }
        link::ChannelHandlers handlers;
        handlers.onData = [weak = weak_from_this()](Bytes payload) {
            if (auto self = weak.lock()) {
                self->onData(payload);
            }
        };
        handlers.onClosed = [self = shared_from_this()](const json& info) { self->onPeerClosed(info); };
        auto opened = mux_->openChannel({{"kind", "file.fetch"}, {"name", name}}, std::move(handlers));
        if (!opened) {
            finish(controlFail(std::move(opened).error()));
            return;
        }
        channel_ = opened.value();
        timer_.expires_after(timeout);
        timer_.async_wait([weak = weak_from_this()](const asio::error_code& error) {
            auto self = weak.lock();
            if (!error && self && !self->done_) {
                self->mux_->closeChannel(self->channel_, {{"code", "timeout"}});
                auto timedOut      = makeError(ErrorCode::timeout, "The file did not arrive in time");
                timedOut.retryable = true;
                self->finish(controlFail(std::move(timedOut)));
            }
        });
    }

private:
    void onData(const Bytes& payload) {
        if (done_) {
            return;
        }
        file_.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        hasher_.update(payload);
        bytes_ += payload.size();
        if (!file_) {
            mux_->closeChannel(channel_, {{"code", "internal_error"}});
            finish(controlFail(makeError(ErrorCode::internal_error, "Cannot write " + pathText(part_))));
        }
    }

    void onPeerClosed(const json& info) {
        mux_->closeChannel(channel_); // 释放本端
        if (done_) {
            return;
        }
        file_.close();
        if (!info.value("ok", false)) {
            const auto code = errorCodeFromString(info.value("code", "")).value_or(ErrorCode::protocol_error);
            finish(controlFail(makeError(code, info.value("message", std::string("The phone could not send the file")))));
            return;
        }
        if (info.value("size", std::uint64_t{0}) != bytes_ || info.value("hash", "") != hasher_.hex()) {
            finish(controlFail(makeError(ErrorCode::protocol_error, "The received file does not match its size or hash")));
            return;
        }
        std::error_code error;
        fs::rename(part_, out_, error);
        if (error) {
            finish(controlFail(makeError(ErrorCode::internal_error, "Cannot write " + pathText(out_) + ": " + error.message())));
            return;
        }
        part_.clear();
        finish(controlOk({{"path", pathText(out_)}, {"bytes", bytes_},
                          {"ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_).count()}}));
    }

    void finish(ControlResponse response) {
        if (done_) {
            return;
        }
        done_ = true;
        timer_.cancel();
        file_.close();
        if (!part_.empty()) {
            std::error_code ignored;
            fs::remove(part_, ignored);
        }
        respond_(std::move(response));
    }

    std::shared_ptr<link::MuxSession> mux_;
    fs::path                          out_;
    fs::path                          part_;
    ControlRespond                    respond_;
    asio::steady_timer                timer_;
    Clock::time_point                 started_{};
    std::uint32_t                     channel_ = 0;
    std::ofstream                     file_;
    ContentHasher                     hasher_;
    std::uint64_t                     bytes_ = 0;
    bool                              done_  = false;
};

struct DeviceRecord {
    std::string  id;
    std::string  name;
    bool         online = false;
    bool         paired = false;
    json         link   = json::object(); // DeviceHub 中的连接描述
    json         state  = json::object(); // 手机推送的 agent.state：{game, runtime, readiness}
    std::int64_t stateAt = 0;
};

struct Waiter {
    std::string                         device;   // 选择器；为空表示唯一在线的那台
    std::string                         kind;     // device | process | world | exited
    std::string                         session;  // 可选：只认这个会话
    std::optional<std::int64_t>         afterEpoch;
    std::shared_ptr<asio::steady_timer> timer;
    ControlRespond                      respond;
};

struct PairingWaiter {
    std::uint64_t                       generation = 0;
    std::shared_ptr<asio::steady_timer> timer;
    ControlRespond                      respond;
};

struct PairingOutcome {
    std::uint64_t generation = 0;
    std::string   reason;
    json          device;
};

struct PendingPairedConfirm {
    std::uint64_t                       generation = 0;
    std::string                         deviceId;
    json                                device;
    std::shared_ptr<asio::steady_timer> timer;
};

class DaemonImpl final : public Daemon {
public:
    explicit DaemonImpl(DaemonOptions options)
        : options_(std::move(options)), work_(asio::make_work_guard(io_)), idleTimer_(io_),
          registry_(link::makeDefaultTransportRegistry(io_)) {}

    ~DaemonImpl() override {
        if (hub_) {
            hub_->stop();
        }
    }

    Result<void> start() override {
        std::error_code ignored;
        fs::create_directories(options_.home, ignored);
        log("starting " + options_.version + " in " + pathText(options_.home));
        loadTrusted();
        token_ = randomHex(16);

        DeviceHubOptions hubOptions;
        hubOptions.listen        = options_.listen;
        hubOptions.pcId          = pcId();
        hubOptions.pcName        = computerName();
        hubOptions.routeHosts = [host = options_.listen.host] {
            return host == "0.0.0.0" ? lanAddresses() : std::vector<std::string>{host};
        };
        for (const auto& item : trusted_) {
            hubOptions.pairedKeys[item.value("device_id", "")] = item.value("token", "");
        }
        hub_ = DeviceHub::create(io_, registry_, std::move(hubOptions));
        hub_->setOnDeviceOnline([this](const json& device) { onDeviceOnline(device); });
        hub_->setOnDeviceOffline([this](const std::string& id) { onDeviceOffline(id); });
        hub_->setOnDeviceNotification([this](const std::string& id, const std::string& method, const json& params) {
            if (method == "agent.state" && params.is_object()) {
                updateState(id, params);
            }
        });
        hub_->setOnPaired([this](const json& device, const std::string& token) { onPaired(device, token); });
        hub_->setOnPairingClosed([this](const std::string& reason) {
            log("pairing closed: " + reason);
            if (reason != "paired") {
                if (!reopeningPairing_ && options_.onPairingUpdated) {
                    options_.onPairingUpdated(reason, {});
                }
                resolvePairingWaiters(pairingGeneration_, reason, json(nullptr));
                if (!reopeningPairing_) {
                    evaluateWaiters();
                }
            }
        });
        auto listened = hub_->start();
        if (!listened) {
            log("cannot listen for devices: " + listened.error().message);
            auto error = std::move(listened).error();
            error.hint = "Another program (for example nl_link_console) may be using " + link::toUri(options_.listen);
            return error;
        }
        endpoint_ = listened.value();
        if (usbEnabled()) {
            (void)startUsb({}); // 用上次记住的 adb；找不到时记在 usb.status 里
        }

        auto control = ControlServer::start(
            io_,
            options_.controlPort,
            token_,
            [this](const std::string& method, const json& params, ControlRespond respond) {
                if (method != "activity.wait") lastCall_ = Clock::now();
                dispatch(method, params, std::move(respond));
            }
        );
        if (!control) {
            log("cannot listen for nlk: " + control.error().message);
            return std::move(control).error();
        }
        control_ = std::move(control).value();
        startedAt_ = unixMillis();
        lastCall_  = Clock::now();
        if (!writeJsonFile(infoPath(), {{"pid", currentProcessId()}, {"port", control_->port()}, {"token", token_},
                                        {"version", options_.version}, {"started_at", startedAt_}, {"activity", true}})) {
            return makeError(ErrorCode::daemon_unavailable, "Cannot write " + pathText(infoPath()));
        }
        log("listening for devices on " + link::toUri(endpoint_) + ", nlk on 127.0.0.1:" + std::to_string(control_->port()));
        scheduleIdleCheck();
        return {};
    }

    void run() override {
        io_.run();
        // 只删除自己写的 daemon.json（新的 daemon 可能已经接管）
        if (const auto current = readDaemonInfo(options_.home); current && current->token == token_) {
            std::error_code ignored;
            fs::remove(infoPath(), ignored);
        }
        log("stopped");
    }

    void stopAsync() override {
        asio::post(io_, [this] { shutdown(); });
    }

    void cancelPairing() override {
        asio::post(io_, [this] { hub_->closePairing(); });
    }

    [[nodiscard]] DaemonInfo info() const override {
        return {currentProcessId(), control_ ? control_->port() : std::uint16_t{0}, token_, options_.version, true};
    }

private:
    // ---- 文件 ------------------------------------------------------------------

    fs::path infoPath() const { return options_.home / "daemon.json"; }
    fs::path trustedPath() const { return options_.home / "trusted.json"; }

    void log(const std::string& line) {
        std::ofstream out(options_.home / "daemon.log", std::ios::app | std::ios::binary);
        const auto now  = std::time(nullptr);
        std::tm    local{};
#ifdef _WIN32
        localtime_s(&local, &now);
#else
        localtime_r(&now, &local);
#endif
        out << std::put_time(&local, "%Y-%m-%d %H:%M:%S") << " [" << currentProcessId() << "] " << line << '\n';
    }

    std::string pcId() {
        const auto path  = options_.home / "pc.json";
        auto       value = readJsonFile(path);
        if (value.is_object() && value.value("id", "").size() >= 16) {
            return value.at("id").get<std::string>();
        }
        const auto id = randomHex(12);
        writeJsonFile(path, {{"id", id}});
        return id;
    }

    void loadTrusted() {
        trusted_.clear();
        const auto value = readJsonFile(trustedPath());
        if (value.is_array()) {
            for (const auto& item : value) {
                if (item.is_object() && !item.value("token", "").empty()) {
                    trusted_.push_back(item);
                }
            }
        }
        for (const auto& item : trusted_) {
            auto& record  = records_[item.value("device_id", "")];
            record.id     = item.value("device_id", "");
            record.name   = item.value("name", "");
            record.paired = true;
        }
        records_.erase("");
    }

    // ---- 设备事件 --------------------------------------------------------------

    void onDeviceOnline(const json& device) {
        const auto id  = device.value("id", "");
        auto&      record = records_[id];
        record.id     = id;
        record.name   = device.value("name", id);
        record.online = true;
        record.link   = device;
        record.paired = record.paired || isTrustedDevice(id);
        log("device online: " + record.name + " (" + id + ")");
        publishDevices();
        evaluateWaiters();
        // 读一次完整状态（之后靠手机推送的 agent.state 更新）
        hub_->request(id, "agent.status", json::object(), kStatusTimeout, [this, id](Result<json> result) {
            if (result && result.value().contains("state") && result.value().at("state").is_object()) {
                updateState(id, result.value().at("state"));
            }
            // agent.status 收到设备侧任何回复（包括方法错误）均证明 link.hello 响应及其长期 token 已经送达并被处理。
            if (result || (result.error().code != ErrorCode::device_offline && result.error().code != ErrorCode::timeout)) {
                confirmPairedDevice(id);
            }
        });
    }

    void onDeviceOffline(const std::string& id) {
        if (const auto found = records_.find(id); found != records_.end()) {
            found->second.online = false;
            log("device offline: " + found->second.name);
            publishDevices();
        }
        evaluateWaiters();
    }

    void updateState(const std::string& id, const json& state) {
        auto& record   = records_[id];
        record.id      = id;
        record.state   = state;
        record.stateAt = unixMillis();
        publishDevices();
        evaluateWaiters();
    }

    void onPaired(const json& device, const std::string& token) {
        const auto id = device.value("id", "");
        std::erase_if(trusted_, [&id](const json& item) { return item.value("device_id", "") == id; });
        trusted_.push_back({{"token", token}, {"device_id", id}, {"name", device.value("name", "")}, {"paired_at", unixMillis() / 1000}});
        writeJsonFile(trustedPath(), trusted_);
        records_[id].paired = true;
        publishDevices();
        log("paired: " + device.value("name", id));
        if (options_.onPairingUpdated) {
            options_.onPairingUpdated("paired", device.value("name", ""));
        }
        beginPairedConfirm(pairingGeneration_, id, device);
    }

    bool isTrustedDevice(const std::string& id) const {
        return std::any_of(trusted_.begin(), trusted_.end(), [&id](const json& item) { return item.value("device_id", "") == id; });
    }

    // ---- 设备选择 --------------------------------------------------------------

    // 选择器：设备 ID 或名称；为空表示唯一在线的那台。
    Result<DeviceRecord*> resolveOnline(const std::string& selector) {
        std::vector<DeviceRecord*> online;
        std::vector<DeviceRecord*> known;
        for (auto& [id, record] : records_) {
            const bool matches = selector.empty() || record.id == selector || record.name == selector;
            if (!matches) {
                continue;
            }
            known.push_back(&record);
            if (record.online) {
                online.push_back(&record);
            }
        }
        if (online.size() == 1) {
            return online.front();
        }
        if (online.size() > 1) {
            std::string names;
            for (const auto* record : online) {
                names += (names.empty() ? "" : ", ") + record->name + " (" + record->id + ")";
            }
            return makeError(ErrorCode::invalid_argument, "More than one phone is online: " + names,
                             "Pick one with -d <name or id>");
        }
        if (!selector.empty() && known.empty()) {
            return makeError(ErrorCode::invalid_argument, "No paired phone matches '" + selector + "'", "Run `nlk devices`");
        }
        return makeError(ErrorCode::device_offline, "The phone is not connected", "");
    }

    bool anyPaired() const {
        return !trusted_.empty();
    }

    // 设备不可用时的失败：没有配对过 → 需要用户介入；配对过但不在线 → 链路不可用。
    ControlResponse unavailable(const Error& error) {
        if (error.code == ErrorCode::device_offline && !anyPaired()) {
            return controlFail(makeError(ErrorCode::needs_user_action, "No phone is paired with this PC"), nullptr,
                               "nlk pair", {"在手机上安装并打开 NetherLink", "在电脑上运行 nlk pair，然后扫码或输入配对码"});
        }
        if (error.code == ErrorCode::device_offline) {
            auto offline      = error;
            offline.retryable = true;
            offline.hint      = "The phone reconnects by itself within about 10 seconds once NetherLink is running and on the same network";
            return controlFail(std::move(offline), nullptr, "nlk wait device --timeout 60");
        }
        return controlFail(error);
    }

    // ---- 控制方法 --------------------------------------------------------------

    void dispatch(const std::string& method, const json& params, ControlRespond respond) {
        if (method == "activity.wait" || method == "activity.record") {
            activity(method, params, std::move(respond));
            return;
        }
        const auto device = params.value("device", "");
        if (method == "daemon.status") {
            respond(controlOk({{"version", options_.version}, {"pid", currentProcessId()}, {"home", pathText(options_.home)},
                               {"listen", link::toUri(endpoint_)}, {"started_at", startedAt_},
                               {"devices", listDevices()}, {"hub", hub_->status()}}));
        } else if (method == "daemon.stop") {
            respond(controlOk({{"stopping", true}}));
            asio::post(io_, [this] { shutdown(); });
        } else if (method == "devices") {
            respond(controlOk({{"devices", listDevices()}}));
        } else if (method == "device.state") {
            auto target = resolveForState(device);
            if (!target) {
                respond(unavailable(target.error()));
                return;
            }
            respond(controlOk(describe(*target.value())));
        } else if (method == "device.call") {
            call(device, params, std::move(respond));
        } else if (method == "device.fetch") {
            fetch(device, params, std::move(respond));
        } else if (method == "device.upload") {
            upload(device, params, std::move(respond));
        } else if (method == "device.wait") {
            wait(device, params, std::move(respond));
        } else if (method == "logs.wait") {
            waitLogs(device, params, std::move(respond));
        } else if (method == "pair.open") {
            openPairing(params, std::move(respond));
        } else if (method == "pair.wait") {
            waitPairing(params, std::move(respond));
        } else if (method == "usb.status") {
            respond(controlOk(usbStatus()));
        } else if (method == "usb.set") {
            setUsb(params.value("enabled", false), params.value("adb", ""), std::move(respond));
        } else if (method == "pair.cancel") {
            hub_->closePairing();
            respond(controlOk({{"cancelled", true}}));
        } else {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "Unknown daemon method '" + method + "'")));
        }
    }

    // device.state 也接受离线的已配对设备（显示最后已知状态）。
    Result<DeviceRecord*> resolveForState(const std::string& selector) {
        auto online = resolveOnline(selector);
        if (online || online.error().code != ErrorCode::device_offline) {
            return online;
        }
        DeviceRecord* latest = nullptr;
        for (auto& [id, record] : records_) {
            if ((selector.empty() || record.id == selector || record.name == selector)
                && (latest == nullptr || record.stateAt > latest->stateAt)) {
                latest = &record;
            }
        }
        if (latest != nullptr && latest->stateAt > 0) {
            return latest;
        }
        return online;
    }

    json describe(const DeviceRecord& record) const {
        return {{"device", {{"id", record.id}, {"name", record.name}, {"online", record.online}, {"paired", record.paired},
                            {"link", record.link}}},
                {"state", record.state}, {"state_at", record.stateAt}};
    }

    json listDevices() const {
        json list = json::array();
        for (const auto& [id, record] : records_) {
            const auto game = record.state.value("game", json::object());
            list.push_back({{"id", record.id}, {"name", record.name}, {"online", record.online}, {"paired", record.paired},
                            {"agent_version", record.link.value("agent_version", "")},
                            {"remote", record.link.value("remote", "")}, {"rtt_ms", record.link.value("rtt_ms", json(nullptr))},
                            {"route", record.online ? record.link.value("route", json(nullptr)) : json(nullptr)},
                            {"game", {{"phase", game.value("phase", "none")}, {"session", game.value("session", json(nullptr))},
                                      {"world_id", game.value("world_id", json(nullptr))}, {"world_epoch", game.value("world_epoch", 0)}}}});
        }
        return list;
    }

    void call(const std::string& device, const json& params, ControlRespond respond) {
        const auto method = params.value("method", "");
        if (method.empty()) {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "device.call needs a method")));
            return;
        }
        auto target = resolveOnline(device);
        if (!target) {
            respond(unavailable(target.error()));
            return;
        }
        hub_->request(target.value()->id, method, params.value("params", json::object()), timeoutParam(params, 30'000),
                      [respond = std::move(respond)](Result<json> result) {
                          respond(result ? controlOk(std::move(result).value()) : controlFail(std::move(result).error()));
                      });
    }

    // params {device, name, out, timeout_ms}：out 是本机的绝对路径
    void fetch(const std::string& device, const json& params, ControlRespond respond) {
        const auto name = params.value("name", "");
        const auto out  = pathFromUtf8(params.value("out", ""));
        if (name.empty() || !out.is_absolute()) {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "device.fetch needs a file name and an absolute out path")));
            return;
        }
        auto target = resolveOnline(device);
        if (!target) {
            respond(unavailable(target.error()));
            return;
        }
        auto mux = hub_->mux(target.value()->id);
        if (!mux) {
            respond(unavailable(mux.error()));
            return;
        }
        std::make_shared<Fetcher>(io_, std::move(mux).value(), out, std::move(respond))->start(name, timeoutParam(params, 60'000));
    }

    // params {device, files:[{local, type, name, path, size, hash}], codec?: zstd（默认）| none, timeout_ms}
    void upload(const std::string& device, const json& params, ControlRespond respond) {
        auto target = resolveOnline(device);
        if (!target) {
            respond(unavailable(target.error()));
            return;
        }
        auto mux = hub_->mux(target.value()->id);
        if (!mux) {
            respond(unavailable(mux.error()));
            return;
        }
        std::vector<Uploader::File> files;
        std::uint64_t               total = 0;
        for (const auto& item : params.value("files", json::array())) {
            if (!item.is_object() || !item.contains("local") || !item["local"].is_string() || !item.contains("size")
                || !item["size"].is_number_unsigned()) {
                respond(controlFail(makeError(ErrorCode::invalid_argument, "device.upload files need local, size, type, name, path, hash")));
                return;
            }
            Uploader::File file;
            file.local  = pathFromUtf8(item["local"].get<std::string>());
            file.size   = item["size"].get<std::uint64_t>();
            file.header = {{"type", item.value("type", "")}, {"name", item.value("name", "")}, {"path", item.value("path", "")},
                           {"size", file.size}, {"hash", item.value("hash", "")}};
            total += file.size;
            files.push_back(std::move(file));
        }
        const auto codec = params.value("codec", "zstd");
        if (codec != "zstd" && codec != "none") {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "codec must be zstd or none")));
            return;
        }
        const json meta{{"kind", "sync.upload"}, {"files", files.size()}, {"bytes", total}};
        std::make_shared<Uploader>(io_, std::move(mux).value(), std::move(files), codec, std::move(respond))
            ->start(meta, timeoutParam(params, 300'000));
    }

    // ---- 等待状态 --------------------------------------------------------------

    void wait(const std::string& device, const json& params, ControlRespond respond) {
        const auto kind = params.value("state", "");
        if (kind != "device" && kind != "process" && kind != "world" && kind != "exited") {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "state must be device, process, world or exited")));
            return;
        }
        // 没有配对过任何手机：等下去也不会有设备上线，除非配对窗口正开着（例如 nlk pair 之后的 wait device）
        if (!anyPaired() && !pairingOpen() && !resolveOnline(device)) {
            respond(unavailable(makeError(ErrorCode::device_offline, "The phone is not connected")));
            return;
        }
        auto waiter     = std::make_shared<Waiter>();
        waiter->device  = device;
        waiter->kind    = kind;
        waiter->session = params.value("session", "");
        if (params.contains("after_epoch") && params.at("after_epoch").is_number_integer()) {
            waiter->afterEpoch = params.at("after_epoch").get<std::int64_t>();
        }
        waiter->respond = std::move(respond);
        waiter->timer   = std::make_shared<asio::steady_timer>(io_);
        waiter->timer->expires_after(timeoutParam(params, 90'000));
        waiters_.push_back(waiter);
        waiter->timer->async_wait([this, weak = std::weak_ptr<Waiter>(waiter)](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self) {
                return;
            }
            finishWaiter(self, timeoutFailure(*self));
        });
        evaluateWaiters();
    }

    ControlResponse timeoutFailure(const Waiter& waiter) {
        auto  target = resolveForState(waiter.device);
        json  data   = target ? describe(*target.value()) : json(nullptr);
        Error error  = makeError(ErrorCode::timeout, "Timed out waiting for state '" + waiter.kind + "'");
        error.retryable = true;
        return controlFail(std::move(error), std::move(data));
    }

    // 返回 nullopt 表示还要继续等。
    std::optional<ControlResponse> check(const Waiter& waiter) {
        auto target = resolveOnline(waiter.device);
        if (!target) {
            if (target.error().code == ErrorCode::invalid_argument) {
                return controlFail(target.error()); // 选择器有歧义或无匹配：等下去也没用
            }
            if (waiter.kind == "device" && !anyPaired() && !pairingOpen()) {
                return unavailable(makeError(ErrorCode::device_offline, "The phone is not connected"));
            }
            return std::nullopt; // 离线：手机会自己重连
        }
        const auto& record = *target.value();
        if (waiter.kind == "device") {
            return controlOk(describe(record));
        }
        if (record.stateAt == 0) {
            return std::nullopt; // 刚上线，完整状态还没读到
        }
        const auto game    = record.state.value("game", json::object());
        const auto phase   = game.value("phase", "none");
        const auto session = game.value("session", "");
        const auto epoch   = game.value("world_epoch", std::int64_t{0});
        const bool sameSession = waiter.session.empty() || session == waiter.session;
        if (waiter.kind == "exited") {
            return !sameSession || !livePhase(phase) ? std::optional(controlOk(describe(record))) : std::nullopt;
        }
        if (!sameSession) {
            return std::nullopt; // 新会话的第一份状态还没推上来
        }
        if (!livePhase(phase)) {
            // 等进程或世界时游戏已经结束：立即失败，带上退出原因
            if (phase == "exited" || !waiter.session.empty()) {
                auto exit = game.value("exit", json::object());
                return controlFail(makeError(ErrorCode::game_not_running,
                                             "The game exited: " + exit.value("reason", std::string("unknown"))
                                                 + (exit.contains("message") ? " (" + exit.value("message", "") + ")" : "")),
                                   describe(record));
            }
            return std::nullopt;
        }
        if (waiter.kind == "process") {
            return phase == "loading" || phase == "in_world" ? std::optional(controlOk(describe(record))) : std::nullopt;
        }
        const bool epochOk = !waiter.afterEpoch || epoch > *waiter.afterEpoch;
        return phase == "in_world" && epochOk ? std::optional(controlOk(describe(record))) : std::nullopt;
    }

    void evaluateWaiters() {
        auto snapshot = waiters_; // finishWaiter 会修改列表
        for (const auto& waiter : snapshot) {
            if (auto outcome = check(*waiter)) {
                finishWaiter(waiter, std::move(*outcome));
            }
        }
    }

    void finishWaiter(const std::shared_ptr<Waiter>& waiter, ControlResponse response) {
        const auto found = std::find(waiters_.begin(), waiters_.end(), waiter);
        if (found == waiters_.end()) {
            return;
        }
        waiters_.erase(found);
        waiter->timer->cancel();
        waiter->respond(std::move(response));
    }

    // ---- 日志：等到匹配的行 ------------------------------------------------------

    struct LogWait {
        std::string                         device;
        std::regex                          pattern;
        LogFilter                           filter;
        std::uint64_t                       after = 0;
        Clock::time_point                   deadline;
        std::shared_ptr<asio::steady_timer> timer;
        ControlRespond                      respond;
        json                                scanned = json::array(); // 等待期间读到的行（只保留最后 30 行）
    };

    void waitLogs(const std::string& device, const json& params, ControlRespond respond) {
        auto wait = std::make_shared<LogWait>();
        const auto pattern = [&](const char* key) -> std::optional<std::string> {
            return params.contains(key) ? std::optional(params.value(key, "")) : std::nullopt;
        };
        auto filter = LogFilter::compile(params.value("grep", ""), pattern("include"), pattern("exclude"));
        if (!filter) {
            respond(controlFail(std::move(filter).error()));
            return;
        }
        wait->filter = std::move(filter).value();
        try {
            wait->pattern = std::regex(params.value("regex", ""), std::regex::ECMAScript);
        } catch (const std::regex_error& error) {
            respond(controlFail(makeError(ErrorCode::invalid_argument, std::string("Invalid regular expression: ") + error.what())));
            return;
        }
        wait->device   = device;
        wait->after    = params.value("after", std::uint64_t{0});
        wait->deadline = Clock::now() + timeoutParam(params, 30'000);
        wait->timer    = std::make_shared<asio::steady_timer>(io_);
        wait->respond  = std::move(respond);
        pollLogs(wait);
    }

    void pollLogs(const std::shared_ptr<LogWait>& wait) {
        auto target = resolveOnline(wait->device);
        if (!target) {
            if (target.error().code != ErrorCode::device_offline || Clock::now() >= wait->deadline) {
                wait->respond(unavailable(target.error()));
                return;
            }
            scheduleLogPoll(wait);
            return;
        }
        hub_->request(target.value()->id, "logs", {{"after", wait->after}, {"limit", 1000}}, kLogPollTimeout,
                      [this, wait](Result<json> result) {
                          if (!result) {
                              if (Clock::now() >= wait->deadline) {
                                  wait->respond(controlFail(std::move(result).error()));
                              } else {
                                  scheduleLogPoll(wait);
                              }
                              return;
                          }
                          const auto& value = result.value();
                          try {
                              for (const auto& line : value.value("lines", json::array())) {
                                  const auto text = line.value("text", "");
                                  if (!wait->filter.accepts(text)) {
                                      continue;
                                  }
                                  wait->scanned.push_back(line);
                                  if (std::regex_search(text, wait->pattern)) {
                                      wait->respond(controlOk({{"matched", true}, {"line", line},
                                                               {"next", line.value("seq", wait->after)}}));
                                      return;
                                  }
                              }
                          } catch (const std::regex_error& error) {
                              wait->respond(controlFail(makeError(ErrorCode::invalid_argument, error.what())));
                              return;
                          }
                          wait->after = value.value("next", wait->after);
                          // 超时时只带回最后 30 行：够看出卡在哪，又不会把 agent 的上下文塞满
                          if (wait->scanned.size() > 30) {
                              wait->scanned.erase(wait->scanned.begin(), wait->scanned.end() - 30);
                          }
                          if (Clock::now() >= wait->deadline) {
                              Error error     = makeError(ErrorCode::timeout, "No log line matched before the timeout");
                              error.retryable = true;
                              wait->respond(controlFail(std::move(error), {{"matched", false}, {"next", wait->after},
                                                                           {"recent", wait->scanned}}));
                              return;
                          }
                          scheduleLogPoll(wait);
                      });
    }

    void scheduleLogPoll(const std::shared_ptr<LogWait>& wait) {
        wait->timer->expires_after(kLogPollInterval);
        wait->timer->async_wait([this, wait](const asio::error_code& error) {
            if (!error) {
                pollLogs(wait);
            }
        });
    }

    // ---- 配对 ------------------------------------------------------------------

    bool pairingOpen() const {
        return hub_->status().value("pairing", json::object()).value("open", false);
    }

    static ControlResponse pairingOutcomeResponse(const std::string& reason, const json& device) {
        if (reason == "paired") {
            return controlOk({{"paired", true}, {"device", device}});
        }
        if (reason == "expired") {
            Error error     = makeError(ErrorCode::timeout, "The pairing window expired before a phone connected");
            error.retryable = true;
            return controlFail(std::move(error), nullptr, "nlk pair");
        }
        const std::string message = reason == "too_many_attempts"
                                      ? "Too many wrong pairing codes; the pairing window closed"
                                      : "The pairing window was closed before a phone connected";
        return controlFail(makeError(ErrorCode::needs_user_action, message), nullptr, "nlk pair");
    }

    const PairingOutcome* findPairingOutcome(const std::uint64_t generation) const {
        for (const auto& item : pairingHistory_) {
            if (item.generation == generation) {
                return &item;
            }
        }
        return nullptr;
    }

    void beginPairedConfirm(const std::uint64_t generation, const std::string& id, const json& device) {
        flushPendingPairedConfirm();
        auto timer            = std::make_shared<asio::steady_timer>(io_, kPairedConfirmFallback);
        pendingPairedConfirm_ = PendingPairedConfirm{generation, id, device, timer};
        timer->async_wait([this, generation](const asio::error_code& error) {
            if (!error && pendingPairedConfirm_ && pendingPairedConfirm_->generation == generation) {
                flushPendingPairedConfirm();
            }
        });
    }

    void confirmPairedDevice(const std::string& id) {
        if (pendingPairedConfirm_ && pendingPairedConfirm_->deviceId == id) {
            flushPendingPairedConfirm();
        }
    }

    void flushPendingPairedConfirm() {
        if (!pendingPairedConfirm_) {
            return;
        }
        auto confirm = std::move(*pendingPairedConfirm_);
        pendingPairedConfirm_.reset();
        if (confirm.timer) {
            confirm.timer->cancel();
        }
        resolvePairingWaiters(confirm.generation, "paired", confirm.device);
    }

    void resolvePairingWaiters(const std::uint64_t generation, const std::string& reason, const json& device) {
        if (generation == 0 || findPairingOutcome(generation) != nullptr) {
            return;
        }
        pairingHistory_.push_back({generation, reason, device});
        if (pairingHistory_.size() > kMaxPairingHistory) {
            pairingHistory_.pop_front();
        }
        const auto response = pairingOutcomeResponse(reason, device);
        auto snapshot       = pairingWaiters_;
        for (const auto& waiter : snapshot) {
            if (waiter->generation == generation) {
                finishPairingWaiter(waiter, response);
            }
        }
    }

    void finishPairingWaiter(const std::shared_ptr<PairingWaiter>& waiter, ControlResponse response) {
        const auto found = std::find(pairingWaiters_.begin(), pairingWaiters_.end(), waiter);
        if (found == pairingWaiters_.end()) {
            return;
        }
        pairingWaiters_.erase(found);
        waiter->timer->cancel();
        waiter->respond(std::move(response));
    }

    void waitPairing(const json& params, ControlRespond respond) {
        const auto targetId = params.contains("pairing_id") && params.at("pairing_id").is_number_unsigned()
                                ? params.at("pairing_id").get<std::uint64_t>()
                                : pairingGeneration_;
        if (targetId == 0) {
            respond(controlFail(makeError(ErrorCode::needs_user_action, "No pairing window is open"), nullptr, "nlk pair"));
            return;
        }
        if (const auto* outcome = findPairingOutcome(targetId)) {
            respond(pairingOutcomeResponse(outcome->reason, outcome->device));
            return;
        }
        const bool confirming = pendingPairedConfirm_ && pendingPairedConfirm_->generation == targetId;
        if ((!pairingOpen() && !confirming) || targetId != pairingGeneration_) {
            respond(controlFail(makeError(ErrorCode::needs_user_action, "The pairing window is no longer open"), nullptr, "nlk pair"));
            return;
        }
        auto waiter        = std::make_shared<PairingWaiter>();
        waiter->generation = targetId;
        waiter->respond    = std::move(respond);
        waiter->timer      = std::make_shared<asio::steady_timer>(io_);
        waiter->timer->expires_after(timeoutParam(params, 300'000));
        pairingWaiters_.push_back(waiter);
        waiter->timer->async_wait([this, weak = std::weak_ptr<PairingWaiter>(waiter)](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self) {
                return;
            }
            Error timedOut     = makeError(ErrorCode::timeout, "Timed out waiting for a phone to pair");
            timedOut.retryable = true;
            finishPairingWaiter(self, controlFail(std::move(timedOut), nullptr, "nlk wait device --timeout 300"));
        });
    }

    void openPairing(const json& params, ControlRespond respond) {
        const bool usb        = params.value("usb", false);
        const bool requireUsb = params.value("require_usb", false);
        if (usb && requireUsb) {
            if (auto started = enableUsb(params.value("adb", "")); !started) {
                json pairing{{"usb", {{"error", started.error().message}, {"devices", json::array()}, {"adb_missing", true},
                                      {"user_steps", adbInstallSteps()}}}};
                respond(controlOk(std::move(pairing)));
                return;
            }
        }
        flushPendingPairedConfirm();
        PairingOffer offer;
        offer.code         = randomPairingCode();
        offer.oneTimeToken = randomHex(8);
        reopeningPairing_  = true;
        auto opened        = hub_->openPairing(offer);
        reopeningPairing_  = false;
        if (!opened) {
            respond(controlFail(std::move(opened).error()));
            return;
        }
        ++pairingGeneration_;
        const auto port = std::to_string(endpoint_.port);
        std::vector<std::string> hosts;
        if (endpoint_.host == "0.0.0.0") {
            hosts = lanAddresses();
        } else if (endpoint_.host != "127.0.0.1") {
            hosts.push_back(endpoint_.host);
        }
        hosts.push_back("10.0.2.2"); // Android Studio 模拟器访问宿主机的地址
        std::string uri = "netherlink://pair?v=1";
        if (usb) {
            uri += "&ep=nl%2Btcp://127.0.0.1:" + port; // USB 路线（adb reverse）在前
        }
        for (const auto& host : hosts) {
            uri += "&ep=nl%2Btcp://" + host + ":" + port;
        }
        uri += "&ot=" + offer.oneTimeToken;
        if (usb) {
            uri += "&pc=" + percentEncode(computerName()); // 手机上确认对话框里显示
        }
        json pairing{{"code", offer.code}, {"uri", uri}, {"address", hosts.front() + ":" + port}, {"addresses", hosts},
                     {"pc_name", computerName()}, {"expires_in_s", offer.duration.count()}, {"pairing_id", pairingGeneration_}};
        log("pairing started");
        if (options_.onPairingOpened) {
            options_.onPairingOpened(pairing);
        }
        if (!usb) {
            respond(controlOk(std::move(pairing)));
            return;
        }
        // USB 配对：确保 USB 路线开着，再经 adb 把配对请求发给手机上的 NetherLink（由用户在手机上确认）
        if (!requireUsb) {
            if (auto started = enableUsb(params.value("adb", "")); !started) {
                pairing["usb"] = {{"error", started.error().message}, {"devices", json::array()}, {"adb_missing", true},
                                  {"user_steps", adbInstallSteps()}};
                respond(controlOk(std::move(pairing)));
                return;
            }
        }
        const auto serial = params.value("serial", "");
        usb_->post([this, uri, serial, pairing = std::move(pairing), respond = std::move(respond)](adb::ReverseKeeper& keeper) mutable {
            json results = json::array();
            std::string error;
            auto devices = keeper.refresh();
            if (!devices) {
                error = devices.error().message;
            } else {
                for (const auto& device : devices.value()) {
                    if (!serial.empty() && device.serial != serial) {
                        continue;
                    }
                    json item{{"serial", device.serial}, {"state", device.state}, {"sent", false}};
                    if (device.state != "device") {
                        item["error"] = device.state == "unauthorized" ? "USB debugging is not authorized on the phone yet"
                                                                       : "The device is " + device.state;
                        results.push_back(std::move(item));
                        continue;
                    }
                    if (auto reversed = keeper.ensureReverse(device.serial); !reversed) {
                        item["error"] = reversed.error().message;
                        results.push_back(std::move(item));
                        continue;
                    }
                    // 显式组件 + VIEW：只送到 NetherLink 自己；URI 用单引号，免得设备上的 sh 解释 & 与 ?
                    auto sent = keeper.runAdb({"-s", device.serial, "shell",
                                               "am start -a android.intent.action.VIEW -n dev.netherlink/.app.LauncherActivity -d "
                                                   + adb::shellQuote(uri)},
                                              std::chrono::seconds(15));
                    if (!sent) {
                        item["error"] = sent.error().message;
                    } else if (sent.value().exitCode != 0 || sent.value().output.find("Error") != std::string::npos) {
                        const auto& output = sent.value().output;
                        const auto  at     = output.find("Error");
                        item["error"] = output.substr(at == std::string::npos ? 0 : at, 200);
                    } else {
                        item["sent"] = true;
                    }
                    results.push_back(std::move(item));
                }
                if (!serial.empty() && results.empty()) {
                    error = "No adb device with serial " + serial;
                } else if (results.empty()) {
                    error = "No phone is connected over USB (adb devices is empty)";
                }
            }
            asio::post(io_, [pairing = std::move(pairing), results = std::move(results), error = std::move(error),
                             respond = std::move(respond)]() mutable {
                pairing["usb"] = {{"devices", std::move(results)}, {"error", error.empty() ? json(nullptr) : json(error)}};
                respond(controlOk(std::move(pairing)));
            });
        });
    }

    // ---- USB 路线（adb reverse，可选） --------------------------------------------

    fs::path usbPath() const { return options_.home / "usb.json"; }

    // 没有 adb 时给用户的步骤：指向官方下载页，由用户自己下载安装
    static std::vector<std::string> adbInstallSteps() {
        return {
#ifdef _WIN32
            "打开 https://developer.android.com/tools/releases/platform-tools ，下载 Windows 版 SDK Platform-Tools 并解压"
            "（由你自己下载并同意 Google 的条款；装过 Android Studio 的电脑已经有了）",
            "把解压出的 platform-tools 目录加入 PATH，或设置环境变量 NLK_ADB 指向其中的 adb.exe，然后在新打开的终端里重新运行 nlk usb on",
#else
            "从 https://developer.android.com/tools/releases/platform-tools 下载对应系统的 Android SDK Platform-Tools 并解压",
            "把 platform-tools 加入 PATH，或设置 NLK_ADB 指向有执行权限的 adb 文件，再运行 nlk usb on",
#endif
            "手机打开开发者选项里的“USB 调试”，用数据线连接电脑并允许这台电脑调试",
        };
    }

    bool usbEnabled() const {
        const auto value = readJsonFile(usbPath());
        return value.is_object() && value.value("enabled", false);
    }

    // adb 的位置：nlk 按自己的环境找到后传来（daemon 的环境是它启动时的快照，用户刚改的 PATH 看不到），
    // 没传时用上次记住的。都没有时返回 needs_user_action，由用户自己安装（不替用户下载）。
    Result<void> startUsb(const std::string& given) {
        std::optional<fs::path> adbPath;
        if (!given.empty() && adb::isExecutable(pathFromUtf8(given))) {
            adbPath = pathFromUtf8(given);
        } else if (const auto saved = readJsonFile(usbPath()); saved.is_object() && saved.value("adb", json()).is_string()
                   && adb::isExecutable(pathFromUtf8(saved.at("adb").get<std::string>()))) {
            adbPath = pathFromUtf8(saved.at("adb").get<std::string>());
        }
        if (usb_ && (!adbPath || usb_->options().adb == *adbPath)) {
            return {};
        }
        if (!adbPath) {
            usbError_ = "adb was not found";
            auto error = makeError(ErrorCode::needs_user_action, "adb was not found; the USB route needs Android SDK Platform-Tools",
                                   "Install it yourself (NetherLink does not download it), then run nlk usb on again");
            error.needsUserAction = true;
            return error;
        }
        if (usb_) {
            usb_->stop(false); // 换了一个 adb
            usb_.reset();
        }
        usbError_.clear();
        adb::ReverseKeeper::Options keeper;
        keeper.adb  = *adbPath;
        keeper.port = endpoint_.port;
        keeper.log  = [this](const std::string& line) { asio::post(io_, [this, line] { log(line); }); };
        usb_        = std::make_unique<adb::ReverseKeeper>(std::move(keeper));
        log("usb route on, adb " + pathText(*adbPath));
        return {};
    }

    // 打开并记住（下次 daemon 启动时自动打开，用同一个 adb）
    Result<void> enableUsb(const std::string& given) {
        auto started = startUsb(given);
        json saved{{"enabled", true}};
        if (usb_) {
            saved["adb"] = pathText(usb_->options().adb);
        }
        writeJsonFile(usbPath(), saved);
        return started;
    }

    void setUsb(const bool enabled, const std::string& adbParam, ControlRespond respond) {
        if (enabled) {
            if (auto started = enableUsb(adbParam); !started) {
                respond(controlFail(std::move(started).error(), usbStatus(), "nlk usb on", adbInstallSteps()));
                return;
            }
            // 先列一次设备并建立 reverse 再回复，结果里就能看到插着的手机
            usb_->post([this, respond = std::move(respond)](adb::ReverseKeeper& keeper) mutable {
                if (auto devices = keeper.refresh()) {
                    for (const auto& device : devices.value()) {
                        if (device.state == "device") {
                            (void)keeper.ensureReverse(device.serial);
                        }
                    }
                }
                asio::post(io_, [this, respond = std::move(respond)] { respond(controlOk(usbStatus())); });
            });
            return;
        } else {
            writeJsonFile(usbPath(), {{"enabled", false}});
            if (usb_) {
                usb_->stop(true); // 撤掉自己建立的 adb reverse
                usb_.reset();
                // 删除 adb reverse 不会关闭已有的 TCP 流，让自动模式立即回到网络。
                for (const auto& device : hub_->devices()) {
                    if (device["route"] == "usb") {
                        auto mux = hub_->mux(device.at("id").get<std::string>());
                        if (mux) mux.value()->close(makeError(ErrorCode::device_offline, "USB route disabled"));
                    }
                }
                log("usb route off");
            }
            usbError_.clear();
        }
        respond(controlOk(usbStatus()));
    }

    json usbStatus() const {
        json status = usb_ ? usb_->status() : json{{"adb", nullptr}, {"devices", json::array()}, {"last_error", nullptr}};
        status["enabled"] = usbEnabled();
        status["running"] = usb_ != nullptr;
        if (!usbError_.empty()) {
            status["last_error"] = usbError_;
        }
        return status;
    }

    // ---- 生命周期 ----------------------------------------------------------------

    void scheduleIdleCheck() {
        idleTimer_.expires_after(std::chrono::seconds(60));
        idleTimer_.async_wait([this](const asio::error_code& error) {
            if (error) {
                return;
            }
            const bool anyOnline = std::any_of(records_.begin(), records_.end(), [](const auto& item) { return item.second.online; });
            if (!anyPaired() && !anyOnline && Clock::now() - lastCall_ > options_.idleExit) {
                log("idle without paired phones, exiting");
                shutdown();
                return;
            }
            scheduleIdleCheck();
        });
    }

    // All mutations and snapshot watermarks run on the daemon's single I/O thread.
    // One outstanding response per reader; a slow reader resumes from its own cursor.
    struct Reader {
        std::uint64_t  after;
        ControlRespond respond;
    };
    ControlResponse snapshot(std::uint64_t after) const {
        json events = json::array();
        for (auto it = journal_.rbegin(); it != journal_.rend() && it->at("seq").get<std::uint64_t>() > after; ++it)
            events.push_back(*it);
        std::reverse(events.begin(), events.end());
        return controlOk(
            {{"cursor", revision_},
             {"devices", listDevices()},
             {"events", std::move(events)},
             {"gap", after != 0 && after < evicted_}}
        );
    }
    void wakeReaders() {
        ++revision_;
        if (readers_.empty()) return;
        readerExpiry_.cancel();
        for (auto& reader : readers_) reader.respond(snapshot(reader.after));
        readers_.clear();
    }
    void publishDevices() {
        auto next = listDevices();
        if (next != publishedDevices_) {
            publishedDevices_ = std::move(next);
            wakeReaders();
        }
    }
    void activity(const std::string& method, const json& p, ControlRespond respond) {
        auto invalid = [&] {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "Invalid activity request")));
        };
        if (!p.is_object()) return invalid();
        if (method == "activity.wait") {
            if (!p.contains("after") || !p["after"].is_number_unsigned()) return invalid();
            auto after = p["after"].get<std::uint64_t>();
            if (after != revision_) return respond(snapshot(after > revision_ ? 0 : after));
            if (readers_.size() >= 16) return invalid();
            if (readers_.empty()) {
                readerExpiry_.expires_after(std::chrono::minutes(10));
                readerExpiry_.async_wait([this](const asio::error_code& e) {
                    if (!e) {
                        for (auto& reader : readers_) reader.respond(snapshot(reader.after));
                        readers_.clear();
                    }
                });
            }
            readers_.push_back({after, std::move(respond)});
            return;
        }
        // Project only bounded, non-payload fields. Never retain argv, code, tokens or results.
        json entry = {{"seq", revision_ + 1}, {"time", unixMillis()}};
        for (auto key : {"id", "command", "actor", "device"}) {
            if (!p.contains(key) || !p[key].is_string() || p[key].get_ref<const std::string&>().size() > 128)
                return invalid();
            entry[key] = p[key];
        }
        if (p.contains("exit")) {
            if (!p["exit"].is_number_integer() || !p.contains("ms") || !p["ms"].is_number_integer()) return invalid();
            entry["exit"] = p["exit"];
            entry["ms"]   = p["ms"];
        }
        if (auto device = resolveOnline(entry["device"].get<std::string>()); device)
            entry["device"] = device.value()->id;
        journal_.push_back(std::move(entry));
        if (journal_.size() > 1024) {
            evicted_ = journal_.front()["seq"].get<std::uint64_t>();
            journal_.pop_front();
        }
        wakeReaders();
        respond(controlOk(nullptr));
    }
    void shutdown() {
        if (stopped_) {
            return;
        }
        stopped_ = true;
        if (pendingPairedConfirm_) {
            if (pendingPairedConfirm_->timer) {
                pendingPairedConfirm_->timer->cancel();
            }
            pendingPairedConfirm_.reset();
        }
        for (auto& waiter : std::list<std::shared_ptr<Waiter>>(waiters_.begin(), waiters_.end())) {
            finishWaiter(waiter, controlFail(makeError(ErrorCode::daemon_unavailable, "The daemon is stopping")));
        }
        for (auto& waiter : std::list<std::shared_ptr<PairingWaiter>>(pairingWaiters_.begin(), pairingWaiters_.end())) {
            finishPairingWaiter(waiter, controlFail(makeError(ErrorCode::daemon_unavailable, "The daemon is stopping")));
        }
        idleTimer_.cancel();
        readerExpiry_.cancel();
        for (auto& reader : readers_)
            reader.respond(controlFail(makeError(ErrorCode::daemon_unavailable, "Daemon stopped")));
        readers_.clear();
        if (control_) {
            control_->stop();
        }
        if (hub_) {
            hub_->stop();
        }
        // 留一点时间把最后的回复写出去
        auto timer = std::make_shared<asio::steady_timer>(io_, std::chrono::milliseconds(200));
        timer->async_wait([this, timer](const asio::error_code&) {
            work_.reset();
            io_.stop();
        });
    }

    DaemonOptions                                            options_;
    asio::io_context                                         io_;
    asio::steady_timer                                         readerExpiry_{io_};
    std::vector<Reader>                                        readers_;
    std::uint64_t                                              revision_ = 1, evicted_ = 0;
    std::deque<json>                                           journal_;
    json                                                       publishedDevices_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    asio::steady_timer                                       idleTimer_;
    link::TransportRegistry                                  registry_;
    std::shared_ptr<DeviceHub>                               hub_;
    std::shared_ptr<ControlServer>                           control_;
    link::Endpoint                                           endpoint_;
    std::string                                              token_;
    std::vector<json>                                        trusted_;
    std::map<std::string, DeviceRecord>                      records_;
    std::vector<std::shared_ptr<Waiter>>                     waiters_;
    std::vector<std::shared_ptr<PairingWaiter>>              pairingWaiters_;
    std::uint64_t                                            pairingGeneration_ = 0;
    std::deque<PairingOutcome>                               pairingHistory_;
    std::optional<PendingPairedConfirm>                      pendingPairedConfirm_;
    bool                                                     reopeningPairing_ = false;
    Clock::time_point                                        lastCall_{};
    std::int64_t                                             startedAt_ = 0;
    bool                                                     stopped_   = false;
    std::string                                              usbError_;
    // 最后声明、最先析构：工作线程投递回 io_ 的任务要在 io_ 之前结束
    std::unique_ptr<adb::ReverseKeeper>                      usb_;
};

} // namespace

std::unique_ptr<Daemon> Daemon::create(DaemonOptions options) {
    return std::make_unique<DaemonImpl>(std::move(options));
}

fs::path defaultHome(const std::function<std::optional<std::string>(std::string_view)>& env) {
    if (env) {
        if (const auto home = env("NLK_HOME"); home && !home->empty()) {
            return pathFromUtf8(*home);
        }
#ifdef _WIN32
        if (const auto local = env("LOCALAPPDATA"); local && !local->empty()) {
            return pathFromUtf8(*local) / "NetherLink";
        }
#elif defined(__APPLE__)
        if (const auto home = env("HOME"); home && !home->empty()) {
            return pathFromUtf8(*home) / "Library" / "Application Support" / "NetherLink";
        }
#else
        if (const auto home = env("HOME"); home && !home->empty()) {
            return pathFromUtf8(*home) / ".local" / "share" / "netherlink";
        }
#endif
    }
    return fs::temp_directory_path() / "NetherLink";
}

std::optional<DaemonInfo> readDaemonInfo(const fs::path& home) {
    const auto value = readJsonFile(home / "daemon.json");
    if (!value.is_object() || !value.value("port", json()).is_number_integer()) {
        return std::nullopt;
    }
    DaemonInfo info;
    info.pid     = value.value("pid", 0);
    info.port    = static_cast<std::uint16_t>(value.value("port", 0));
    info.token   = value.value("token", "");
    info.version = value.value("version", "");
    info.activity = value.value("activity", false);
    return info;
}

} // namespace nl::host
