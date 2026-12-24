#include "task.hpp"
#include <algorithm>

namespace nl::gui {
    namespace {
        constexpr std::size_t kListed = 30;

        const Json& child(const Json& object, const char* name) {
            static const Json none;
            if (!object.is_object()) return none;
            const auto it = object.find(name);
            return it == object.end() ? none : *it;
        }
        std::string str(const Json& object, const char* name) {
            const auto& v = child(object, name);
            return v.is_string() ? v.get<std::string>() : "";
        }
        std::int64_t num(const Json& object, const char* name) {
            const auto& v = child(object, name);
            return v.is_number() ? v.get<std::int64_t>() : 0;
        }
        bool flag(const Json& object, const char* name) {
            const auto& v = child(object, name);
            return v.is_boolean() && v.get<bool>();
        }
        std::size_t count(const Json& object, const char* name) {
            const auto& v = child(object, name);
            return v.is_array() ? v.size() : 0;
        }
        std::string dump(const Json& j) { return j.dump(2, ' ', false, Json::error_handler_t::replace); }
        void        line(std::string& out, const std::string& text) {
            if (text.empty()) return;
            if (!out.empty() && out.back() != '\n') out += '\n';
            out += text;
        }
        // 异常对象里最有用的一行是 traceback 末尾的 "ValueError: ..."。
        std::string headline(const Json& exception) {
            auto text = str(exception, "message");
            if (text.empty()) text = str(exception, "traceback");
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
            const auto last = text.find_last_of('\n');
            return last == std::string::npos ? text : text.substr(last + 1);
        }
        std::string trace(const Json& exception) {
            if (exception.is_null()) return {};
            auto text = str(exception, "traceback");
            return text.empty() ? dump(exception) : text;
        }

        // 列出同步计划里某一类文件，超过上限只报数量。
        void files(std::string& out, const Json& plan, const char* field, const char* mark, std::size_t& listed) {
            const auto& packs = child(plan, "packs");
            if (!packs.is_array()) return;
            for (const auto& pack : packs) {
                const auto& entries = child(pack, field);
                if (!entries.is_array()) continue;
                auto name = str(pack, "source");
                if (name.empty()) name = str(pack, "name");
                for (const auto& file : entries) {
                    if (listed++ < kListed && file.is_string()) line(out, mark + name + "/" + file.get<std::string>());
                }
            }
        }
        std::string removedPacks(const Json& plan) {
            std::string out;
            const auto& packs = child(plan, "removed_packs");
            if (!packs.is_array()) return out;
            for (const auto& pack : packs) line(out, "停用 " + str(pack, "type") + " 包 " + str(pack, "name"));
            return out;
        }

        // 热更结果：有模块失败时列出 traceback。
        bool modules(Report& report, const Json& reload, std::string& summary) {
            const auto failed = count(reload, "failed");
            if (!failed) {
                const auto updated = count(reload, "updated");
                summary = updated ? "Python 热更 " + std::to_string(updated) + " 个模块" : "没有需要热更的模块";
                for (const auto& item : child(reload, "updated")) line(report.detail, "已热更  " + str(item, "module"));
                return true;
            }
            summary = std::to_string(failed) + " 个模块热更失败";
            for (const auto& item : child(reload, "failed")) {
                line(report.detail, "失败  " + str(item, "module") + "：" + str(item, "message"));
                line(report.detail, str(item, "traceback"));
            }
            report.state = Report::State::Failed;
            report.open  = true;
            return false;
        }

