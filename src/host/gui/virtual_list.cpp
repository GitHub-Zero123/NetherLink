#include "virtual_list.hpp"
#include "log_text.hpp"
#include <cmath>

namespace nl::gui {
    namespace {
        std::string pixels(std::size_t px) { return std::to_string(px) + "px"; }
        // Cut on a UTF-8 boundary; only the detail pane needs the unabridged text.
        std::string clip(const std::string& text) {
            auto part = text.substr(0, 1024);
            if (part.size() < text.size())
                while (!part.empty() && (static_cast<unsigned char>(text[part.size()]) & 192) == 128) part.pop_back();
            return part;
        }
        bool toggle(Rml::Element* element, const char* name, bool on) {
            if (element->IsClassSet(name) == on) return false;
            element->SetClass(name, on);
            return true;
        }
    } // namespace

    VirtualList::VirtualList(Rml::Element* viewport, Kind kind)
    : kind_(kind),
      viewport_(viewport),
      track_(viewport->GetFirstChild()) {}

    void VirtualList::grow() {
        auto* doc = track_->GetOwnerDocument();
        View  item{};
        auto  row = doc->CreateElement("div");
        item.row  = row.get();
        row->SetClass("row", true);
        row->SetClass("hidden", true);
        row->SetAttribute("slot", int(views_.size()));
        std::size_t filled = 0;
        auto        cell   = [&](Rml::Element* parent, const char* name) {
            auto element = doc->CreateElement("div");
            element->SetClass(name, true);
            auto text            = doc->CreateTextNode("");
            item.cells[filled++] = static_cast<Rml::ElementText*>(text.get());
            element->AppendChild(std::move(text));
            parent->AppendChild(std::move(element));
        };
        cell(row.get(), "stamp");
        auto message = doc->CreateElement("div");
        message->SetClass("msg", true);
        cell(message.get(), "head");
        cell(message.get(), "tail");
        row->AppendChild(std::move(message));
        cell(row.get(), "tag");
        cell(row.get(), "source");
        track_->AppendChild(std::move(row));
        views_.push_back(item);
    }

    void VirtualList::bind(View& view, const Row& row) {
        std::array<std::string, cellCount> text;
        bool                               trace = false;
        if (kind_ == Kind::Runs) {
            text = {row.stamp.substr(0, 8), clip(row.text), "", row.level, row.source};
        } else if (row.cont) {
            const auto first = row.text.find_first_not_of(" \t");
            trace            = first != 0;
            if (const auto frame = traceFrame(row.text))
                text[1] = clip(frame->path + ":" + std::to_string(frame->line) + "  " + frame->function);
            else text[1] = clip(first == std::string::npos ? row.text : row.text.substr(first));
        } else {
            const auto parts = splitLog(clip(row.text), row.level == "ERROR");
            // The list is narrow, so the hour is left to the detail pane, and a bare
            // sequence number (a line without a session) says nothing to the reader.
            text = {
                row.stamp.size() >= 12 ? row.stamp.substr(3) : row.stamp,
                parts.head,
                parts.tail,
                parts.tag,
                row.source.starts_with('#') ? "" : row.source
            };
        }
        view.row->SetClass("bad", row.level == "ERROR");
        view.row->SetClass("warn", row.level == "WARN");
        view.row->SetClass("trace", trace);
        for (std::size_t i = 0; i < cellCount; ++i) view.cells[i]->SetText(text[i]);
    }

