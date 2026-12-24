#pragma once

#include "feed.hpp"
#include <RmlUi/Core.h>
#include <array>
#include <optional>

namespace nl::gui {

    // The scroll track is the full logical height. Its children are a bounded pool;
    // each cell owns one permanent text node, never parsed markup from a remote log.
    class VirtualList {
    public:
        enum class Kind { Logs, Runs };

    private:
        static constexpr std::size_t cellCount = 5; // stamp, head, tail, tag, source
        struct View {
            Rml::Element*                            row;
            std::array<Rml::ElementText*, cellCount> cells;
        };
        Kind              kind_;
        Rml::Element*     viewport_;
        Rml::Element*     track_;
        RowPool           pool_;
        std::vector<View> views_;
        std::size_t       heightRows_ = 0, removed_ = 0;
        int               pitch_          = 0;
        float             previousHeight_ = 0;
        float             anchored_       = 0;
        bool              follow_ = true, positionDirty_ = true, reveal_ = false;
        std::uint64_t     selected_ = 0;
        void              grow();
        void              bind(View& view, const Row& row);
        std::size_t       headOf(std::size_t index) const;

    public:
        std::size_t bindings = 0;
        Feed        data;
        VirtualList(Rml::Element* viewport, Kind kind);
        void follow(bool enabled) {
            follow_        = enabled;
            positionDirty_ = true;
        }
        bool       following() const { return follow_; }
        void       onScroll();
        void       resetFilter(std::string text, std::string level, std::string source);
        void       clear();
        const Row* select(Rml::Element* target);
        const Row* navigate(int delta);
        void       deselect() { selected_ = 0; }
        const Row* selected() const;
        // Visible position of the selected card's first row.
        std::optional<std::size_t> selectedIndex() const;
        // True when the row at this visible position belongs to the card above it.
        bool continued(std::size_t index) const;
        // Call after layout, then update the context again only when nodes changed.
        bool        sync(float dpi);
        void        prepare(float dpi);
        std::size_t views() const { return views_.size(); }
    };
} // namespace nl::gui
