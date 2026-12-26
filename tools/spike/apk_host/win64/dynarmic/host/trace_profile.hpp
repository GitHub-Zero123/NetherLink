#pragma once
#include "program_cache.hpp"
#include <type_traits>
#include "../cpu_api.hpp"
#include <algorithm>
#include <memory>
#include <system_error>
#include <tuple>

namespace apk {
    struct TraceSeed {
        Addr     pc{};
        uint32_t fpcr{}, hits{}, branch{}, taken{}, fallthrough{}, reserved{};
        // One-based index; zero means no eligible branch in this prefix.
        bool preferTaken() const {
            const uint64_t observations = uint64_t(taken) + fallthrough;
            return branch && observations >= 16 && 10ull * taken >= 9 * observations;
        }
    };

    static_assert(sizeof(TraceSeed) == 32 && std::has_unique_object_representations_v<TraceSeed>);
    enum class PgoMode { off, train, warm, use };
    struct TraceProfile {
        static constexpr size_t   maxSeeds = 4096;
        static constexpr uint32_t fpMask   = 0x07c80000;
        struct Range {
            Addr   base, size;
            string key;
        };
        std::vector<Range>     images;
        string                 identity; // digest of registered executable images, in loader order
        std::vector<TraceSeed> seeds;

        bool contains(Addr pc) const {
            return !(pc & 3) && std::any_of(images.begin(), images.end(), [&](const Range& r) {
                return pc >= r.base && r.size >= 4 && pc - r.base <= r.size - 4;
            });
        }
        View bytes() const {
            return {reinterpret_cast<const uint8_t*>(seeds.data()), seeds.size() * sizeof(TraceSeed)};
        }
        bool valid() const {
            if (seeds.empty() || seeds.size() > maxSeeds) return false;
            for (const auto& s : seeds) {
                if (!contains(s.pc) || s.pc >= (1ull << 35) || (s.fpcr & ~fpMask) || s.reserved || !s.hits
                    || s.branch > 62 || uint64_t(s.taken) + s.fallthrough > s.hits
                    || (!s.branch && (s.taken || s.fallthrough)))
                    return false;
            }
            return true;
        }
        bool save(const std::filesystem::path& path) const {
            if (!valid()) return false;
            ProgramCache file;
            file.put("pgo1:" + identity, bytes());
            return file.save(path);
        }
        bool load(const std::filesystem::path& path) {
            seeds.clear();
            std::error_code error;
            if (std::filesystem::file_size(path, error) > maxSeeds * sizeof(TraceSeed) + 1024 || error) return false;
            ProgramCache file;
            if (!file.load(path)) return false;
            const auto   key = "pgo1:" + identity;
            const size_t n   = file.get(key, nullptr, 0);
            if (!n || n % sizeof(TraceSeed) || n > maxSeeds * sizeof(TraceSeed)) return false;
            seeds.resize(n / sizeof(TraceSeed));
            if (file.get(key, seeds.data(), n) != n || !valid()) {
                seeds.clear();
                return false;
            }
            return true;
        }
        static unsigned forward(uint32_t insn) {
            // Only B.cond, CBZ/CBNZ and TBZ/TBNZ with a short forward target.
            // No sign extension is needed: all negative displacements fail the cap.
            unsigned delta = 0;
            if (((insn & 0xff000010u) == 0x54000000u && (insn & 15) < 14) || (insn & 0x7e000000u) == 0x34000000u)
                delta = (insn >> 5) & 0x7ffff;
            else if ((insn & 0x7e000000u) == 0x36000000u) delta = (insn >> 5) & 0x3fff;
            return delta > 1 && delta < 64 ? delta : 0;
        }
    };

    // Training uses ordinary, unsteered traces. At intervals, ask Run for
    // one instruction: Dynarmic returns at the first executed block exit.
    // Never allocate in a slice; other lanes can be live.
    class TraceSampler {
        struct Sample {
            Addr     pc;
            uint32_t fpcr;
            uint16_t retired, next;
        };
        std::vector<Sample> samples;
        uint32_t            random    = 91827, burst{};
        uint64_t            remaining = 65536;

