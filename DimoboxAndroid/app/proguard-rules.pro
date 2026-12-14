# ProGuard rules for DimoboxCore
-keep class com.dimobox.** { *; }
-keepclassmembers class com.dimobox.** { *; }

# Keep native methods
-keepclasseswithmembernames class * {
    native <methods>;
}

# Keep JNI bridge
-keep class com.dimobox.DimoboxActivity {
    native <methods>;
    *;
}

# SDL2
-keep class org.libsdl.** { *; }