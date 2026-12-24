#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <string>
#include <vector>

namespace nl::gui {

    struct Row {
        std::string stamp, level, source, text;
        bool        cont = false; // shown as part of the error card opened by an earlier row
        std::size_t bytes() const { return stamp.size() + level.size() + source.size() + text.size(); }
    };

    // Model indices are stable serials, not positions in the filtered or retained window.
    class Feed {
    public:
        static constexpr std::size_t maxRows  = 100'000;
        static constexpr std::size_t maxBytes = 32 * 1024 * 1024;

        void append(Row row) {
            const auto id  = first_ + rows_.size();
            bytes_        += row.bytes();
            rows_.push_back(std::move(row));
            include(rows_.back(), id);
            while (rows_.size() > maxRows || bytes_ > maxBytes) {
                if (!visible_.empty() && visible_.front() == first_) {
                    visible_.pop_front();
                    ++removed_;
                }
                if (counted(rows_.front()) && inScope(rows_.front())) --errors_;
                bytes_ -= rows_.front().bytes();
                ++first_;
                rows_.pop_front();
            }
        }
        void clear() {
            first_ += rows_.size();
            bytes_ = errors_ = removed_ = 0;
            rows_.clear();
            visible_.clear();
        }
        bool filter(std::string text, std::string level, std::string source) {
            if (text == text_ && level == level_ && source == source_) return false;
            text_   = std::move(text);
            level_  = std::move(level);
            source_ = std::move(source);
            visible_.clear();
            removed_ = errors_ = 0;
            for (std::size_t i = 0; i < rows_.size(); ++i) include(rows_[i], first_ + i);
            return true;
        }
        bool          filtered() const { return !text_.empty() || !source_.empty() || !level_.empty(); }
        std::size_t   size() const { return visible_.size(); }
        std::size_t   errors() const { return errors_; }
        std::size_t   removed() const { return removed_; }
        std::uint64_t id(std::size_t index) const { return visible_.at(index); }
        std::size_t   indexOf(std::uint64_t id) const {
            auto it = std::lower_bound(visible_.begin(), visible_.end(), id);
            return it != visible_.end() && *it == id ? static_cast<std::size_t>(it - visible_.begin()) : size();
        }
        const Row& at(std::size_t index) const { return rows_.at(id(index) - first_); }

    private:
        bool inScope(const Row& row) const {
            return (source_.empty() || row.source == source_)
                && (text_.empty() || row.text.find(text_) != std::string::npos);
        }
        static bool counted(const Row& row) { return row.level == "ERROR" && !row.cont; }
        // Error shortcut counts the current session/query independently of severity.
        void include(const Row& row, std::uint64_t id) {
            if (!inScope(row)) return;
            if (counted(row)) ++errors_;
            if (level_.empty() || row.level == level_) visible_.push_back(id);
        }
        std::deque<Row>           rows_;
        std::deque<std::uint64_t> visible_;
        std::uint64_t             first_ = 1;
        std::size_t               bytes_ = 0, errors_ = 0, removed_ = 0;
        std::string               text_, level_, source_;
    };

    // Ring of fixed-height view slots. A scroll of one row only rebinds the entering row.
    // Offset the ring by the eviction count so trimming the head preserves existing bindings.
    class RowPool {
    public:
        static constexpr std::size_t buffer = 4;
        struct Slot {
            std::uint64_t id    = 0;
            std::size_t   index = 0;
        };
        template <class Bind>
        void update(const Feed& feed, std::size_t top, std::size_t inView, Bind bind) {
            const auto count = inView + 2 * buffer + 1;
            slots_.resize(count);
            const auto start = std::min(top > buffer ? top - buffer : 0, feed.size());
            for (std::size_t offset = 0; offset < count; ++offset) {
                const auto index = start + offset;
                const auto slot  = (feed.removed() + index) % count;
                auto&      old   = slots_[slot];
                const auto id    = index < feed.size() ? feed.id(index) : 0;
                if (old.id != id || (id && old.index != index)) {
                    const bool changed = old.id != id;
                    old                = {id, index};
                    bind(slot, index, changed, id ? &feed.at(index) : nullptr);
                }
            }
        }
        std::size_t capacity() const { return slots_.size(); }
        const Slot& slot(std::size_t i) const { return slots_.at(i); }
        void        invalidate() { slots_.clear(); }

    private:
        std::vector<Slot> slots_;
    };
} // namespace nl::gui
