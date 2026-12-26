#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <map>
#include <utility>

namespace apk {
    // Win32 owns the producer. Only the emulation thread may call guest JNI.
    struct Input {
        enum Kind { key, move, button, wheel, release, resize, focus, character } kind;
        int   code{}, scan{};
        bool  down{}, relative{};
        float x{}, y{}, scroll{};
    };

    class InputQueue {
        std::mutex        mutex;
        std::deque<Input> pending;

    public:
        void push(Input event) {
            std::lock_guard guard(mutex);
            if (!pending.empty()) {
                auto& last = pending.back();
                if (event.kind == Input::resize && last.kind == event.kind) {
                    last = event;
                    return;
                }
                if (event.kind == Input::move && last.kind == event.kind && last.relative == event.relative) {
                    if (event.relative) {
                        last.x += event.x;
                        last.y += event.y;
                    } else last = event;
                    return;
                }
            }
            // A stalled guest must not accumulate minutes of mouse movement.
            if (pending.size() >= 256) {
                pending.clear();
                pending.push_back({Input::release});
            }
            pending.push_back(event);
        }
        std::deque<Input> take() {
            std::lock_guard guard(mutex);
            return std::exchange(pending, {});
        }
    };

    struct GameInput {
        struct Press {
            int      scan;
            uint64_t time;
        };
        std::map<int, Press> keys;
        uint64_t             keyObject{}, motionObject{}, when{}, downTime{}, mouseDown{};
        bool                 mouseRelative{};
        Input                current{};
        unsigned             buttons{}, meta{}, action{}, source{};
        bool                 active{}, inGame{};

        // The first inventory request needs the serial scheduler *before*
        // top_screen changes. Bound the hold if a key is remapped or ignored.
        void beginKey(int key, unsigned swap) {
            if (!inGame) return;
            switch (key) {
            case 33:  // E
            case 48:  // T
            case 76:  // slash
            case 111: // Escape
                uiRequest = swap;
                break;
            }
        }
        void gameplay(bool active) {
            inGame = active;
            if (!active) uiRequest.reset();
        }
        bool canPair(unsigned swap) const { return inGame && (!uiRequest || swap - *uiRequest >= 120); }

    private:
        std::optional<unsigned> uiRequest;
    };
} // namespace apk
