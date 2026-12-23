#pragma once

#include "feed.hpp"
#include <RmlUi/Core.h>
#include <array>

namespace nl::gui {

    // The scroll track is the full logical height. Its children are a bounded pool;
    // each cell owns one permanent text node, never parsed markup from a remote log.
    class VirtualList {
        struct View {
            Rml::Element*                    row;
            std::array<Rml::ElementText*, 4> cells;
        };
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

    public:
        std::size_t bindings = 0;
        Feed        data;
        explicit VirtualList(Rml::Element* viewport);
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
        const Row* selected() const;
        // Call after layout, then update the context again only when nodes changed.
        bool        sync(float dpi);
        void        prepare(float dpi);
        std::size_t views() const { return views_.size(); }
    };
} // namespace nl::gui
