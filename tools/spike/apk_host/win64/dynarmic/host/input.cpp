#include "runtime.hpp"
#include "graphics.hpp"
#include "window.hpp"
#include <bit>
#include <iostream>

namespace apk {
    namespace {
        constexpr auto     gameActivity = "com/google/androidgamesdk/GameActivity";
        constexpr auto     keyEvent     = "android/view/KeyEvent";
        constexpr auto     motionEvent  = "android/view/MotionEvent";
        constexpr unsigned keyboard = 0x101, mouse = 0x2002, relativeMouse = 0x20004;
    } // namespace
    unsigned Host::keyCharacter(int code, unsigned meta) {
        if (code >= 29 && code <= 54) return (meta & 1 ? 'A' : 'a') + code - 29;
        if (code >= 7 && code <= 16) return '0' + code - 7;
        if (code == 62) return ' ';
        if (code == 66) return '\n';
        if (code == 76) return '/';
        return 0;
    }

    Addr Host::mirroredText() {
        if (!textMirror) textMirror = makeString(utf8(editor.text()));
        return textMirror;
    }

    void Host::editing(bool visible) {
        if (visible) setGameplay(false);
        else editor.hide();
        if (graphics && graphics->nativeWindow()) graphics->nativeWindow()->textInput(visible);
    }
    void Host::publishText() {
        textMirror = 0;
        if (textChanged) call(textChanged, {env, activity, mirroredText()});
    }

    void Host::setGameplay(bool active) {
        if (active && editor.visible) editing(false);
        if (controls.inGame == active) return;
        controls.gameplay(active);
        if (graphics && graphics->nativeWindow()) graphics->nativeWindow()->gameplay(active);
    }

    Addr Host::inputMethod(Addr receiver, const Method& m, Addr va) {
        const auto& e    = controls.current;
        const auto& name = m.name;
        bool        key  = receiver == controls.keyObject;
        if (m.type != (key ? keyEvent : motionEvent)) throw std::runtime_error("wrong input receiver");
        if (name == "getEventTime") return controls.when;
        if (name == "getDownTime") return controls.downTime;
        if (name == "getSource") return controls.source;
        if (name == "getDeviceId") return key ? 1 : 2;
        if (name == "getFlags") return key ? 8 : 0;
        if (name == "getAction") return controls.action;
        if (name == "getMetaState") return controls.meta;
        if (key) {
            if (name == "getKeyCode") return e.code;
            if (name == "getScanCode") return e.scan;
            if (name == "getRepeatCount") return 0;
            if (name == "getUnicodeChar") return keyCharacter(e.code, controls.meta);
        } else {
            if (name == "getPointerCount") return 1;
            if (name == "getToolType") return 3; // TOOL_TYPE_MOUSE
            if (name == "getPointerId" || name == "getHistorySize" || name == "getEdgeFlags") return 0;
            if (name == "getButtonState") return controls.buttons;
            if (name == "getActionButton") return e.kind == Input::button ? e.code : 0;
            float value = 0;
            if (name == "getXPrecision" || name == "getYPrecision") value = 1;
            else if (name == "getAxisValue" && m.signature == "(II)F") {
                switch (int(argument(va))) {
                case 0:
                    value = e.x;
                    break;
                case 1:
                    value = e.y;
                    break;
                case 2:
                    value = controls.buttons ? 1.f : 0.f;
                    break;
                case 9:
                    value = e.scroll;
                    break;
                case 27:
                    value = e.relative ? e.x : 0;
                    break;
                case 28:
                    value = e.relative ? e.y : 0;
                    break;
                }
            } else throw std::runtime_error("unsupported mouse query " + name);
            state().v[0] = {std::bit_cast<uint32_t>(value), 0};
            return 0;
        }
        throw std::runtime_error("unsupported key query " + name);
    }

