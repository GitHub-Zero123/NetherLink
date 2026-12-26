#include "runtime.hpp"
#include "graphics.hpp"
#include <format>
#include <iostream>

namespace apk {
    Addr Host::object(string type) {
        auto handle = alloc(8);
        objects.emplace(handle, std::move(type));
        return handle;
    }
    Addr Host::clazz(const string& name) {
        auto& id = classes[name];
        if (!id) id = object("java/lang/Class");
        return id;
    }
    Addr Host::makeString(const string& value) {
        auto ref = object("java/lang/String");
        strings.emplace(ref, value);
        return ref;
    }
    Addr Host::table(const string& prefix, int count) {
        auto ptr = alloc(count * 8);
        for (int i = 0; i < count; i++) put(ptr + i * 8, trap(prefix + std::to_string(i)));
        auto ref = alloc(8);
        put(ref, ptr);
        return ref;
    }
    Addr Host::argument(Addr va) {
        int off = get<int>(va + 24);
        return get<Addr>(off < 0 ? get<Addr>(va + 8) + off : get<Addr>(va));
    }

    Addr Host::java(const string& name) {
        auto& x = state().x;
        Addr  a = x[0], b = x[1], c = x[2], d = x[3];
        if (a == vm && (name == "vm:4" || name == "vm:6")) {
            put(b, env);
            return 0;
        }
        if (a != env || !name.starts_with("jni:")) throw std::runtime_error("invalid JNIEnv");
        auto className = [&]() -> string {
            for (auto& [label, id] : classes)
                if (id == b) return label;
            throw std::runtime_error("unknown jclass");
        };
        auto slot = std::stoi(name.substr(4));
        switch (slot) {
        case 6:
            return clazz(text(b));
        case 20:
        case 21:
        case 25:
            return b;
        case 15:
        case 17:
        case 19:
        case 22:
        case 23:
        case 228:
            return 0;
        case 31:
            return clazz(objects.at(b));
        case 33:
        case 113:
        case 94:
        case 144: {
            Addr id = alloc(8);
            ids.emplace(id, Method{className(), text(c), text(d)});
            return id;
        }
        case 35: {
            const auto& method = ids.at(c);
            if (method.type == "java/lang/Class" && method.name == "getClassLoader"
                && method.signature == "()Ljava/lang/ClassLoader;")
                return classLoader;
            if (method.type == "java/lang/ClassLoader" && method.name == "findClass"
                && method.signature == "(Ljava/lang/String;)Ljava/lang/Class;") {
                auto type = strings.at(argument(d));
                std::replace(type.begin(), type.end(), '.', '/');
                return clazz(type);
            }
            return invoke(slot, b, method, d);
        }
        case 38:
        case 50:
        case 53:
        case 56: // CallFloatMethodV
        case 62:
        case 115:
        case 130:
        case 142:
            return invoke(slot, b, ids.at(c), d);
        case 29: {
            auto& method = ids.at(c);
            if (method.name == "<init>" && method.type == "com/xbox/httpclient/HttpClientRequest"
                && method.signature == "(Landroid/content/Context;)V")
                return object(method.type);
            if (method.name == "<init>" && method.type == "java/security/spec/X509EncodedKeySpec"
                && method.signature == "([B)V") {
                Addr ref  = object(method.type);
                keys[ref] = arrays.at(argument(d));
                return ref;
            }
            break;
        }
        case 150:
            if (className() == "android/os/Build$VERSION" && ids.at(c).name == "SDK_INT") return 35;
            if (className() == "android/util/Base64" && ids.at(c).name == "DEFAULT") return 0;
            break;
        case 171:
            return arrays.at(b).size();
        case 176: {
            if (b > 16 << 20) throw std::runtime_error("byte array limit");
            Addr id = object("[B");
            arrays[id].resize(b);
            return id;
        }
        case 184: {
            auto& bytes = arrays.at(b);
            if (c) put<uint8_t>(c, 1);
            Addr ref = alloc(bytes.size());
            write(ref, bytes.data(), bytes.size());
            return ref;
        }
        case 192: {
            auto& bytes = arrays.at(b);
            if (d <= 1) read(c, bytes.data(), bytes.size());
            return 0;
        }
        case 200:
        case 208: {
            auto& bytes = arrays.at(b);
            if (c > bytes.size() || d > bytes.size() - c) throw std::runtime_error("byte range");
            if (d) {
                if (slot == 200) write(x[4], bytes.data() + c, d);
                else read(x[4], bytes.data() + c, d);
            }
            return 0;
        }
        case 100: {
            const auto& f = ids.at(c);
            if (b != config || f.signature != "I") break;
            if (f.name == "densityDpi") return 160;
            if (f.name == "screenWidthDp") return graphics ? graphics->layout.width : 1280;
            if (f.name == "screenHeightDp") return graphics ? graphics->layout.height : 720;
            if (f.name == "orientation") return 2;
            return 0;
        }
        case 102:
            if (b != config || ids.at(c).name != "fontScale") break;
            state().v[0][0] = 0x3f800000;
            return 0;
        case 163: {
            if (c > 1u << 20) throw std::runtime_error("oversized UTF-16 string");
            std::wstring value(size_t(c), L'\0');
            if (c) read(b, value.data(), c * 2);
            return makeString(utf8(value));
        }
        case 164:
        case 165: {
            auto wide = utf16(strings.at(b));
            if (slot == 164) return wide.size();
            if (c) put<uint8_t>(c, 1);
            auto ptr = alloc(2 * (wide.size() + 1));
            write(ptr, wide.c_str(), 2 * (wide.size() + 1));
            return ptr;
        }
        case 166:
            return 0;
        case 167:
            return b ? makeString(text(b)) : 0;
        case 168:
            return strings.at(b).size();
        case 169:
            if (c) put<uint8_t>(c, 1);
            return cstring(strings.at(b));
        case 170:
            return 0;
        case 215: {
            auto owner = className();
            if (d > 4096) throw std::runtime_error("invalid JNI native count");
            for (Addr i = 0; i < d; i++) {
                auto entry                                       = get<std::array<Addr, 3>>(c + 24 * i);
                natives[{owner, text(entry[0]), text(entry[1])}] = entry[2];
            }
            return 0;
        }
        case 219:
            put(b, vm);
            return 0;
        }
        throw std::runtime_error("unsupported JNI call");
    }

