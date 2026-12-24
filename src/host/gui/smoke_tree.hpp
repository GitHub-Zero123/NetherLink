#pragma once
// The UI debugger part of both hosts' smoke tests: a synthetic screen, driven with real
// pointer events through RmlUi.
#include "desktop.hpp"
#include <cmath>
#include <stdexcept>
#include <string>

namespace nl::gui::smoke {

    inline Reply sampleTree() {
        Json controls = Json::array();
        auto add      = [&](const std::string& path, const char* type, int x, int y, int w, int h, const std::string& label) {
            Json control{{"path", path}, {"type", type}, {"box", {x, y, w, h}}, {"center", {x + w / 2, y + h / 2}}};
            if (!label.empty()) control["text"] = label;
            controls.push_back(std::move(control));
        };
        add("root_panel", "Panel", 0, 0, 600, 270, "");
        add("root_panel/shop", "Image", 30, 20, 540, 230, "");
        add("root_panel/shop/title", "Label", 250, 28, 100, 20, "限时商店");
        add("root_panel/shop/goods", "StackGrid", 50, 56, 500, 180, "");
        for (int i = 0; i < 12; ++i) {
            const int  x = 55 + i % 6 * 82, y = 60 + i / 6 * 88;
            const auto slot = "root_panel/shop/goods/slot_" + std::to_string(i);
            add(slot, "Button", x, y, 72, 78, "购买 " + std::to_string(i + 1));
            add(slot + "/icon", "Image", x + 16, y + 8, 40, 40, "");
            add(slot + "/price", "Label", x + 8, y + 56, 56, 14, std::to_string(100 + i * 25) + " 金币");
        }
        // Long name, partly off screen: its outline has to stay inside the picture.
        add("root_panel/a_control_with_a_really_long_name_that_cannot_fit", "Panel", 560, 240, 200, 200, "");
        Reply reply;
        reply.command = "ui";
        reply.payload = {
            {"data", {{"controls", controls}, {"screen", "shop.main"}, {"canvas", {600, 270}}, {"count", 41}}}
        };
        return reply;
    }

