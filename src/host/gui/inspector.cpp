// The UI debugger page: a foldable control tree, the screenshot with the hovered and selected
// control outlined on it, and the properties of the selection.
#include "desktop.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>

namespace nl::gui {
    namespace {
        // Pages are fetched on their own up to here; beyond it each page walks a huge tree on
        // the phone, so the user asks for more.
        constexpr std::size_t autoLoad = 600;
        // Per level. Screens nest fifteen deep and more, so levels sit close together.
        constexpr int indent = 6;

        std::string escape(const std::string& s) { return Rml::StringUtilities::EncodeRml(s); }
        std::string field(const Json& obj, const char* name) {
            auto it = obj.find(name);
            return it != obj.end() && it->is_string() ? it->get<std::string>() : "";
        }
        UiControl parse(const Json& c) {
            UiControl control;
            control.path  = field(c, "path");
            control.type  = field(c, "type");
            control.label = field(c, "text");
            const auto box = c.find("box");
            if (box != c.end() && box->is_array() && box->size() == 4) {
                for (std::size_t i = 0; i < 4; ++i) control.box[i] = (*box)[i].get<double>();
                control.hasBox = true;
            }
            const auto center = c.find("center");
            if (center != c.end() && center->is_array() && center->size() == 2) {
                for (std::size_t i = 0; i < 2; ++i) control.center[i] = (*center)[i].get<int>();
                control.hasCenter = true;
            }
            const auto checked = c.find("checked");
            if (checked != c.end() && checked->is_boolean()) control.checked = checked->get<bool>();
            return control;
        }
        // Which of the small coloured marks stands for a control type.
        const char* mark(const std::string& type) {
            for (auto name : {"Button", "Toggle", "Dropdown", "Combox", "Slider", "SliderBox", "Joystick"})
                if (type == name) return "k-press";
            for (auto name : {"Label", "RichText"})
                if (type == name) return "k-text";
            for (auto name : {"Image", "ImageCycler"})
                if (type == name) return "k-image";
            for (auto name : {"EditBox", "MulLinesEdit"})
                if (type == name) return "k-input";
            for (auto name : {"ScrollView", "ScrollbarBox", "ScrollTrack", "StackPanel", "Grid", "StackGrid",
                              "CollectionPanel"})
                if (type == name) return "k-list";
            return "k-box";
        }
        std::string trim(double value) {
            char out[32];
            std::snprintf(out, sizeof(out), "%.2f", value);
            std::string s = out;
            while (s.back() == '0') s.pop_back();
            if (s.back() == '.') s.pop_back();
            return s;
        }
        std::string px(float n) { return std::to_string(static_cast<int>(n)) + "px"; }
        std::string percent(double part, double whole) { return trim(100 * part / whole) + "%"; }
        // The part of a control that is on the screen. Controls can sit far outside it, and the
        // renderer does not clip their outlines to the picture.
        std::optional<std::array<double, 4>> onCanvas(const UiControl& c, double width, double height) {
            if (!c.hasBox || width <= 0 || height <= 0) return std::nullopt;
            const double left = std::max(0.0, c.box[0]), top = std::max(0.0, c.box[1]);
            const double right = std::min(width, c.box[0] + c.box[2]), bottom = std::min(height, c.box[1] + c.box[3]);
            if (right <= left || bottom <= top) return std::nullopt;
            return std::array<double, 4>{left, top, right - left, bottom - top};
        }
    } // namespace

    void Desktop::resetInspector() {
        tree_.reset();
        screen_.clear();
        treeArgs_.clear();
        nextPage_ = -1;
        wantPage_ = false;
        dropPage_ = pageInFlight_;
        selected_ = hovered_ = UiTree::none;
        treeTotal_ = 0;
        canvasW_ = canvasH_ = 0;
        replacePreview({});
        treeHeader();
        treeDirty_ = propsDirty_ = true;
    }

