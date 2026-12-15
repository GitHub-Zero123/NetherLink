#include "netherlink/common/error.hpp"

#include <android/log.h>
#include <jni.h>

namespace {
constexpr const char* kTag = "NetherLink";
} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM*, void*) {
    __android_log_print(ANDROID_LOG_INFO, kTag, "libnetherlink_agent %s loaded", NETHERLINK_VERSION);
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_version(JNIEnv* env, jclass) {
    return env->NewStringUTF(NETHERLINK_VERSION);
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_netherlink_agent_NativeAgent_abi(JNIEnv* env, jclass) {
#if defined(__aarch64__)
    return env->NewStringUTF("arm64-v8a");
#elif defined(__x86_64__)
    return env->NewStringUTF("x86_64");
#else
    return env->NewStringUTF("unknown");
#endif
}