    // `frame` renders once, `scale` is the density.
    template <class Frame>
    void checkInspector(Desktop& desktop, Rml::Context& context, Rml::ElementDocument& doc, float scale, Frame frame) {
        auto element = [&](const char* id) { return doc.GetElementById(id); };
        auto require = [](bool ok, const char* what) {
            if (!ok) throw std::runtime_error(what);
        };
        auto click = [&](Rml::Vector2f at) {
            context.ProcessMouseMove(static_cast<int>(at.x), static_cast<int>(at.y), 0);
            context.ProcessMouseButtonDown(0, 0);
            context.ProcessMouseButtonUp(0, 0);
            desktop.dispatch();
            frame();
        };
        auto rows = [&] {
            auto* track = element("tree")->GetFirstChild();
            int   shown = 0;
            for (int i = 0; i < track->GetNumChildren(); ++i) shown += !track->GetChild(i)->IsClassSet("hidden");
            return shown;
        };
        auto row = [&](int index) {
            auto* track = element("tree")->GetFirstChild();
            auto* item  = track->GetChild(index % track->GetNumChildren());
            return item->GetAbsoluteOffset(Rml::BoxArea::Border) + Rml::Vector2f(item->GetOffsetWidth() / 2, item->GetOffsetHeight() / 2);
        };
        auto text = [&](const char* id) { return element(id)->GetInnerRML(); };

        desktop.beginTask("读取控件树", "执行中…", true);
        frame();
        require(!element("task")->IsVisible(true), "A tree read showed the task bar");
        desktop.result(sampleTree());
        frame();
        frame();
        require(!element("task")->IsVisible(true), "A successful tree read left the task bar");
        require(rows() > 8, "The control tree is empty");
        require(element("tree")->GetFirstChild()->GetChild(0)->GetClientHeight() >= 18 * scale, "Tree rows are squeezed");

        click(row(1));
        require(text("propName") == "shop", "A tree row did not select its control");
        require(element("propName")->GetClientWidth() > 20 * scale, "The property title is squeezed away");
        require(!element("pickBox")->IsClassSet("hidden"), "The selection is not outlined");

        // The middle of the first button's icon: the smallest control wins.
        auto*      stage  = element("stage");
        const auto origin = stage->GetAbsoluteOffset(Rml::BoxArea::Border);
        auto       at     = [&](float x, float y) {
            return origin + Rml::Vector2f(x / 600 * stage->GetClientWidth(), y / 270 * stage->GetClientHeight());
        };
        click(at(91, 88));
        require(text("propName") == "icon", "Clicking the picture did not pick the smallest control");

        const int before = rows();
        desktop.action("foldAll");
        frame();
        require(rows() == 1, "Folding did not collapse the tree");
        desktop.action("foldAll");
        frame();
        require(rows() >= before, "Unfolding did not restore the tree");

        // Picked on the picture while folded away: the tree opens up to it.
        desktop.action("foldAll");
        frame();
        click(at(91, 88));
        require(rows() > 4, "Picking did not reveal the control");

        click(row(1));
        desktop.key({Key::Down});
        frame();
        require(text("propName") == "title", "Arrow down did not move the selection");
        desktop.key({Key::Left});
        frame();
        require(text("propName") == "shop", "Arrow left did not go to the parent");
        desktop.action("boxes");
        frame();
        auto*      layer = element("outlines");
        const auto edge  = origin + Rml::Vector2f(stage->GetClientWidth(), stage->GetClientHeight());
        require(layer->GetNumChildren() > 20, "No outlines");
        for (int i = 0; i < layer->GetNumChildren(); ++i) {
            auto*      box = layer->GetChild(i);
            const auto end = box->GetAbsoluteOffset(Rml::BoxArea::Border)
                           + Rml::Vector2f(box->GetOffsetWidth(), box->GetOffsetHeight());
            require(end.x <= edge.x + 2 && end.y <= edge.y + 2, "An outline leaves the picture");
        }
        desktop.action("boxes");

        // The long name must not push the actions out of the panel.
        desktop.action("ui:row:40");
        frame();
        auto*       panel = element("props");
        auto*       copy  = element("copyPath");
        const float right = panel->GetAbsoluteOffset(Rml::BoxArea::Border).x + panel->GetOffsetWidth();
        require(
            copy->GetAbsoluteOffset(Rml::BoxArea::Border).x + copy->GetOffsetWidth() <= right,
            "A long name pushed the buttons out"
        );
        click(at(91, 88));
        frame();

        // A deep screen scrolls sideways, and picking a deep control brings its name into view.
        Reply       deep = sampleTree();
        std::string path = "root_panel";
        for (int i = 0; i < 30; ++i) {
            path += "/a_nested_layer_" + std::to_string(i);
            deep.payload["data"]["controls"].push_back({{"path", path}, {"type", "Panel"}, {"box", {1, 1, 2, 2}}});
        }
        desktop.result(std::move(deep));
        frame();
        stage = element("stage");
        auto* view = element("tree");
        click(stage->GetAbsoluteOffset(Rml::BoxArea::Border)
              + Rml::Vector2f(2.f / 600 * stage->GetClientWidth(), 2.f / 270 * stage->GetClientHeight()));
        frame();
        require(view->GetScrollWidth() > view->GetClientWidth() + 20 * scale, "A deep tree cannot scroll sideways");
        require(view->GetScrollLeft() > 0, "The deep selection stayed out of sight");

        // The page tabs sit level with the bottom of the main card.
        auto bottom = [&](const char* id) {
            return element(id)->GetAbsoluteOffset(Rml::BoxArea::Border).y + element(id)->GetOffsetHeight();
        };
        require(std::abs(bottom("nav") - bottom("main")) < 2 * scale, "Empty space under the page tabs");
        desktop.result(sampleTree());
        frame();
        click(row(1));
    }