    void Desktop::inspect(const Json& data, bool append) {
        std::string keep;
        if (!append) {
            if (selected_ != UiTree::none) keep = tree_.node(selected_).control.path;
            if (field(data, "screen") != screen_) tree_.reset();
            else tree_.clear();
            screen_         = field(data, "screen");
            selected_ = hovered_ = UiTree::none;
            const auto size = data.value("canvas", Json::array());
            canvasW_        = size.size() == 2 ? size[0].get<double>() : 0;
            canvasH_        = size.size() == 2 ? size[1].get<double>() : 0;
            aspect_         = !preview_.rgba.empty() && preview_.height ? double(preview_.width) / preview_.height
                            : canvasH_ > 0                              ? canvasW_ / canvasH_
                                                                        : 0;
            if (aspect_ > 0) {
                const std::string image =
                    preview_.rgba.empty() ? "" : "<img src='?device' style='position:absolute;width:100%;height:100%;'/>";
                el("canvas")->SetInnerRML(
                    "<div id='stage'>" + image
                    + "<div id='outlines'></div><div id='hoverBox' class='mark hidden'></div>"
                      "<div id='pickBox' class='mark hidden'></div><div id='markTag' class='hidden'></div></div>"
                );
                stageRect_ = {};
            }
            el("tree")->SetScrollTop(0);
        }
        for (const auto& c : data.at("controls")) tree_.add(parse(c));
        const auto count = data.find("count");
        treeTotal_       = count != data.end() && count->is_number() ? count->get<std::size_t>() : tree_.size();
        const auto next  = data.find("next");
        nextPage_        = next != data.end() && next->is_number_integer() ? next->get<int>() : -1;
        wantPage_        = nextPage_ >= 0 && !treeArgs_.empty() && tree_.size() < autoLoad;
        if (!keep.empty()) {
            selected_ = tree_.find(keep);
            if (selected_ != UiTree::none) {
                tree_.reveal(selected_);
                revealControl_ = selected_;
            }
        }
        renderOutlines();
        treeHeader();
        treeDirty_ = propsDirty_ = true;
    }

    // A single control read again keeps its place in the tree.
    void Desktop::refreshControl(const Json& control) {
        const auto at = tree_.find(field(control, "path"));
        if (at == UiTree::none) return;
        tree_.update(at, parse(control));
        treeDirty_ = propsDirty_ = true;
        renderOutlines();
        text("propStatus", "已刷新");
    }

    void Desktop::treeHeader() {
        std::string title = screen_.empty() ? "未读取" : screen_;
        if (tree_.size()) {
            title += "  ·  " + std::to_string(tree_.size());
            if (treeTotal_ > tree_.size()) title += " / " + std::to_string(treeTotal_);
        }
        text("nodeInfo", title);
        show("more", nextPage_ >= 0 && !wantPage_ && !pageInFlight_);
        show("foldAll", tree_.size() > 0);
    }

    // Continuation pages go out like background reads, so a click in the meantime still works.
    void Desktop::loadPage() {
        if (!wantPage_ || nextPage_ < 0 || treeArgs_.empty()) return;
        if (!bridge_ || bridge_->busy() || task_.running || target().empty()) return;
        auto args = treeArgs_;
        std::erase(args, "--shot"); // the picture came with the first page
        args.insert(args.end(), {"--offset", std::to_string(nextPage_)});
        if (!screen_.empty()) args.insert(args.end(), {"--screen", screen_});
        if (!bridge_->submit(std::move(args), device_)) return;
        wantPage_     = false;
        pageInFlight_ = quietInFlight_ = true;
    }

    void Desktop::renderOutlines() {
        auto* layer = doc_.GetElementById("outlines");
        if (!layer) return;
        std::string boxes;
        if (outlines_)
            for (std::size_t i = 0; i < tree_.size(); ++i)
                if (const auto b = onCanvas(tree_.node(i).control, canvasW_, canvasH_))
                    boxes += "<div class='outline' style='left:" + percent((*b)[0], canvasW_)
                           + ";top:" + percent((*b)[1], canvasH_) + ";width:" + percent((*b)[2], canvasW_)
                           + ";height:" + percent((*b)[3], canvasH_) + ";'></div>";
        layer->SetInnerRML(boxes);
    }

    void Desktop::selectControl(std::size_t control, bool reveal) {
        if (control >= tree_.size()) return;
        selected_ = control;
        tree_.reveal(control);
        if (reveal) revealControl_ = control;
        treeDirty_ = propsDirty_ = true;
        text("propStatus", "");
    }

    std::string Desktop::selectedPath() const {
        return selected_ == UiTree::none ? "" : tree_.node(selected_).control.path;
    }

