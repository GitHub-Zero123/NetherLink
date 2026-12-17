# QrDecoderLoader 通过独立的 DexClassLoader 和反射访问这三个入口。
-keep class dev.netherlink.scanner.QrDecoder {
    public <init>();
    public java.lang.String decodeLuminance(byte[],int,int,int,int,int,int);
    public java.lang.String decodeArgb(int[],int,int);
}

# 独立运行的 R8 不加载应用默认规则；Android 的 EnumMap 会反射调用 values()。
-keepclassmembers enum com.google.zxing.** {
    public static **[] values();
    public static ** valueOf(java.lang.String);
}
