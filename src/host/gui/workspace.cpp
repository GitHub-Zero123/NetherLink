#include "workspace.hpp"
#include "netherlink/common/file_tree.hpp"
#include "netherlink/host/local_machine.hpp"
#ifdef _WIN32
#include <windows.h>
#endif
#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

namespace nl::gui {
    void Workspace::reorder(std::size_t from, std::size_t to) {
        if (from >= environments.size() || to >= environments.size() || from == to) return;
        auto item = std::move(environments[from]);
        environments.erase(environments.begin() + from);
        environments.insert(environments.begin() + to, std::move(item));
        if (selected == from) selected = to;
        else if (from < selected && selected <= to) --selected;
        else if (to <= selected && selected < from) ++selected;
    }
    void Workspace::validate() const {
        if (version != 1 || (!environments.empty() && !current())) throw std::runtime_error("不兼容的项目配置");
        std::set<std::string> names;
        for (const auto& e : environments) {
            if (e.name.empty() || e.name.size() > 200 || !names.insert(e.name).second)
                throw std::runtime_error("项目名称不能为空或重复");
            if (e.world.empty() || e.world.size() > 64 || e.world.front() == '.'
                || e.world.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-")
                       != std::string::npos)
                throw std::runtime_error("存档 ID 应为 1–64 个英文字母、数字、_、- 或 .，不能以点开头");
            if (e.reload != "auto" && e.reload != "none" && e.reload != "python" && e.reload != "addons"
                && e.reload != "world")
                throw std::runtime_error("无效的重载方式");
            std::set<std::filesystem::path::string_type> seen;
            for (const auto& d : e.dirs) {
                if (!d.enabled) continue;
                const auto p = pathFromUtf8(d.path);
                if (!p.is_absolute() || d.path.find('\0') != std::string::npos)
                    throw std::runtime_error("请选择完整的 Mod 目录路径");
                auto normalized = p.lexically_normal();
                if (!normalized.has_filename()) normalized = normalized.parent_path();
                // Both Windows and the default macOS volume ignore case.
                auto key = normalized.native();
#ifdef _WIN32
                CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
#else
                for (auto& ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
#endif
                if (!seen.insert(key).second) throw std::runtime_error("启用的路径重复");
            }
        }
    }
    Workspace load(const std::filesystem::path& file) {
        if (!std::filesystem::exists(file)) return {};
        auto ws = Json::parse(std::ifstream(file, std::ios::binary)).get<Workspace>();
        if (ws.sidebar == 222 || ws.sidebar == 272 || ws.sidebar == 304) ws.sidebar = Workspace{}.sidebar; // earlier defaults
        ws.validate();
        return ws;
    }
    void save(const std::filesystem::path& file, const Workspace& ws) {
        ws.validate();
        std::filesystem::create_directories(file.parent_path());
        auto tmp  = file;
        tmp      += "." + host::randomHex(8) + ".tmp";
        try {
            std::ofstream out;
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out.open(tmp, std::ios::binary);
            out << Json(ws).dump(2);
            out.close();
#ifdef _WIN32
            if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                throw std::runtime_error("无法保存项目配置");
#else
            std::error_code failed; // rename replaces the destination atomically on POSIX
            std::filesystem::rename(tmp, file, failed);
            if (failed) throw std::runtime_error("无法保存项目配置");
#endif
        } catch (...) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            throw;
        }
    }

    Args
    plan(const Environment& env, const std::string& op, const std::string& runningWorld, const std::string& modules) {
        if (op == "launch") return {"launch", "--world", env.world, "--reuse"};
        if (op == "sync" || op == "check") {
            Args args{"sync"};
            for (const auto& dir : env.dirs)
                if (dir.enabled) args.push_back(dir.path);
            if (args.size() == 1) throw std::runtime_error("没有启用的路径。请先添加 Mod，或选择仅启动存档。");
            args.insert(args.end(), {"--world", env.world, "--reload", env.reload});
            if (op == "check") args.push_back("--dry-run");
            return args;
        }
        if (env.world != runningWorld) throw std::runtime_error("当前存档与目标不符，请先启动目标存档");
        if (op == "stop") return {"stop"};
        if (op != "python" && op != "addons" && op != "world") throw std::runtime_error("未知设备操作");
        Args args{"reload", op};
        if (op == "python") {
            std::istringstream in(modules);
            for (std::string module; std::getline(in, module, ',');) {
                const auto first = module.find_first_not_of(" \t");
                if (first == std::string::npos) continue;
                args.insert(args.end(), {"--module", module.substr(first, module.find_last_not_of(" \t") - first + 1)});
            }
        }
        return args;
    }
} // namespace nl::gui