    // What a tree row or a point on the picture stands for; returns the control, or none.
    bool Desktop::pointAt(Rml::Element* target, float x, float y, bool click) {
        auto* canvas  = el("canvas");
        auto* view    = el("tree");
        auto* track   = view->GetFirstChild();
        auto  found   = UiTree::none;
        bool  chevron = false, inside = false;
        for (auto* e = target; e; e = e->GetParentNode()) {
            if (e->IsClassSet("chev")) chevron = true;
            if (e->GetParentNode() == track) {
                const auto slot = static_cast<std::size_t>(e->GetAttribute<int>("slot", -1));
                if (slot < treeViews_.size() && treeViews_[slot].row < tree_.rows().size())
                    found = tree_.rows()[treeViews_[slot].row];
                inside = true;
                break;
            }
            if (e == canvas) {
                auto* stage = doc_.GetElementById("stage");
                if (stage && canvasW_ > 0 && stage->GetClientWidth() > 0 && stage->GetClientHeight() > 0) {
                    const auto origin = stage->GetAbsoluteOffset(Rml::BoxArea::Border);
                    found             = tree_.pick(
                        (x - origin.x) / stage->GetClientWidth() * canvasW_,
                        (y - origin.y) / stage->GetClientHeight() * canvasH_
                    );
                }
                inside = true;
                break;
            }
        }
        if (!click) {
            if (hovered_ != found) {
                hovered_   = found;
                treeDirty_ = true;
            }
            return false;
        }
        if (!inside || found == UiTree::none) return false;
        const bool onTree = view->Contains(target);
        if (onTree) view->Focus();
        actions_.push_back((chevron && onTree ? "ui:fold:" : onTree ? "ui:row:" : "ui:pick:") + std::to_string(found));
        return true;
    }

    bool Desktop::inspectorKey(Key key) {
        const auto& rows = tree_.rows();
        if (rows.empty()) return false;
        auto row = selected_ == UiTree::none ? UiTree::none : tree_.rowOf(selected_);
        if (key == Key::Up || key == Key::Down) {
            if (row == UiTree::none) row = 0;
            else if (key == Key::Up) row = row ? row - 1 : 0;
            else row = std::min(row + 1, rows.size() - 1);
            selectControl(rows[row], true);
            return true;
        }
        if ((key != Key::Left && key != Key::Right) || row == UiTree::none) return false;
        const auto  control = selected_;
        const auto& node    = tree_.node(control);
        if (key == Key::Left) {
            if (node.children && tree_.open(control)) tree_.open(control, false);
            else if (node.parent != UiTree::none) selectControl(node.parent, true);
        } else if (node.children) {
            if (!tree_.open(control)) tree_.open(control, true);
            else selectControl(control + 1, true); // the first child follows its parent
        }
        treeDirty_ = true;
        return true;
    }

    // Matches the .node rules: chevron, mark, name, label (capped) and type, 5dp apart.
    float Desktop::rowWidth(std::size_t control) const {
        const auto& node    = tree_.node(control);
        auto*       measure = el("nodeInfo"); // the same 12dp face as the rows
        auto        text    = [&](const std::string& s) {
            return static_cast<float>(Rml::ElementUtilities::GetStringWidth(measure, s));
        };
        float width = (4 + indent * node.depth + 14 + 5 + 8 + 5 + 5 + 12) * dpi_;
        width      += text(node.control.name) + text(node.control.type);
        if (!node.control.label.empty()) width += std::min(text(node.control.label), 200 * dpi_) + 5 * dpi_;
        return std::ceil(width);
    }

    void Desktop::scrollTree(float wheel) {
        auto* view = el("tree");
        view->SetScrollLeft(view->GetScrollLeft() + wheel * 60 * dpi_);
    }