    void VirtualList::onScroll() {
        if (!pitch_ || positionDirty_) return;
        const float maxScroll = viewport_->GetScrollHeight() - viewport_->GetClientHeight();
        follow_               = viewport_->GetScrollTop() >= maxScroll - 1;
    }
    void VirtualList::resetFilter(std::string text, std::string level, std::string source) {
        if (data.filter(std::move(text), std::move(level), std::move(source))) {
            removed_       = 0;
            anchored_      = 0;
            positionDirty_ = true;
        }
    }
    void VirtualList::clear() {
        data.clear();
        selected_ = removed_ = 0;
        follow(true);
    }
    bool VirtualList::continued(std::size_t index) const {
        // A filter or the retention limit may have taken the row above away.
        return index > 0 && index < data.size() && data.at(index).cont && data.id(index - 1) + 1 == data.id(index);
    }
    std::size_t VirtualList::headOf(std::size_t index) const {
        while (continued(index)) --index;
        return index;
    }
    const Row* VirtualList::select(Rml::Element* target) {
        for (auto* e = target; e && e != viewport_; e = e->GetParentNode()) {
            if (e->GetParentNode() != track_) continue;
            auto n = static_cast<std::size_t>(e->GetAttribute<int>("slot", -1));
            if (n >= pool_.capacity()) break;
            auto slot = pool_.slot(n);
            if (!slot.id || slot.index >= data.size() || data.id(slot.index) != slot.id) break;
            selected_ = data.id(headOf(slot.index));
            viewport_->Focus();
            return navigate(0);
        }
        return nullptr;
    }
    std::optional<std::size_t> VirtualList::selectedIndex() const {
        const auto index = data.indexOf(selected_);
        if (index == data.size()) return std::nullopt;
        return index;
    }
    const Row* VirtualList::selected() const {
        const auto index = selectedIndex();
        return index ? &data.at(*index) : nullptr;
    }
    const Row* VirtualList::navigate(int delta) {
        if (!pitch_ || data.size() == 0) return nullptr;
        auto i = data.indexOf(selected_);
        if (i == data.size()) i = headOf(std::min(data.size() - 1, static_cast<std::size_t>(anchored_)));
        else if (delta > 0) {
            auto next = i + 1;
            while (continued(next)) ++next;
            if (next < data.size()) i = next;
        } else if (delta < 0 && i > 0) i = headOf(i - 1);
        selected_ = data.id(i);
        follow(false);
        // The detail pane can shrink the viewport after the click.
        // Wait until sync() knows the new height before revealing the selection.
        reveal_ = true;
        return &data.at(i);
    }
    void VirtualList::prepare(float dpi) {
        const int pitch = std::max(1, int(std::round(32 * dpi)));
        if (pitch_ != pitch || heightRows_ != data.size()) {
            if (pitch_ != pitch) pool_.invalidate();
            pitch_      = pitch;
            heightRows_ = data.size();
            // RmlUi clamps scroll offsets to the previous layout until Context::Update.
            track_->SetProperty("height", pixels(heightRows_ * pitch));
            positionDirty_ = true;
        }
    }
    bool VirtualList::sync(float) {
        const float height = viewport_->GetClientHeight();
        if (height <= 0) return false;
        bool      dirty = false;
        const int pitch = pitch_;
        if (height != previousHeight_ || positionDirty_ || data.removed() != removed_) {
            previousHeight_ = height;
            positionDirty_  = true;
            const auto lost = data.removed() - removed_;
            removed_        = data.removed();
            float scroll    = follow_ ? std::max(0.f, float(heightRows_ * pitch) - height)
                                      : std::max(0.f, (anchored_ - float(lost)) * pitch);
            if (reveal_ && !follow_) {
                const auto i = data.indexOf(selected_);
                if (i < data.size()) {
                    const auto top = static_cast<float>(i * pitch);
                    scroll         = std::clamp(scroll, top + std::min(0.f, pitch - height), top);
                }
            }
            reveal_ = false;
            viewport_->SetScrollTop(scroll);
            positionDirty_ = false;
            dirty          = true;
        }
        anchored_          = viewport_->GetScrollTop() / pitch;
        const auto visible = static_cast<std::size_t>(std::ceil(height / pitch));
        auto       count   = visible + RowPool::buffer * 2 + 1;
        while (views_.size() < count) {
            grow();
            dirty = true;
        }
        while (views_.size() > count) {
            track_->RemoveChild(views_.back().row);
            views_.pop_back();
            dirty = true;
        }
        pool_.update(
            data,
            static_cast<std::size_t>(anchored_),
            visible,
            [&](std::size_t i, std::size_t index, bool changed, const Row* row) {
                dirty   = true;
                auto& v = views_[i];
                v.row->SetClass("hidden", !row);
                if (!row) return;
                v.row->SetProperty("top", pixels(index * pitch_));
                v.row->SetProperty("height", pixels(pitch_));
                if (!changed) return;
                ++bindings;
                bind(v, *row);
            }
        );
        // Card shape and selection depend on neighbouring rows, which can arrive or leave later.
        for (std::size_t i = 0; i < views_.size() && i < pool_.capacity(); ++i) {
            const auto slot = pool_.slot(i);
            if (!slot.id || slot.index >= data.size()) continue;
            auto*      row = views_[i].row;
            dirty |= toggle(row, "cont", continued(slot.index));
            dirty |= toggle(row, "open", continued(slot.index + 1));
            dirty |= toggle(row, "picked", selected_ && data.id(headOf(slot.index)) == selected_);
        }
        return dirty;
    }
} // namespace nl::gui
