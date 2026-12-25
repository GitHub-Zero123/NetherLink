#include "runtime.hpp"
#include "graphics.hpp"
#include <windows.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <format>

namespace apk {
    namespace {
        // Read Android v1 signer metadata (not verification of the entire APK).
        uint32_t packageHash(Source& apk) {
            uint32_t result = 0;
            bool     any    = false;
            for (auto& name : apk.list("META-INF/")) {
                if (!name.ends_with(".RSA") && !name.ends_with(".DSA") && !name.ends_with(".EC")) continue;
                auto            data = apk.read("META-INF/" + name, 1 << 20);
                CRYPT_DATA_BLOB blob{DWORD(data.size()), data.data()};
                struct Query {
                    HCERTSTORE store{};
                    HCRYPTMSG  message{};
                    ~Query() {
                        if (message) CryptMsgClose(message);
                        if (store) CertCloseStore(store, 0);
                    }
                } q;
                if (!CryptQueryObject(
                        CERT_QUERY_OBJECT_BLOB,
                        &blob,
                        CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED,
                        CERT_QUERY_FORMAT_FLAG_BINARY,
                        0,
                        nullptr,
                        nullptr,
                        nullptr,
                        &q.store,
                        &q.message,
                        nullptr
                    ))
                    throw std::runtime_error("invalid APK signer metadata");
                DWORD count = 0, size = sizeof count;
                if (!CryptMsgGetParam(q.message, CMSG_SIGNER_COUNT_PARAM, 0, &count, &size) || !count)
                    throw std::runtime_error("no APK signer");
                for (DWORD i = 0; i < count; i++) {
                    size = 0;
                    if (!CryptMsgGetParam(q.message, CMSG_SIGNER_CERT_INFO_PARAM, i, nullptr, &size))
                        throw std::runtime_error("bad signer reference");
                    Bytes info(size);
                    if (!CryptMsgGetParam(q.message, CMSG_SIGNER_CERT_INFO_PARAM, i, info.data(), &size))
                        throw std::runtime_error("bad signer certificate");
                    auto cert = CertFindCertificateInStore(
                        q.store,
                        X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                        0,
                        CERT_FIND_SUBJECT_CERT,
                        info.data(),
                        nullptr
                    );
                    if (!cert) throw std::runtime_error("missing signer certificate");
                    uint32_t hash = 1;
                    for (DWORD j = 0; j < cert->cbCertEncoded; j++) hash = 31 * hash + int8_t(cert->pbCertEncoded[j]);
                    CertFreeCertificateContext(cert);
                    result ^= hash;
                    any     = true;
                }
            }
            if (!any) throw std::runtime_error("missing APK v1 signature block");
            return result;
        }