    // Like the log list: only the rows in view exist, and they are reused while scrolling.
    void Desktop::syncTree() {
        auto*       view  = el("tree");
        auto*       track = view->GetFirstChild();
        const auto& rows  = tree_.rows();
        const int   pitch = std::max(1, static_cast<int>(std::round(22 * dpi_)));
        const float height = view->GetClientHeight();
        if (height <= 0) return;
        bool       dirty = false;
        const auto count = static_cast<std::size_t>(std::ceil(height / pitch)) + 9;
        while (treeViews_.size() < count) {
            TreeRow item;
            auto    row = doc_.CreateElement("div");
            item.element = row.get();
            row->SetClass("node", true);
            row->SetClass("hidden", true); // until bind() gives it a control
            row->SetAttribute("slot", static_cast<int>(treeViews_.size()));
            row->SetInnerRML("<div class='chev'><img sprite='right'/></div><div class='kind'></div>"
                             "<div class='name'></div><div class='label'></div><div class='type'></div>");
            // An empty string in markup makes no text node, so add the ones bind() writes to.
            for (int i = 2; i < 5; ++i) row->GetChild(i)->AppendChild(doc_.CreateTextNode(""));
            track->AppendChild(std::move(row));
            treeViews_.push_back(item);
            treeDirty_ = true;
        }
        while (treeViews_.size() > count) {
            track->RemoveChild(treeViews_.back().element);
            treeViews_.pop_back();
            treeDirty_ = true;
        }
        if (treeDirty_) {
            show("treeHint", rows.empty());
            // Only the rows in view exist, so the sideways extent is measured from the model.
            float widest = 0;
            for (const auto control : rows) widest = std::max(widest, rowWidth(control));
            track->SetProperty("width", px(std::max(widest, view->GetClientWidth() - std::round(8 * dpi_))));
            track->SetProperty("height", px(static_cast<float>(rows.size() * pitch)));
            context_.Update(); // RmlUi clamps scroll offsets to the previous layout
            dirty = true;
        }
        if (revealControl_ != UiTree::none) {
            const auto row = tree_.rowOf(revealControl_);
            if (row != UiTree::none) {
                const float top = static_cast<float>(row * pitch);
                view->SetScrollTop(std::clamp(view->GetScrollTop(), top + std::min(0.f, pitch - height), top));
                // Sideways only if some of the row is out of sight; a little of the parents stays.
                const float start = std::round(indent * tree_.node(revealControl_).depth * dpi_);
                const float left  = view->GetScrollLeft();
                if (start < left || rowWidth(revealControl_) > left + view->GetClientWidth())
                    view->SetScrollLeft(std::max(0.f, start - std::round(48 * dpi_)));
                dirty = true;
            }
            revealControl_ = UiTree::none;
        }
        const auto top   = static_cast<std::size_t>(view->GetScrollTop() / pitch);
        const auto first = std::min(top > 4 ? top - 4 : 0, rows.size());
        for (std::size_t offset = 0; offset < count; ++offset) {
            const auto index = first + offset;
            auto&      item  = treeViews_[index % count];
            auto*      row   = item.element;
            if (index >= rows.size()) {
                if (item.row != UiTree::none) {
                    item.row = UiTree::none;
                    row->SetClass("hidden", true);
                    dirty = true;
                }
                continue;
            }
            if (item.row == index && !treeDirty_) continue;
            item.row            = index;
            dirty               = true;
            const auto  control = rows[index];
            const auto& node    = tree_.node(control);
            row->SetClass("hidden", false);
            row->SetClass("picked", control == selected_);
            row->SetClass("hover", control == hovered_);
            row->SetProperty("top", px(static_cast<float>(index * pitch)));
            row->SetProperty("height", px(static_cast<float>(pitch)));
            row->SetProperty("padding-left", std::to_string(4 + indent * node.depth) + "dp");
            auto* chevron = row->GetChild(0);
            chevron->SetClass("leaf", !node.children);
            chevron->GetFirstChild()->SetAttribute("sprite", node.children && tree_.open(control) ? "down" : "right");
            row->GetChild(1)->SetClassNames(std::string("kind ") + mark(node.control.type));
            const std::string cells[] = {node.control.name, node.control.label, node.control.type};
            for (int i = 0; i < 3; ++i)
                static_cast<Rml::ElementText*>(row->GetChild(2 + i)->GetFirstChild())->SetText(cells[i]);
        }
        treeDirty_ = false;
        if (dirty) context_.Update();
    }