    void Host::engine(bool initActivity, Graphics* gl, unsigned target, string goal, bool nativeReaders) {
        graphics     = gl;
        probing      = gl != nullptr;
        auto exports = load("libminecraftpe.so", nativeReaders);
        if (nativeReaders) std::cout << "native_readers=" << (readers.lock ? "enabled" : "guest") << std::endl;
        if (nativeWeakLock) std::cout << "native_weak_lock=" << (guestWeakLock ? "enabled" : "guest") << std::endl;
        auto version = call(exports.at("JNI_OnLoad"), {vm, 0});
        if (version != 0x10004 && version != 0x10006) throw std::runtime_error("JNI_OnLoad rejected");
        std::cout << std::format(
            "libraries={} relocations={} constructors={} JNI_OnLoad={:#x}\n",
            libraryCount,
            relocations,
            constructors,
            version
        );
        for (string method : {"nativeGetEngineVersion", "nativeGetGameSemVerString"}) {
            auto fn     = exports.at("Java_com_mojang_minecraftpe_MainActivity_" + method);
            auto result = call(fn, {env, activity});
            std::cout << method << "=" << strings.at(result) << std::endl;
        }
        if (probing) {
            if (auto it = exports.find("Java_com_mojang_minecraftpe_MainActivity_nativeSetTextboxText");
                it != exports.end())
                textChanged = it->second;
            if (auto it = exports.find("Java_com_mojang_minecraftpe_MainActivity_nativeReturnKeyPressed");
                it != exports.end())
                returnPressed = it->second;
        }
        if (initActivity || probing) {
            auto fn     = exports.at("Java_com_google_androidgamesdk_GameActivity_initializeNativeCode");
            Addr handle = call(
                fn,
                {env,
                 activity,
                 makeString("/data/files"),
                 makeString("/sdcard/files"),
                 makeString("/sdcard/obb"),
                 assets,
                 0,
                 config}
            );
            if (!handle || threads.size() < 2 || natives.empty())
                throw std::runtime_error("GameActivity handshake failed");
            std::cout << "GameActivity=" << handle << " registered=" << natives.size() << " threads=" << threads.size()
                      << std::endl;
            if (probing) {
                if (!goal.empty()) {
                    rpcEntry = exports.at("Java_com_mojang_minecraftpe_MainActivity_nativeJsCall");
                    stage    = Stage::probe;
                    if (goal == "hud") graphics->finishSwap = UINT32_MAX;
                }
                lifecycle(exports, handle);
                auto reached = [&]() {
                    if (goal.empty()) return ticks >= target;
                    if (goal == "rpc") return stage == Stage::startWorld;
                    if (goal == "world") return stage == Stage::hide;
                    return stage == Stage::done;
                };
                auto advance = [&] {
                    processInput(handle);
                    auto last   = gameTime.realtime() ? 0 : gameTime.read();
                    auto frames = graphics->swaps;
                    resume();
                    if (!gameTime.realtime() && graphics->swaps > frames) gameTime.advanceTo(last + 16666666);
                };
                for (unsigned i = 0; i < target + 128 && ticks < target && !reached(); ++i) advance();
                if (!reached()) throw std::runtime_error("tick budget: " + report());
                if (goal == "live") {
                    std::cout << "HUD ready. Close the window to exit." << std::endl;
                    for (;;) advance();
                }
                if (!goal.empty()) std::cout << report() << std::endl;
                std::cout << "ticks=" << ticks << " assets=" << assetCount << " valid_signatures=" << verified
                          << " swaps=" << graphics->swaps << " draws=" << graphics->draws << std::endl;
            }
        }
    }

    void Host::render() {
        auto                 exports   = load("libsmoke.so");
        Addr                 callbacks = alloc(128), ref = alloc(80);
        std::array<Addr, 10> fields{
            callbacks,
            vm,
            env,
            activity,
            cstring("/data/files"),
            cstring("/sdcard/files"),
            35,
            0,
            assets,
            cstring("/sdcard/obb")
        };
        write(ref, fields.data(), sizeof fields);
        call(exports.at("ANativeActivity_onCreate"), {ref, 0, 0});
        for (auto slot : {0, 1, 7, 10, 3, 4, 5}) {
            auto fn = get<Addr>(callbacks + slot * 8);
            if (fn) call(fn, {ref, slot == 7 || slot == 10 ? window : 0});
        }
        if (frame.empty()) throw std::runtime_error("no guest frame posted");
    }
} // namespace apk