    void Host::sendInput(Addr handle, Input event) {
        auto entry = [&](const char* name, const char* sig) { return natives.at({gameActivity, name, sig}); };
        if (event.kind == Input::character) {
            if (editor.visible && editor.character(wchar_t(event.code))) publishText();
            return;
        }
        if (event.kind == Input::release) {
            editor.cancelComposition();
            while (!controls.keys.empty()) {
                auto [code, press] = *controls.keys.begin();
                sendInput(handle, {Input::key, code, press.scan, false});
            }
            for (int mask : {1, 2, 4})
                if (controls.buttons & mask)
                    sendInput(
                        handle,
                        {Input::button, mask, 0, false, controls.mouseRelative, controls.current.x, controls.current.y}
                    );
            return;
        }
        if (event.kind == Input::focus) {
            call(entry("onWindowFocusChangedNative", "(JZ)V"), {env, activity, handle, Addr(event.code)});
            return;
        }
        if (event.kind == Input::resize) {
            if (event.code == graphics->layout.width && event.scan == graphics->layout.height) return;
            graphics->layout.resize(event.code, event.scan);
            call(
                entry("onSurfaceChangedNative", "(JLandroid/view/Surface;III)V"),
                {env, activity, handle, window, 1, Addr(event.code), Addr(event.scan)}
            );
            call(
                entry("onContentRectChangedNative", "(JIIII)V"),
                {env, activity, handle, 0, 0, Addr(event.code), Addr(event.scan)}
            );
            std::cout << "surface resized " << event.code << "x" << event.scan << std::endl;
            return;
        }
        if (event.kind == Input::key && event.down && editor.visible) {
            // WM_CHAR supplies the committed character (including IME results).
            // Do not also send its physical key through the Android text path.
            int  k     = event.code;
            bool shift = controls.meta & 1, ctrl = controls.meta & 0x1000;
            if (k == 66 && returnPressed) {
                if (shift && editor.multiline) {
                    if (editor.character(L'\n')) publishText();
                } else call(returnPressed, {env, activity});
                return;
            }
            if (k == 67 || k == 112 || k == 21 || k == 22 || k == 122 || k == 123 || (k >= 29 && k <= 54)
                || (k >= 7 && k <= 16) || k == 62 || k == 55 || k == 56 || (k >= 68 && k <= 76)) {
                if (editor.edit(k, shift, ctrl, clipboard)) publishText();
                return;
            }
        }
        controls.when    = gameTime.read() / 1000000;
        controls.current = event;
        if (event.kind == Input::key) {
            if (event.down && !controls.keys.emplace(event.code, GameInput::Press{event.scan, controls.when}).second)
                return;
            if (event.down) controls.beginKey(event.code, graphics->swaps);
            auto it = controls.keys.find(event.code);
            if (it == controls.keys.end()) return;
            controls.downTime = it->second.time;
            if (!event.down) controls.keys.erase(it);
            controls.meta   = (controls.keys.contains(59) ? 0x41u : 0) | (controls.keys.contains(60) ? 0x81u : 0)
                            | (controls.keys.contains(113) ? 0x3000u : 0) | (controls.keys.contains(114) ? 0x5000u : 0);
            controls.source = keyboard;
            controls.action = event.down ? 0 : 1;
            if (!controls.keyObject) controls.keyObject = object(keyEvent);
            controls.active = true;
            call(
                entry(event.down ? "onKeyDownNative" : "onKeyUpNative", "(JLandroid/view/KeyEvent;)Z"),
                {env, activity, handle, controls.keyObject}
            );
        } else {
            if (!controls.motionObject) controls.motionObject = object(motionEvent);
            controls.source        = event.relative ? relativeMouse : mouse;
            controls.mouseRelative = event.relative;
            if (event.kind == Input::button) {
                if (bool(controls.buttons & event.code) == event.down) return;
                auto before = controls.buttons;
                if (event.down) controls.buttons |= event.code;
                else controls.buttons &= ~event.code;
                if (!before) controls.mouseDown = controls.when;
                controls.action = !before ? 0 : !controls.buttons ? 1 : event.down ? 11 : 12;
            } else if (event.kind == Input::wheel) controls.action = 8;
            else controls.action = (event.relative || controls.buttons) ? 2 : 7;
            controls.downTime = controls.buttons || event.kind == Input::button ? controls.mouseDown : controls.when;
            controls.active   = true;
            // GameActivity.processMotionEvent passes counts, device, source, action,
            // timestamps, flags, modifiers, action button, buttons, classification,
            // edge flags, and two FP precisions. Axis values come through JNI.
            call(
                entry("onTouchEventNative", "(JLandroid/view/MotionEvent;IIIIIJJIIIIIIFF)Z"),
                {env,
                 activity,
                 handle,
                 controls.motionObject,
                 1,
                 0,
                 2,
                 controls.source,
                 controls.action,
                 controls.when,
                 controls.downTime,
                 0,
                 controls.meta,
                 Addr(event.code),
                 controls.buttons,
                 0,
                 0},
                {1.f, 1.f}
            );
        }
        controls.active = false;
    }

    void Host::processInput(Addr handle) {
        auto* ui = graphics->nativeWindow();
        if (!ui) return;
        auto batch = ui->input.take();
        if (batch.empty()) return;
        if (current || thread().wait != Thread::parked || uiCaller || pendingUi)
            throw std::runtime_error("guest UI thread is busy");
        for (auto e : batch) {
            if (e.kind != Input::resize && stage != Stage::frame && stage != Stage::done) continue;
            if ((e.kind == Input::move || e.kind == Input::button || e.kind == Input::wheel) && !e.relative
                && !graphics->layout.pointer(e.x, e.y) && !(e.kind == Input::button && !e.down))
                continue;
            sendInput(handle, e);
        }
    }
} // namespace apk
