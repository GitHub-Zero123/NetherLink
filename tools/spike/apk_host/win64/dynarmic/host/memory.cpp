#include "storage.hpp"
#include <map>

namespace apk {
    string normalize(string_view name) {
        if (name.empty() || name.find_first_of("\\:") != string_view::npos || name.find('\0') != string_view::npos)
            return {};
        string out;
        while (!name.empty()) {
            auto next = name.find('/');
            auto part = name.substr(0, next);
            if (part == "..") return {};
            if (!part.empty() && part != ".") {
                out += '/';
                out += part;
            }
            if (next == string_view::npos) break;
            name.remove_prefix(next + 1);
        }
        return out.empty() ? "/" : out;
    }
    namespace {
        class Memory final : public Storage {
            Source&                                 source;
            uint64_t                                next = 1;
            std::map<string, std::shared_ptr<File>> nodes;
            bool                                    allowed(const string& p) const {
                return p.starts_with("/data/files/") || p.starts_with("/data/cache/")
                    || p.starts_with("/sdcard/files/");
            }
            std::shared_ptr<File> add(const string& path, bool directory) {
                auto f       = std::make_shared<File>();
                f->directory = directory;
                f->inode     = next++;
                nodes.emplace(path, f);
                return f;
            }

        public:
            explicit Memory(Source& src) : source(src) {
                for (auto path :
                     {"/", "/data", "/data/files", "/data/cache", "/sdcard", "/sdcard/files", "/sdcard/obb"})
                    add(path, true);
            }
            std::shared_ptr<File> find(const string& p) override {
                auto it = nodes.find(p);
                return it == nodes.end() ? nullptr : it->second;
            }
            std::shared_ptr<File> create(const string& p, bool dir) override {
                if (!allowed(p) || normalize(p) != p || nodes.contains(p) || nodes.size() >= 65536) return nullptr;
                auto parent = find(p.substr(0, p.rfind('/')));
                if (!parent || !parent->directory) return nullptr;
                return add(p, dir);
            }
            bool remove(const string& p) override {
                auto f = find(p);
                if (!allowed(p) || !f || (f->directory && !list(p).empty())) return false;
                return nodes.erase(p) != 0;
            }
            bool rename(const string& from, const string& to) override {
                if (!allowed(from) || !allowed(to) || normalize(to) != to) return false;
                auto entry = find(from);
                if (!entry) return false;
                if (from == to) return true;
                auto parent = find(to.substr(0, to.rfind('/')));
                auto target = find(to);
                if (!parent || !parent->directory || to.starts_with(from + "/")) return false;
                if (target && (target->directory != entry->directory || (target->directory && !list(to).empty())))
                    return false;
                // Stage all new names before detaching the old subtree. Open handles keep their inode.
                decltype(nodes) moved{{to, entry}};
                auto            prefix = from + "/";
                auto            first = nodes.lower_bound(prefix), end = first;
                while (end != nodes.end() && end->first.starts_with(prefix)) {
                    moved.emplace(to + end->first.substr(from.size()), end->second);
                    ++end;
                }
                nodes.erase(first, end);
                nodes.erase(from);
                nodes.erase(to);
                nodes.merge(moved);
                return true;
            }
            std::vector<string> list(const string& p) override {
                string              prefix = p == "/" ? p : p + "/";
                std::vector<string> out;
                for (auto i = nodes.lower_bound(prefix); i != nodes.end() && i->first.starts_with(prefix); ++i) {
                    auto suffix = i->first.substr(prefix.size());
                    if (!suffix.empty() && suffix.find('/') == string::npos) out.push_back(suffix);
                }
                return out;
            }
            Addr available(const string& p) const override {
                if (!allowed(p + "/")) return 0;
                Addr bytes = 0;
                for (auto& [key, node] : nodes)
                    if (node->asset.empty()) bytes += node->data.size();
                return bytes < (512ull << 20) ? (512ull << 20) - bytes : 0;
            }
            bool install(const string& src, const string& dest, bool directory) override {
                if (!allowed(dest) || normalize(dest) != dest) return false;
                if (directory) {
                    bool any = false;
                    for (auto& suffix : source.list(src + "/"))
                        any |= install(src + "/" + suffix, dest + "/" + suffix, false);
                    return any;
                }
                if (!source.contains(src)) return false;
                for (size_t pos = dest.find('/', 1); pos != string::npos; pos = dest.find('/', pos + 1)) {
                    auto key = dest.substr(0, pos);
                    if (!find(key) && !create(key, true)) return false;
                }
                if (auto f = find(dest)) return !f->directory;
                auto f = create(dest, false);
                if (!f) return false;
                f->asset = src;
                return true;
            }
        };
    } // namespace
    std::unique_ptr<Storage> memoryStorage(Source& src) { return std::make_unique<Memory>(src); }
} // namespace apk
