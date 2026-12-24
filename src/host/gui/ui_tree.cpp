#include "ui_tree.hpp"
#include <utility>

namespace nl::gui {

    void UiTree::clear() {
        nodes_.clear();
        stale_ = true;
    }
    void UiTree::reset() {
        clear();
        opened_.clear();
        folded_.clear();
    }
    std::size_t UiTree::find(const std::string& path) const {
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].control.path == path) return i;
        return none;
    }
    std::size_t UiTree::add(UiControl control) {
        Node node;
        auto slash = control.path.find_last_of('/');
        // In preorder the parent is one of the last nodes' ancestors, so this is short.
        while (slash != std::string::npos && node.parent == none) {
            const auto prefix = control.path.substr(0, slash);
            for (std::size_t i = nodes_.size(); i-- > 0;)
                if (nodes_[i].control.path == prefix) {
                    node.parent = i;
                    break;
                }
            slash = prefix.find_last_of('/');
        }
        // Without its parent a control keeps the whole path, so it can still be told apart.
        control.name = node.parent == none ? control.path
                                           : control.path.substr(nodes_[node.parent].control.path.size() + 1);
        if (node.parent != none) {
            node.depth = nodes_[node.parent].depth + 1;
            ++nodes_[node.parent].children;
        }
        node.control = std::move(control);
        nodes_.push_back(std::move(node));
        stale_ = true;
        return nodes_.size() - 1;
    }
    void UiTree::update(std::size_t i, UiControl control) {
        control.name       = nodes_.at(i).control.name;
        nodes_[i].control = std::move(control);
    }
    bool UiTree::open(std::size_t i) const {
        const auto& node = nodes_.at(i);
        if (opened_.contains(node.control.path)) return true;
        return !folded_.contains(node.control.path) && node.depth < openDepth;
    }
    void UiTree::open(std::size_t i, bool value) {
        const auto& path = nodes_.at(i).control.path;
        (value ? opened_ : folded_).insert(path);
        (value ? folded_ : opened_).erase(path);
        stale_ = true;
    }
    void UiTree::openAll(bool value) {
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].children) open(i, value);
    }
    void UiTree::reveal(std::size_t i) {
        for (auto p = nodes_.at(i).parent; p != none; p = nodes_[p].parent)
            if (!open(p)) open(p, true);
    }
    const std::vector<std::size_t>& UiTree::rows() const {
        if (!stale_) return rows_;
        stale_ = false;
        rows_.clear();
        std::vector<char> shown(nodes_.size(), 0);
        // Parents always precede their children.
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const auto p = nodes_[i].parent;
            shown[i]     = p == none || (shown[p] && open(p));
            if (shown[i]) rows_.push_back(i);
        }
        return rows_;
    }
    std::size_t UiTree::rowOf(std::size_t node) const {
        const auto& list = rows();
        for (std::size_t row = 0; row < list.size(); ++row)
            if (list[row] == node) return row;
        return none;
    }
    std::size_t UiTree::pick(double x, double y) const {
        auto   best = none;
        double area = 0;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const auto& c = nodes_[i].control;
            if (!c.hasBox || c.box[2] <= 0 || c.box[3] <= 0) continue;
            if (x < c.box[0] || y < c.box[1] || x >= c.box[0] + c.box[2] || y >= c.box[1] + c.box[3]) continue;
            const auto size = c.box[2] * c.box[3];
            if (best == none || size <= area) {
                best = i;
                area = size;
            }
        }
        return best;
    }

} // namespace nl::gui
