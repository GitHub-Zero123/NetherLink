#include "log_output.hpp"

#include "netherlink/host/local_machine.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <regex>

namespace nl::cli {
namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr std::size_t kMaxLines = 50;
constexpr std::size_t kMaxBytes = 8 * 1024;

std::string encode(const json& record) {
    return record.dump(-1, ' ', false, json::error_handler_t::replace);
}

bool fitsInline(const json& records) {
    if (records.size() > kMaxLines) {
        return false;
    }
    std::size_t lines = records.size(), bytes = 0;
    for (const auto& record : records) {
        const auto& text = record.at("text").get_ref<const std::string&>();
        if (text.size() > kMaxBytes) {
            return false;
        }
        lines += static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
        bytes += encode(record).size() + 1;
        if (lines > kMaxLines || bytes > kMaxBytes) {
            return false;
        }
    }
    return true;
}

} // namespace

// 只回收本工具命名的普通文件。不递归，不跟随日志目录或文件符号链接。
void pruneLogs(const fs::path& home) {
    const auto dir = home / "cache" / "logs";
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(dir, ec))) {
        return;
    }
    const auto cutoff = fs::file_time_type::clock::now() - 24h;
    static const std::regex name(R"(nlk-[0-9a-f]{32}\.jsonl)");
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code error;
        const auto filename = it->path().filename().u8string();
        if (fs::is_regular_file(it->symlink_status(error)) &&
            std::regex_match(std::string(filename.begin(), filename.end()), name) &&
            it->last_write_time(error) < cutoff && !error) {
            fs::remove(it->path(), error);
        }
    }
}

Result<CommandOutcome> deliverLogs(CommandOutcome outcome, const fs::path& home, std::string_view mode) {
    auto& data = outcome.failure ? outcome.details.data : outcome.data;
    const bool single = data.contains("line");
    const char* key = outcome.failure ? "recent" : single ? "line" : "lines";
    if (!data.contains(key)) {
        return outcome;
    }
    const auto one = single ? json::array({data.at(key)}) : json(nullptr);
    const auto& records = single ? one : data.at(key);
    data["count"] = records.size();
    if (mode == "inline" || (mode == "auto" && fitsInline(records))) {
        data["mode"] = "inline";
        return outcome;
    }

    const auto dir = fs::absolute(home / "cache" / "logs");
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec || !fs::is_directory(fs::symlink_status(dir, ec))) {
        return makeError(ErrorCode::internal_error, "Cannot create the log cache directory", "Check NLK_HOME or use --mode inline");
    }
    const auto path = dir / ("nlk-" + host::randomHex(16) + ".jsonl");
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        return makeError(ErrorCode::internal_error, "Cannot open the log cache file", "Check NLK_HOME or use --mode inline");
    }
    std::size_t bytes = 0;
    for (const auto& record : records) {
        const auto line = encode(record);
        file << line << '\n';
        bytes += line.size() + 1;
    }
    file.close();
    if (!file) {
        fs::remove(path, ec);
        return makeError(ErrorCode::internal_error, "Cannot write the log cache file", "Check free disk space");
    }
    const auto utf8 = path.u8string();
    data.erase(key);
    data["mode"] = "file";
    data["file"] = std::string(utf8.begin(), utf8.end());
    data["bytes"] = bytes;
    data["hint"] = "Search the JSONL file or read a small slice. Auto-cleaned by the next nlk logs after 24h.";
    if (outcome.failure) {
        outcome.failure->hint = "Recent logs: " + data["file"].get<std::string>() + ". " + data["hint"].get<std::string>();
    }
    return outcome;
}

} // namespace nl::cli