        void sync(Report& report, const Json& data) {
            const auto  uploaded = num(data, "upload_files"), removed = num(data, "remove_files");
            const auto  disabled = count(data, "removed_packs");
            std::size_t listed   = 0;
            report.detail        = removedPacks(data);
            files(report.detail, data, "remove", "删除  ", listed);
            files(report.detail, data, "upload", "上传  ", listed);
            if (listed > kListed) line(report.detail, "… 另有 " + std::to_string(listed - kListed) + " 个文件");

            std::string changes;
            if (uploaded) changes = "上传 " + std::to_string(uploaded) + " 个文件";
            if (removed) changes += (changes.empty() ? "" : " · ") + ("删除 " + std::to_string(removed) + " 个");
            if (disabled) changes += (changes.empty() ? "" : " · ") + ("停用 " + std::to_string(disabled) + " 个包");
            if (changes.empty()) changes = "文件没有改动";

            if (flag(data, "dry_run")) {
                report.summary = changes;
                report.open    = !report.detail.empty();
                return;
            }
            const auto& reload = child(data, "reload");
            const auto  kind   = str(reload, "kind");
            std::string after;
            if (!child(reload, "error").is_null()) {
                after        = "重载失败";
                report.state = Report::State::Failed;
                report.open  = true;
                line(report.detail, dump(child(reload, "error")));
            } else if (flag(reload, "skipped")) {
                after        = "未重载：游戏不在目标存档";
                report.state = Report::State::Warn;
                line(report.detail, str(reload, "reason"));
            } else if (kind == "python") modules(report, reload, after);
            else if (kind == "addons") after = "已重载资源并重进";
            else if (kind == "world") after = "已重进存档";
            else after = "无需重载";
            report.summary = changes + " · " + after;
        }

        void execution(Report& report, const Json& data) {
            const auto& exception = child(data, "exception");
            const auto& value     = child(data, "value");
            report.detail         = str(data, "stdout");
            if (!exception.is_null()) {
                report.state   = Report::State::Failed;
                report.summary = headline(exception);
                line(report.detail, trace(exception));
            } else {
                report.summary = "执行完成";
                if (!value.is_null()) line(report.detail, "返回值  " + dump(value));
            }
            report.open = !report.detail.empty();
        }

        void tests(Report& report, int code, const Json& data) {
            const auto& summary = child(data, "summary");
            report.summary =
                std::to_string(num(summary, "passed")) + " 通过 · " + std::to_string(num(summary, "failed")) + " 失败";
            if (flag(summary, "flaky")) report.summary += " · 结果不稳定";
            if (code) report.state = Report::State::Failed;
            std::size_t index = 0;
            for (const auto& run : child(data, "runs")) {
                line(report.detail, "第 " + std::to_string(++index) + " 次");
                for (const auto& item : child(run, "cases"))
                    line(report.detail, (flag(item, "ok") ? "  通过  " : "  失败  ") + str(item, "case"));
                line(report.detail, trace(child(run, "exception")));
                if (!flag(run, "done")) line(report.detail, "  未收到结束标记");
            }
            report.open = true;
        }
    } // namespace

    bool quietCommand(const std::string& command) { return command == "logs" || command == "devices" || command == "fps"; }

    std::string taskTitle(const Args& args) {
        if (args.empty()) return {};
        const auto& command = args.front();
        const auto  has     = [&](const char* word) { return std::find(args.begin(), args.end(), word) != args.end(); };
        const auto  second  = args.size() > 1 ? args[1] : std::string();
        if (command == "sync") {
            if (has("--dry-run")) return "检查同步差异";
            const auto mode = std::find(args.begin(), args.end(), "--reload");
            const bool none = mode != args.end() && mode + 1 != args.end() && *(mode + 1) == "none";
            return none ? "同步 Mod" : "同步并重载";
        }
        if (command == "reload")
            return second == "python" ? "Python 热更" : second == "world" ? "重进存档" : "重载资源";
        if (command == "ui") {
            if (second == "tree") return "读取控件树";
            if (second == "find") return "查找控件";
            if (second == "click") return "点击控件";
            if (second == "wait") return "等待控件";
            return "检查控件";
        }
        if (command == "profile") return second == "start" ? "开始性能采样" : "读取采样结果";
        if (command == "launch") return "启动存档";
        if (command == "stop") return "停止游戏";
        if (command == "shot") return "游戏截图";
        if (command == "exec") return "执行代码";
        if (command == "test") return "运行测试";
        if (command == "observe") return "读取画面";
        if (command == "status") return "设备状态";
        if (command == "world") return second == "remove" ? "删除存档" : "存档列表";
        if (command == "pair") return "配对设备";
        return command;
    }