        bool verify(Bytes& der, Bytes& data, Bytes& signature) {
            CERT_PUBLIC_KEY_INFO* info = nullptr;
            DWORD                 size = 0;
            if (!CryptDecodeObjectEx(
                    X509_ASN_ENCODING,
                    X509_PUBLIC_KEY_INFO,
                    der.data(),
                    DWORD(der.size()),
                    CRYPT_DECODE_ALLOC_FLAG,
                    nullptr,
                    &info,
                    &size
                ))
                throw std::runtime_error("bad public key");
            BCRYPT_KEY_HANDLE key{};
            auto              ok = info->Algorithm.pszObjId && !std::strcmp(info->Algorithm.pszObjId, szOID_RSA_RSA)
                                && CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, info, 0, nullptr, &key);
            LocalFree(info);
            if (!ok) throw std::runtime_error("cannot import RSA public key");
            BCRYPT_PKCS1_PADDING_INFO alg{BCRYPT_SHA256_ALGORITHM};
            BYTE                      digest[32];
            bool                      valid =
                BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, data.data(), ULONG(data.size()), digest, sizeof digest)
                    >= 0
                && BCryptVerifySignature(
                       key,
                       &alg,
                       digest,
                       sizeof digest,
                       signature.data(),
                       ULONG(signature.size()),
                       BCRYPT_PAD_PKCS1
                   ) >= 0;
            BCryptDestroyKey(key);
            return valid;
        }
        string identifier(bool uuid) {
            uint8_t data[16];
            if (BCryptGenRandom(nullptr, data, sizeof data, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
                throw std::runtime_error("entropy unavailable");
            data[6] = 0x40 | (data[6] & 15);
            data[8] = 0x80 | (data[8] & 63);
            string result;
            for (int i = 0; i < (uuid ? 16 : 8); ++i) {
                if (i == 4 || i == 6 || i == 8 || i == 10)
                    if (uuid) result += '-';
                result += std::format("{:02x}", data[i]);
            }
            return result;
        }
    } // namespace
    Addr Host::singleton(const string& type) {
        auto& id = singletons[type];
        if (!id) id = object(type);
        return id;
    }
    Addr Host::invoke(int slot, Addr receiver, const Method& m, Addr va) {
        auto& [owner, n, sig] = m;
        const bool isStatic   = slot == 115 || slot == 130 || slot == 142;
        if (isStatic && receiver != clazz(owner)) throw std::runtime_error("wrong static receiver");
        if (controls.active && (receiver == controls.keyObject || receiver == controls.motionObject))
            return inputMethod(receiver, m, va);
        if (owner == "com/facebook/react/bridge/Callback" && slot == 62) {
            reply(receiver, m, va);
            return 0;
        }
        if (owner == "com/xbox/httpclient/HttpClientRequest" && slot == 62) {
            if (n == "setHttpUrl" || n == "setHttpHeader" || n == "setHttpMethodAndBody") return 0;
            if (n == "doRequestAsync" && sig == "(J)V" && httpFailure) {
                auto& x    = state().x;
                x[1]       = receiver;
                x[2]       = argument(va);
                x[3]       = makeString("java.net.UnknownHostException");
                x[4]       = makeString("offline");
                x[5]       = makeString("");
                x[6]       = 1;
                state().pc = httpFailure;
                return env;
            }
        }
        if (owner == "java/util/Arrays" && slot == 115 && n == "copyOfRange" && sig == "([BII)[B") {
            auto   args = arguments(va, 3);
            auto&  src  = arrays.at(args[0]);
            size_t from = uint32_t(args[1]), to = uint32_t(args[2]);
            if (from > src.size() || from > to || to > 16 << 20) throw std::runtime_error("copyOfRange bound");
            auto  id  = object("[B");
            auto& dst = arrays[id];
            dst.resize(to - from);
            std::copy_n(src.begin() + from, std::min(to, src.size()) - from, dst.begin());
            return id;
        }
        if (owner == "android/util/Base64" && n == "decode" && sig == "(Ljava/lang/String;I)[B") {
            auto        args = arguments(va, 2);
            const auto& src  = strings.at(args[0]);
            DWORD       len  = DWORD(src.size());
            auto        id   = object("[B");
            auto&       out  = arrays[id];
            out.resize(len);
            if (uint32_t(args[1])
                || !CryptStringToBinaryA(src.c_str(), len, CRYPT_STRING_BASE64, out.data(), &len, nullptr, nullptr))
                throw std::runtime_error("base64 decode error");
            out.resize(len);
            return id;
        }
        if (owner == "java/security/Signature") {
            auto arg = argument(va);
            if (slot == 115 && n == "getInstance" && strings.at(arg) == "SHA256withRSA") return object(owner);
            if (slot == 62 && n == "initVerify") {
                verifierKeys[receiver] = arg;
                verifiers[receiver].clear();
                return 0;
            }
            if (slot == 62 && n == "update" && sig == "([B)V") {
                auto& data = verifiers.at(receiver);
                auto& add  = arrays.at(arg);
                if (data.size() + add.size() > 64 << 20) throw std::runtime_error("signature buffer limit");
                data.insert(data.end(), add.begin(), add.end());
                return 0;
            }
            if (slot == 38 && n == "verify" && sig == "([B)Z") {
                auto& data  = verifiers.at(receiver);
                bool  valid = verify(keys.at(verifierKeys.at(receiver)), data, arrays.at(arg));
                data.clear();
                verified += valid;
                return valid;
            }
        }
        if (owner == "java/security/KeyFactory") {
            if (slot == 115 && n == "getInstance" && strings.at(argument(va)) == "RSA") return object(owner);
            if (slot == 35 && n == "generatePublic") {
                auto ref  = object("java/security/PublicKey");
                keys[ref] = keys.at(argument(va));
                return ref;
            }
        }
        if (owner == "com/xbox/httpclient/NetworkObserver" && slot == 142 && n == "Initialize") return 0;
        if (slot == 115 && n == "getInstance" && owner.starts_with("com/mojang/minecraftpe/")
            && sig == "()L" + owner + ";")
            return singleton(owner);
        if (slot == 35 && n == "getCacheDir" && owner == "android/content/ContextWrapper")
            return singleton("java/io/File");
        if (slot == 35 && n == "getPath" && receiver == singleton("java/io/File")) return makeString("/data/cache");
        if (slot == 35 && n == "getPackageName" && owner == "android/content/Context")
            return makeString("com.netease.mctest");
        if (owner == "com/mojang/minecraftpe/HardwareInformation") {
            static const std::map<string, string> cpuStrings{
                {"getDeviceModelName", "NetherLink Win64"},
                {"getRawModelName", "NetherLink Win64"},
                {"getCPUType", "arm64-v8a"},
                {"getCPUName", "AArch64"},
                {"getCPUFeatures", "fp asimd"},
                {"getSerialNumber", "unknown"},
                {"getBoard", "netherlink"},
                {"getAndroidVersion", "15"},
                {"getInstallerPackageName", ""}
            };
            if (sig == "()Ljava/lang/String;" && cpuStrings.contains(n)) return makeString(cpuStrings.at(n));
            if (n == "getSecureId") {
                if (deviceId.empty()) deviceId = identifier(false);
                return makeString(deviceId);
            }
            if (n == "getIsRooted") return 0;
            if (n == "getSignaturesHashCode") {
                if (!signer) signer = packageHash(source);
                return *signer;
            }
            if (n == "getCPUBits") return 64;
            if (n == "getNumCores" || n == "getNumClusters" || n == "getPerformanceCoreCount") return 1;
        }
        if (owner == "com/mojang/minecraftpe/BatteryMonitor" && receiver == singleton(owner) && slot == 50
            && sig == "()I") {
            if (n == "getBatteryLevel" || n == "getBatteryScale") return 100;
            if (n == "getBatteryStatus") return 5;
            if (n == "getBatteryTemperature") return 250;
        }
        if (owner == "com/mojang/minecraftpe/ThermalMonitor" && receiver == singleton(owner) && slot == 38
            && n == "getLowPowerModeEnabled" && sig == "()Z")
            return 0;
        if (owner == activityClass && receiver == activity) {
            static const std::map<string, string> paths{
                {"getInternalStoragePath", "/data"},
                {"getFilesStoragePath", "/data/files"},
                {"getFileSharingStoragePath", "/sdcard/files"},
                {"getExternalStoragePath", "/sdcard/files"},
                {"getGalleryPath", "/sdcard/Pictures"},
                {"getDeviceModel", "NetherLink Win64"},
                {"getSysLanguage", "zh_CN"},
                {"getOSName", "android"},
                {"getOSVersion", "15"},
                {"getLegacyDeviceID", ""}
            };
            static const std::map<string, Addr> nums{
                {"getAndroidVersion", 35},
                {"getLogoStep", 3},
                {"getPlatformDpi", 160},
                {"getDensityDpi", 160},
                {"getOrientation", 0}
            };
            static const std::map<string, Addr> memory{
                {"getTotalMemory", 4096},
                {"getFreeMemory", 3072},
                {"getUsedMemory", 1024},
                {"getMemoryLimit", 3840},
                {"getLowMemoryThreshold", 256}
            };
            if (sig == "()Ljava/lang/String;" && paths.contains(n)) return makeString(paths.at(n));
            if (sig == "()I" && (n == "getDisplayWidth" || n == "getScreenWidth"))
                return graphics ? graphics->layout.width : 1280;
            if (sig == "()I" && (n == "getDisplayHeight" || n == "getScreenHeight"))
                return graphics ? graphics->layout.height : 720;
            if (slot == 62 && n == "setTextBoxBackend" && sig == "(Ljava/lang/String;)V") {
                auto value = argument(va);
                editor.set(value ? utf16(strings.at(value)) : std::wstring{});
                textMirror = 0;
                return 0;
            }
            if (slot == 35 && n == "getTextBoxBackend" && sig == "()Ljava/lang/String;") return mirroredText();
            if (slot == 62 && n == "setCaretPosition" && sig == "(I)V") {
                editor.setCaret(int32_t(argument(va)));
                return 0;
            }
            if (slot == 50 && n == "getCaretPosition" && sig == "()I") return editor.caret();
            if (slot == 62 && n == "showKeyboard" && sig == "(Ljava/lang/String;IZZZI)V") {
                auto args = arguments(va, 6);
                editor.show(
                    args[0] ? utf16(strings.at(args[0])) : std::wstring{},
                    int32_t(args[1]),
                    uint8_t(args[2]) != 0,
                    uint8_t(args[3]) != 0,
                    uint8_t(args[4]) != 0
                );
                textMirror = 0;
                editing(true);
                return 0;
            }
            if (slot == 62 && n == "hideKeyboard" && sig == "()V") {
                editing(false);
                return 0;
            }
            if (slot == 50 && n == "getKeyFromKeyCode" && sig == "(III)I") {
                auto args = arguments(va, 2);
                return keyCharacter(int(args[0]), unsigned(args[1]));
            }
            // The game owns a private clipboard, not ambient access to Windows clipboard data.
            if (slot == 62 && n == "setClipboard" && sig == "(Ljava/lang/String;)V") {
                auto value = argument(va);
                clipboard  = value ? utf16(strings.at(value)) : std::wstring{};
                return 0;
            }
            if (slot == 62 && n == "copyToClipboard" && sig == "([B)V") {
                auto value = argument(va);
                clipboard.clear();
                if (value) {
                    const auto& bytes = arrays.at(value);
                    if (!bytes.empty()) clipboard = utf16({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
                }
                return 0;
            }
            if (slot == 35 && n == "readFromClipboard" && sig == "()Ljava/lang/String;")
                return makeString(utf8(clipboard));
            // No Android vibrator or media player on the desktop. These are
            // optional notifications, not failures of the input operation.
            if (slot == 62 && n == "vibrate" && sig == "(I)V") return 0;
            if (slot == 62 && n == "startTextToSpeech" && sig == "(Ljava/lang/String;)V") return 0;
            if (slot == 38 && n == "isTextToSpeechInProgress" && sig == "()Z") return 0;
            if (slot == 38 && n == "isSharePlatformInstalled" && sig == "(Ljava/lang/String;)Z") return 0;
            if (slot == 62 && sig == "()V" && (n == "musicPause" || n == "musicResume")) return 0;
            if (slot == 38 && sig == "()Z" && n == "hasHardwareKeyboard") return graphics && graphics->nativeWindow();
            if (slot == 56 && sig == "()F" && n == "getKeyboardHeight") {
                state().v[0] = {};
                return 0;
            }
            if (slot == 62 && sig == "()V" && (n == "lockCursor" || n == "unlockCursor")) {
                setGameplay(n == "lockCursor");
                return 0;
            }
            if (sig == "()I" && nums.contains(n)) return nums.at(n);
            if (sig == "()J" && memory.contains(n)) return memory.at(n) << 20;
            if (n == "getTimeFromProcessStart") return (gameTime.read() - start) / 1000000;
            if (n == "getNtesAppInitStartTime") return (start + epoch) / 1000000;
            if (n == "getLegacyExternalStoragePath") return makeString("");
            if (n == "createUUID") return makeString(identifier(true));
            if (n == "getHardwareInfo") return singleton("com/mojang/minecraftpe/HardwareInformation");
            if (n == "getBatteryMonitor") return singleton("com/mojang/minecraftpe/BatteryMonitor");
            if (n == "getThermalMonitor") return singleton("com/mojang/minecraftpe/ThermalMonitor");
            if (n == "copyInnerAssetDir" || n == "copyInnerAssetFile") {
                auto args = arguments(va, 2);
                return storage->install(
                    "assets" + normalize(strings.at(args[0])),
                    normalize(strings.at(args[1])),
                    n == "copyInnerAssetDir"
                );
            }
            if (n == "calculateAvailableDiskFreeSpace" || n == "getUsableSpace")
                return storage->available(normalize(strings.at(argument(va))));
            if (n == "getImageData") {
                auto path = strings.at(argument(va));
                if (storage->find(normalize(path))
                    || (!path.starts_with('/') && source.contains("assets" + normalize(path))))
                    throw std::runtime_error("image decoder needed");
                return 0;
            }
            if (n == "getIPAddresses" || n == "getBroadcastAddresses") {
                auto ref    = object("[Ljava/lang/String;");
                arrays[ref] = {};
                return ref;
            }
            if (slot == 38
                && (n == "isTablet" || n == "isChromebook" || n == "checkKeepStartSize" || n == "hasNotchInScreen"
                    || n == "hasWriteExternalStoragePermission" || n == "hasAudioPermission" || n == "isTTSInstalled"
                    || n == "hasReadMediaImagesPermission" || n == "getIsRunningInBrowserStack" || n == "isTTSEnabled"
                    || n == "supportsTTSLanguage"))
                return 0;
            if (slot == 62
                && (n == "setCachedDeviceId" || n == "postPyErrorDump" || n == "initEnvSDK" || n == "setVolume"
                    || n == "setKeepScreenOnFlag"))
                return 0;
            if (slot == 62 && n == "tick" && sig == "()V") return tick();
            if (slot == 62 && n == "setRuntimeMsg") {
                auto id = argument(va);
                if (id) message(strings.at(id));
                return 0;
            }
            if (slot == 62
                && (n == "stopTextToSpeech" || n == "setTTSLanguage" || n == "updateLocalization" || n == "initCCVoice"
                    || n == "postAsync" || n == "hideLogo" || n == "deviceIdCorrelationStart" || n == "setDumpUserInfo"
                    || n == "launchGameCallback" || n == "releaseMulticast" || n == "checkFullScreen"))
                return 0;
            if (slot == 62 && n == "changeOrientation" && uint32_t(argument(va)) == 2) return 0;
            if (slot == 38 && n == "supportsSizeQuery")
                return storage->available(normalize(strings.at(argument(va)))) != 0;
            if (slot == 35
                && (n == "getAppChannel" || n == "getChannel" || n == "getMachineCode" || n == "getUnisdkVer"
                    || n == "getNetworkISP" || n == "getIMEI" || n == "getFirstDeviceId" || n == "getMacAddress"
                    || n == "getPropStr"))
                return makeString("");
            if (slot == 35 && n == "getRomSize") return makeString(std::to_string(512ull << 20));
            if (slot == 35 && n == "getCpuFreq") return makeString("0");
            if (slot == 35 && n == "getCpuName") return makeString("AArch64");
            if (slot == 35 && n == "getTimeZone") return makeString("UTC");
            if (slot == 38 && (n == "getIsRoot" || n == "isDeviceRooted")) return 0;
            if (slot == 38 && (n == "getIsEmulator" || n == "unisdkInit")) return 1;
            if (slot == 35 && (n == "reviewWords" || n == "reviewNickname"))
                return makeString(R"({"code":100,"message":"offline","regularId":"-1"})");
            if (slot == 62 && n == "extendFunc" && strings.at(argument(va)).find("extMpayConfig") != string::npos)
                return 0;
            if (slot == 62 && n == "runNativeCallbackOnUiThread" && sig == "(J)V") {
                if (!current || pendingUi || uiCaller) throw std::runtime_error("nested UI call");
                pendingUi     = argument(va);
                uiCaller      = current;
                thread().wait = Thread::ui;
                return 0;
            }
        }
        throw std::runtime_error(owner + "." + n + sig);
    }

    void Host::lifecycle(const Symbols& exports, Addr handle) {
        uiEntry = exports.at("Java_com_mojang_minecraftpe_MainActivity_nativeRunNativeCallbackOnUiThread");
        for (string type : {"CocosUIKeyboard", "CocosUIMTextFont", "CocosWebView", "Photo", "CCLive"}) {
            auto fn = "Java_com_mojang_minecraftpe_" + type
                    + (type == "CocosUIMTextFont" ? "_nativeRegisterClass" : "_NativeRegisterClass");
            if (exports.contains(fn)) call(exports.at(fn), {env, clazz("com/mojang/minecraftpe/" + type)});
        }
        resume();
        call(exports.at("Java_com_mojang_minecraftpe_MainActivity_nativeCopyInnerAsset"), {env, activity});
        auto event = [&](const string& name, const string& sig) {
            return natives.at({"com/google/androidgamesdk/GameActivity", name, sig});
        };
        call(event("onStartNative", "(J)V"), {env, activity, handle});
        call(event("onResumeNative", "(J)V"), {env, activity, handle});
        call(event("onSurfaceCreatedNative", "(JLandroid/view/Surface;)V"), {env, activity, handle, window});
        call(
            event("onSurfaceChangedNative", "(JLandroid/view/Surface;III)V"),
            {env, activity, handle, window, 1, Addr(graphics->layout.width), Addr(graphics->layout.height)}
        );
        call(event("onWindowFocusChangedNative", "(JZ)V"), {env, activity, handle, 1});
    }
} // namespace apk
