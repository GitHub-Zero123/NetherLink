#pragma once
#include <optional>
#include <string>

namespace nl::gui {

    // How one game log line is presented: "[ShopMod] UI registered: shop.main" becomes the
    // tag "ShopMod", the emphasised head "UI registered" and the dimmed tail ": shop.main".
    struct LogParts {
        std::string tag, head, tail;
    };
    LogParts splitLog(const std::string& text, bool error);

    // A Python traceback line: File "tests/a.py", line 42, in check
    struct Frame {
        std::string path, function;
        int         line = 0;
    };
    std::optional<Frame> traceFrame(const std::string& text);

    // Decides which lines belong to the same error card: indented lines below an error, and a
    // whole traceback up to and including the exception line that closes it.
    class ErrorGroups {
    public:
        bool continues(const std::string& level, const std::string& source, const std::string& text);
        void reset() { *this = {}; }

    private:
        std::string source_;
        bool        open_ = false, traceback_ = false;
    };

} // namespace nl::gui