    Report describe(const std::string& command, int code, const Json& payload) {
        Report      report;
        const auto& data  = child(payload, "data");
        const auto& error = child(payload, "error");
        if (code == 10 && !str(data, "code").empty()) {
            report.state   = Report::State::Warn;
            report.summary = "在手机上输入配对码 " + str(data, "code");
            line(report.detail, "配对码    " + str(data, "code"));
            if (!str(data, "address").empty()) line(report.detail, "电脑地址  " + str(data, "address"));
            line(report.detail, "打开手机上的 NetherLink，选择「输入配对码」。");
            report.open = true;
            return report;
        }
        if (code == 10) {
            report.state   = Report::State::Warn;
            report.summary = "请在安卓设备上完成配对或确认，再重试";
            report.detail  = str(error, "message");
            return report;
        }
        // 一次删多个存档时，失败也带逐项结果。
        if (command == "world" && child(data, "results").is_array()) {
            std::size_t done = 0, failed = 0;
            for (const auto& item : child(data, "results")) {
                if (flag(item, "ok")) {
                    ++done;
                    line(report.detail, "已删除  " + str(item, "id"));
                } else {
                    ++failed;
                    line(report.detail, "失败    " + str(item, "id") + "：" + str(child(item, "error"), "message"));
                }
            }
            report.summary = "已删除 " + std::to_string(done) + " 个存档";
            if (failed) {
                report.summary += " · " + std::to_string(failed) + " 个失败";
                report.state = Report::State::Failed;
                report.open  = true;
            }
            return report;
        }
        if (!error.is_null() || (code != 0 && data.is_null())) {
            report.state   = Report::State::Failed;
            report.summary = str(error, "message");
            if (report.summary.empty()) report.summary = "命令失败（exit " + std::to_string(code) + "）";
            line(report.detail, str(error, "message"));
            line(report.detail, str(error, "hint"));
            line(report.detail, str(error, "code") + "  exit " + std::to_string(code));
            // 同步在传完文件之后才重载，重载失败不等于文件没到手机上。
            if (command == "sync" && !child(child(data, "reload"), "error").is_null())
                report.summary = "文件已同步，重载失败：" + report.summary;
            report.open = true;
            return report;
        }

        if (command == "sync") sync(report, data);
        else if (command == "exec") execution(report, data);
        else if (command == "test") tests(report, code, data);
        else if (command == "reload") {
            if (str(data, "kind") == "addons") report.summary = "资源已重载，已重进存档";
            else if (str(data, "kind") == "world") report.summary = "已重进存档";
            else modules(report, data, report.summary);
        } else if (command == "launch") {
            const auto world = str(data, "world_id");
            report.summary =
                (flag(data, "reused") ? "游戏已在存档中" : "已进入存档") + (world.empty() ? "" : " " + world);
        } else if (command == "stop") report.summary = "游戏已停止";
        else if (command == "shot") {
            report.summary = "截图已更新";
            report.detail  = str(data, "path");
        } else if (command == "pair") report.summary = "配对请求已完成";
        else if (command == "world" && str(data, "action") == "remove") {
            const auto packs = count(data, "removed_packs");
            report.summary   = "已删除存档 " + str(data, "id");
            if (packs) report.summary += " · 回收 " + std::to_string(packs) + " 个包";
        } else if (command == "world") {
            report.summary = std::to_string(count(data, "worlds")) + " 个存档";
            for (const auto& world : child(data, "worlds"))
                line(
                    report.detail,
                    (flag(world, "in_use") ? "* " : "  ") + str(world, "id") + "   " + str(world, "name")
                );
            report.open = true;
        } else if (command == "profile") {
            report.summary = "完成"; // the performance page shows the numbers
        } else {
            const auto controls = count(data, "controls");
            report.summary      = controls ? std::to_string(controls) + " 个控件" : "完成";
            report.detail       = dump(data);
            report.open         = !controls;
        }
        if (code != 0 && report.state == Report::State::Done) report.state = Report::State::Failed;
        return report;
    }

    std::string destructiveChanges(const Json& plan) {
        auto        out    = removedPacks(plan);
        std::size_t listed = 0;
        std::string removed;
        files(removed, plan, "remove", "删除  ", listed);
        line(out, removed);
        // 确认框没有滚动条，只保留前几行。
        std::size_t at = 0;
        for (int i = 0; i < 12 && at != std::string::npos; ++i) at = out.find('\n', at + 1);
        if (at != std::string::npos) out = out.substr(0, at) + "\n…";
        if (num(plan, "remove_files") > 0) line(out, "共删除 " + std::to_string(num(plan, "remove_files")) + " 个文件");
        return out;
    }

} // namespace nl::gui
