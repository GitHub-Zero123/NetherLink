# NetherLink release 的 R8 规则。只删除未用代码与优化，不混淆类名：
# :game 进程里，宿主的类与 dev 版 APK 在同一个类加载器里（宿主优先），混淆成 a.b 这样的短名
# 可能与 dev 版自己混淆过的类同名，游戏就会加载到宿主的类（zxing 单独打成 dex 也是同样原因）。
-dontobfuscate

# 崩溃堆栈保留文件名与行号
-keepattributes SourceFile,LineNumberTable

# JNI：native 方法按名字绑定；原生侧在 JNI_OnLoad 里按名字找 AgentBridge 的静态方法
-keepclasseswithmembernames,includedescriptorclasses class * {
    native <methods>;
}
-keep class dev.netherlink.agent.NativeAgent { *; }
-keep class dev.netherlink.agent.AgentBridge {
    static <methods>;
}

# :game 进程的宿主：游戏类加载器按名字加载 NlGameActivity 并反射调用 configure；
# 它继承 dev 版的 MainActivity，覆盖的方法由 dev 版的代码调用。整个包原样保留
-keep class dev.netherlink.game.** { *; }

# dev 版引擎 nativeJsCall 的回调契约：引擎的原生代码按名字调用 Callback.Result / Reject（Java 侧看不到调用）
-keep class com.facebook.react.bridge.Callback { *; }
-keep interface com.facebook.react.bridge.Callback$Listener { *; }

# engine-contract 只在编译时提供 dev 版类的桩，运行时由 dev 版自己提供
-dontwarn com.mojang.**
-dontwarn com.netease.**
