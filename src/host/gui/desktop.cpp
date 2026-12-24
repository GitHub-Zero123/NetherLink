#include "desktop.hpp"

#include "netherlink/common/file_tree.hpp"
#include "netherlink/host/mcdev_project.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <iomanip>

namespace nl::gui {
    namespace {
        using namespace std::chrono_literals;
        std::string esc(const std::string& s) { return Rml::StringUtilities::EncodeRml(s); }
        std::string str(const Json& obj, const char* name) {
            auto it = obj.find(name);
            return it != obj.end() && it->is_string() ? it->get<std::string>() : "";
        }
        std::string dump(const Json& j) { return j.dump(2, ' ', false, Json::error_handler_t::replace); }
        std::string timeOf(std::int64_t ms) {
            auto    sec = static_cast<std::time_t>(ms / 1000);
            std::tm local{};
#ifdef _WIN32
            if (sec < 0 || localtime_s(&local, &sec)) return "-";
#else
            if (sec < 0 || !localtime_r(&sec, &local)) return "-";
#endif
            std::ostringstream out;
            out << std::put_time(&local, "%H:%M:%S") << '.' << std::setfill('0') << std::setw(3) << ms % 1000;
            return out.str();
        }
        std::string actionId(Rml::Element* target) {
            for (auto* e = target; e; e = e->GetParentNode())
                if (!e->GetId().empty()) return e->GetId();
            return {};
        }
        // Keeps the end of a long path, which is what tells folders apart. The budget is in
        // Latin character widths; CJK characters take two.
        std::string pathTail(std::string path, std::size_t budget) {
            std::replace(path.begin(), path.end(), '\\', '/');
            while (path.size() > 1 && path.back() == '/') path.pop_back();
            auto width = [](std::string_view s) {
                std::size_t n = 0;
                for (const unsigned char ch : s)
                    if ((ch & 192) != 128) n += ch >= 0xE0 ? 2 : 1;
                return n;
            };
            if (width(path) <= budget) return path;
            auto start = path.find_last_of('/');
            if (start == std::string::npos) return path;
            for (auto at = start; at > 0;) {
                at = path.find_last_of('/', at - 1);
                if (at == std::string::npos || width(std::string_view(path).substr(at)) + 1 > budget) break;
                start = at;
            }
            return "…" + path.substr(start);
        }
        std::string lower(std::string s) {
            for (auto& ch : s)
                if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
            return s;
        }
        // Buttons that would start another command while one is running.
        constexpr const char* kCommandButtons[] = {
            "sync",
            "launch",
            "python",
            "shot",
            "applyModules",
            "run",
            "inspectTree",
            "find",
            "observe",
            "inspect",
            "wait",
            "click",
            "execute",
            "worldsRemove",
            "sample"
        };
        constexpr std::int64_t kWeek = 7LL * 24 * 60 * 60 * 1000;
        std::int64_t           nowMillis() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch()
            )
                .count();
        }
        std::int64_t number(const Json& obj, const char* name) {
            auto it = obj.find(name);
            return it != obj.end() && it->is_number() ? it->get<std::int64_t>() : 0;
        }
        bool flag(const Json& obj, const char* name) {
            auto it = obj.find(name);
            return it != obj.end() && it->is_boolean() && it->get<bool>();
        }
        std::string labelFor(const Args& args) {
            std::string result = "nlk";
            for (const auto& a : args) result += " " + (a.find(' ') == std::string::npos ? a : "\"" + a + "\"");
            return result;
        }
    } // namespace

    Desktop::Desktop(Platform& platform, Rml::Context& context, Rml::ElementDocument& doc, Preview& preview, bool demo)
    : platform_(platform),
      context_(context),
      doc_(doc),
      preview_(preview),
      logs_(el("logView"), VirtualList::Kind::Logs),
      runs_(el("runView"), VirtualList::Kind::Runs) {
        file_     = homeDirectory() / "environments.json";
        readOnly_ = demo;
        if (!demo) {
            try {
                std::filesystem::create_directories(file_.parent_path());
                bridge_    = std::make_unique<Bridge>(platform_.waker(), file_.parent_path());
                workspace_ = load(file_);
            } catch (const std::exception& e) {
                readOnly_ = true;
                notice(std::string("无法加载工作区，本次修改不会保存：") + e.what());
            }
        }
        choices_ = {{"日志", "tab0"},          {"UI 调试", "tab1"},
                    {"代码执行", "tab2"},      {"性能调试", "tab3"},
                    {"运行记录", "tab4"},      {"存档管理", "tab5"},
                    {"新建项目", "new"},
                    {"编辑项目", "edit"},  {"侧栏换边", "swap"},
                    {"还原布局", "reset"},     {"日志搜索", "filterFocus"},
                    {"主题切换", "theme"},     {"GitHub 仓库", "github"},
                    {"连接设备", "connect"},   {"Python 热更", "op:python"},
                    {"重进存档", "op:world"},  {"资源重载", "op:addons"},
                    {"游戏截图", "op:shot"},   {"检查差异", "op:check"},
                    {"启动存档", "op:launch"}, {"同步并重载", "op:sync"},
                    {"显示或隐藏侧栏", "toggle"}};
        if (platform_.macStyle()) {
            doc_.SetClass("mac", true);
            text("searchKey", "⌘ K");
            text("syncKey", "⌘ R");
            text("run", "执行  ⌘ Enter");
        }
        layout();
        theme();
        environments();
        switchPage(0);
        for (auto type : {"click", "change", "scroll", "mousemove", "mousescroll"}) context_.AddEventListener(type, this, true);
    }
    Desktop::~Desktop() {
        platform_.stopTimer(Timer::Live);
        platform_.stopTimer(Timer::Progress);
        for (auto type : {"click", "change", "scroll", "mousemove", "mousescroll"}) context_.RemoveEventListener(type, this, true);
    }
    Rml::Element* Desktop::el(const std::string& id) const {
        auto* e = doc_.GetElementById(id);
        if (!e) throw std::runtime_error("Missing UI element: " + id);
        return e;
    }
    void        Desktop::show(const std::string& id, bool visible) { el(id)->SetClass("hidden", !visible); }
    std::string Desktop::value(const std::string& id) const {
        return static_cast<Rml::ElementFormControl*>(el(id))->GetValue();
    }
    void Desktop::value(const std::string& id, const std::string& v) {
        const bool previous = setting_;
        setting_            = true;
        static_cast<Rml::ElementFormControl*>(el(id))->SetValue(v);
        setting_ = previous;
    }
    void Desktop::text(const std::string& id, const std::string& v) {
        auto* element = el(id);
        if (!element->GetFirstChild()) element->AppendChild(doc_.CreateTextNode(v));
        else static_cast<Rml::ElementText*>(element->GetFirstChild())->SetText(v);
    }
    void Desktop::notice(const std::string& message) {
        text("noticeText", message.substr(0, 300));
        show("notice", !message.empty());
    }
    void Desktop::output(const std::string& title, const std::string& body, const std::string& raw) {
        show("execute", false);
        previewArgs_.clear();
        lastOutput_ = body;
        rawOutput_  = raw;
        showRaw_    = false;
        text("resultTitle", "  " + title);
        taskShown_ = false;
        renderOutput();
        show("results", true);
    }
    void Desktop::renderOutput() {
        const auto& body = showRaw_ ? rawOutput_ : lastOutput_;
        auto        end  = std::min<std::size_t>(body.size(), 16384);
        while (end < body.size() && end && (static_cast<unsigned char>(body[end]) & 192) == 128) --end;
        value("output", body.substr(0, end) + (end < body.size() ? "\n… 复制可获取完整内容" : ""));
        show("raw", !rawOutput_.empty());
        text("raw", showRaw_ ? "返回摘要" : "原始 JSON");
    }
    void Desktop::taskBusy(bool busy) {
        for (auto id : kCommandButtons) el(id)->SetClass("off", busy);
    }
    // A quiet task is a read whose result shows up on the page itself; the bar only appears
    // if it fails.
    void Desktop::beginTask(const std::string& title, const std::string& stage, bool quiet) {
        task_      = {title, "", "", true, quiet, Rml::GetSystemInterface()->GetElapsedTime()};
        dismissAt_ = 0;
        for (auto state : {"done", "warn", "failed"}) el("task")->SetClass(state, false);
        text("taskTitle", title);
        text("taskSummary", stage);
        text("taskTime", "");
        show("taskDetail", false);
        show("taskLogs", false);
        show("taskClose", false);
        show("taskTrack", !quiet);
        show("task", !quiet);
        show("results", false);
        notice("");
        taskBusy(true);
        if (visible_ && !quiet) platform_.startTimer(Timer::Progress, 40);
    }
    void Desktop::finishTask(const Report& report, const std::string& raw) {
        platform_.stopTimer(Timer::Progress);
        const auto seconds = Rml::GetSystemInterface()->GetElapsedTime() - task_.started;
        task_.running      = false;
        task_.detail       = report.detail;
        task_.raw          = raw;
        queued_.clear();
        el("task")->SetClass("done", report.state == Report::State::Done);
        el("task")->SetClass("warn", report.state == Report::State::Warn);
        el("task")->SetClass("failed", report.state == Report::State::Failed);
        text("taskSummary", report.summary);
        std::ostringstream time;
        time << std::fixed << std::setprecision(1) << seconds << " s";
        text("taskTime", time.str());
        show("taskTrack", false);
        show("taskDetail", !report.detail.empty() || !raw.empty());
        show("taskClose", true);
        const bool done = report.state == Report::State::Done && !report.open;
        show("task", !(task_.quiet && done));
        taskBusy(false);
        show("taskLogs", page_ != 0);
        if (report.open) {
            output(task_.title, report.detail, raw);
            taskShown_ = true;
        }
        if (done && !task_.quiet) {
            dismissAt_ = Rml::GetSystemInterface()->GetElapsedTime() + 6;
            if (visible_) platform_.startTimer(Timer::Progress, 500);
        }
        if (sampling_ && visible_) platform_.startTimer(Timer::Progress, 250);
    }
    void Desktop::dismissTask() {
        if (dismissAt_ <= 0 || task_.running || Rml::GetSystemInterface()->GetElapsedTime() < dismissAt_) return;
        dismissAt_ = 0;
        if (!sampling_) platform_.stopTimer(Timer::Progress);
        // Someone reading the detail keeps the bar.
        if (!(taskShown_ && !el("results")->IsClassSet("hidden"))) show("task", false);
    }
    bool Desktop::confirm(const std::string& q) {
        // The modal loop may deliver a device snapshot while the user decides.
        const auto previous = target();
        const bool accepted = platform_.confirm(q);
        if (previous != target()) throw std::runtime_error("设备或存档已改变，请重新确认");
        return accepted;
    }
    void Desktop::persist() {
        if (!readOnly_) save(file_, workspace_);
    }
    void Desktop::theme() {
        const auto& t    = workspace_.theme;
        const bool  dark = t == "dark" || (t == "system" && platform_.systemDark());
        doc_.SetClass("motion", platform_.animations());
        if (dark_ == dark) return;
        dark_ = dark;
        platform_.frameDark(dark);
        doc_.SetClass("dark", dark);
    }
    void Desktop::layout() {
        show("sidebar", !workspace_.collapsed);
        show("divider", !workspace_.collapsed);
        el("shell")->SetClass("right", workspace_.right);
        el("sidebar")->SetProperty("width", std::to_string(std::clamp(workspace_.sidebar, 232, 420)) + "dp");
    }
    // The project list: every project is one click away and carries its own Mod paths.
    void Desktop::environments() {
        const auto* env = workspace_.current();
        show("setup", env == nullptr);
        show("projects", env != nullptr);
        show("new", env != nullptr);
        show("sync", env != nullptr);
        show("envTiles", env != nullptr);
        show("targetLine", env != nullptr);
        text("targetName", env ? env->name : "");
        show("moduleBox", false);
        text("syncLabel", env && env->reload == "none" ? "同步 Mod" : "同步并重载");
        std::string list;
        for (std::size_t i = 0; i < workspace_.environments.size(); ++i) {
            const auto& project = workspace_.environments[i];
            const bool  active  = i == workspace_.selected;
            list += std::string("<div class='project") + (active ? " active" : "")
                  + "'><div class='line'><button class='pick' id='env" + std::to_string(i)
                  + "'><div class='id'><div class='name ellipsis'>" + esc(project.name)
                  + "</div><div class='world ellipsis'>" + esc(project.world)
                  // The save the phone has open, whichever project is picked.
                  + (project.world == world() ? "<span class='live'> · 运行中</span>" : "") + "</div></div></button>"
                  + (active ? "<button class='plain' id='edit'><img class='glyph' sprite='edit'/></button>" : "") + "</div>";
            if (active) {
                const auto budget = static_cast<std::size_t>((std::clamp(workspace_.sidebar, 232, 420) - 48) / 7.5);
                for (std::size_t j = 0; j < project.dirs.size(); ++j) {
                    const auto& dir = project.dirs[j];
                    // The folder name is what tells packs apart.
                    auto path = dir.path;
                    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.pop_back();
                    const auto slash = path.find_last_of("/\\");
                    const auto leaf  = slash == std::string::npos ? path : path.substr(slash + 1);
                    list += "<div class='mod'><div class='top'><div class='leaf ellipsis'>" + esc(leaf)
                          + "</div><button class='switch" + (dir.enabled ? " on" : "") + "' id='mod"
                          + std::to_string(j) + "'><div></div></button></div><div class='full ellipsis'>"
                          + esc(pathTail(dir.path, budget)) + "</div></div>";
                }
                if (project.dirs.empty()) list += "<div class='dim'>没有 Mod 路径，同步时只启动存档。</div>";
            }
            list += "</div>";
        }
        el("projects")->SetInnerRML(list);
    }
    void Desktop::edit(bool fresh) {
        if (!fresh && !workspace_.current()) return;
        editing_   = true;
        editIndex_ = fresh ? std::nullopt : std::optional(workspace_.selected);
        draft_     = fresh ? Environment{} : *workspace_.current();
        text("editTitle", fresh ? "新建项目" : "编辑项目");
        text("editError", "");
        value("envName", draft_.name);
        value("world", draft_.world);
        value("reload", draft_.reload);
        value("newPath", "");
        show("removeEnv", !fresh);
        show("import", fresh);
        show("editor", true);
        directories();
        el("envName")->Focus();
    }
    void Desktop::directories() {
        std::string entries;
        for (std::size_t i = 0; i < draft_.dirs.size(); ++i) {
            const auto n = std::to_string(i);
            entries += "<div class='dirrow'><input type='text' id='path" + n + "'/><button id='delete" + n
                     + "'><img class='glyph' sprite='remove'/></button></div>";
        }
        el("directories")->SetInnerRML(entries);
        for (std::size_t i = 0; i < draft_.dirs.size(); ++i) value("path" + std::to_string(i), draft_.dirs[i].path);
    }
    void Desktop::readDraft() {
        draft_.name   = value("envName");
        draft_.world  = value("world");
        draft_.reload = value("reload");
        for (std::size_t i = 0; i < draft_.dirs.size(); ++i) draft_.dirs[i].path = value("path" + std::to_string(i));
    }
    void Desktop::saveDraft() {
        readDraft();
        // A path typed but not confirmed with Enter is still meant to be saved.
        if (!value("newPath").empty()) {
            draft_.dirs.push_back({value("newPath")});
            value("newPath", "");
            directories();
        }
        auto next = workspace_;
        if (editIndex_) next.environments[*editIndex_] = draft_;
        else {
            next.selected = next.environments.size();
            next.environments.push_back(draft_);
        }
        next.validate();
        if (!readOnly_) save(file_, next);
        workspace_ = std::move(next);
        editing_   = false;
        show("editor", false);
        environments();
    }

    void Desktop::switchPage(int n) {
        page_ = n;
        for (int i = 0; i < 6; ++i) {
            show("page" + std::to_string(i), i == n);
            show("tools" + std::to_string(i), i == n);
            el("tab" + std::to_string(i))->SetClass("active", i == n);
        }
        static constexpr const char* titles[] = {"日志", "UI 调试", "代码执行", "性能调试", "运行记录", "存档"};
        text("pageTitle", titles[n]);
        show("levels", n == 0);
        show("worldsSummary", n == 5);
        show("results", false);
        closeRecord();
        if (n == 1) treeDirty_ = propsDirty_ = true;
        if (n == 3) perfDirty_ = fpsDirty_ = true;
        if (n == 5) {
            renderWorlds();
            loadWorlds();
        }
        if (n == 0 && (live_ || pull_)) readLogs();
        schedule();
    }
    void Desktop::renderChoice() {
        std::string items;
        for (std::size_t i = 0; i < matches_.size(); i++) {
            const auto index = std::stoul(matches_[i]);
            items += "<button class='plain" + std::string(static_cast<int>(i) == match_ ? " active" : "") + "' id='pick"
                   + std::to_string(i) + "'>" + esc(choices_.at(index).first) + "</button>";
        }
        el("choices")->SetInnerRML(items);
        auto* box = el("searchBox");
        el("choices")->SetProperty("left", std::to_string(box->GetAbsoluteOffset(Rml::BoxArea::Border).x) + "px");
        el("choices")->SetProperty("width", std::to_string(box->GetOffsetWidth()) + "px");
        show("choices", !items.empty());
    }
    void Desktop::search() {
        const auto q = value("query");
        match_       = 0;
        while (!choices_.empty()
               && (choices_.back().second.starts_with("env") || choices_.back().second == "logSearch"))
            choices_.pop_back();
        for (std::size_t i = 0; i < workspace_.environments.size(); ++i) {
            const auto& env = workspace_.environments[i];
            choices_.emplace_back(env.name + " / " + env.world, "env" + std::to_string(i));
        }
        if (!q.empty()) choices_.emplace_back("在日志中查找：" + q, "logSearch");
        matches_.clear();
        const auto needle = lower(q);
        for (std::size_t i = 0; i < choices_.size() && matches_.size() < 9; ++i)
            if (q.empty() || lower(choices_[i].first).find(needle) != std::string::npos)
                matches_.push_back(std::to_string(i));
        renderChoice();
    }

    std::string Desktop::world() const {
        for (const auto& dev : devices_)
            if (str(dev, "id") == device_ && dev.value("online", false)) return str(dev.at("game"), "world_id");
        return {};
    }
    std::string Desktop::target() const {
        for (const auto& dev : devices_)
            if (str(dev, "id") == device_ && dev.value("online", false))
                return str(dev, "name") + " (" + device_ + ")  /  " + world();
        return {};
    }
    void Desktop::selectDevice(const std::string& id) {
        if (device_ != id) {
            device_ = id;
            since_  = 0;
            logs_.clear();
            groups_.reset();
            closeRecord();
            auto* source = static_cast<Rml::ElementFormControlSelect*>(el("source"));
            sessions_.clear();
            setting_ = true;
            source->RemoveAll();
            source->Add("全部会话", "");
            source->SetSelection(0);
            setting_ = false;
            filter();
            unseen_ = 0;
        }
        environments(); // which project is running follows the device
        el("devices")->SetClass("online", !target().empty());
        std::string name = "选择设备";
        for (const auto& d : devices_)
            if (str(d, "id") == device_) name = str(d, "name");
        text("deviceName", name);
        pendingSync_.clear();
        if (!queued_.empty()) finishTask({Report::State::Warn, "设备已切换，操作未执行"});
        worlds_ = Json::array();
        picked_.clear();
        renderWorlds();
        resetInspector();
        resetPerf();
        live_ = wantLive_ && !target().empty();
        schedule();
        show("results", false);
        if (!target().empty()) {
            notice("");
            if (page_ == 0 && visible_) readLogs();
            else pull_ = true;
            loadWorlds();
        } else if (!device_.empty()) {
            notice("设备已离线，显示的是上次读取的日志。");
        }
    }
    void Desktop::setDevices(const Json& devices) {
        if (devices_ == devices) return;
        const auto oldTarget = target();
        devices_             = devices;
        std::string only;
        int         online = 0;
        bool        keep   = false;
        for (const auto& d : devices_) {
            auto id = str(d, "id");
            if (d.value("online", false)) {
                ++online;
                only = id;
            }
            keep |= device_ == id;
        }
        const auto next = keep ? device_ : online == 1 ? only : "";
        if (device_ != next || oldTarget != target()) selectDevice(next);
        if (menuAnchor_ == "devices") closeMenu();
    }
    void Desktop::schedule() {
        platform_.stopTimer(Timer::Live);
        el("live")->SetClass("active", live_);
        text("liveLabel", live_ ? "实时读取" : "已暂停");
        if (visible_ && live_ && page_ == 0 && !editing_ && bridge_ && !bridge_->busy())
            platform_.startTimer(Timer::Live, 850);
        if (watchingFps()) platform_.startTimer(Timer::Live, 1000);
    }
    void Desktop::visible(bool showWindow) {
        visible_ = showWindow;
        if (!showWindow) platform_.stopTimer(Timer::Progress);
        else if (task_.running) platform_.startTimer(Timer::Progress, 40);
        else if (sampling_) platform_.startTimer(Timer::Progress, 250);
        else if (dismissAt_ > 0) platform_.startTimer(Timer::Progress, 500);
        if (showWindow && page_ == 0 && pull_) readLogs();
        schedule();
    }
    void Desktop::tick() {
        platform_.stopTimer(Timer::Live);
        if (live_ && page_ == 0 && visible_ && !editing_) readLogs();
        if (watchingFps()) request({"fps"});
    }
    // Frame rate is read only while someone is looking at it.
    bool Desktop::watchingFps() const {
        return visible_ && page_ == 3 && !editing_ && bridge_ && !bridge_->busy() && !world().empty();
    }
    void Desktop::readLogs() {
        if (target().empty()) {
            live_ = false;
            schedule();
            return;
        }
        if (!bridge_ || bridge_->busy()) {
            pull_ = true;
            return;
        }
        Args args{"logs", "--limit", "1000", "--mode", "inline"};
        if (since_) args.insert(args.end(), {"--since", std::to_string(since_)});
        pull_ = false;
        request(std::move(args));
    }
    void Desktop::filter() {
        logs_.resetFilter(value("filter"), level_, value("source"));
        unseen_ = 0;
        el("level-all")->SetClass("active", level_.empty());
        el("errors")->SetClass("active", level_ == "ERROR");
        el("level-WARN")->SetClass("active", level_ == "WARN");
        el("level-INFO")->SetClass("active", level_ == "INFO");
    }
    void Desktop::appendLogs(const Json& data) {
        const auto last = data.value("last_seq", std::uint64_t{});
        if (last < since_) {
            since_ = 0;
            logs_.clear();
            groups_.reset();
            closeRecord();
            pull_ = true;
            return;
        }
        if (since_ && data.value("dropped", 0LL) > 0) {
            logs_.data.append({"", "WARN", "NetherLink", "设备已丢弃部分旧日志，当前记录不完整"});
            groups_.reset();
        }
        for (auto& line : data.at("lines")) {
            auto seq = line.value("seq", std::uint64_t{});
            if (seq && seq <= since_) continue;
            auto level = str(line, "level");
            if (level == "warning") level = "WARN";
            for (auto& ch : level)
                if (ch >= 'a' && ch <= 'z') ch = char(ch - 'a' + 'A');
            auto side = str(line, "side");
            if (side.empty() && line.contains("session") && line["session"].is_number_unsigned())
                side = "S" + std::to_string(line["session"].get<std::uint64_t>());
            if (!side.empty() && sessions_.size() < 64 && sessions_.insert(side).second)
                static_cast<Rml::ElementFormControlSelect*>(el("source"))->Add(esc(side), side);
            if (side.empty()) side = "#" + std::to_string(seq);
            auto count = logs_.data.size() + logs_.data.removed();
            auto       message = str(line, "text");
            const bool cont    = groups_.continues(level, side.starts_with('#') ? "" : side, message);
            logs_.data.append({timeOf(line.value("t", std::int64_t{})), level, side, std::move(message), cont});
            if (!logs_.following() && logs_.data.size() + logs_.data.removed() > count) ++unseen_;
        }
        const auto next = data.value("next", since_);
        if (next > since_ && next < last && live_) pull_ = true;
        since_ = next;
    }
    void Desktop::history(const Json& event) {
        auto        cmd = "nlk " + str(event, "command");
        const auto  id = str(event, "id"), actor = str(event, "actor"), device = str(event, "device");
        std::string status = "开始";
        if (event.contains("exit")) {
            auto exit  = event.value("exit", 1);
            status     = exit == 0 ? "完成" : exit == 10 ? "WARN" : "ERROR";
            cmd       += "    " + std::to_string(event.value("ms", 0LL)) + " ms    exit " + std::to_string(exit);
            if (activityId_ == id) {
                activityId_.clear();
                text("activity", "");
            }
        } else {
            activityId_ = id;
            text("activity", actor + " · " + cmd);
        }
        if (!device.empty()) cmd += "   /   " + device;
        cmd += "    [" + id.substr(0, 8) + "]";
        runs_.data.append({timeOf(event.value("time", std::int64_t{})), status, actor, std::move(cmd)});
    }
    void Desktop::request(Args args) {
        if (!bridge_) throw std::runtime_error("当前无法连接 daemon");
        const bool local = args.front() == "pair" || args.front() == "devices";
        if (!local && target().empty()) throw std::runtime_error("请先在标题栏选择在线设备");
        const bool listing = args.front() == "world" && args.size() > 1 && args[1] == "list";
        if (quietCommand(args.front()) || listing) {
            if (!bridge_->submit(args, local ? "" : device_)) throw std::runtime_error("已有命令执行中，请稍后再试");
            quietInFlight_ = true;
            listingWorlds_ = listing;
            if (args.front() != "fps") notice(""); // a poll must not wipe a message every second
        } else {
            if (task_.running) throw std::runtime_error("上一个操作还在执行");
            const bool tree = args.front() == "ui";
            // Both pages show their own progress.
            beginTask(taskTitle(args), "执行中…", tree || args.front() == "profile");
            if (tree) text("nodeInfo", "读取中…");
            send(std::move(args));
        }
        schedule();
    }
    void Desktop::send(Args args) {
        // Live log reads share the bridge; an explicit operation waits for them instead of failing.
        if (bridge_->busy() && quietInFlight_) {
            queued_ = std::move(args);
            return;
        }
        const auto command = args.front();
        if (!bridge_->submit(std::move(args), command == "pair" ? "" : device_)) {
            finishTask({Report::State::Failed, "已有命令执行中，请稍后再试"});
            return;
        }
        quietInFlight_ = false;
    }
    void Desktop::operate(const std::string& op, Mode mode) {
        if (mode != Mode::Preview && op != "pair" && target().empty()) {
            toggleMenu("devices");
            return;
        }
        Args args;
        if (op == "shot" || op == "status" || op == "pair") args = {op};
        else {
            auto* env = workspace_.current();
            if (!env) throw std::runtime_error("请先新建项目");
            args = plan(*env, op, world(), el("moduleBox")->IsClassSet("hidden") ? "" : value("modules"));
        }
        if (mode == Mode::Preview) {
            output("操作预览 · 未执行", (target().empty() ? "未选择在线设备" : target()) + "\n" + labelFor(args));
            previewOperation_ = op;
            previewArgs_      = args;
            previewTarget_    = target();
            show("execute", op == "pair" || !previewTarget_.empty());
            return;
        }
        if (mode == Mode::ConfirmPreview && (previewTarget_ != target() || previewArgs_ != args))
            throw std::runtime_error("设备、项目或参数已改变，请重新预览。");
        show("execute", false);
        if (op == "sync") {
            // Read the plan first: it decides whether anything would be removed from the phone.
            const auto apply = args;
            args.push_back("--dry-run");
            request(std::move(args));
            pendingSync_ = apply;
            syncTarget_  = target();
            task_.title  = taskTitle(apply);
            text("taskTitle", task_.title);
            text("taskSummary", "正在检查差异…");
            return;
        }
        if (op == "stop" && !confirm(target() + "\n\n停止手机上正在运行的游戏？")) return;
        request(std::move(args));
    }
    void Desktop::code() {
        auto method = value("method");
        if (value("code").empty()) throw std::runtime_error("请输入代码");
        if (target().empty()) throw std::runtime_error("请先选择在线设备");
        Args args{method, "--side", value("side"), "-c", value("code")};
        if (method == "test") args.insert(args.end(), {"--repeat", value("repeat")});
        request(std::move(args));
    }
    void Desktop::replacePreview(Preview next) {
        el("canvas")->SetInnerRML("<div class='hint'>读取控件树或截图后显示画面</div>");
        Rml::ReleaseTexture("?device");
        preview_ = std::move(next);
    }
    void Desktop::result(Reply r) {
        const bool worlds  = r.command == "world";
        const bool listing = worlds
                          && (std::exchange(listingWorlds_, false)
                              || (r.code == 0 && str(r.payload.at("data"), "action") == "list"));
        const bool quiet   = quietCommand(r.command) || listing;
        // Whatever a deletion managed to do, the list on screen is out of date.
        if (worlds && !listing) worldsStale_ = true;
        // A further page of the control tree was fetched in the background.
        const bool page = r.command == "ui" && std::exchange(pageInFlight_, false);
        const bool drop = page && std::exchange(dropPage_, false);
        if (!r.device.empty() && r.device != device_) {
            pendingSync_.clear();
            if (!quiet && !page) finishTask({Report::State::Warn, "设备已切换，未显示原设备的结果"});
            return;
        }
        if (page) {
            if (!drop) {
                if (r.code == 0) inspect(r.payload.at("data"), true);
                else notice(describe(r.command, r.code, r.payload).summary);
                treeHeader();
            }
            return;
        }
        if (listing) {
            if (r.code == 0) showWorlds(r.payload.at("data"));
            else notice(describe(r.command, r.code, r.payload).summary);
            return;
        }
        if (quiet) {
            // A reading that fails (the game is loading, or gone) just leaves a gap.
            if (r.command == "fps") {
                if (r.code == 0) addFps(r.payload.at("data").value("fps", 0.0));
                return;
            }
            if (r.code != 0) {
                if (r.command == "logs") live_ = false;
                notice(describe(r.command, r.code, r.payload).summary);
            } else if (r.command == "logs") appendLogs(r.payload.at("data"));
            else setDevices(r.payload.at("data").at("devices"));
            return;
        }
        if (r.command == "sync" && !pendingSync_.empty() && r.code == 0) {
            auto args = std::exchange(pendingSync_, {});
            if (editing_ || !workspace_.current() || target() != syncTarget_
                || plan(*workspace_.current(), "sync", world()) != args) {
                finishTask({Report::State::Warn, "设备或项目已改变，未写入手机"});
                return;
            }
            const auto removed = destructiveChanges(r.payload.at("data"));
            if (!removed.empty()) {
                // Time spent reading the dialog is not part of the operation.
                const auto asked = Rml::GetSystemInterface()->GetElapsedTime();
                if (!confirm(syncTarget_ + "\n\n同步会从手机上移除以下内容：\n" + removed + "\n\n继续同步？")) {
                    finishTask({Report::State::Warn, "已取消，手机内容未改动"});
                    return;
                }
                task_.started += Rml::GetSystemInterface()->GetElapsedTime() - asked;
            }
            text("taskSummary", "正在上传并重载…");
            send(std::move(args));
            return;
        }
        pendingSync_.clear();
        if (r.command == "ui" && r.code != 0) {
            text("propStatus", "");
            treeHeader();
        }
        if (r.code == 0) {
            const auto& data = r.payload.at("data");
            if (r.command == "ui" && data.contains("controls")) {
                replacePreview(std::move(r.preview));
                inspect(data, false);
            } else if (r.command == "ui" && data.contains("control")) {
                refreshControl(data.at("control"));
                treeHeader();
            } else if (r.command == "shot" && !r.preview.rgba.empty()) {
                replacePreview(std::move(r.preview));
                switchPage(1);
                treeArgs_.clear();
                inspect(Json{{"controls", Json::array()}, {"screen", "截图"}}, false);
                text("nodeInfo", str(data, "path"));
            } else if (r.command == "ui") {
                text("propStatus", describe(r.command, r.code, r.payload).summary);
                treeHeader();
            }
        }
        finishTask(describe(r.command, r.code, r.payload), dump(r.payload));
        if (r.command == "profile") profileResult(r);
        // Show what the game printed while handling the operation.
        const bool ran = r.command == "sync" || r.command == "launch" || r.command == "reload" || r.command == "exec"
                      || r.command == "test";
        if (ran && (r.code == 0 || r.code == 6)) pull_ = true;
    }
    void Desktop::receive() {
        if (!bridge_) return;
        try {
            if (auto s = bridge_->snapshot()) {
                setDevices(s->at("devices"));
                if (s->value("gap", false)) runs_.data.append({"", "WARN", "", "部分历史已过期"});
                for (auto& e : s->at("events")) history(e);
            }
            if (auto r = bridge_->result()) {
                result(std::move(*r));
                if (!queued_.empty() && !bridge_->busy()) send(std::exchange(queued_, {}));
                loadPage();
                if (pull_ && page_ == 0 && visible_ && !bridge_->busy()) readLogs();
                if (worldsStale_ && !bridge_->busy()) loadWorlds();
                schedule();
            }
        } catch (const std::exception& e) {
            // Never leave the task bar spinning after a failure while handling the reply.
            if (task_.running && !bridge_->busy()) finishTask({Report::State::Failed, e.what()});
            else notice(e.what());
        }
    }

    void Desktop::closeRecord() {
        show("detail", false);
        recordCopy_.clear();
        recordFile_.clear();
        logs_.deselect();
        runs_.deselect();
    }
    std::filesystem::path Desktop::modFile(const std::string& name) const {
        const auto* env = workspace_.current();
        if (!env || name.empty() || name.find('\0') != std::string::npos) return {};
        for (const auto& dir : env->dirs) {
            if (!dir.enabled) continue;
            std::error_code failed;
            const auto      root = std::filesystem::weakly_canonical(pathFromUtf8(dir.path), failed);
            if (failed || root.empty()) continue;
            // The name starts at a script folder, which usually sits in a pack folder below the
            // directory the user added (mods/BP/<ScriptFolder>/...).
            std::vector<std::filesystem::path> bases{root};
            for (std::size_t i = 0; i < bases.size() && bases.size() < 64; ++i) {
                if (std::distance(bases[i].begin(), bases[i].end()) - std::distance(root.begin(), root.end()) >= 2) continue;
                for (std::filesystem::directory_iterator it(bases[i], failed), end; !failed && it != end; it.increment(failed))
                    if (it->is_directory(failed) && bases.size() < 64) bases.push_back(it->path());
            }
            for (const auto& base : bases) {
                const auto file = std::filesystem::weakly_canonical(base / pathFromUtf8(name), failed);
                if (failed || !std::filesystem::is_regular_file(file, failed)) continue;
                // The name comes from the device: ".." or an absolute path must not leave the Mod directory.
                const auto inside = file.lexically_relative(root);
                if (!inside.empty() && *inside.begin() != "..") return file;
            }
        }
        return {};
    }
    void Desktop::showRecord(const VirtualList& list) {
        const auto index = list.selectedIndex();
        if (!index) {
            closeRecord();
            return;
        }
        const auto& data = list.data;
        const auto& head = data.at(*index);
        const bool  logs = &list == &logs_, error = head.level == "ERROR", warn = head.level == "WARN";
        auto        brief = [](const std::string& s, std::size_t limit) {
            if (s.size() <= limit) return s;
            auto end = limit;
            while (end && (static_cast<unsigned char>(s[end]) & 192) == 128) --end;
            return s.substr(0, end) + "…";
        };

        std::string          last = head.text, whole = head.text;
        bool                 traced = head.text.find("Traceback") != std::string::npos;
        std::optional<Frame> frame = traceFrame(head.text);
        for (auto i = *index + 1; list.continued(i); ++i) {
            const auto& line = data.at(i);
            whole            += "\n" + line.text;
            traced           = traced || line.text.find("Traceback (most recent call last)") != std::string::npos;
            last             = line.text;
            if (auto found = traceFrame(line.text)) frame = std::move(found); // the innermost call wins
        }
        // A traceback opens with boilerplate; the exception on its last line is what matters.
        const bool traceback = traced && !last.empty() && last.front() != ' ' && last.front() != '\t';
        const auto parts  = splitLog(traceback ? last : head.text, error);
        const auto source = head.source.starts_with('#') ? std::string("游戏") : head.source;

        auto* detail = el("detail");
        detail->SetClass("bad", error);
        detail->SetClass("warn", warn);
        text("badge", error ? (logs ? "错误" : "失败") : warn ? "警告" : head.level == "INFO" ? "信息" : head.level);
        text("recordTitle", brief(logs ? parts.head + parts.tail : head.text, 320));
        text("recordTime", head.stamp.empty() ? "—" : head.stamp);
        text("recordSource", parts.tag.empty() || !logs ? source : source + " · " + parts.tag);
        show("rowFunction", logs && frame && !frame->function.empty());
        show("rowLocation", logs && frame);
        recordFile_.clear();
        if (logs && frame) {
            const auto slash = frame->path.find_last_of("/\\");
            const auto leaf  = slash == std::string::npos ? frame->path : frame->path.substr(slash + 1);
            text("recordFunction", brief(frame->function, 80));
            text("recordLocation", brief(leaf, 80) + ":" + std::to_string(frame->line));
            recordFile_ = modFile(frame->path);
        }
        show("locate", !recordFile_.empty());
        recordCopy_ = std::move(whole);
        text("copyRecord", error ? "复制报错" : "复制内容");

        // The cards that led up to this one, oldest first.
        std::string before;
        auto        at = *index;
        for (int n = 0; logs && n < 4 && at > 0; ++n) {
            --at;
            while (list.continued(at)) --at;
            const auto& row   = data.at(at);
            const auto  other = splitLog(brief(row.text, 160), row.level == "ERROR");
            before = "<div class='prev'><div class='m'>" + esc(other.head + other.tail) + "</div><div class='t'>"
                   + esc(row.stamp) + "</div></div>" + before;
        }
        el("before")->SetInnerRML(before.empty() ? "" : "<h3>发生之前</h3>" + before);
        show("detail", true);
        detail->SetScrollTop(0);
    }

    std::string Desktop::projectsUsing(const std::string& world) const {
        std::string names;
        for (const auto& project : workspace_.environments)
            if (project.world == world) names += (names.empty() ? "" : "、") + project.name;
        return names;
    }
    void Desktop::loadWorlds() {
        if (page_ != 5 || !bridge_ || target().empty()) return;
        if (bridge_->busy() || task_.running) {
            worldsStale_ = true;
            return;
        }
        worldsStale_ = false;
        request({"world", "list"});
        renderWorlds();
    }
    void Desktop::showWorlds(const Json& data) {
        defaultWorld_ = str(data, "default_world");
        auto items    = data.value("worlds", Json::array());
        // The one being played first, then the most recently played.
        std::stable_sort(items.begin(), items.end(), [](const Json& a, const Json& b) {
            if (flag(a, "in_use") != flag(b, "in_use")) return flag(a, "in_use");
            return number(a, "last_played") > number(b, "last_played");
        });
        worlds_ = std::move(items);
        std::set<std::string> kept;
        for (const auto& world : worlds_)
            if (!flag(world, "in_use") && picked_.contains(str(world, "id"))) kept.insert(str(world, "id"));
        picked_ = std::move(kept);
        renderWorlds();
    }
    void Desktop::renderWorlds() {
        auto choice = [](const std::string& value) -> std::string {
            if (value == "flat") return "超平坦";
            if (value == "infinite") return "无限";
            if (value == "old") return "旧版";
            if (value == "creative") return "创造";
            if (value == "survival") return "生存";
            if (value == "adventure") return "冒险";
            return value;
        };
        // A size the way a reader compares it.
        auto amount = [](std::int64_t bytes) -> std::string {
            if (bytes >= (1 << 30)) {
                std::ostringstream gigabytes;
                gigabytes << std::fixed << std::setprecision(1) << double(bytes) / (1 << 30) << " GB";
                return gigabytes.str();
            }
            if (bytes >= (1 << 20)) return std::to_string(bytes >> 20) + " MB";
            return bytes > 0 ? "不足 1 MB" : "";
        };
        std::string  rows;
        bool         sizes = false;
        std::int64_t total = 0, chosen = 0;
        for (std::size_t i = 0; i < worlds_.size(); ++i) {
            const auto& world = worlds_[i];
            const auto  id = str(world, "id"), name = str(world, "name"), used = projectsUsing(id);
            const bool  locked = flag(world, "in_use"), configured = flag(world, "configured");

            std::string meta = configured ? choice(str(world, "type")) + " · " + choice(str(world, "game_mode")) : "";
            const auto  packs = world.value("behavior_packs", Json::array()).size()
                             + world.value("resource_packs", Json::array()).size();
            auto add = [&](const std::string& part) { meta += (meta.empty() ? "" : " · ") + part; };
            if (packs) add(std::to_string(packs) + " 个包");
            // Older phone builds report neither size nor time.
            if (world.contains("size_bytes")) {
                sizes            = true;
                const auto bytes = number(world, "size_bytes");
                total            += bytes;
                if (picked_.contains(id)) chosen += bytes;
                if (bytes > 0) add(amount(bytes));
            }
            if (!flag(world, "created")) add("尚未生成");
            else if (const auto played = number(world, "last_played")) {
                const auto days = std::max<std::int64_t>(0, (nowMillis() - played) / (kWeek / 7));
                add(days == 0 ? "今天玩过" : std::to_string(days) + " 天前玩过");
            }

            std::string tags;
            if (locked) tags += "<div class='tag live'>使用中</div>";
            if (id == defaultWorld_) tags += "<div class='tag'>默认</div>";
            if (!used.empty()) tags += "<div class='tag ellipsis'>项目：" + esc(used) + "</div>";
            if (!configured) tags += "<div class='tag warn'>非 NetherLink 配置</div>";

            rows += std::string("<div class='save") + (picked_.contains(id) ? " picked" : "")
                  + (locked ? " locked" : "") + "' id='world" + std::to_string(i)
                  + "'><div class='box'><img class='glyph' sprite='check'/></div><div class='text'>"
                  + "<div class='title'><div class='name ellipsis'>" + esc(name.empty() ? id : name) + "</div>"
                  + (name.empty() || name == id ? "" : "<div class='key ellipsis'>" + esc(id) + "</div>")
                  + "</div><div class='meta'>" + esc(meta) + "</div></div>" + tags + "</div>";
        }
        if (rows.empty()) {
            const auto note = target().empty() ? "选择在线设备后查看手机上的存档。"
                            : listingWorlds_   ? "正在读取…"
                                               : "手机上还没有存档。";
            rows            = std::string("<div class='nothing'>") + note + "</div>";
        }
        el("worlds")->SetInnerRML(rows);
        std::string summary = worlds_.empty() ? "" : "共 " + std::to_string(worlds_.size()) + " 个";
        if (total) summary += " · " + amount(total);
        if (!picked_.empty()) summary += "　已选 " + std::to_string(picked_.size()) + " 个" + (chosen ? "，" + amount(chosen) : "");
        text("worldsSummary", summary);
        show("worldsStale", sizes);
        text("worldsRemove", picked_.empty() ? "删除" : "删除 " + std::to_string(picked_.size()));
        el("worldsRemove")->SetClass("off", picked_.empty() || task_.running);
    }
    void Desktop::removeWorlds() {
        if (picked_.empty()) return;
        std::string names;
        std::size_t listed = 0;
        Args        args{"world", "remove", "--"};
        for (const auto& id : picked_) {
            args.push_back(id);
            if (++listed > 10) continue;
            const auto used = projectsUsing(id);
            names          += "\n" + id + (used.empty() ? "" : "（项目 " + used + " 在用）");
        }
        if (listed > 10) names += "\n… 共 " + std::to_string(listed) + " 个";
        if (!confirm(
                target() + "\n\n从手机上删除这 " + std::to_string(listed) + " 个存档？" + names
                + "\n\n存档数据无法恢复；不再被其他存档使用的 Mod 包会一并删除。"
            ))
            return;
        request(std::move(args));
        picked_.clear();
        renderWorlds();
    }

    void Desktop::action(const std::string& id) {
        auto index = [&](std::size_t prefix) { return static_cast<std::size_t>(std::stoul(id.substr(prefix))); };
        if (editing_) {
            if (id == "cancel") {
                editing_ = false;
                show("editor", false);
            } else if (id == "save") saveDraft();
            else if (id == "removeEnv" && editIndex_) {
                if (confirm("移除这个项目？不会删除目录或手机存档。")) {
                    auto next = workspace_;
                    next.environments.erase(next.environments.begin() + *editIndex_);
                    next.selected = 0;
                    if (!readOnly_) save(file_, next);
                    workspace_ = std::move(next);
                    editing_   = false;
                    show("editor", false);
                    environments();
                }
            } else if (id == "import") {
                auto files = platform_.pick(false);
                if (files.empty()) return;
                host::McdevProjectOptions options;
                options.config  = files.front();
                options.project = files.front().parent_path();
                auto result     = host::loadMcdevProject(options);
                if (!result) throw std::runtime_error(result.error().message);
                const auto& project = result.value().value();
                readDraft();
                if ((!draft_.name.empty() || !draft_.dirs.empty() || !draft_.world.empty())
                    && !confirm("用导入的项目替换当前草稿？"))
                    return;
                draft_       = {};
                draft_.name  = pathToUtf8(project.projectDir.filename());
                draft_.world = project.worldId;
                for (const auto& dir : project.modDirs) draft_.dirs.push_back({pathToUtf8(dir)});
                value("envName", draft_.name);
                value("world", draft_.world);
                value("reload", "auto");
                text("editError", "仅导入存档 ID 和已启用目录；其他世界参数与重建选项不迁移。");
                directories();
            } else if (id == "addPath" || id == "addDir" || id.starts_with("delete")) {
                readDraft();
                if (id == "addPath") {
                    if (value("newPath").empty()) return;
                    draft_.dirs.push_back({value("newPath")});
                    value("newPath", "");
                } else if (id == "addDir") {
                    for (auto& dir : platform_.pick(true)) draft_.dirs.push_back({pathToUtf8(dir)});
                } else {
                    auto i = index(6);
                    if (i < draft_.dirs.size()) draft_.dirs.erase(draft_.dirs.begin() + i);
                }
                directories();
            }
            schedule();
            return;
        }
        if (task_.running
            && std::find(std::begin(kCommandButtons), std::end(kCommandButtons), id) != std::end(kCommandButtons))
            return;
        if (perfAction(id)) return;
        if (id.starts_with("menuItem")) {
            const auto i = index(8);
            if (i >= menuItems_.size()) return;
            const auto cmd    = menuItems_[i].action;
            const auto anchor = menuAnchor_;
            closeMenu();
            el(anchor)->Focus();
            action(cmd);
            return;
        }
        if (id == "theme" || id == "devices" || id == "moreActions") {
            toggleMenu(id);
            return;
        }
        closeMenu();
        if (id.starts_with("theme:")) {
            const auto old   = workspace_.theme;
            workspace_.theme = id.substr(6);
            try {
                persist();
            } catch (...) {
                workspace_.theme = old;
                throw;
            }
            theme();
            return;
        }
        if (id.starts_with("target:")) {
            const auto chosen = id.substr(7);
            for (const auto& d : devices_)
                if (str(d, "id") == chosen) {
                    selectDevice(chosen);
                    break;
                }
            return;
        }
        if (id.starts_with("pick")) {
            const auto chosen = choices_.at(std::stoul(matches_.at(index(4)))).second;
            auto       q      = value("query");
            value("query", "");
            show("choices", false);
            el("query")->Blur();
            if (chosen == "logSearch") {
                switchPage(0);
                show("filterBar", true);
                value("filter", q);
                filter();
            } else action(chosen);
            return;
        }
        if (id != "query") show("choices", false);
        if (id.starts_with("tab") && id.size() == 4 && id.back() >= '0' && id.back() <= '5') switchPage(int(index(3)));
        else if (id.starts_with("world") && id.size() > 5 && isdigit(static_cast<unsigned char>(id[5]))) {
            const auto i = index(5);
            if (i >= worlds_.size() || flag(worlds_[i], "in_use")) return;
            const auto world = str(worlds_[i], "id");
            if (!picked_.erase(world)) picked_.insert(world);
            renderWorlds();
        } else if (id == "worldsStale") {
            picked_.clear();
            for (const auto& world : worlds_) {
                const auto key    = str(world, "id");
                const auto played = number(world, "last_played");
                // Nothing a project, the default or the player's own game menu created.
                if (flag(world, "in_use") || !flag(world, "configured") || key == defaultWorld_
                    || !projectsUsing(key).empty())
                    continue;
                if (!flag(world, "created") || (played && nowMillis() - played > kWeek)) picked_.insert(key);
            }
            notice(picked_.empty() ? "没有可以清理的存档：项目在用的、默认的和 7 天内玩过的都不会选中。" : "");
            renderWorlds();
        } else if (id == "worldsReload") {
            if (target().empty()) toggleMenu("devices");
            else loadWorlds();
        } else if (id == "worldsRemove") removeWorlds();
        else if (id == "createFirst" || id == "new" || id == "edit") edit(id != "edit");
        else if (id == "importFirst") {
            edit(true);
            action("import");
        } else if (id == "dismiss") notice("");
        else if (id.starts_with("env") && id.size() > 3 && isdigit(static_cast<unsigned char>(id[3]))) {
            auto i = index(3);
            if (i >= workspace_.environments.size()) return;
            workspace_.selected  = i;
            workspace_.collapsed = false;
            layout();
            environments();
            persist();
            // Picked from the search box, the project may be outside the visible part of the list.
            context_.Update();
            el("env" + std::to_string(i))->ScrollIntoView(Rml::ScrollAlignment::Nearest);
        } else if (id.starts_with("mod") && id.size() > 3 && isdigit(static_cast<unsigned char>(id[3]))) {
            auto next = workspace_;
            if (!next.current()) return;
            auto& dirs = next.environments[next.selected].dirs;
            auto  i    = index(3);
            if (i >= dirs.size()) return;
            dirs[i].enabled = !dirs[i].enabled;
            next.validate();
            if (!readOnly_) save(file_, next);
            workspace_ = std::move(next);
            environments();
        } else if (id == "toggle" || id == "swap" || id == "reset") {
            if (id == "reset") {
                workspace_.right     = false;
                workspace_.sidebar   = Workspace{}.sidebar;
                workspace_.collapsed = false;
            } else if (id == "swap") workspace_.right = !workspace_.right;
            else workspace_.collapsed = !workspace_.collapsed;
            layout();
            persist();
        } else if (id == "github")
            platform_.openUrl("https://github.com/GitHub-Zero123/NetherLink");
        else if (id == "close") platform_.close();
        else if (id == "min") platform_.minimize();
        else if (id == "max") platform_.toggleMaximize();
        else if (id == "query" || id == "searchBox") {
            el("query")->Focus();
            search();
        } else if (id == "filterFocus") {
            switchPage(0);
            show("filterBar", true);
            el("filter")->Focus();
        } else if (id == "clearFilter") {
            value("filter", "");
            filter();
            el("filter")->Blur();
            show("filterBar", false);
        } else if (id == "resetFilters") {
            value("source", "");
            level_.clear();
            action("clearFilter");
            filter();
        } else if (id == "filter" || id == "source") filter();
        else if (id == "errors" || id.starts_with("level-")) {
            level_ = id == "errors" ? "ERROR" : id == "level-all" ? "" : id.substr(6);
            filter();
        } else if (id == "closeDetail") closeRecord();
        else if (id == "copyRecord") Rml::GetSystemInterface()->SetClipboardText(recordCopy_);
        else if (id == "locate") {
            if (!recordFile_.empty()) platform_.reveal(recordFile_);
        } else if (id == "latest") {
            logs_.follow(true);
            unseen_ = 0;
        } else if (id == "runsLatest") runs_.follow(true);
        else if (id == "reloadDevices") request({"devices"});
        else if (id == "pair") request({"pair"});
        else if (id == "connect") {
            if (devices_.empty()) request({"pair"});
            else toggleMenu("devices");
        } else if (id == "refresh") {
            if (target().empty()) request({"devices"});
            else readLogs();
        } else if (id == "live") {
            if (target().empty()) {
                toggleMenu("devices");
                return;
            }
            live_     = !live_;
            wantLive_ = live_;
            if (live_) readLogs();
            schedule();
        } else if (id == "specifyModules") {
            show("moduleBox", true);
            el("modules")->Focus();
        } else if (id == "cancelModules") {
            value("modules", "");
            show("moduleBox", false);
        } else if (id == "applyModules") {
            if (value("modules").empty()) throw std::runtime_error("请输入要热更的模块名");
            operate("python", Mode::Direct);
        } else if (id == "launch" || id == "sync" || id == "python" || id == "shot") {
            show("moduleBox", false);
            operate(id, Mode::Direct);
        } else if (id.starts_with("do:")) operate(id.substr(3), Mode::Direct);
        else if (id.starts_with("op:")) operate(id.substr(3), Mode::Preview);
        else if (id == "execute") operate(previewOperation_, Mode::ConfirmPreview);
        else if (id == "run") code();
        else if (id == "method") {
            bool test = value("method") == "test";
            value("side", test ? "server" : "client");
            show("repeat", test);
        } else if (id == "hideResult") show("results", false);
        else if (id == "copy") Rml::GetSystemInterface()->SetClipboardText(showRaw_ ? rawOutput_ : lastOutput_);
        else if (id == "raw") {
            showRaw_ = !showRaw_;
            renderOutput();
        } else if (id == "taskDetail") {
            if (taskShown_ && !el("results")->IsClassSet("hidden")) {
                show("results", false);
                return;
            }
            output(task_.title, task_.detail, task_.raw);
            taskShown_ = true;
            if (task_.detail.empty() && !task_.raw.empty()) {
                showRaw_ = true;
                renderOutput();
            }
        } else if (id == "taskLogs") {
            switchPage(0);
            logs_.follow(true);
            show("taskLogs", false);
        } else if (id == "taskClose") show("task", false);
        else if (id == "observe") request({"observe"});
        else if (id == "inspectTree" || id == "find") {
            Args args = id == "find" ? Args{"ui", "find", "--text", value("needle"), "--shot", "--limit", "100"}
                                     : Args{"ui", "tree", "--all", "--shot", "--limit", "100"};
            request(args);
            // A page still on its way belongs to the old read.
            treeArgs_ = args;
            wantPage_ = false;
            dropPage_ = pageInFlight_;
        } else if (id == "more") {
            wantPage_ = nextPage_ >= 0;
            loadPage();
            treeHeader();
        } else if (id == "foldAll") {
            // Fold everything if anything below a root shows, else open everything.
            bool any = false;
            for (auto i : tree_.rows()) any |= tree_.node(i).depth > 0;
            tree_.openAll(!any);
            treeDirty_ = true;
        } else if (id == "boxes") {
            outlines_ = !outlines_;
            el("boxes")->SetClass("active", outlines_);
            renderOutlines();
        } else if (id.starts_with("ui:")) {
            const auto control = static_cast<std::size_t>(std::stoul(id.substr(id.rfind(':') + 1)));
            if (control >= tree_.size()) return;
            if (id.starts_with("ui:fold:")) {
                tree_.open(control, !tree_.open(control));
                treeDirty_ = true;
            } else selectControl(control, id.starts_with("ui:pick:"));
        } else if (id == "copyPath") {
            if (selected_ == UiTree::none) return;
            Rml::GetSystemInterface()->SetClipboardText(selectedPath());
            text("propStatus", "路径已复制");
        } else if (id == "inspect" || id == "wait" || id == "click") {
            // Waiting also works for a control that is not on screen yet, typed by hand.
            auto path = selectedPath();
            if (id == "wait" && !value("needle").empty()) path = value("needle");
            if (path.empty()) throw std::runtime_error("请先选择控件");
            Args args = {"ui", id, "--path", path};
            if (!screen_.empty()) args.insert(args.end(), {"--screen", screen_});
            if (id == "click" && !confirm(target() + "\n点击 " + screen_ + " / " + path + "？")) return;
            request(std::move(args));
            text("propStatus", id == "wait" ? "等待中…" : id == "click" ? "点击中…" : "刷新中…");
        }
    }
    void Desktop::ProcessEvent(Rml::Event& event) {
        if (setting_) return;
        auto*      node  = event.GetTargetElement();
        const bool click = event.GetType() == "click";
        // The tree and the picture have no ids of their own: they are told apart by position.
        if (page_ == 1 && (click || event.GetType() == "mousemove")
            && pointAt(node, event.GetParameter<float>("mouse_x", 0), event.GetParameter<float>("mouse_y", 0), click))
            return;
        if (page_ == 3 && click && pickProfileRow(node)) return;
        if (event.GetType() == "mousemove") return;
        if (event.GetType() == "mousescroll") {
            // Shift turns the wheel sideways in the control tree.
            if (page_ == 1 && event.GetParameter<int>("shift_key", 0) && el("tree")->Contains(node)) {
                scrollTree(event.GetParameter<float>("wheel_delta_y", 0));
                event.StopPropagation();
            }
            return;
        }
        if (event.GetType() == "scroll") {
            if (node == el("logView")) logs_.onScroll();
            if (node == el("runView")) runs_.onScroll();
            return;
        }
        auto id = actionId(node);
        if (event.GetType() == "change") {
            if (id == "newPath" && event.GetParameter<bool>("linebreak", false)) actions_.push_back("addPath");
            if (id == "query" || id == "filter" || id == "source" || id == "method") {
                if (actions_.empty() || actions_.back() != id) actions_.push_back(id);
            }
            return;
        }
        if (id == "logView" || id == "runView") {
            auto& list = id == "logView" ? logs_ : runs_;
            if (list.select(node)) showRecord(list);
        } else if (id != "method" && id != "filter" && id != "source") actions_.push_back(id);
    }
    // DOM mutations are deferred until the Win32/RmlUi input dispatch stack has unwound.
    void Desktop::dispatch() {
        while (!actions_.empty()) {
            auto id = std::move(actions_.front());
            actions_.pop_front();
            try {
                action(id);
            } catch (const std::exception& e) {
                if (editing_) text("editError", e.what());
                else notice(e.what());
            }
        }
    }

    bool Desktop::key(const KeyPress& press) {
        const Key k = press.key;
        if (menuKey(k)) return true;
        if (k == Key::Escape) {
            if (!drag_.empty()) cancelDrag();
            else if (editing_) actions_.push_back("cancel");
            else if (!el("choices")->IsClassSet("hidden")) {
                show("choices", false);
                el("query")->Blur();
            } else if (page_ == 0 && !el("filterBar")->IsClassSet("hidden")) actions_.push_back("clearFilter");
            else if (!el("results")->IsClassSet("hidden")) show("results", false);
            else closeRecord();
            return true;
        }
        if (editing_) return false;
        if (!el("choices")->IsClassSet("hidden") && !matches_.empty()) {
            if (k == Key::Up || k == Key::Down) {
                match_ = (match_ + (k == Key::Up ? -1 : 1) + int(matches_.size())) % int(matches_.size());
                renderChoice();
                return true;
            }
            if (k == Key::Enter) {
                actions_.push_back("pick" + std::to_string(match_));
                return true;
            }
        }
        if (page_ == 1 && context_.GetFocusElement() == el("tree") && inspectorKey(k)) return true;
        const bool command = press.command, alt = press.alt;
        if ((page_ == 0 || page_ == 4) && context_.GetFocusElement() == el(page_ == 0 ? "logView" : "runView")) {
            auto& list = page_ == 0 ? logs_ : runs_;
            if (k == Key::Up || k == Key::Down) {
                if (list.navigate(k == Key::Up ? -1 : 1)) showRecord(list);
                return true;
            }
            if (command && k == Key::C) {
                if (list.selected()) Rml::GetSystemInterface()->SetClipboardText(recordCopy_);
                return true;
            }
            if (command && k == Key::End) {
                list.follow(true);
                return true;
            }
        }
        if (command && k == Key::K) {
            el("query")->Focus();
            search();
        } else if (command && k == Key::F) actions_.push_back("filterFocus");
        else if (command && k == Key::Enter && page_ == 2) actions_.push_back("run");
        else if (press.control && k == Key::Tab)
            actions_.push_back("tab" + std::to_string((page_ + (press.shift ? 5 : 1)) % 6));
        else if (alt && k >= Key::Digit1 && k <= Key::Digit6)
            actions_.push_back(std::array{"toggle", "tab0", "tab3", "tab4", "tab1", "tab2"}[int(k) - int(Key::Digit1)]);
        else if (alt && k == Key::D) actions_.push_back("swap");
        else if (alt && k == Key::N) actions_.push_back("new");
        else if (!alt && k == Key::F4) actions_.push_back("edit");
        else if ((!alt && k == Key::F5) || (platform_.macStyle() && command && k == Key::R)) actions_.push_back("sync");
        else return false;
        return true;
    }
    Hit Desktop::hit(int x, int y) {
        if (editing_ || y > 56 * dpi_) return Hit::Client;
        const auto id = actionId(context_.GetElementAtPoint({float(x), float(y)}));
        if (id == "max") return Hit::MaximizeButton;
        const bool caption =
            id == "root" || id == "header" || id == "headLeft" || id == "actions" || id == "winButtons";
        return caption ? Hit::Caption : Hit::Client;
    }
    bool Desktop::mouse(Pointer event, int x, int y) {
        if (event == Pointer::DoubleClick && !editing_) {
            if (actionId(context_.GetElementAtPoint({float(x), float(y)})) != "divider") return false;
            workspace_.sidebar = Workspace{}.sidebar;
            layout();
            environments();
            try {
                persist();
            } catch (const std::exception& e) {
                notice(e.what());
            }
            return true;
        }
        if (event == Pointer::Down && !editing_) {
            const auto id = actionId(context_.GetElementAtPoint({float(x), float(y)}));
            if (!menuAnchor_.empty() && id != menuAnchor_ && id != "popup" && !id.starts_with("menuItem")) closeMenu();
            if (id != "query" && !id.starts_with("pick")) show("choices", false);
            if (id != "divider") return false;
            drag_     = id;
            dragX_    = x;
            dragY_    = y;
            oldWidth_ = std::clamp(workspace_.sidebar, 232, 420);
            el("divider")->SetClass("dragging", true);
            platform_.capturePointer(true);
            return true;
        }
        if (drag_.empty()) return false;
        if (event == Pointer::Move) {
            int maxWidth = std::max(232, std::min(420, int(context_.GetDimensions().x / dpi_) - 510));
            workspace_.sidebar =
                std::clamp(oldWidth_ + int((x - dragX_) / dpi_) * (workspace_.right ? -1 : 1), 232, maxWidth);
        }
        if (event == Pointer::Up) {
            el("divider")->SetClass("dragging", false);
            drag_.clear();
            platform_.capturePointer(false);
            layout();
            environments();
            try {
                persist();
            } catch (const std::exception& e) {
                notice(e.what());
            }
        }
        return true;
    }
    void Desktop::cancelDrag() {
        if (drag_.empty()) return;
        el("divider")->SetClass("dragging", false);
        workspace_.sidebar = oldWidth_;
        drag_.clear();
        platform_.capturePointer(false);
        layout();
    }
    void Desktop::hint() {
        const auto id       = actionId(context_.GetHoverElement());
        const auto now      = Rml::GetSystemInterface()->GetElapsedTime();
        const auto eligible = !editing_ && drag_.empty() && menuAnchor_.empty() && el("choices")->IsClassSet("hidden");
        if (!eligible || id != hintTarget_) {
            hintTarget_ = eligible ? id : "";
            hintSince_  = now;
            if (!el("tooltip")->IsClassSet("hidden")) {
                show("tooltip", false);
                context_.Update();
            }
        }
        if (!eligible || !el("tooltip")->IsClassSet("hidden")) return;
        static constexpr std::pair<std::string_view, std::string_view> labels[] = {
            {"theme", "切换主题"},
            {"github", "打开 GitHub 仓库"},
            {"refresh", "刷新日志"},
            {"inspectTree", "读取手机上当前界面的控件"},
            {"divider", "拖动调整宽度"},
            {"edit", "编辑项目   F4"},
            {"live", "开启或停止实时读取"},
            {"sync", "同步改动并自动重载；有删除时先确认   F5"},
            {"python", "重载手机上的 Python 模块，不上传本地文件"},
            {"launch", "启动或复用当前存档，不自动同步"}
        };
        for (auto [key, label] : labels) {
            if (key != id) continue;
            const auto remaining = hintSince_ + 0.5 - now;
            if (remaining > 0) {
                context_.RequestNextUpdate(remaining);
                return;
            }
            auto*      button = el(id);
            const auto pos    = button->GetAbsoluteOffset(Rml::BoxArea::Border);
            const auto extent = context_.GetDimensions();
            auto*      tip    = el("tooltip");
            std::string shown{label};
            if (platform_.macStyle()) {
                for (auto [from, to] : {std::pair{"Ctrl ", "⌘ "}, {"Alt ", "⌥ "}, {"F5", "⌘ R"}})
                    if (const auto at = shown.find(from); at != std::string::npos)
                        shown.replace(at, std::string_view(from).size(), to);
            }
            text("tooltip", shown);
            show("tooltip", true);
            tip->SetProperty("left", "0px");
            tip->SetProperty("top", "0px");
            context_.Update();
            const float x =
                std::clamp(pos.x, 6 * dpi_, std::max(6 * dpi_, extent.x - tip->GetOffsetWidth() - 6 * dpi_));
            const float y = pos.y + button->GetOffsetHeight() + 6 * dpi_;
            tip->SetProperty("left", std::to_string(int(x)) + "px");
            tip->SetProperty(
                "top",
                std::to_string(
                    int(y + tip->GetOffsetHeight() < extent.y ? y : pos.y - tip->GetOffsetHeight() - 4 * dpi_)
                ) + "px"
            );
            context_.Update();
            return;
        }
    }
    void Desktop::update(float dpi) {
        dpi_ = dpi;
        if (maximized_ != platform_.maximized()) {
            maximized_ = !maximized_;
            el("maxIcon")->SetAttribute("sprite", maximized_ ? "restore" : "maximize");
        }
        if (drag_ == "divider") layout();
        // Below this width the record panel would squeeze the log, so it floats over it instead.
        doc_.SetClass("narrow", context_.GetDimensions().x < 1180 * dpi);
        if (page_ == 0) {
            const bool empty = !logs_.data.size();
            show("empty", empty);
            if (empty) {
                const bool        connected = !target().empty();
                const bool        filtered  = logs_.data.filtered();
                text(
                    "emptyTitle",
                    filtered           ? "没有匹配的日志"
                    : connected        ? "暂无日志"
                    : devices_.empty() ? "连接安卓设备"
                                       : "选择调试设备"
                );
                text(
                    "emptyHint",
                    filtered           ? "试试更换关键词、会话或日志级别。"
                    : connected        ? "点击刷新，或开启实时读取。"
                    : devices_.empty() ? "请在手机上打开 NetherLink，扫码或输入配对码。"
                                       : "从设备菜单选择在线设备，或配对新设备。"
                );
                text("connect", devices_.empty() ? "配对设备" : "选择设备");
                show("emptyActions", !connected && !filtered);
                show("resetFilters", filtered);
            }
            text("errors", logs_.data.errors() ? "错误 " + std::to_string(logs_.data.errors()) : "错误");
            el("errors")->SetClass("none", !logs_.data.errors());
            if (logs_.following()) unseen_ = 0;
            show("latest", !logs_.following());
            if (!logs_.following()) text("latest", unseen_ ? "回到最新 +" + std::to_string(unseen_) : "回到最新");
        }
        if (!el("task")->IsClassSet("hidden")) {
            const bool open = taskShown_ && !el("results")->IsClassSet("hidden");
            text("taskDetail", open ? "收起详情" : "详情");
        }
        if (task_.running) {
            const auto elapsed = std::max(0.0, Rml::GetSystemInterface()->GetElapsedTime() - task_.started);
            text("taskTime", std::to_string(int(elapsed)) + " s");
            el("taskBar")->SetProperty("left", std::to_string(int(std::fmod(elapsed, 1.4) / 1.4 * 128) - 28) + "%");
        }
        if (page_ == 2) text("runTarget", target().empty() ? "未选择在线设备" : "执行于 " + target());
        if (page_ == 0) logs_.prepare(dpi);
        if (page_ == 4) runs_.prepare(dpi);
        context_.Update();
        if ((page_ == 0 && logs_.sync(dpi)) || (page_ == 4 && runs_.sync(dpi))) context_.Update();
        if (page_ == 1) syncInspector();
        if (sampling_ && Rml::GetSystemInterface()->GetElapsedTime() >= sampleEnd_) {
            try {
                stopSample();
            } catch (const std::exception& e) {
                sampling_ = false;
                notice(e.what());
            }
        }
        if (page_ == 3) {
            syncFps();
            syncProfile();
            context_.Update();
        }
        dismissTask();
        hint();
    }
    void Desktop::stress() {
        workspace_.environments = {
            {"商店联调", "shop_dev", {{"D:/ShopMod/behavior"}, {"D:/ShopMod/resource"}}},
            {"大厅回归", "lobby_test", {}},
            {"公会系统", "guild_dev", {{"D:/Guild/behavior"}}}
        };
        environments();
        struct Line {
            const char *level, *source, *text;
        };
        static constexpr Line lines[] = {
            {"INFO", "server", "[NL_TEST] {\"case\":\"player_ready\",\"ok\":true}"},
            {"INFO", "client", "[ShopMod] 打开商店界面"},
            {"INFO", "server", "[ShopMod] 购买请求  goods=12 count=1"},
            {"INFO", "server", "[ShopMod] Loaded 24 goods from config/shop.json"},
            {"INFO", "client", "[ShopMod] UI registered: shop.main_screen"},
            {"WARN", "server", "[Inventory] Item not found: shop:golden_key"}
        };
        for (int i = 0; i < 100000; i++) {
            char stamp[16];
            std::snprintf(stamp, sizeof(stamp), "00:%02d:%02d.%03d", i / 3600 % 60, i / 60 % 60, i * 173 % 1000);
            const auto  n    = " #" + std::to_string(i);
            const auto& line = lines[i % std::size(lines)];
            if (i % 43 == 20) {
                logs_.data.append({stamp, "ERROR", "server", "[Inventory] AssertionError: Expected 1, got 0" + n});
                logs_.data.append({stamp, "ERROR", "server", "  File \"tests/inventory.py\", line 42, in check_reward", true});
                i += 1;
            } else {
                const bool json = std::string_view(line.text).starts_with("[NL_TEST]");
                logs_.data.append({stamp, line.level, line.source, json ? line.text : line.text + n});
            }
        }
    }
} // namespace nl::gui
