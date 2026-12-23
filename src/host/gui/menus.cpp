#include "desktop.hpp"

#include <algorithm>
#include <cmath>

namespace nl::gui {

    void Desktop::closeMenu() {
        if (menuAnchor_.empty()) return;
        el(menuAnchor_)->SetClass("active", false);
        menuAnchor_.clear();
        menuItems_.clear();
        menuCursor_ = -1;
        show("popup", false);
    }

    void Desktop::dismissPopups() {
        closeMenu();
        show("choices", false);
    }

    void Desktop::toggleMenu(const std::string& anchor) {
        const bool wasOpen = anchor == menuAnchor_;
        dismissPopups();
        if (wasOpen) return;
        auto* button = el(anchor);
        button->Focus();
        button->SetClass("active", true);
        menuAnchor_       = anchor;
        int         width = 204;
        std::string title;
        if (anchor == "theme") {
            title      = "外观";
            menuItems_ = {
                {"跟随系统", "theme:system", "system", "", workspace_.theme == "system"},
                {"浅色", "theme:light", "light", "", workspace_.theme == "light"},
                {"深色", "theme:dark", "dark", "", workspace_.theme == "dark"}
            };
        } else if (anchor == "devices") {
            title = devices_.empty() ? "没有已配对的设备" : "调试设备";
            width = 284;
            for (const auto& d : devices_) {
                auto id   = d.at("id").get<std::string>();
                auto name = d.value("name", id);
                if (devices_.size() > 1) name += " · " + id.substr(0, 6);
                std::string detail = d.value("online", false) ? "在线" : "离线";
                if (detail == "在线" && d.contains("game")) {
                    const auto& game = d["game"];
                    if (game.contains("world_id") && game["world_id"].is_string())
                        detail = game["world_id"].get<std::string>();
                }
                menuItems_.push_back({name, "target:" + id, "phone", detail, id == device_});
            }
            menuItems_.push_back({"刷新设备", "reloadDevices", "refresh", ""});
            menuItems_.push_back({"配对新设备", "pair", "add", ""});
        } else if (anchor == "pageMenu") {
            title      = "工作页";
            menuItems_ = {
                {"日志", "tab0", "logs", "Alt 2", page_ == 0},
                {"UI 调试", "tab1", "inspect", "Alt 5", page_ == 1},
                {"代码执行", "tab2", "code", "Alt 6", page_ == 2},
                {"性能调试", "tab3", "performance", "Alt 3", page_ == 3},
                {"运行记录", "tab4", "runs", "Alt 4", page_ == 4}
            };
        } else {
            title      = "设备操作";
            width      = 212;
            menuItems_ = {{"设备状态", "do:status", "phone", ""}, {"存档列表", "do:list", "folder", ""}};
            if (workspace_.current()) {
                menuItems_.push_back({"检查同步差异", "do:check", "search", ""});
                menuItems_.push_back({"指定模块热更…", "specifyModules", "code", ""});
                menuItems_.push_back({"重载资源并重进", "do:addons", "environment", ""});
                menuItems_.push_back({"重进当前存档", "do:world", "refresh", ""});
                menuItems_.push_back({"停止游戏", "do:stop", "stop", ""});
            }
        }

        auto        encode = [](const std::string& s) { return Rml::StringUtilities::EncodeRml(s); };
        std::string rml    = "<div class='menu-title'>" + title + "</div>";
        for (std::size_t i = 0; i < menuItems_.size(); ++i) {
            const auto& entry = menuItems_[i];
            rml += "<button class='menu-item" + std::string(entry.checked ? " checked" : "") + "' id='menuItem"
                 + std::to_string(i) + "'>";
            if (anchor == "theme") {
                rml += "<div class='swatch " + entry.icon + "'><div/></div>";
            } else rml += "<img class='glyph' sprite='" + entry.icon + "'/>";
            rml += "<div class='grow'>" + encode(entry.label) + "</div>";
            if (!entry.hint.empty()) rml += "<div class='menu-hint'>" + encode(entry.hint) + "</div>";
            if (entry.checked) rml += "<img class='glyph tick' sprite='check'/>";
            rml += "</button>";
        }

        auto*       popup = el("popup");
        const auto  pos   = button->GetAbsoluteOffset(Rml::BoxArea::Border);
        const auto  size  = context_.GetDimensions();
        const float w = width * dpi_, h = std::min(369.f, 45.f + 36.f * menuItems_.size()) * dpi_;
        const bool  toSide = anchor == "moreActions";
        const float x = toSide ? (workspace_.right ? pos.x - w - 6 * dpi_ : pos.x + button->GetOffsetWidth() + 6 * dpi_)
                               : pos.x + button->GetOffsetWidth() - w;
        const float y = toSide ? pos.y : pos.y + button->GetOffsetHeight() + 6 * dpi_;
        auto        px = [](float n) { return std::to_string(std::lround(n)) + "px"; };
        popup->SetProperty("left", px(std::clamp(x, 6 * dpi_, std::max(6 * dpi_, size.x - w - 6 * dpi_))));
        popup->SetProperty("top", px(std::clamp(y, 6 * dpi_, std::max(6 * dpi_, size.y - h - 6 * dpi_))));
        popup->SetProperty("width", px(w));
        popup->SetInnerRML(rml);
        popup->SetScrollTop(0);
        show("popup", true);
    }

    bool Desktop::menuKey(WPARAM key) {
        if (menuAnchor_.empty()) return false;
        if (key == VK_ESCAPE || key == VK_TAB) {
            closeMenu();
            return key == VK_ESCAPE;
        }
        if (key == VK_RETURN || key == VK_SPACE) {
            if (menuCursor_ >= 0) actions_.push_back("menuItem" + std::to_string(menuCursor_));
            else closeMenu();
            return true;
        }
        const int count = static_cast<int>(menuItems_.size());
        if (key != VK_UP && key != VK_DOWN && key != VK_HOME && key != VK_END) {
            closeMenu();
            return false;
        }
        if (menuCursor_ >= 0) el("menuItem" + std::to_string(menuCursor_))->SetClass("highlight", false);
        if (key == VK_HOME) menuCursor_ = 0;
        else if (key == VK_END) menuCursor_ = count - 1;
        else if (menuCursor_ < 0) menuCursor_ = key == VK_UP ? count - 1 : 0;
        else menuCursor_ = (menuCursor_ + (key == VK_UP ? -1 : 1) + count) % count;
        auto* item = el("menuItem" + std::to_string(menuCursor_));
        item->SetClass("highlight", true);
        item->ScrollIntoView(false);
        return true;
    }
} // namespace nl::gui
