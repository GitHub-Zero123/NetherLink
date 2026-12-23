#include "virtual_list.hpp"
#include <cmath>

namespace nl::gui {
    namespace {
        std::string pixels(std::size_t px) { return std::to_string(px) + "px"; }
    } // namespace

    VirtualList::VirtualList(Rml::Element* viewport) : viewport_(viewport), track_(viewport->GetFirstChild()) {}

    void VirtualList::grow() {
        auto* doc = track_->GetOwnerDocument();
        View  item{};
        auto  row = doc->CreateElement("div");
        item.row  = row.get();
        row->SetClass("row", true);
        row->SetClass("hidden", true);
        row->SetAttribute("slot", int(views_.size()));
        int i = 0;
        for (auto name : {"stamp", "level", "source", "message"}) {
            auto cell = doc->CreateElement("div");
            cell->SetClass(name, true);
            auto text       = doc->CreateTextNode("");
            item.cells[i++] = static_cast<Rml::ElementText*>(text.get());
            cell->AppendChild(std::move(text));
            row->AppendChild(std::move(cell));
        }
        track_->AppendChild(std::move(row));
        views_.push_back(item);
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
    const Row* VirtualList::select(Rml::Element* target) {
        for (auto* e = target; e && e != viewport_; e = e->GetParentNode()) {
            if (e->GetParentNode() != track_) continue;
            auto n = static_cast<std::size_t>(e->GetAttribute<int>("slot", -1));
            if (n >= pool_.capacity()) break;
            auto slot = pool_.slot(n);
            if (!slot.id || slot.index >= data.size() || data.id(slot.index) != slot.id) break;
            selected_ = slot.id;
            viewport_->Focus();
            return navigate(0);
        }
        return nullptr;
    }
    const Row* VirtualList::selected() const {
        const auto index = data.indexOf(selected_);
        return index == data.size() ? nullptr : &data.at(index);
    }
    const Row* VirtualList::navigate(int delta) {
        if (!pitch_ || data.size() == 0) return nullptr;
        auto i = data.indexOf(selected_);
        if (i == data.size()) i = std::min(data.size() - 1, static_cast<std::size_t>(anchored_));
        else
            i = static_cast<std::size_t>(std::clamp(static_cast<int>(i) + delta, 0, static_cast<int>(data.size() - 1)));
        selected_ = data.id(i);
        for (std::size_t j = 0; j < views_.size(); ++j)
            views_[j].row->SetClass("picked", pool_.slot(j).id == selected_);
        follow(false);
        // The detail pane can shrink the viewport after the click.
        // Wait until sync() knows the new height before revealing the selection.
        reveal_ = true;
        return &data.at(i);
    }
    void VirtualList::prepare(float dpi) {
        const int pitch = std::max(1, int(std::round(25 * dpi)));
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
                v.row->SetClass("picked", data.id(index) == selected_);
                v.row->SetClass("bad", row->level == "ERROR");
                v.row->SetClass("warn", row->level == "WARN");
                v.cells[0]->SetText(row->stamp);
                v.cells[1]->SetText(row->level);
                v.cells[2]->SetText(row->source);
                // Only the selected row needs its unabridged text in the detail pane.
                auto text = row->text.substr(0, 1024);
                if (text.size() < row->text.size())
                    while (!text.empty() && (static_cast<unsigned char>(row->text[text.size()]) & 192) == 128)
                        text.pop_back();
                v.cells[3]->SetText(text);
            }
        );
        return dirty;
    }
} // namespace nl::gui
