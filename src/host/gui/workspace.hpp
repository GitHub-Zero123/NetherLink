#pragma once
#include <nlohmann/json.hpp>
#include <filesystem>
#include <string>
#include <vector>

namespace nl::gui {
    using Json = nlohmann::json;
    using Args = std::vector<std::string>;
    struct Directory {
        std::string path;
        bool        enabled = true;
        NLOHMANN_DEFINE_TYPE_INTRUSIVE(Directory, path, enabled)
    };
    struct Environment {
        std::string            name, world;
        std::vector<Directory> dirs;
        std::string            reload = "auto";
        NLOHMANN_DEFINE_TYPE_INTRUSIVE(Environment, name, world, dirs, reload)
    };
    struct Workspace {
        int                      version = 1;
        int                      sidebar = 222;
        bool                     right = false, collapsed = false;
        std::string              theme = "system";
        std::vector<Environment> environments;
        std::size_t              selected = 0;
        NLOHMANN_DEFINE_TYPE_INTRUSIVE(Workspace, version, sidebar, right, collapsed, theme, environments, selected)
        const Environment* current() const {
            return selected < environments.size() ? &environments[selected] : nullptr;
        }
        void reorder(std::size_t from, std::size_t to);
        void validate() const;
    };
    Workspace load(const std::filesystem::path& file);
    void      save(const std::filesystem::path& file, const Workspace& workspace);
    Args      plan(
        const Environment& env,
        const std::string& operation,
        const std::string& runningWorld,
        const std::string& modules = {}
    );
} // namespace nl::gui
