#pragma once
#include <array>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace nl::gui {

    // One control as reported by `ui tree`. Coordinates are in the game's UI canvas units.
    struct UiControl {
        std::string           path, name, type, label;
        std::array<double, 4> box{};
        std::array<int, 2>    center{};
        bool                  hasBox = false, hasCenter = false;
        std::optional<bool>   checked;
    };

    // The controls of one screen as a collapsible tree. Parents come from the path, so the
    // list may arrive in pages, or be a search result whose ancestors are missing.
    class UiTree {
    public:
        static constexpr std::size_t none = static_cast<std::size_t>(-1);
        // Deeper levels start folded so a large screen stays readable.
        static constexpr int openDepth = 3;

        struct Node {
            UiControl   control;
            std::size_t parent   = none;
            std::size_t children = 0;
            int         depth    = 0;
        };

        // Forgets the controls but remembers what the user folded, for the next read.
        void        clear();
        void        reset(); // another screen or device: forget that too
        std::size_t add(UiControl control);
        std::size_t size() const { return nodes_.size(); }
        const Node& node(std::size_t i) const { return nodes_.at(i); }
        void        update(std::size_t i, UiControl control);
        std::size_t find(const std::string& path) const;

        bool open(std::size_t i) const;
        void open(std::size_t i, bool value);
        void openAll(bool value);
        // Unfolds the ancestors so the control has a row.
        void reveal(std::size_t i);

        // Indices of the rows on screen, in tree order.
        const std::vector<std::size_t>& rows() const;
        std::size_t                     rowOf(std::size_t node) const;
        // The smallest control covering a point; among equals the one drawn last.
        std::size_t pick(double x, double y) const;

    private:
        std::vector<Node>                nodes_;
        std::set<std::string>            opened_, folded_;
        mutable std::vector<std::size_t> rows_;
        mutable bool                     stale_ = true;
    };

} // namespace nl::gui
