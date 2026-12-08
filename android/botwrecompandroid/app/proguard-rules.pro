-keep class com.botwrecompandroid.BOTWRecompAndroidActivity {
    public static *;
    public void loadLibraries();
    protected java.lang.String[] getLibraries();
}
-keep class org.libsdl.app.** { *; }
-keepclasseswithmembernames,includedescriptorclasses class * {
    native <methods>;
}