    public:
        static constexpr size_t limit = 2 * 1024 * 1024;
        TraceSampler() { samples.reserve(limit); }
        TraceSampler(const TraceSampler&)            = delete;
        TraceSampler& operator=(const TraceSampler&) = delete;
        size_t        size() const { return samples.size(); }
        int           run(nldyn::Cpu* cpu, nldyn::State& state, uint64_t& budget, bool switched) noexcept {
            auto ticks = nl_dyn_lane_ticks(cpu);
            while (budget) {
                if (samples.size() == limit) return nl_dyn_run(cpu, &state, &budget, switched);
                const Addr     pc     = state.pc;
                const uint32_t fpcr   = state.fpcr & TraceProfile::fpMask;
                auto           slice  = burst ? uint64_t{1} : std::min(budget, remaining);
                int            event  = nl_dyn_run(cpu, &state, &slice, switched);
                const auto     now    = nl_dyn_lane_ticks(cpu);
                const auto     spent  = now - ticks;
                ticks                 = now;
                budget               -= std::min(budget, spent);
                if (burst) {
                    if (!event && !slice && spent && spent <= 64) {
                        const Addr delta = state.pc - pc;
                        samples.push_back(
                            {pc, fpcr, uint16_t(spent), uint16_t(delta < 256 && !(delta & 3) ? delta / 4 : 0)}
                        );
                    }
                    --burst;
                } else {
                    remaining -= std::min(remaining, spent);
                    if (!remaining) {
                        random    = random * 1664525u + 1013904223u;
                        remaining = 32768 + (random >> 16);
                        burst     = 12;
                    }
                }
                if (event || slice) return event;
                switched = false;
            }
            return 0;
        }

        template <class ReadCode>
        void collect(TraceProfile& profile, ReadCode readCode) const {
            struct Entry {
                TraceSeed seed;
                unsigned  target{};
            };
            std::unordered_map<Addr, Entry> entries;
            for (auto sample : samples) {
                if (!profile.contains(sample.pc)) continue;
                const Addr key       = sample.pc | (Addr(sample.fpcr) << 37);
                auto [it, fresh]     = entries.try_emplace(key);
                auto& [seed, target] = it->second;
                if (fresh) {
                    seed.pc   = sample.pc;
                    seed.fpcr = sample.fpcr;
                    for (unsigned i = 0; i < 64; ++i) {
                        Addr at = sample.pc + 4 * i;
                        if (!profile.contains(at)) break;
                        auto word = readCode(at);
                        if ((word & 0x1c000000u) != 0x14000000u) continue;
                        const unsigned delta = TraceProfile::forward(word);
                        if (delta && i + delta < 64) {
                            seed.branch = i + 1;
                            target      = i + delta;
                        }
                        break; // Don't infer past another branch or a system instruction.
                    }
                }
                ++seed.hits;
                if (!seed.branch || sample.retired < seed.branch) continue;
                // With the default forward guard only the fallthrough can
                // execute past this branch without leaving the trace.
                if (sample.retired > seed.branch || sample.next == seed.branch) ++seed.fallthrough;
                else if (sample.next == target) ++seed.taken;
            }
            profile.seeds.clear();
            for (auto& [key, e] : entries)
                if (e.seed.hits >= 4) profile.seeds.push_back(e.seed);
            auto&      seeds = profile.seeds;
            const auto keep  = std::min(TraceProfile::maxSeeds, seeds.size());
            std::partial_sort(
                seeds.begin(),
                seeds.begin() + keep,
                seeds.end(),
                [](const TraceSeed& a, const TraceSeed& b) {
                    return std::tie(a.hits, a.pc, a.fpcr) > std::tie(b.hits, b.pc, b.fpcr);
                }
            );
            seeds.resize(keep);
        }
    };

    struct PgoSession {
        PgoMode                       mode;
        std::filesystem::path         file;
        TraceProfile                  profile;
        std::unique_ptr<TraceSampler> sampler;
        PgoSession(PgoMode m, const std::filesystem::path& root) : mode(m), file(root / "pgo-v1.bin") {
            if (mode == PgoMode::train) sampler = std::make_unique<TraceSampler>();
        }
    };
} // namespace apk
