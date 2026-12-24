#include "log_text.hpp"
#include <nlohmann/json.hpp>
#include <charconv>

namespace nl::gui {
    namespace {
        constexpr std::size_t kTagLimit = 32;

        std::string trimRight(std::string s) {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\n' || s.back() == '\t'))
                s.pop_back();
            return s;
        }
        // The engine prefixes its lines: "[2026-12-24 01:17:04,888] [INFO][Engine] message". The
        // list has its own time column and shows severity by colour, so both are dropped.
        void stripEnginePrefix(std::string& s) {
            const auto skip = [&](std::size_t length) {
                const auto next = s.find_first_not_of(' ', length);
                s               = next == std::string::npos ? std::string() : s.substr(next);
            };
            if (s.size() > 25 && s[0] == '[' && s[5] == '-' && s[8] == '-' && s[11] == ' ' && s[14] == ':'
                && s.find(']') == 24)
                skip(25);
            for (const std::string_view level : {"[DEBUG]", "[INFO]", "[WARNING]", "[WARN]", "[ERROR]", "[CRITICAL]"})
                if (s.starts_with(level)) {
                    skip(level.size());
                    break;
                }
        }
        bool opensTraceback(const std::string& s) {
            const auto first = s.find_first_not_of(" \t");
            return first != std::string::npos && s.compare(first, 9, "Traceback") == 0;
        }
        // Where the dimmed part starts: ": value", " from source" or the first " key=value".
        std::size_t detailStart(const std::string& s) {
            auto at = std::min(s.find(": "), s.find(" from "));
            if (const auto equals = s.find('='); equals != std::string::npos) {
                const auto space = s.rfind(' ', equals);
                if (space != std::string::npos) at = std::min(at, space);
            }
            return at;
        }
    } // namespace

    LogParts splitLog(const std::string& text, bool error) {
        LogParts parts;
        auto     rest = trimRight(text);
        stripEnginePrefix(rest);
        if (!rest.empty() && rest.front() == '[') {
            const auto end = rest.find(']');
            if (end != std::string::npos && end > 1 && end <= kTagLimit
                && (end + 1 == rest.size() || rest[end + 1] == ' ')) {
                parts.tag = rest.substr(1, end - 1);
                const auto body = rest.find_first_not_of(' ', end + 1);
                rest            = body == std::string::npos ? std::string() : rest.substr(body);
            }
        }
        // Test results are JSON; show the case name and its verdict.
        if (parts.tag == "NL_TEST") {
            const auto result = nlohmann::json::parse(rest, nullptr, false);
            if (result.is_object() && result.contains("case") && result["case"].is_string()) {
                parts.head = result["case"].get<std::string>();
                if (result.contains("ok") && result["ok"].is_boolean())
                    parts.tail = result["ok"].get<bool>() ? "  ok: true" : "  ok: false";
                return parts;
            }
        }
        const auto at = error ? std::string::npos : detailStart(rest);
        if (at == std::string::npos || at == 0) parts.head = rest;
        else {
            parts.head = rest.substr(0, at);
            parts.tail = rest.substr(at);
        }
        return parts;
    }

    std::optional<Frame> traceFrame(const std::string& text) {
        const auto start = text.find_first_not_of(" \t");
        if (start == std::string::npos || text.compare(start, 6, "File \"") != 0) return {};
        const auto open  = start + 6;
        const auto close = text.find("\", line ", open);
        if (close == std::string::npos) return {};
        Frame frame;
        frame.path             = text.substr(open, close - open);
        const auto* digits     = text.data() + close + 8;
        const auto [end, fail] = std::from_chars(digits, text.data() + text.size(), frame.line);
        if (fail != std::errc{} || frame.path.empty()) return {};
        const auto rest = static_cast<std::size_t>(end - text.data());
        if (text.compare(rest, 5, ", in ") == 0) frame.function = trimRight(text.substr(rest + 5));
        return frame;
    }

    bool ErrorGroups::continues(const std::string& level, const std::string& source, const std::string& text) {
        if (level != "ERROR") {
            open_ = false;
            return false;
        }
        const bool indented = !text.empty() && (text.front() == ' ' || text.front() == '\t');
        const bool opens = opensTraceback(text);
        if (open_ && source == source_ && (indented || traceback_ || opens)) {
            if (opens) traceback_ = true;
            else if (!indented) traceback_ = false; // the exception line ends the traceback
            return true;
        }
        open_      = true;
        source_    = source;
        traceback_ = opens;
        return false;
    }

} // namespace nl::gui
