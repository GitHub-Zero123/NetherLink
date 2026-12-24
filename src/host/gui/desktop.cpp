#include "desktop.hpp"

#include "netherlink/common/file_tree.hpp"
#include "netherlink/host/mcdev_project.hpp"
#include <RmlUi_Platform_Win32.h>
#include <shobjidl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <chrono>
#include <cmath>
#include <sstream>
#include <iomanip>

namespace nl::gui {
    namespace {
        using namespace std::chrono_literals;
        using Microsoft::WRL::ComPtr;
        std::string esc(const std::string& s) { return Rml::StringUtilities::EncodeRml(s); }
        std::string str(const Json& obj, const char* name) {
            auto it = obj.find(name);
            return it != obj.end() && it->is_string() ? it->get<std::string>() : "";
        }
        std::string dump(const Json& j) { return j.dump(2, ' ', false, Json::error_handler_t::replace); }
        std::string timeOf(std::int64_t ms) {
            auto    sec = static_cast<std::time_t>(ms / 1000);
            std::tm local{};
            if (sec < 0 || localtime_s(&local, &sec)) return "-";
            std::ostringstream out;
            out << std::put_time(&local, "%H:%M:%S") << '.' << std::setfill('0') << std::setw(3) << ms % 1000;
            return out.str();
        }
        std::string actionId(Rml::Element* target) {
            for (auto* e = target; e; e = e->GetParentNode())
                if (!e->GetId().empty()) return e->GetId();
            return {};
        }
        std::vector<std::filesystem::path> pick(HWND hwnd, bool folders) {
            ComPtr<IFileOpenDialog> dlg;
            if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
                throw std::runtime_error("无法打开文件选择器");
            DWORD flags = FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
            if (folders) flags |= FOS_PICKFOLDERS | FOS_ALLOWMULTISELECT;
            else {
                flags |= FOS_FILEMUSTEXIST;
                COMDLG_FILTERSPEC spec{L"MCDevTool (*.json)", L"*.json"};
                dlg->SetFileTypes(1, &spec);
            }
            dlg->SetOptions(flags);
            if (FAILED(dlg->Show(hwnd))) return {};
            ComPtr<IShellItemArray> items;
            if (FAILED(dlg->GetResults(&items))) return {};
            DWORD count = 0;
            items->GetCount(&count);
            std::vector<std::filesystem::path> result;
            for (DWORD i = 0; i < count; ++i) {
                ComPtr<IShellItem> item;
                PWSTR              file = nullptr;
                if (SUCCEEDED(items->GetItemAt(i, &item))
                    && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &file))) {
                    result.emplace_back(file);
                    CoTaskMemFree(file);
                }
            }
            return result;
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
            "more",
            "find",
            "observe",
            "inspect",
            "wait",
            "click",
            "execute"
        };
        std::string labelFor(const Args& args) {
            std::string result = "nlk";
            for (const auto& a : args) result += " " + (a.find(' ') == std::string::npos ? a : "\"" + a + "\"");
            return result;
        }
    } // namespace

    Desktop::Desktop(HWND window, Rml::Context& context, Rml::ElementDocument& doc, Preview& preview, bool demo)
    : window_(window),
      context_(context),
      doc_(doc),
      preview_(preview),
      logs_(el("logView")),
      runs_(el("runView")) {
        file_     = homeDirectory() / "environments.json";
        readOnly_ = demo;
        if (!demo) {
            try {
                std::filesystem::create_directories(file_.parent_path());
                bridge_    = std::make_unique<Bridge>(window_, file_.parent_path());
                workspace_ = load(file_);
            } catch (const std::exception& e) {
                readOnly_ = true;
                notice(std::string("无法加载工作区，本次修改不会保存：") + e.what());
            }
        }
        choices_ = {{"日志", "tab0"},          {"UI 调试", "tab1"},
                    {"代码执行", "tab2"},      {"性能调试", "tab3"},
                    {"运行记录", "tab4"},      {"新建测试环境", "new"},
                    {"编辑测试环境", "edit"},  {"侧栏换边", "swap"},
                    {"还原布局", "reset"},     {"日志搜索", "filterFocus"},
                    {"主题切换", "theme"},     {"GitHub 仓库", "github"},
                    {"连接设备", "connect"},   {"Python 热更", "op:python"},
                    {"重进存档", "op:world"},  {"资源重载", "op:addons"},
                    {"游戏截图", "op:shot"},   {"检查差异", "op:check"},
                    {"启动存档", "op:launch"}, {"同步并重载", "op:sync"}};
        layout();
        theme();
        environments();
        switchPage(0);
        for (auto type : {"click", "change", "scroll"}) context_.AddEventListener(type, this, true);
    }
    Desktop::~Desktop() {
        KillTimer(window_, 1);
        KillTimer(window_, 2);
        for (auto type : {"click", "change", "scroll"}) context_.RemoveEventListener(type, this, true);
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
    void Desktop::beginTask(const std::string& title, const std::string& stage) {
        task_ = {title, "", "", true, Rml::GetSystemInterface()->GetElapsedTime()};
        for (auto state : {"done", "warn", "failed"}) el("task")->SetClass(state, false);
        text("taskTitle", title);
        text("taskSummary", stage);
        text("taskTime", "");
        show("taskDetail", false);
        show("taskClose", false);
        show("taskTrack", true);
        show("task", true);
        show("results", false);
        notice("");
        taskBusy(true);
        if (visible_) SetTimer(window_, 2, 40, nullptr);
    }
    void Desktop::finishTask(const Report& report, const std::string& raw) {
        KillTimer(window_, 2);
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
        show("task", true);
        taskBusy(false);
        if (report.open) output(task_.title, report.detail, raw);
    }
    bool Desktop::confirm(const std::string& q) {
        // The modal loop may deliver a device snapshot while the user decides.
        const auto previous = target();
        const auto response = MessageBoxW(
            window_,
            RmlWin32::ConvertToUTF16(q).c_str(),
            L"NetherLink",
            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2
        );
        if (previous != target()) throw std::runtime_error("设备或存档已改变，请重新确认");
        return response == IDYES;
    }
    void Desktop::persist() {
        if (!readOnly_) save(file_, workspace_);
    }
    void Desktop::theme() {
        DWORD light = 1, size = sizeof(light);
        RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &light,
            &size
        );
        const auto& t       = workspace_.theme;
        const bool  dark    = t == "dark" || (t == "system" && !light);
        BOOL        animate = FALSE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
        doc_.SetClass("motion", animate != FALSE);
        if (dark_ == dark) return;
        dark_                = dark;
        const BOOL frameDark = dark;
        DwmSetWindowAttribute(window_, 20, &frameDark, sizeof(frameDark));
        doc_.SetClass("dark", dark);
    }
    void Desktop::layout() {
        show("sidebar", !workspace_.collapsed);
        show("divider", !workspace_.collapsed);
        el("shell")->SetClass("right", workspace_.right);
        el("sidebar")->SetProperty("width", std::to_string(std::clamp(workspace_.sidebar, 220, 420)) + "dp");
    }
    void Desktop::environments() {
        std::string rows;
        for (std::size_t i = 0; i < workspace_.environments.size(); ++i) {
            const auto& env = workspace_.environments[i];
            std::string n   = std::to_string(i);
            const auto  packs =
                std::count_if(env.dirs.begin(), env.dirs.end(), [](const auto& dir) { return dir.enabled; });
            rows += "<div id='item" + n + "' class='flex envrow" + (i == workspace_.selected ? " active" : "")
                  + "'><button class='plain grow' id='env" + n + "'><div class='name'>" + esc(env.name)
                  + "</div><div class='world'>" + esc(env.world)
                  + (packs ? " · " + std::to_string(packs) + " 个 Mod 路径" : std::string(" · 仅启动存档"))
                  + "</div></button><div class='handle' id='grip" + n
                  + "'><img class='glyph' sprite='grip'/></div></div>";
        }
        show("setup", rows.empty());
        show("new", !rows.empty());
        show("quickActions", !rows.empty());
        show("moduleBox", false);
        el("environmentList")->SetInnerRML(rows);
        const auto* env = workspace_.current();
        text("syncLabel", env && env->reload == "none" ? "同步 Mod" : "同步并重载");
        show("chosen", env != nullptr);
        if (env) {
            std::string paths;
            int         on = 0;
            for (const auto& dir : env->dirs) {
                if (dir.enabled) ++on;
                // The folder name is what tells packs apart; its parent is context.
                auto path = dir.path;
                while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.pop_back();
                const auto slash  = path.find_last_of("/\\");
                const auto leaf   = slash == std::string::npos ? path : path.substr(slash + 1);
                const auto parent = slash == std::string::npos ? std::string() : path.substr(0, slash);
                paths += "<div class='dir" + std::string(dir.enabled ? "" : " disabled")
                       + "'><img class='glyph' sprite='folder'/><div class='text'><div class='leaf'>" + esc(leaf)
                       + "</div><div class='parent'>" + (dir.enabled ? esc(parent) : "停用") + "</div></div></div>";
            }
            text("dirCount", "Mod 路径 · " + std::to_string(on));
            el("paths")->SetInnerRML(paths.empty() ? "<div class='dim'>仅启动存档</div>" : paths);
        }
    }
    void Desktop::edit(bool fresh) {
        if (!fresh && !workspace_.current()) return;
        editing_   = true;
        editIndex_ = fresh ? std::nullopt : std::optional(workspace_.selected);
        draft_     = fresh ? Environment{} : *workspace_.current();
        text("editTitle", fresh ? "新建测试环境" : "编辑测试环境");
        text("editError", "");
        value("envName", draft_.name);
        value("world", draft_.world);
        value("reload", draft_.reload);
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
            entries += "<div class='flex'><button id='enabled" + n + "'>" + (draft_.dirs[i].enabled ? "启用" : "停用")
                     + "</button><input type='text' class='grow' id='path" + n + "'/><button id='delete" + n
                     + "'>×</button></div>";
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
        for (int i = 0; i < 5; ++i) {
            show("page" + std::to_string(i), i == n);
            if (i != 3) show("tools" + std::to_string(i), i == n);
            el("tab" + std::to_string(i))->SetClass("active", i == n);
        }
        show("results", false);
        if (n == 3) stats();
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
            auto* source = static_cast<Rml::ElementFormControlSelect*>(el("source"));
            sessions_.clear();
            setting_ = true;
            source->RemoveAll();
            source->Add("全部会话", "");
            source->SetSelection(0);
            setting_ = false;
            filter();
            unseen_ = 0;
            live_   = false;
        }
        el("deviceDot")->SetClass("online", !target().empty());
        std::string name = "选择设备";
        for (const auto& d : devices_)
            if (str(d, "id") == device_) name = str(d, "name");
        text("deviceName", name);
        pendingSync_.clear();
        if (!queued_.empty()) finishTask({Report::State::Warn, "设备已切换，操作未执行"});
        screen_.clear();
        selectedPath_.clear();
        treeArgs_.clear();
        next_ = -1;
        replacePreview({});
        el("controls")->SetInnerRML("");
        text("nodeInfo", "未读取");
        if (target().empty()) live_ = false;
        schedule();
        show("results", false);
        if (!target().empty()) {
            notice("");
            if (page_ == 0 && visible_) readLogs();
            else pull_ = true;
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
        KillTimer(window_, 1);
        el("live")->SetClass("active", live_);
        text("liveLabel", live_ ? "停止读取" : "实时读取");
        if (visible_ && live_ && page_ == 0 && !editing_ && bridge_ && !bridge_->busy())
            SetTimer(window_, 1, 850, nullptr);
    }
    void Desktop::visible(bool showWindow) {
        visible_ = showWindow;
        if (!showWindow) KillTimer(window_, 2);
        else if (task_.running) SetTimer(window_, 2, 40, nullptr);
        if (showWindow && page_ == 0 && pull_) readLogs();
        schedule();
    }
    void Desktop::tick() {
        KillTimer(window_, 1);
        if (live_ && page_ == 0 && visible_ && !editing_) readLogs();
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
        auto level = value("level");
        logs_.resetFilter(value("filter"), level == "all" ? "" : level, value("source"));
        unseen_ = 0;
        el("errors")->SetClass("active", level == "ERROR");
    }
    void Desktop::appendLogs(const Json& data) {
        const auto last = data.value("last_seq", std::uint64_t{});
        if (last < since_) {
            since_ = 0;
            logs_.clear();
            pull_ = true;
            return;
        }
        if (since_ && data.value("dropped", 0LL) > 0)
            logs_.data.append({"", "WARN", "NetherLink", "设备已丢弃部分旧日志，当前记录不完整"});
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
            logs_.data.append({timeOf(line.value("t", std::int64_t{})), level, side, str(line, "text")});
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
    void Desktop::stats() {
        auto row = [](const std::string& key, const std::string& value) {
            return "<div class='stat'><div class='k'>" + esc(key) + "</div><div class='v'>" + value + "</div></div>";
        };
        std::string html = "<div class='stat-title'>尚无游戏性能采样</div><div "
                           "class='dim'>以下是桌面端自身的计数，不代表手机帧率。</div>"
                           "<div class='stat-group'>";
        html += row("Vulkan 提交", std::to_string(frames_));
        for (auto* list : {&logs_, &runs_}) {
            html +=
                row(list == &logs_ ? "日志" : "运行记录",
                    std::to_string(list->data.size()) + " 条 / " + std::to_string(list->views()) + " 行视图");
        }
        html += "</div>";
        if (!timings_.empty()) {
            html += "<div class='stat-group'>";
            for (auto& [key, ms] : timings_) html += row(key, std::to_string(int(ms)) + " ms");
            html += "</div>";
        }
        el("stats")->SetInnerRML(html);
    }
    void Desktop::request(Args args) {
        if (!bridge_) throw std::runtime_error("当前无法连接 daemon");
        const bool local = args.front() == "pair" || args.front() == "devices";
        if (!local && target().empty()) throw std::runtime_error("请先在标题栏选择在线设备");
        if (quietCommand(args.front())) {
            if (!bridge_->submit(args, local ? "" : device_)) throw std::runtime_error("已有命令执行中，请稍后再试");
            submitted_ = args.front();
            notice("");
        } else {
            if (task_.running) throw std::runtime_error("上一个操作还在执行");
            beginTask(taskTitle(args), "执行中…");
            send(std::move(args));
        }
        schedule();
    }
    void Desktop::send(Args args) {
        // Live log reads share the bridge; an explicit operation waits for them instead of failing.
        if (bridge_->busy() && quietCommand(submitted_)) {
            queued_ = std::move(args);
            return;
        }
        const auto command = args.front();
        if (!bridge_->submit(std::move(args), command == "pair" ? "" : device_)) {
            finishTask({Report::State::Failed, "已有命令执行中，请稍后再试"});
            return;
        }
        submitted_ = command;
    }
    void Desktop::operate(const std::string& op, Mode mode) {
        if (mode != Mode::Preview && op != "pair" && target().empty()) {
            toggleMenu("devices");
            return;
        }
        Args args;
        if (op == "list") args = {"world", "list"};
        else if (op == "shot" || op == "status" || op == "pair") args = {op};
        else {
            auto* env = workspace_.current();
            if (!env) throw std::runtime_error("请先创建测试环境");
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
            throw std::runtime_error("设备、环境或参数已改变，请重新预览。");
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
    void Desktop::inspect(const Json& data) {
        controls_ = data.at("controls");
        screen_   = str(data, "screen");
        selectedPath_.clear();
        next_ = data.contains("next") && data["next"].is_number_integer() ? data["next"].get<int>() : -1;
        std::string list, boxes = preview_.rgba.empty()
                                    ? ""
                                    : "<img src='?device' style='position:absolute;width:100%;height:100%;'/>";
        auto        canvas = data.value("canvas", Json::array());
        double      w      = canvas.size() == 2 ? canvas[0].get<double>() : 0,
                    h      = canvas.size() == 2 ? canvas[1].get<double>() : 0;
        auto        pct    = [](double v) { return std::to_string(std::clamp(v, 0., 100.)) + "%;"; };
        std::size_t i      = 0;
        for (auto& c : controls_) {
            const auto n = std::to_string(i++);
            auto       t = str(c, "text");
            list += "<button class='plain' id='node" + n + "'>" + esc(t.empty() ? str(c, "path") : t) + "</button>";
            if (w > 0 && h > 0 && c.contains("box") && c["box"].size() == 4) {
                const auto& b = c["box"];
                boxes += "<div id='box" + n + "' class='node' style='left:" + pct(100 * b[0].get<double>() / w)
                       + "top:" + pct(100 * b[1].get<double>() / h) + "width:" + pct(100 * b[2].get<double>() / w)
                       + "height:" + pct(100 * b[3].get<double>() / h) + "'></div>";
            }
        }
        el("controls")->SetInnerRML(list);
        aspect_ = !preview_.rgba.empty() && preview_.height ? double(preview_.width) / preview_.height
                : w > 0 && h > 0                            ? w / h
                                                            : 0;
        el("canvas")->SetInnerRML("<div id='stage'>" + boxes + "</div>");
        text("nodeInfo", screen_ + "  /  " + std::to_string(i) + " 个控件");
        show("more", next_ >= 0);
        show("results", false);
    }
    void Desktop::result(Reply r) {
        const bool quiet = quietCommand(r.command);
        if (!r.device.empty() && r.device != device_) {
            pendingSync_.clear();
            if (!quiet) finishTask({Report::State::Warn, "设备已切换，未显示原设备的结果"});
            return;
        }
        if (r.command != "logs") {
            timings_.emplace_back(r.command, r.milliseconds);
            if (timings_.size() > 6) timings_.pop_front();
            if (page_ == 3) stats();
        }
        if (quiet) {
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
                finishTask({Report::State::Warn, "设备或环境已改变，未写入手机"});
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
        if (r.code == 0) {
            const auto& data = r.payload.at("data");
            if (r.command == "ui" && data.contains("controls")) {
                replacePreview(std::move(r.preview));
                inspect(data);
            } else if (r.command == "shot" && !r.preview.rgba.empty()) {
                replacePreview(std::move(r.preview));
                switchPage(1);
                inspect(Json{{"controls", Json::array()}, {"screen", "截图"}});
                text("nodeInfo", str(data, "path"));
            }
        }
        finishTask(describe(r.command, r.code, r.payload), dump(r.payload));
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
                if (pull_ && page_ == 0 && visible_ && !bridge_->busy()) readLogs();
                schedule();
            }
        } catch (const std::exception& e) {
            // Never leave the task bar spinning after a failure while handling the reply.
            if (task_.running && !bridge_->busy()) finishTask({Report::State::Failed, e.what()});
            else notice(e.what());
        }
    }

    void Desktop::action(const std::string& id) {
        auto index = [&](std::size_t prefix) { return static_cast<std::size_t>(std::stoul(id.substr(prefix))); };
        if (editing_) {
            if (id == "cancel") {
                editing_ = false;
                show("editor", false);
            } else if (id == "save") saveDraft();
            else if (id == "removeEnv" && editIndex_) {
                if (confirm("移除本机环境？不会删除目录或手机存档。")) {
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
                auto files = pick(window_, false);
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
            } else if (id == "addPath" || id == "addDir" || id.starts_with("delete") || id.starts_with("enabled")) {
                readDraft();
                if (id == "addPath") draft_.dirs.push_back({});
                else if (id == "addDir") {
                    for (auto& dir : pick(window_, true)) draft_.dirs.push_back({pathToUtf8(dir)});
                } else if (id.starts_with("delete")) {
                    auto i = index(6);
                    if (i < draft_.dirs.size()) draft_.dirs.erase(draft_.dirs.begin() + i);
                } else {
                    auto& dir   = draft_.dirs.at(index(7));
                    dir.enabled = !dir.enabled;
                }
                directories();
                if (id == "addPath") el("path" + std::to_string(draft_.dirs.size() - 1))->Focus();
            }
            schedule();
            return;
        }
        if (task_.running
            && std::find(std::begin(kCommandButtons), std::end(kCommandButtons), id) != std::end(kCommandButtons))
            return;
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
        if (id.starts_with("tab") && id.size() == 4 && id.back() >= '0' && id.back() <= '4') switchPage(int(index(3)));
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
            ShellExecuteW(
                window_,
                L"open",
                L"https://github.com/GitHub-Zero123/NetherLink",
                nullptr,
                nullptr,
                SW_SHOWNORMAL
            );
        else if (id == "close") PostMessageW(window_, WM_CLOSE, 0, 0);
        else if (id == "min") ShowWindow(window_, SW_MINIMIZE);
        else if (id == "max") ShowWindow(window_, IsZoomed(window_) ? SW_RESTORE : SW_MAXIMIZE);
        else if (id == "query" || id == "searchBox") {
            el("query")->Focus();
            search();
        } else if (id == "filterFocus" || id == "localSearch") {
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
            value("level", "all");
            action("clearFilter");
        } else if (id == "filter" || id == "level" || id == "source") filter();
        else if (id == "errors") {
            value("level", value("level") == "ERROR" ? "all" : "ERROR");
            filter();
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
            live_ = !live_;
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
            output(task_.title, task_.detail, task_.raw);
            if (task_.detail.empty() && !task_.raw.empty()) {
                showRaw_ = true;
                renderOutput();
            }
        } else if (id == "taskClose") show("task", false);
        else if (id == "observe") request({"observe"});
        else if (id == "inspectTree" || id == "more" || id == "find") {
            Args args;
            if (id == "more") {
                if (next_ < 0 || treeArgs_.empty()) return;
                args = treeArgs_;
                args.insert(args.end(), {"--offset", std::to_string(next_)});
                if (!screen_.empty()) args.insert(args.end(), {"--screen", screen_});
            } else {
                args = id == "find" ? Args{"ui", "find", "--text", value("needle"), "--shot"}
                                    : Args{"ui", "tree", "--all", "--shot"};
            }
            request(args);
            if (id != "more") treeArgs_ = args;
        } else if (id.starts_with("box") || (id.starts_with("node") && id != "nodeInfo")) {
            const auto  which = index(id.starts_with("box") ? 3 : 4);
            const auto& item  = controls_.at(which);
            selectedPath_     = str(item, "path");
            for (std::size_t i = 0; i < controls_.size(); ++i) {
                el("node" + std::to_string(i))->SetClass("active", i == which);
                if (auto* box = doc_.GetElementById("box" + std::to_string(i))) box->SetClass("picked", i == which);
            }
            value("needle", selectedPath_);
            text("nodeInfo", selectedPath_);
            output("控件属性", dump(item));
        } else if (id == "inspect" || id == "wait" || id == "click") {
            auto path = value("needle");
            if (path.empty()) throw std::runtime_error("请先选择控件");
            Args args = {"ui", id, "--path", path};
            if (!screen_.empty()) args.insert(args.end(), {"--screen", screen_});
            if (id == "click") {
                if (screen_.empty() || path != selectedPath_)
                    throw std::runtime_error("请从当前控件树选择节点后再点击");
                if (!confirm(target() + "\n点击 " + screen_ + " / " + path + "？")) return;
            }
            request(std::move(args));
        }
    }
    void Desktop::ProcessEvent(Rml::Event& event) {
        if (setting_) return;
        auto* node = event.GetTargetElement();
        if (event.GetType() == "scroll") {
            if (node == el("logView")) logs_.onScroll();
            if (node == el("runView")) runs_.onScroll();
            return;
        }
        auto id = actionId(node);
        if (event.GetType() == "change") {
            if (id == "query" || id == "filter" || id == "level" || id == "source" || id == "method") {
                if (actions_.empty() || actions_.back() != id) actions_.push_back(id);
            }
            return;
        }
        if (id == "logView" || id == "runView") {
            if (const auto* row = (id == "logView" ? logs_ : runs_).select(node))
                output(row->stamp + "   " + row->source, row->text);
        } else if (id != "method" && id != "level" && id != "filter" && id != "source") actions_.push_back(id);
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

    bool Desktop::key(WPARAM k) {
        if (menuKey(k)) return true;
        if (k == VK_ESCAPE) {
            if (!drag_.empty()) cancelDrag();
            else if (editing_) actions_.push_back("cancel");
            else if (!el("choices")->IsClassSet("hidden")) {
                show("choices", false);
                el("query")->Blur();
            } else if (page_ == 0 && !el("filterBar")->IsClassSet("hidden")) actions_.push_back("clearFilter");
            else show("results", false);
            return true;
        }
        if (editing_) return false;
        if (!el("choices")->IsClassSet("hidden") && !matches_.empty()) {
            if (k == VK_UP || k == VK_DOWN) {
                match_ = (match_ + (k == VK_UP ? -1 : 1) + int(matches_.size())) % int(matches_.size());
                renderChoice();
                return true;
            }
            if (k == VK_RETURN) {
                actions_.push_back("pick" + std::to_string(match_));
                return true;
            }
        }
        const bool ctrl = GetKeyState(VK_CONTROL) < 0, alt = GetKeyState(VK_MENU) < 0;
        if ((page_ == 0 || page_ == 4) && context_.GetFocusElement() == el(page_ == 0 ? "logView" : "runView")) {
            auto& list = page_ == 0 ? logs_ : runs_;
            if (k == VK_UP || k == VK_DOWN) {
                if (auto* row = list.navigate(k == VK_UP ? -1 : 1)) output(row->stamp + "   " + row->source, row->text);
                return true;
            }
            if (ctrl && k == 'C') {
                if (auto* row = list.selected()) Rml::GetSystemInterface()->SetClipboardText(row->text);
                return true;
            }
            if (ctrl && k == VK_END) {
                list.follow(true);
                return true;
            }
        }
        if (ctrl && k == 'K') {
            el("query")->Focus();
            search();
        } else if (ctrl && k == 'F') actions_.push_back("filterFocus");
        else if (ctrl && k == VK_RETURN && page_ == 2) actions_.push_back("run");
        else if (ctrl && k == VK_TAB)
            actions_.push_back("tab" + std::to_string((page_ + (GetKeyState(VK_SHIFT) < 0 ? 4 : 1)) % 5));
        else if (alt && k >= '1' && k <= '6')
            actions_.push_back(std::array{"toggle", "tab0", "tab3", "tab4", "tab1", "tab2"}[k - '1']);
        else if (alt && k == 'D') actions_.push_back("swap");
        else if (alt && k == 'N') actions_.push_back("new");
        else if (!alt && k == VK_F4) actions_.push_back("edit");
        else if (!alt && k == VK_F5) actions_.push_back("sync");
        else return false;
        return true;
    }
    int Desktop::hit(int x, int y) {
        if (editing_ || y > 52 * dpi_) return HTCLIENT;
        const auto id = actionId(context_.GetElementAtPoint({float(x), float(y)}));
        if (id == "max") return HTMAXBUTTON;
        return id == "header" || id == "actions" || id == "winButtons" ? HTCAPTION : HTCLIENT;
    }
    bool Desktop::mouse(UINT msg, int x, int y) {
        if (msg == WM_LBUTTONDBLCLK && !editing_) {
            if (actionId(context_.GetElementAtPoint({float(x), float(y)})) != "divider") return false;
            workspace_.sidebar = Workspace{}.sidebar;
            layout();
            try {
                persist();
            } catch (const std::exception& e) {
                notice(e.what());
            }
            return true;
        }
        if (msg == WM_LBUTTONDOWN && !editing_) {
            const auto id = actionId(context_.GetElementAtPoint({float(x), float(y)}));
            if (!menuAnchor_.empty() && id != menuAnchor_ && id != "popup" && !id.starts_with("menuItem")) closeMenu();
            if (id != "query" && !id.starts_with("pick")) show("choices", false);
            if (id != "divider" && id != "dock" && !id.starts_with("grip")) return false;
            drag_     = id;
            dragX_    = x;
            dragY_    = y;
            oldWidth_ = workspace_.sidebar;
            el("divider")->SetClass("dragging", id == "divider");
            SetCapture(window_);
            return true;
        }
        if (drag_.empty()) return false;
        if (msg == WM_MOUSEMOVE && drag_ == "divider") {
            int maxWidth = std::max(220, std::min(420, int(context_.GetDimensions().x / dpi_) - 510));
            workspace_.sidebar =
                std::clamp(oldWidth_ + int((x - dragX_) / dpi_) * (workspace_.right ? -1 : 1), 220, maxWidth);
        }
        if (msg == WM_MOUSEMOVE && drag_ == "dock") {
            const auto width = context_.GetDimensions().x;
            auto*      hint  = el("dropHint");
            const auto bar   = el("sidebar")->GetOffsetWidth();
            hint->SetProperty("width", std::to_string(int(bar)) + "px");
            hint->SetProperty("left", std::to_string(x > width * .65f ? int(width - bar) : 0) + "px");
            show("dropHint", std::abs(x - dragX_) > 4 * dpi_ && (x < width * .35f || x > width * .65f));
        }
        if (msg == WM_MOUSEMOVE && drag_.starts_with("grip")) {
            const auto from = std::stoul(drag_.substr(4));
            for (std::size_t i = 0; i < workspace_.environments.size(); ++i) {
                auto* row = el("item" + std::to_string(i));
                auto  pos = row->GetAbsoluteOffset(Rml::BoxArea::Border);
                bool  inside =
                    y >= pos.y && y < pos.y + row->GetOffsetHeight() && x >= pos.x && x < pos.x + row->GetOffsetWidth();
                row->SetClass("dragging", i == from);
                row->SetClass("before", inside && from > i);
                row->SetClass("after", inside && from < i);
            }
        }
        if (msg == WM_LBUTTONUP) {
            clearDropHint();
            auto drag = std::exchange(drag_, {});
            ReleaseCapture();
            if (drag == "dock") {
                if (std::abs(x - dragX_) + std::abs(y - dragY_) < 4 * dpi_) workspace_.right = !workspace_.right;
                else if (x < context_.GetDimensions().x * .35f) workspace_.right = false;
                else if (x > context_.GetDimensions().x * .65f) workspace_.right = true;
            } else if (drag.starts_with("grip")) {
                auto from = std::stoul(drag.substr(4));
                for (std::size_t i = 0; i < workspace_.environments.size(); ++i) {
                    auto*      row = el("item" + std::to_string(i));
                    const auto pos = row->GetAbsoluteOffset();
                    if (x >= pos.x && x < pos.x + row->GetOffsetWidth() && y >= pos.y
                        && y < pos.y + row->GetOffsetHeight()) {
                        workspace_.reorder(from, i);
                        break;
                    }
                }
                environments();
            }
            layout();
            try {
                persist();
            } catch (const std::exception& e) {
                notice(e.what());
            }
        }
        return true;
    }
    void Desktop::clearDropHint() {
        show("dropHint", false);
        el("divider")->SetClass("dragging", false);
        if (!drag_.starts_with("grip")) return;
        for (std::size_t i = 0; i < workspace_.environments.size(); ++i) {
            auto* row = el("item" + std::to_string(i));
            for (auto name : {"before", "after", "dragging"}) row->SetClass(name, false);
        }
    }
    void Desktop::cancelDrag() {
        if (drag_.empty()) return;
        clearDropHint();
        workspace_.sidebar = oldWidth_;
        drag_.clear();
        ReleaseCapture();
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
            {"toggle", "显示或隐藏测试环境   Alt 1"},
            {"theme", "切换主题"},
            {"github", "打开 GitHub 仓库"},
            {"refresh", "刷新日志"},
            {"localSearch", "在日志中查找   Ctrl F"},
            {"inspectTree", "读取手机上当前界面的控件"},
            {"dock", "拖动换边，或单击切换停靠位置"},
            {"divider", "拖动调整宽度"},
            {"live", "开启或停止实时读取"},
            {"sync", "同步改动并自动重载；有删除时先确认   F5"},
            {"python", "重载手机上的模块，不上传本地文件"},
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
            text("tooltip", std::string(label));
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
        ++frames_;
        if (maximized_ != (IsZoomed(window_) != FALSE)) {
            maximized_ = !maximized_;
            el("maxIcon")->SetAttribute("sprite", maximized_ ? "restore" : "maximize");
        }
        if (drag_ == "divider") layout();
        if (page_ == 0) {
            const bool empty = !logs_.data.size();
            show("empty", empty);
            if (empty) {
                const bool        connected = !target().empty();
                const bool        filtered  = logs_.data.filtered();
                const std::string icon      = filtered ? "search" : connected ? "logs" : "phone";
                if (el("emptyIcon")->GetAttribute<std::string>("sprite", "") != icon)
                    el("emptyIcon")->SetAttribute("sprite", icon);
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
            text("errors", std::to_string(logs_.data.errors()) + " 错误");
            el("errors")->SetClass("none", !logs_.data.errors());
            if (logs_.following()) unseen_ = 0;
            show("latest", !logs_.following());
            if (!logs_.following()) text("latest", unseen_ ? "回到最新 +" + std::to_string(unseen_) : "回到最新");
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
        if (page_ == 1) fitStage();
        hint();
    }
    // Screenshot and control boxes keep the phone's aspect ratio inside whatever space the panel has.
    void Desktop::fitStage() {
        auto* stage = doc_.GetElementById("stage");
        if (!stage || aspect_ <= 0) return;
        auto*       canvas = el("canvas");
        const float inset  = std::round(10 * dpi_); // keeps the picture inside the rounded card
        const float cw = canvas->GetClientWidth() - 2 * inset, ch = canvas->GetClientHeight() - 2 * inset;
        if (cw <= 0 || ch <= 0) return;
        const float w = std::floor(std::min(cw, float(ch * aspect_))), h = std::floor(float(w / aspect_));
        if (std::abs(stage->GetOffsetWidth() - w) < 1 && std::abs(stage->GetOffsetHeight() - h) < 1) return;
        auto px = [](float n) { return std::to_string(int(n)) + "px"; };
        stage->SetProperty("width", px(w));
        stage->SetProperty("height", px(h));
        stage->SetProperty("left", px(inset + (cw - w) / 2));
        stage->SetProperty("top", px(inset + (ch - h) / 2));
        context_.Update();
    }
    void Desktop::stress() {
        workspace_.environments = {
            {"商店联调", "shop_dev", {{"D:/ShopMod/behavior"}, {"D:/ShopMod/resource"}}},
            {"大厅回归", "lobby_test", {}}
        };
        environments();
        for (int i = 0; i < 100000; i++) {
            logs_.data.append(
                {"16:42:31.204",
                 i % 43 == 0 ? "ERROR" : "INFO",
                 "Test",
                 "[" + std::to_string(i) + "]  虚拟列表测试 · pooled rows"}
            );
        }
    }
} // namespace nl::gui