    // A sample as the CLI reports it: starting, then the rows.
    template <class Frame>
    void checkPerf(Desktop& desktop, Rml::Context& context, Rml::ElementDocument& doc, float scale, Frame frame) {
        auto element = [&](const char* id) { return doc.GetElementById(id); };
        auto require = [](bool ok, const char* what) {
            if (!ok) throw std::runtime_error(what);
        };
        auto click = [&](Rml::Element* target) {
            const auto at = target->GetAbsoluteOffset(Rml::BoxArea::Border);
            context.ProcessMouseMove(
                static_cast<int>(at.x + target->GetOffsetWidth() / 2), static_cast<int>(at.y + target->GetOffsetHeight() / 2), 0
            );
            context.ProcessMouseButtonDown(0, 0);
            context.ProcessMouseButtonUp(0, 0);
            desktop.dispatch();
            frame();
        };
        desktop.action("tab3");
        frame();
        for (int i = 0; i < 90; ++i) {
            Reply reading;
            reading.command = "fps";
            reading.payload = {{"data", {{"fps", i % 17 == 0 ? 18.0 : 58.0}}}};
            desktop.result(std::move(reading));
        }
        Reply started;
        started.command = "profile";
        started.payload = {{"data", {{"started", true}, {"side", "client"}}}};
        desktop.beginTask("开始性能采样", "执行中…", true);
        desktop.result(std::move(started));
        frame();
        require(element("sample")->GetInnerRML() != "开始采样", "Sampling does not show a way to stop");

        Json rows = Json::array();
        for (int i = 0; i < 300; ++i)
            rows.push_back(
                {{"file", i % 3 ? "ShopMod/features/shop/Client.py" : "mod/common/system/eventBus.py"},
                 {"line", 10 + i},
                 {"name", "function_" + std::to_string(i)},
                 {"calls", 1000 - i},
                 {"own_ms", 90.0 / (i + 1)},
                 {"total_ms", 120.0 / (i + 1)},
                 {"mod", i % 3 != 0},
                 {"callers", Json::array({{{"file", "ShopMod/main.py"}, {"line", 3}, {"name", "onTick"}, {"calls", 7}}})}}
            );
        Reply done;
        done.command = "profile";
        done.payload = {
            {"data",
             {{"side", "client"}, {"seconds", 10.0}, {"calls", 240000}, {"python_ms", 3200.0}, {"mod_ms", 1200.0},
              {"mods", {"ShopMod"}}, {"rows", rows}}}
        };
        desktop.beginTask("读取采样结果", "执行中…", true);
        desktop.result(std::move(done));
        frame();
        frame();
        require(
            !element("task")->IsVisible(true) && !element("results")->IsVisible(true),
            "A finished sample opened a panel over the table"
        );
        auto* track = element("perfList")->GetFirstChild();
        require(track->GetNumChildren() < 80, "The function table is not pooled");
        auto* first = track->GetChild(0);
        require(first->GetClientHeight() >= 18 * scale, "Function rows are squeezed");
        require(
            first->GetChild(5)->GetInnerRML() == "function_1", "Only the user's mods should show, costliest first"
        );
        click(first);
        require(!element("perfDetail")->IsClassSet("hidden"), "Picking a function shows nothing");
        click(element("sort:calls"));
        click(element("modOnly"));
        require(track->GetChild(0)->GetChild(5)->GetInnerRML() == "function_0", "Showing everything did not add the engine");
        click(element("modOnly"));

        // Both sides at once: each row and the summary say which side it was.
        Json both{{"side", "both"}, {"seconds", 10.0}, {"mods", {"ShopMod"}}};
        both["sides"]["client"] = {{"python_ms", 3200.0}, {"mod_ms", 1200.0}};
        both["sides"]["server"] = {{"python_ms", 400.0}, {"mod_ms", 90.0}};
        both["rows"]            = Json::array(
            {{{"side", "server"}, {"file", "ShopMod/s.py"}, {"line", 1}, {"name", "serverTick"}, {"own_ms", 9.0}, {"mod", true}},
             {{"side", "client"}, {"file", "ShopMod/c.py"}, {"line", 2}, {"name", "clientTick"}, {"own_ms", 5.0}, {"mod", true}}}
        );
        Reply pair;
        pair.command = "profile";
        pair.payload = {{"data", both}};
        desktop.beginTask("读取采样结果", "执行中…", true);
        desktop.result(std::move(pair));
        frame();
        frame();
        require(
            track->GetChild(0)->GetChild(4)->GetInnerRML() == "服务端"
                && !element("sideHead")->IsClassSet("off"),
            "A two sided sample does not say which side a row ran on"
        );
        require(element("perfSummary")->GetInnerRML().find("客户端") != std::string::npos, "A side is missing");
    }

} // namespace nl::gui::smoke