    void Desktop::syncMarks() {
        if (!doc_.GetElementById("stage")) return;
        auto visible = [&](std::size_t control) {
            return control == UiTree::none ? std::nullopt : onCanvas(tree_.node(control).control, canvasW_, canvasH_);
        };
        auto place = [&](const char* id, std::size_t control) {
            auto*      box = el(id);
            const auto b   = visible(control);
            box->SetClass("hidden", !b);
            if (!b) return;
            box->SetProperty("left", percent((*b)[0], canvasW_));
            box->SetProperty("top", percent((*b)[1], canvasH_));
            box->SetProperty("width", percent((*b)[2], canvasW_));
            box->SetProperty("height", percent((*b)[3], canvasH_));
        };
        place("pickBox", selected_);
        place("hoverBox", hovered_ == selected_ ? UiTree::none : hovered_);
        // The tag names what the pointer is over, or else the selection.
        const auto tagged = hovered_ != UiTree::none ? hovered_ : selected_;
        auto*      tag    = el("markTag");
        const auto shown  = visible(tagged);
        tag->SetClass("hidden", !shown);
        if (!shown) return;
        const auto& c = tree_.node(tagged).control;
        const auto& b = *shown;
        text("markTag", c.name.substr(c.name.find_last_of('/') + 1) + "  " + trim(c.box[2]) + " × " + trim(c.box[3]));
        auto*       stage = el("stage");
        const float sw = stage->GetClientWidth(), sh = stage->GetClientHeight();
        const float tw = tag->GetOffsetWidth(), th = tag->GetOffsetHeight();
        const float left = static_cast<float>(b[0] / canvasW_) * sw;
        float       top  = static_cast<float>(b[1] / canvasH_) * sh - th;
        if (top < 0) top = std::min(sh - th, static_cast<float>((b[1] + b[3]) / canvasH_) * sh);
        tag->SetProperty("left", px(std::clamp(left, 0.f, std::max(0.f, sw - tw))));
        tag->SetProperty("top", px(std::max(0.f, top)));
    }

    void Desktop::syncProperties() {
        if (!propsDirty_) return;
        propsDirty_        = false;
        const bool chosen = selected_ != UiTree::none;
        show("propActions", chosen);
        show("propHint", !chosen);
        if (!chosen) {
            text("propName", "属性");
            text("propType", "");
            text("propStatus", "");
            el("propRows")->SetInnerRML("");
            return;
        }
        const auto& node = tree_.node(selected_);
        const auto& c    = node.control;
        text("propName", c.name.substr(c.name.find_last_of('/') + 1));
        text("propType", c.type);
        std::string rows;
        auto        row = [&](const char* key, const std::string& value) {
            rows += "<div class='prop'><div class='k'>" + std::string(key) + "</div><div class='v'>" + escape(value)
                  + "</div></div>";
        };
        if (!c.label.empty()) row("文字", c.label);
        row("路径", c.path);
        if (c.hasBox) {
            row("位置", trim(c.box[0]) + ", " + trim(c.box[1]));
            row("尺寸", trim(c.box[2]) + " × " + trim(c.box[3]));
        }
        if (c.hasCenter) row("点击点", std::to_string(c.center[0]) + ", " + std::to_string(c.center[1]));
        else row("点击点", "不在可视区域内");
        if (c.checked) row("开关状态", *c.checked ? "开" : "关");
        row("层级 / 子控件", std::to_string(node.depth) + " / " + std::to_string(node.children));
        el("propRows")->SetInnerRML(rows);
    }

    // The picture keeps the phone's aspect ratio; the properties get what height is left.
    void Desktop::fitStage() {
        auto* stage = doc_.GetElementById("stage");
        auto* canvas = el("canvas");
        auto* view   = el("view");
        if (view->GetClientHeight() <= 0) return;
        const float inset = std::round(8 * dpi_);
        float       wanted = std::round(160 * dpi_);
        if (stage && aspect_ > 0) {
            const float cw = canvas->GetClientWidth() - 2 * inset;
            wanted         = std::min(std::floor(float(cw / aspect_)) + 2 * inset, view->GetClientHeight() * 0.62f);
        }
        if (std::abs(canvas->GetOffsetHeight() - wanted) >= 1) {
            canvas->SetProperty("height", px(wanted));
            context_.Update();
        }
        if (!stage || aspect_ <= 0) return;
        const float cw = canvas->GetClientWidth() - 2 * inset, ch = canvas->GetClientHeight() - 2 * inset;
        if (cw <= 0 || ch <= 0) return;
        const float w = std::floor(std::min(cw, float(ch * aspect_))), h = std::floor(float(w / aspect_));
        const std::array<float, 4> rect{std::floor(inset + (cw - w) / 2), std::floor(inset + (ch - h) / 2), w, h};
        if (rect == stageRect_) return;
        stageRect_ = rect;
        stage->SetProperty("left", px(rect[0]));
        stage->SetProperty("top", px(rect[1]));
        stage->SetProperty("width", px(w));
        stage->SetProperty("height", px(h));
        context_.Update();
    }

    void Desktop::syncInspector() {
        fitStage();
        syncTree();
        syncProperties();
        syncMarks();
        context_.Update();
    }
} // namespace nl::gui
