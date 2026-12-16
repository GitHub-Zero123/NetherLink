#pragma once

#include "netherlink/common/error.hpp"

#include <optional>
#include <regex>
#include <string>
#include <utility>

namespace nl::host {

// 普通读取在 CLI 过滤；等待时必须在 daemon 内先过滤再判断命中，不能跳过后续有效记录。
struct LogFilter {
    std::string literal;
    std::optional<std::regex> include;
    std::optional<std::regex> exclude;

    static Result<LogFilter> compile(std::string literal, const std::optional<std::string>& keep,
                                     const std::optional<std::string>& drop) {
        LogFilter filter;
        filter.literal = std::move(literal);
        const char* option = "--regex";
        try {
            if (keep) {
                filter.include.emplace(*keep, std::regex::ECMAScript);
            }
            option = "--exclude";
            if (drop) {
                filter.exclude.emplace(*drop, std::regex::ECMAScript);
            }
        } catch (const std::regex_error& error) {
            return makeError(ErrorCode::invalid_argument, std::string("Invalid ") + option + ": " + error.what());
        }
        return filter;
    }

    bool accepts(const std::string& text) const {
        return text.find(literal) != std::string::npos && (!include || std::regex_search(text, *include)) &&
               (!exclude || !std::regex_search(text, *exclude));
    }
};

} // namespace nl::host
