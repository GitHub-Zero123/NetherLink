// The performance page: the game's frame rate, and a timed sample of its Python functions.
#include "desktop.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace nl::gui {
    namespace {
        constexpr std::size_t fpsKept = 90; // one reading a second

        std::string escape(const std::string& s) { return Rml::StringUtilities::EncodeRml(s); }
        std::string field(const Json& obj, const char* name) {
            auto it = obj.find(name);
            return it != obj.end() && it->is_string() ? it->get<std::string>() : "";
        }
        double real(const Json& obj, const char* name) {
            auto it = obj.find(name);
            return it != obj.end() && it->is_number() ? it->get<double>() : 0;
        }
        std::string fixed(double value, int digits) {
            char out[32];
            std::snprintf(out, sizeof(out), "%.*f", digits, value);
            return out;
        }
        std::string px(float n) { return std::to_string(static_cast<int>(n)) + "px"; }
        std::string sideName(const std::string& side) {
            return side == "client" ? "客户端" : side == "server" ? "服务端" : "";
        }
        // "Mod/QuModLibs/Util.py:313" without the leading folders that do not fit.
        std::string shortPlace(const std::string& file, std::int64_t line) {
            std::string shown = file;
            while (shown.size() > 34) {
                const auto slash = shown.find('/', shown.starts_with("…/") ? 4 : 0);
                if (slash == std::string::npos) break;
                shown = "…/" + shown.substr(slash + 1);
            }
            return shown + ":" + std::to_string(line);
        }
    } // namespace

    void Desktop::resetPerf() {
        sampling_ = stopping_ = false;
        profile_              = Json();
        perfRows_.clear();
        perfPicked_ = -1;
        fps_.clear();
        fpsDirty_ = perfDirty_ = true;
    }

    // Starting and stopping are separate commands, so logs keep flowing and the game can be
    // driven from here while the sample runs.
    void Desktop::sample() {
        if (sampling_) {
            stopSample();
            return;
        }
        sampleSide_    = value("perfSide");
        sampleSeconds_ = std::stoi(value("perfSeconds"));
        // The script's own timer ends the sample if this window goes away.
        request({"profile", "start", "--side", sampleSide_, "--seconds", std::to_string(sampleSeconds_ + 30)});
    }
    void Desktop::stopSample() {
        if (!sampling_ || stopping_ || task_.running) return;
        request({"profile", "stop", "--side", sampleSide_, "--all", "--top", "500"});
        stopping_ = true;
    }

    void Desktop::profileResult(const Reply& r) {
        const auto data = r.payload.value("data", Json::object());
        if (r.code == 0 && data.value("started", false)) {
            sampling_ = true;
            stopping_ = false;
            sampleEnd_ = Rml::GetSystemInterface()->GetElapsedTime() + sampleSeconds_;
            if (visible_) platform_.startTimer(Timer::Progress, 250);
        } else {
            sampling_ = stopping_ = false;
            if (r.code == 0 && data.contains("rows")) {
                profile_    = data;
                perfPicked_ = -1;
                sortProfile();
            }
        }
        perfDirty_ = true;
    }

    void Desktop::sortProfile() {
        perfRows_.clear();
        if (!profile_.is_object()) return;
        const auto& rows = profile_.at("rows");
        const bool  mine = modOnly_ && !profile_.value("mods", Json::array()).empty();
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (!mine || rows[i].value("mod", false)) perfRows_.push_back(i);
        const char* key = perfSort_ == "total" ? "total_ms" : perfSort_ == "calls" ? "calls" : "own_ms";
        std::stable_sort(perfRows_.begin(), perfRows_.end(), [&](std::size_t a, std::size_t b) {
            return real(rows[a], key) > real(rows[b], key);
        });
        perfDirty_ = true;
    }

    void Desktop::addFps(double fps) {
        fps_.emplace_back(static_cast<float>(fps), sampling_);
        if (fps_.size() > fpsKept) fps_.pop_front();
        fpsDirty_ = true;
    }

    void Desktop::syncFps() {
        if (!fpsDirty_) return;
        fpsDirty_   = false;
        auto* graph = el("fpsGraph");
        while (graph->GetNumChildren() < static_cast<int>(fpsKept)) {
            auto bar = doc_.CreateElement("div");
            bar->SetClass("bar", true);
            bar->AppendChild(doc_.CreateElement("div"));
            graph->AppendChild(std::move(bar));
        }
        float top = 60;
        for (const auto& [value, sampled] : fps_) top = std::max(top, value);
        const auto offset = fpsKept - fps_.size(); // newest on the right
        for (std::size_t i = 0; i < fpsKept; ++i) {
            auto*      fill  = graph->GetChild(static_cast<int>(i))->GetChild(0);
            const bool known = i >= offset;
            const auto value = known ? fps_[i - offset].first : 0.f;
            const bool probe = known && fps_[i - offset].second;
            fill->SetProperty("height", std::to_string(static_cast<int>(100 * value / top)) + "%");
            fill->SetClass("probe", probe);
            fill->SetClass("low", known && !probe && value < 30);
        }
        // Readings under the profiler are slowed by it, so they stay out of the figures.
        float sum = 0, lowest = 0;
        int   counted = 0;
        for (const auto& [value, sampled] : fps_) {
            if (sampled) continue;
            lowest  = counted ? std::min(lowest, value) : value;
            sum    += value;
            ++counted;
        }
        text("fpsNow", fps_.empty() ? "—" : fixed(fps_.back().first, 0));
        text("fpsRange", counted ? "平均 " + fixed(sum / counted, 0) + "  最低 " + fixed(lowest, 0) : "");
    }

    // Like the log list: only the rows in view exist.
    void Desktop::syncProfile() {
        auto* view  = el("perfList");
        auto* track = view->GetFirstChild();
        if (sampling_) {
            const auto left = std::max(0.0, sampleEnd_ - Rml::GetSystemInterface()->GetElapsedTime());
            text("sample", "停止（" + std::to_string(static_cast<int>(std::ceil(left))) + " s）");
        } else text("sample", "开始采样");

        const int   pitch  = std::max(1, static_cast<int>(std::round(22 * dpi_)));
        const float height = view->GetClientHeight();
        if (height <= 0) return;
        const auto count = static_cast<std::size_t>(std::ceil(height / pitch)) + 9;
        while (perfViews_.size() < count) {
            PerfRow item;
            auto    row  = doc_.CreateElement("div");
            item.element = row.get();
            row->SetClass("perfrow", true);
            row->SetClass("hidden", true);
            row->SetAttribute("slot", static_cast<int>(perfViews_.size()));
            row->SetInnerRML("<div class='share'></div><div class='num'></div><div class='num'></div>"
                             "<div class='num'></div><div class='side'></div><div class='fn'></div><div class='file'></div>");
            for (int i = 1; i < 7; ++i) row->GetChild(i)->AppendChild(doc_.CreateTextNode(""));
            track->AppendChild(std::move(row));
            perfViews_.push_back(item);
            perfDirty_ = true;
        }
        while (perfViews_.size() > count) {
            track->RemoveChild(perfViews_.back().element);
            perfViews_.pop_back();
            perfDirty_ = true;
        }
        if (perfDirty_) {
            summarize();
            track->SetProperty("height", px(static_cast<float>(perfRows_.size() * pitch)));
            context_.Update();
        }
        const auto  top   = static_cast<std::size_t>(view->GetScrollTop() / pitch);
        const auto  first = std::min(top > 4 ? top - 4 : 0, perfRows_.size());
        double      most  = 0;
        const auto* rows  = profile_.is_object() ? &profile_.at("rows") : nullptr;
        if (perfDirty_)
            for (auto i : perfRows_) most = std::max(most, real((*rows)[i], "own_ms"));
        if (most > 0) perfMost_ = most;
        for (std::size_t offset = 0; offset < count; ++offset) {
            const auto index = first + offset;
            auto&      item  = perfViews_[index % count];
            auto*      row   = item.element;
            if (index >= perfRows_.size()) {
                if (item.row != static_cast<std::size_t>(-1)) {
                    item.row = static_cast<std::size_t>(-1);
                    row->SetClass("hidden", true);
                }
                continue;
            }
            if (item.row == index && !perfDirty_) continue;
            item.row         = index;
            const auto& data = (*rows)[perfRows_[index]];
            row->SetClass("hidden", false);
            row->SetClass("picked", static_cast<int>(perfRows_[index]) == perfPicked_);
            row->SetProperty("top", px(static_cast<float>(index * pitch)));
            row->SetProperty("height", px(static_cast<float>(pitch)));
            // The bar behind the row compares own time with the costliest function.
            row->GetChild(0)->SetProperty(
                "width", std::to_string(static_cast<int>(perfMost_ > 0 ? 100 * real(data, "own_ms") / perfMost_ : 0)) + "%"
            );
            const std::string cells[] = {
                fixed(real(data, "own_ms"), 1),
                fixed(real(data, "total_ms"), 1),
                fixed(real(data, "calls"), 0),
                sideName(field(data, "side")),
                field(data, "name"),
                shortPlace(field(data, "file"), static_cast<std::int64_t>(real(data, "line")))
            };
            row->GetChild(4)->SetClass("off", !data.contains("side"));
            for (int i = 0; i < 6; ++i)
                static_cast<Rml::ElementText*>(row->GetChild(1 + i)->GetFirstChild())->SetText(cells[i]);
        }
        perfDirty_ = false;
    }

    // The line above the table, and the panel for the picked function.
    void Desktop::summarize() {
        for (const char* key : {"own", "total", "calls"})
            el(std::string("sort:") + key)->SetClass("active", perfSort_ == key);
        el("modOnly")->SetClass("active", modOnly_);
        show("perfHint", perfRows_.empty());
        std::string summary;
        const bool  both = profile_.is_object() && profile_.contains("sides");
        el("sideHead")->SetClass("off", !both);
        if (profile_.is_object()) {
            const auto seconds = std::max(0.001, real(profile_, "seconds"));
            auto       share   = [&](const Json& figures, const char* key) {
                const auto ms = real(figures, key);
                return fixed(ms / (seconds * 10), 0) + "%（" + fixed(ms, 0) + " ms）";
            };
            auto part = [&](const std::string& side, const Json& figures) {
                return sideName(side) + " Python 占 " + share(figures, "python_ms") + "，其中我的 Mod "
                     + share(figures, "mod_ms");
            };
            if (both) {
                for (const auto& [side, figures] : profile_.at("sides").items()) summary += part(side, figures) + "\n";
            } else summary = part(field(profile_, "side"), profile_) + "  ·  ";
            summary += "采样 " + fixed(seconds, 1) + " s。采样会明显拖慢游戏，数字适合比高低。";
        } else if (sampling_) summary = "采样中，照常操作游戏。";
        text("perfSummary", summary);

        const bool chosen = profile_.is_object() && perfPicked_ >= 0;
        show("perfDetail", chosen);
        if (!chosen) return;
        const auto& row = profile_.at("rows").at(static_cast<std::size_t>(perfPicked_));
        const auto side = sideName(field(row, "side"));
        text("perfName", (side.empty() ? "" : side + "  ") + field(row, "name"));
        text("perfPlace", field(row, "file") + ":" + fixed(real(row, "line"), 0));
        std::string callers;
        for (const auto& c : row.value("callers", Json::array()))
            callers += "<div class='caller ellipsis'>" + fixed(real(c, "calls"), 0) + " 次  ←  " + escape(field(c, "name"))
                     + "  " + escape(shortPlace(field(c, "file"), static_cast<std::int64_t>(real(c, "line")))) + "</div>";
        el("perfCallers")->SetInnerRML(callers);
        show("perfLocate", !modFile(field(row, "file")).empty());
    }

    bool Desktop::pickProfileRow(Rml::Element* target) {
        auto* view  = el("perfList");
        auto* track = view->GetFirstChild();
        for (auto* e = target; e && e != view; e = e->GetParentNode()) {
            if (e->GetParentNode() != track) continue;
            const auto slot = static_cast<std::size_t>(e->GetAttribute<int>("slot", -1));
            if (slot >= perfViews_.size() || perfViews_[slot].row >= perfRows_.size()) return false;
            actions_.push_back("perf:row:" + std::to_string(perfRows_[perfViews_[slot].row]));
            return true;
        }
        return false;
    }

    bool Desktop::perfAction(const std::string& id) {
        if (id == "sample") sample();
        else if (id == "modOnly") {
            modOnly_ = !modOnly_;
            sortProfile();
        } else if (id.starts_with("sort:")) {
            perfSort_ = id.substr(5);
            sortProfile();
        } else if (id.starts_with("perf:row:")) {
            const auto row = std::stoi(id.substr(9));
            perfPicked_    = perfPicked_ == row ? -1 : row;
            perfDirty_     = true;
        } else if (id == "perfLocate" || id == "perfCopy") {
            if (!profile_.is_object() || perfPicked_ < 0) return true;
            const auto& row = profile_.at("rows").at(static_cast<std::size_t>(perfPicked_));
            if (id == "perfCopy")
                Rml::GetSystemInterface()->SetClipboardText(
                    field(row, "file") + ":" + fixed(real(row, "line"), 0) + " " + field(row, "name")
                );
            else if (const auto file = modFile(field(row, "file")); !file.empty()) platform_.reveal(file);
        } else return false;
        return true;
    }
} // namespace nl::gui
