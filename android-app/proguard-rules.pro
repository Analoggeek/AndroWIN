# AndroWIN ProGuard rules
-keep class com.androwin.core.engine.NativeEngine { *; }
-keepclasseswithmembernames class * {
    native <methods>;
}
