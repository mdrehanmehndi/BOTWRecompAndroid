// BOTWRecompAndroid on Android: SDL's activity runs the runtime (libmain.so, runtime/main.c). Before the native code starts
// this sets up what the desktop finds next to its executable (runtime/platform/android.c, runtime/paths.c):
// - the shipped resources (assets/res: the start screen's font, the icon) copied to <internal files>/res;
// - the Vulkan driver: the first driver in <external files>/drivers (a .so, or an adrenotools .zip: Turnip), copied to
//   internal storage (dlopen refuses external storage) and named in LARECOMP_VK_DRIVER; none there = the system's;
// - LARECOMP_NATIVE_LIB_DIR: where adrenotools finds its hook libraries;
// - the game code (botwgame.so + botwgame.so.id, built from the player's own game files: android/build_gamelib.sh) from
//   <external files>/extracted to <internal files>/res, where runtime/gamelib.c looks for it next to "the executable".
// - the game code's builder (docs/las/ANDROID-PORT.md, Fase 6): assets/gen (the generator, its Python's standard library,
//   zig's headers) unpacked to <internal files>/gen once per app version, named in LARECOMP_GEN_DIR; its programs
//   (libpymain.so, libzig.so) are in nativeLibraryDir;
// - the system's pickers for the start screen (runtime/ui/launcher.mm): the game files folder (exefs/ and romfs/ are
//   found in it; exefs/ is copied to its version's extracted/ - <external files>/extracted for 1.0.0, v160/ and v182/
//   inside it for the others, runtime/paths.h - and romfs.bin built there straight from romfs/) and the Vulkan driver
//   (a .zip copied to the drivers folder).
// The data root (game files, saves, settings) is <external files>: /sdcard/Android/data/com.botwrecomp.android/files.
// While in front it reports the battery and thermal state once a second for the performance overlay
// (runtime/ui/perf_overlay.mm): apps can't read those in /sys.
package com.botwrecompandroid;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.content.IntentFilter;
import android.content.res.AssetManager;
import android.os.BatteryManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.KeyEvent;
import android.view.MotionEvent;

import org.libsdl.app.SDLActivity;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

public class BOTWRecompAndroidActivity extends SDLActivity {
    private static final String TAG = "BOTWRecompAndroid";
    private static String bootState;
    private static native void nativeMemoryPressure(int level, long available, long total, long threshold, boolean low, int pss);

    // ---- Controllers SDL has no gamepad mapping for (#370; runtime/hle/input.c input_raw_pad_*). Android lists them as a
    // gamepad or joystick and sends their buttons and axes in its standard layout (KEYCODE_BUTTON_*, AXIS_*), so those events
    // are read here and handed to the runtime, which makes a virtual gamepad of each. A device SDL has as a gamepad is left
    // to SDL: the runtime says which (nativePadAttach, asked again every few seconds).
    private static native int nativePadAttach(int deviceId, int vendor, int product, String name);
    private static native void nativePadDetach(int deviceId);
    private static native boolean nativePadKey(int deviceId, int keyCode, boolean down);
    private static native void nativePadAxes(int deviceId, float lx, float ly, float rx, float ry, float lt, float rt, float hx, float hy);

    private static final class RawPad {
        boolean candidate;   // looks like a controller (fixed for the device)
        boolean on;          // the runtime reads it from these events now
        long asked;          // when nativePadAttach was last asked (uptime ms)
        // the axes it has: left stick, right stick, triggers, hat (-1: none); trigger ranges
        int lx = -1, ly = -1, rx = -1, ry = -1, lt = -1, rt = -1, hx = -1, hy = -1;
        float ltMin, ltMax = 1, rtMin, rtMax = 1;
    }
    private final android.util.SparseArray<RawPad> rawPads = new android.util.SparseArray<>();
    private static final int RAW_RECHECK_MS = 3000;

    private static boolean hasAxis(android.view.InputDevice d, int axis) {
        return d.getMotionRange(axis, android.view.InputDevice.SOURCE_JOYSTICK) != null;
    }

    // What the device is: a real (not virtual) gamepad or joystick with a stick, or with the A and B buttons - not a
    // phone's sensor that registers one button (#477)
    private static RawPad rawLayout(android.view.InputDevice d) {
        RawPad p = new RawPad();
        int src = d.getSources();
        boolean pad = (src & android.view.InputDevice.SOURCE_GAMEPAD) == android.view.InputDevice.SOURCE_GAMEPAD
                || (src & android.view.InputDevice.SOURCE_JOYSTICK) == android.view.InputDevice.SOURCE_JOYSTICK;
        boolean stick = hasAxis(d, android.view.MotionEvent.AXIS_X) && hasAxis(d, android.view.MotionEvent.AXIS_Y);
        boolean[] ab = d.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B);
        p.candidate = pad && !d.isVirtual() && (stick || (ab[0] && ab[1]));
        if (!p.candidate) return p;
        if (stick) { p.lx = android.view.MotionEvent.AXIS_X; p.ly = android.view.MotionEvent.AXIS_Y; }
        // right stick: Z / RZ (Xbox, PlayStation and most pads on Android), else RX / RY
        boolean zrz = hasAxis(d, android.view.MotionEvent.AXIS_Z) && hasAxis(d, android.view.MotionEvent.AXIS_RZ);
        boolean rxry = hasAxis(d, android.view.MotionEvent.AXIS_RX) && hasAxis(d, android.view.MotionEvent.AXIS_RY);
        if (zrz) { p.rx = android.view.MotionEvent.AXIS_Z; p.ry = android.view.MotionEvent.AXIS_RZ; }
        else if (rxry) { p.rx = android.view.MotionEvent.AXIS_RX; p.ry = android.view.MotionEvent.AXIS_RY; }
        // triggers: LTRIGGER / RTRIGGER, else BRAKE / GAS, else (the right stick on Z / RZ) RX / RY
        if (hasAxis(d, android.view.MotionEvent.AXIS_LTRIGGER) && hasAxis(d, android.view.MotionEvent.AXIS_RTRIGGER)) {
            p.lt = android.view.MotionEvent.AXIS_LTRIGGER; p.rt = android.view.MotionEvent.AXIS_RTRIGGER;
        } else if (hasAxis(d, android.view.MotionEvent.AXIS_BRAKE) && hasAxis(d, android.view.MotionEvent.AXIS_GAS)) {
            p.lt = android.view.MotionEvent.AXIS_BRAKE; p.rt = android.view.MotionEvent.AXIS_GAS;
        } else if (zrz && rxry) {
            p.lt = android.view.MotionEvent.AXIS_RX; p.rt = android.view.MotionEvent.AXIS_RY;
        }
        if (p.lt >= 0) {
            android.view.InputDevice.MotionRange a = d.getMotionRange(p.lt, android.view.InputDevice.SOURCE_JOYSTICK);
            android.view.InputDevice.MotionRange b = d.getMotionRange(p.rt, android.view.InputDevice.SOURCE_JOYSTICK);
            p.ltMin = a.getMin(); p.ltMax = a.getMax(); p.rtMin = b.getMin(); p.rtMax = b.getMax();
        }
        if (hasAxis(d, android.view.MotionEvent.AXIS_HAT_X) && hasAxis(d, android.view.MotionEvent.AXIS_HAT_Y)) {
            p.hx = android.view.MotionEvent.AXIS_HAT_X; p.hy = android.view.MotionEvent.AXIS_HAT_Y;
        }
        return p;
    }

    // The device's entry when the runtime reads it from the events here, else null
    private RawPad rawPad(android.view.InputDevice d) {
        if (d == null) return null;
        int id = d.getId();
        RawPad p = rawPads.get(id);
        if (p == null) {
            p = rawLayout(d);
            rawPads.put(id, p);
        }
        if (!p.candidate) return null;
        long now = android.os.SystemClock.uptimeMillis();
        if (p.asked == 0 || now - p.asked >= RAW_RECHECK_MS) {
            p.asked = now;
            boolean was = p.on;
            p.on = nativePadAttach(id, d.getVendorId(), d.getProductId(), d.getName()) != 0;
            if (was != p.on) Log.i(TAG, "controller " + id + " (" + d.getName() + "): " + (p.on ? "read from Android's input events" : "left to SDL"));
        }
        return p.on ? p : null;
    }

    private static float rawAxis(MotionEvent e, int axis) { return axis < 0 ? 0 : e.getAxisValue(axis); }
    private static float rawTrigger(MotionEvent e, int axis, float min, float max) {
        if (axis < 0 || max <= min) return 0;
        return Math.max(0, Math.min(1, (e.getAxisValue(axis) - min) / (max - min)));
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        int src = e.getSource();
        if ((src & (android.view.InputDevice.SOURCE_GAMEPAD | android.view.InputDevice.SOURCE_JOYSTICK | android.view.InputDevice.SOURCE_DPAD)) != 0
                && e.getDevice() != null && !SDLActivity.mBrokenLibraries) {
            RawPad p = rawPad(e.getDevice());
            if (p != null) {
                if (e.getRepeatCount() > 0) return nativePadKey(e.getDeviceId(), e.getKeyCode(), true) || super.dispatchKeyEvent(e);
                if (nativePadKey(e.getDeviceId(), e.getKeyCode(), e.getAction() == KeyEvent.ACTION_DOWN)) return true;
            }
        }
        return super.dispatchKeyEvent(e);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent e) {
        if ((e.getSource() & android.view.InputDevice.SOURCE_JOYSTICK) == android.view.InputDevice.SOURCE_JOYSTICK
                && e.getAction() == MotionEvent.ACTION_MOVE && !SDLActivity.mBrokenLibraries) {
            RawPad p = rawPad(e.getDevice());
            if (p != null) {
                nativePadAxes(e.getDeviceId(), rawAxis(e, p.lx), rawAxis(e, p.ly), rawAxis(e, p.rx), rawAxis(e, p.ry),
                        rawTrigger(e, p.lt, p.ltMin, p.ltMax), rawTrigger(e, p.rt, p.rtMin, p.rtMax), rawAxis(e, p.hx), rawAxis(e, p.hy));
                return true;
            }
        }
        return super.dispatchGenericMotionEvent(e);
    }

    // A device that went (its virtual gamepad too) or changed: asked about again
    private final android.hardware.input.InputManager.InputDeviceListener rawPadListener = new android.hardware.input.InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int id) { rawPads.remove(id); }
        @Override public void onInputDeviceChanged(int id) { rawPads.remove(id); }
        @Override public void onInputDeviceRemoved(int id) {
            RawPad p = rawPads.get(id);
            rawPads.remove(id);
            if (p != null && p.on) nativePadDetach(id);
        }
    };

    private final Handler stats = new Handler(Looper.getMainLooper());
    private final Runnable report = new Runnable() {
        @Override
        public void run() {
            reportDeviceStats();
            stats.postDelayed(this, 1000);
        }
    };

    private static native void nativeDeviceStats(float battTempC, float battPct, float watts, int thermal, float headroom, int plugged);
    // the start screen (runtime/ui/launcher.mm)
    private static native int nativeGameVersion(byte[] head);
    private static native void nativeImportSearched(int folders);  // (the search's folders so far, every 10: #373)
    private static native void nativeImportLooking();  // (the picked folder is being searched: busy, and said so)
    private static native String nativeImportBegin(String name, int version);
    private static native void nativeImportProgress(long done, long total);
    private static native void nativeImportDone(int result);
    private static native void nativeImportDetail(String what);  // (a failure's cause, shown under it)
    private native String nativeBuildRomfs(String[] paths, long[] sizes);
    private static native String nativeFindBaseForV190();
    private static native boolean nativeCheckLayeredDirs(int version, String baseDir, String updDir);
    private static native boolean nativeCheckMergedRomfs(int version, String basePath, String[] updPaths, String versionTxt);
    private native String nativeMergeRomfs(String basePath, String[] updPaths, long[] updSizes);
    private static native boolean nativeCheckRomfs(int version, String[] paths, String versionTxt);
    private static native boolean nativeCheckRomfsImage(int version, int fd);  // (fd: closed by the native side)
    private static native String nativeImageLoose(int fd);
    private static native void nativeDriverPicked(String name);
    private static native void nativeModImportDone(String message);
    // A .bnp (BCML mod) unpacked into dir (runtime/bnp.h bnp_unpack): "" done, else why not (English, for the menu)
    private static native String nativeBnpUnpack(String bnp, String dir);
    private static native void nativeLogFolderPicked(String name);

    private static native String nativeSaveDir();  // (this version's save_0, absolute)
    private static native void nativeSaveDone(int result, String detail);
    private static final int REQ_GAME = 0x4c41, REQ_DRIVER = 0x4c42, REQ_MOD = 0x4c46, REQ_LOG = 0x4c47,
            REQ_DRIVER_RECOVER = 0x4c48, REQ_SAVE_IN = 0x4c49, REQ_SAVE_OUT = 0x4c4a, REQ_SAVE_IN_TREE = 0x4c4c,
            REQ_DLC = 0x4c4d, REQ_LSFG = 0x4c4e, REQ_BNP = 0x4c50, REQ_HOTFIX_SO = 0x4c51, REQ_GFX_MOD = 0x4c52,
            REQ_GAME_UPDATE = 0x4c53;
    private static native void nativeLsfgImported(int result, String detail);  // (0 imported, 1 cancelled, 2 failed)
    private static native void nativeHotfixImported(int result, String detail);
    private static native String nativeReshadeDir();
    private static native void nativeGfxModImported(int result, String detail);
    private native String nativeBuildDlc(String[] paths, long[] sizes);
    private static native void nativeDlcDone(int result, String detail);
    private static BOTWRecompAndroidActivity self;
    private WatchMapServer watchMap;
    private CoopVoiceTest coopVoiceTest;
    private CoopVoiceRoom coopVoiceRoom;

    private volatile String activeHotfixSoPath = null;

    private static String sha256Hex(File f) {
        try (InputStream in = new FileInputStream(f)) {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) > 0) md.update(buf, 0, n);
            byte[] dig = md.digest();
            StringBuilder sb = new StringBuilder(dig.length * 2);
            for (byte b : dig) sb.append(String.format("%02x", b));
            return sb.toString();
        } catch (Throwable e) {
            return "";
        }
    }

    private static String shortSha(String fullSha) {
        if (fullSha == null || fullSha.isEmpty()) return "unknown";
        return fullSha.length() > 8 ? fullSha.substring(0, 8) : fullSha;
    }

    private static boolean isElfFile(File f) {
        if (f == null || !f.isFile() || f.length() < 64) return false;
        byte[] magic = new byte[4];
        try (InputStream in = new FileInputStream(f)) {
            return in.read(magic) == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
        } catch (Throwable e) {
            return false;
        }
    }

    private static void copyWithSync(InputStream in, File dstTmp) throws IOException {
        try (FileOutputStream out = new FileOutputStream(dstTmp)) {
            byte[] buf = new byte[32768];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            out.flush();
            out.getFD().sync();
        }
    }

    private static void writeTextFile(File f, String s) throws IOException {
        try (FileOutputStream out = new FileOutputStream(f)) {
            out.write(s.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            out.flush();
            out.getFD().sync();
        }
    }

    private static String readTextFile(File f) {
        if (f == null || !f.exists()) return "";
        try (InputStream in = new FileInputStream(f)) {
            byte[] b = new byte[(int) Math.min(f.length(), 4096)];
            int n = in.read(b);
            return n > 0 ? new String(b, 0, n, java.nio.charset.StandardCharsets.UTF_8).trim() : "";
        } catch (Throwable e) {
            return "";
        }
    }

    private static String readMetaSha(File meta) {
        String raw = readTextFile(meta);
        if (raw.isEmpty()) return "";
        String[] lines = raw.split("\\r?\\n");
        return lines.length >= 2 ? lines[1].trim() : "";
    }

    private static void unlinkSo(File dst) {
        if (dst == null || !dst.exists()) return;
        try { dst.setWritable(true, false); } catch (Throwable ignored) {}
        try { Os.chmod(dst.getAbsolutePath(), 0644); } catch (Throwable ignored) {}
        if (!dst.delete()) {
            Log.w(TAG, "[hotfix] failed to unlink " + dst.getAbsolutePath());
        }
    }

    private static void installReadOnlySo(File srcTmp, File dst) throws IOException, ErrnoException {
        srcTmp.setReadOnly();
        Os.chmod(srcTmp.getAbsolutePath(), 0444);
        if (dst.exists()) {
            try { dst.setWritable(true, false); } catch (Throwable ignored) {}
            try { Os.chmod(dst.getAbsolutePath(), 0644); } catch (Throwable ignored) {}
            if (!dst.delete()) throw new IOException("Cannot unlink existing " + dst.getAbsolutePath());
        }
        try {
            Os.rename(srcTmp.getAbsolutePath(), dst.getAbsolutePath());
        } catch (ErrnoException e) {
            if (!srcTmp.renameTo(dst)) throw new IOException("Atomic rename failed: " + e.getMessage(), e);
        }
        dst.setReadOnly();
        Os.chmod(dst.getAbsolutePath(), 0444);
    }

    public static void markHotfixBootOk() {
        if (self == null) return;
        File hotfixDir = new File(self.getFilesDir(), "hotfix");
        File marker = new File(hotfixDir, "boot_in_progress");
        File failedShaFile = new File(hotfixDir, "failed.sha256");
        boolean cleared = false;
        if (marker.exists()) cleared = marker.delete();
        if (failedShaFile.exists()) failedShaFile.delete();
        if (cleared) javaBootLog(self, "[hotfix] markHotfixBootOk(): SDL_main started cleanly; boot_in_progress cleared");
    }

    private static void javaBootLogErr(Context ctx, String line, Throwable t) {
        StringBuilder sb = new StringBuilder(line);
        if (t != null) {
            sb.append(": ").append(t.toString());
            Throwable c = t.getCause();
            if (c != null && c != t) sb.append(" (cause: ").append(c.toString()).append(")");
        }
        javaBootLog(ctx, sb.toString());
    }

    private static void javaBootLog(Context ctx, String line) {
        String msg = new java.text.SimpleDateFormat("HH:mm:ss.SSS", java.util.Locale.US).format(new java.util.Date()) + " " + line + "\n";
        Log.i(TAG, "[boot] " + line);
        try {
            File ext = ctx.getExternalFilesDir(null);
            if (ext != null) {
                ext.mkdirs();
                try (FileOutputStream fos = new FileOutputStream(new File(ext, "java-boot.log"), true)) {
                    fos.write(msg.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    fos.flush();
                }
            }
        } catch (Throwable ignored) {}
        try {
            File hubLogs = new File(android.os.Environment.getExternalStorageDirectory(), "Download/BOTWRecompHotfix/logs");
            if (hubLogs.exists() || (hasAllFilesAccess() && hubLogs.mkdirs())) {
                try (FileOutputStream fos = new FileOutputStream(new File(hubLogs, "java-boot.log"), true)) {
                    fos.write(msg.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    fos.flush();
                }
            }
        } catch (Throwable ignored) {}
    }

    public static boolean hasAllFilesAccess() {
        return android.os.Build.VERSION.SDK_INT < 30 || android.os.Environment.isExternalStorageManager();
    }

    public static void requestHotfixFolderAccess() {
        if (self == null) return;
        if (!hasAllFilesAccess()) {
            self.runOnUiThread(() -> {
                try {
                    self.startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                            Uri.parse("package:" + self.getPackageName())));
                } catch (Exception e) {
                    self.startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                }
            });
            nativeHotfixImported(0, "Allow All Files Access on the page Android opened, then tap Reload / restart.");
        } else {
            seedHotfixDirs();
            nativeHotfixImported(0, "Hotfix folder ready: /storage/emulated/0/Download/BOTWRecompHotfix/");
        }
    }

    private static void seedHotfixDirs() {
        if (!hasAllFilesAccess()) return;
        File hub = new File(android.os.Environment.getExternalStorageDirectory(), "Download/BOTWRecompHotfix");
        String[] sub = {"config", "reshade", "reshade/Shaders", "reshade/Presets", "reshade/Textures", "mods", "skins", "logs"};
        for (String s : sub) new File(hub, s).mkdirs();
    }

    public static void pickHotfixSo() {
        self.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                self.startActivityForResult(i, REQ_HOTFIX_SO);
            } catch (Exception e) {
                Log.e(TAG, "Hotfix picker", e);
                nativeHotfixImported(2, e.toString());
            }
        });
    }

    public static void resetHotfixSo() {
        if (self == null) return;
        File hotfixDir = new File(self.getFilesDir(), "hotfix");
        File hotfixSo = new File(hotfixDir, "libmain.so");
        File marker = new File(hotfixDir, "boot_in_progress");
        File meta = new File(hotfixDir, "hotfix.meta");
        File failedShaFile = new File(hotfixDir, "failed.sha256");
        marker.delete();
        meta.delete();
        failedShaFile.delete();
        unlinkSo(hotfixSo);
        javaBootLog(self, "[hotfix] reset to bundled libmain.so by user");
        nativeHotfixImported(0, "Reset to bundled libmain.so. Restart to apply.");
    }

    private void importHotfixSo(Uri u) {
        try {
            File hotfixDir = new File(getFilesDir(), "hotfix");
            hotfixDir.mkdirs();
            File tmp = new File(hotfixDir, "libmain.so.tmp");
            File dst = new File(hotfixDir, "libmain.so");
            if (tmp.exists()) unlinkSo(tmp);
            try (InputStream in = getContentResolver().openInputStream(u)) {
                if (in == null) throw new IOException("Could not open selected file");
                copyWithSync(in, tmp);
            }
            if (tmp.length() < 4096 || !isElfFile(tmp)) {
                unlinkSo(tmp);
                throw new IOException("Selected file is not a valid arm64-v8a libmain.so ELF binary");
            }
            installReadOnlySo(tmp, dst);
            String fullSha = sha256Hex(dst);
            new File(hotfixDir, "failed.sha256").delete();
            new File(hotfixDir, "boot_in_progress").delete();
            writeTextFile(new File(hotfixDir, "hotfix.meta"), "saf:" + dst.length() + "\n" + fullSha + "\nSAF");
            javaBootLog(this, "[hotfix] SAF imported libmain.so (" + dst.length() + " B, sha256=" + shortSha(fullSha) + ")");
            nativeHotfixImported(0, "Imported [HOTFIX " + shortSha(fullSha) + "] (" + (dst.length() / 1024) + " KB). Restart to apply.");
        } catch (Exception e) {
            javaBootLogErr(this, "[hotfix] SAF import failed", e);
            nativeHotfixImported(2, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }

    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL3", "shaderc_shared", "main"};
    }

    @Override
    public String getMainSharedObject() {
        String path = activeHotfixSoPath;
        if (path != null && !path.isEmpty()) return path;
        return super.getMainSharedObject();
    }

    @Override
    public void loadLibraries() {
        self = this;
        try {
            File ext = getExternalFilesDir(null);
            if (ext != null) {
                File cur = new File(ext, "java-boot.log");
                File prev = new File(ext, "java-boot-previous.log");
                if (cur.exists()) { prev.delete(); cur.renameTo(prev); }
            }
        } catch (Throwable ignored) {}
        if (hasAllFilesAccess()) seedHotfixDirs();
        javaBootLog(this, "loadLibraries() start (allFilesAccess=" + hasAllFilesAccess() + ")");

        File hotfixDir = new File(getFilesDir(), "hotfix");
        hotfixDir.mkdirs();
        File hotfixSo = new File(hotfixDir, "libmain.so");
        File hotfixTmp = new File(hotfixDir, "libmain.so.tmp");
        File marker = new File(hotfixDir, "boot_in_progress");
        File meta = new File(hotfixDir, "hotfix.meta");
        File failedShaFile = new File(hotfixDir, "failed.sha256");
        File apkVerFile = new File(hotfixDir, "apk_version.txt");
        File extSo = new File(android.os.Environment.getExternalStorageDirectory(), "Download/BOTWRecompHotfix/libmain.so");

        long curVerCode = 0;
        try {
            curVerCode = getPackageManager().getPackageInfo(getPackageName(), 0).getLongVersionCode();
        } catch (Throwable ignored) {}
        long prevVerCode = 0;
        try {
            String vs = readTextFile(apkVerFile);
            if (!vs.isEmpty()) prevVerCode = Long.parseLong(vs.trim());
        } catch (Throwable ignored) {}
        if (curVerCode > 0 && prevVerCode > 0 && curVerCode > prevVerCode && !(extSo.exists() && extSo.canRead()) && hotfixSo.exists()) {
            unlinkSo(hotfixSo);
            meta.delete();
            marker.delete();
            javaBootLog(this, "[hotfix] APK updated (" + prevVerCode + " -> " + curVerCode + "); cleared stale SAF hotfix");
        }
        if (curVerCode > 0) {
            try { writeTextFile(apkVerFile, Long.toString(curVerCode)); } catch (Throwable ignored) {}
        }

        boolean rolledBack = false;
        String hotfixLog = "";
        String hotfixStatus = "Bundled APK libmain.so";
        String hotfixBadge = "[BUNDLED]";

        if (marker.exists()) {
            String crashedSha = readTextFile(marker);
            if (crashedSha.isEmpty()) crashedSha = readMetaSha(meta);
            if (!crashedSha.isEmpty()) {
                try { writeTextFile(failedShaFile, crashedSha); } catch (Throwable e) { javaBootLogErr(this, "[hotfix] failed writing failed.sha256", e); }
            }
            marker.delete();
            unlinkSo(hotfixSo);
            meta.delete();
            rolledBack = true;
            hotfixLog = "[hotfix] previous boot with hotfix (sha256=" + shortSha(crashedSha) + ") crashed before SDL_main; rolled back";
            hotfixStatus = "Rolled back (crashed " + shortSha(crashedSha) + "); drop newer libmain.so";
            javaBootLog(this, hotfixLog);
        }

        String badSha = readTextFile(failedShaFile);
        boolean extExists = extSo.exists() && extSo.isFile() && extSo.length() > 4096;
        boolean extReadable = extExists && extSo.canRead();
        if (extExists && !extReadable) {
            javaBootLog(this, "[hotfix] Download/BOTWRecompHotfix/libmain.so exists (" + extSo.length() + " B) but unreadable (allFilesAccess=" + hasAllFilesAccess() + ")");
        }

        boolean stageFromExt = false;
        if (extReadable) {
            if (!isElfFile(extSo)) {
                javaBootLog(this, "[hotfix] ignoring Download/BOTWRecompHotfix/libmain.so (not an ELF binary)");
            } else {
                String extSha = sha256Hex(extSo);
                if (!badSha.isEmpty() && extSha.equals(badSha)) {
                    rolledBack = true;
                    hotfixStatus = "Skipped crashed build (" + shortSha(extSha) + "); drop newer libmain.so";
                    javaBootLog(this, "[hotfix] ignoring Download/BOTWRecompHotfix/libmain.so (matches crashed sha256=" + shortSha(extSha) + ")");
                } else {
                    if (!badSha.isEmpty()) {
                        failedShaFile.delete();
                        badSha = "";
                        rolledBack = false;
                        javaBootLog(this, "[hotfix] new SHA-256 detected (" + shortSha(extSha) + "); cleared rollback guard");
                    }
                    stageFromExt = true;
                    String stagedSha = hotfixSo.exists() ? sha256Hex(hotfixSo) : "";
                    if (!hotfixSo.exists() || !extSha.equals(stagedSha)) {
                        try {
                            if (hotfixTmp.exists()) unlinkSo(hotfixTmp);
                            try (InputStream in = new FileInputStream(extSo)) {
                                copyWithSync(in, hotfixTmp);
                            }
                            installReadOnlySo(hotfixTmp, hotfixSo);
                            String verifiedSha = sha256Hex(hotfixSo);
                            if (!verifiedSha.equals(extSha)) {
                                unlinkSo(hotfixSo);
                                throw new IOException("SHA-256 mismatch after staging: " + shortSha(verifiedSha) + " != " + shortSha(extSha));
                            }
                            writeTextFile(meta, extSo.length() + ":" + extSo.lastModified() + "\n" + extSha + "\nDownload/BOTWRecompHotfix");
                            javaBootLog(this, "[hotfix] staged Download/BOTWRecompHotfix/libmain.so (" + hotfixSo.length() + " B, sha256=" + shortSha(extSha) + ")");
                        } catch (Throwable e) {
                            if (hotfixTmp.exists()) unlinkSo(hotfixTmp);
                            javaBootLogErr(this, "[hotfix] failed staging Download/BOTWRecompHotfix/libmain.so", e);
                        }
                    } else {
                        javaBootLog(this, "[hotfix] hotfix/libmain.so matches Download/BOTWRecompHotfix (sha256=" + shortSha(extSha) + ")");
                    }
                }
            }
        }

        if (!stageFromExt && hotfixSo.exists() && meta.exists()) {
            unlinkSo(hotfixSo);
            meta.delete();
            javaBootLog(this, "[hotfix] cleared stale cached hotfix; using bundled APK libmain.so");
        }

        if (hotfixSo.exists()) {
            String curSha = sha256Hex(hotfixSo);
            if (!badSha.isEmpty() && curSha.equals(badSha)) {
                unlinkSo(hotfixSo);
                meta.delete();
                activeHotfixSoPath = null;
                rolledBack = true;
                javaBootLog(this, "[hotfix] removed staged libmain.so matching failed sha256=" + shortSha(badSha));
            }
        }

        boolean haveHotfix = !rolledBack && hotfixSo.exists() && hotfixSo.isFile() && hotfixSo.length() > 4096 && isElfFile(hotfixSo);
        if (!haveHotfix) {
            activeHotfixSoPath = null;
            javaBootLog(this, "[hotfix] loading bundled APK libmain.so via super.loadLibraries()");
            super.loadLibraries();
            if (hotfixLog.isEmpty()) hotfixLog = "[hotfix] using bundled APK libmain.so";
        } else {
            String activeSha = sha256Hex(hotfixSo);
            String activeShort = shortSha(activeSha);
            try {
                org.libsdl.app.SDL.setContext(this);
                String[] optDeps = {"c++_shared", "avutil", "avcodec", "avformat", "swscale"};
                for (String dep : optDeps) {
                    try { System.loadLibrary(dep); } catch (Throwable ignored) {}
                }
                System.loadLibrary("SDL3");
                System.loadLibrary("shaderc_shared");
                hotfixSo.setReadOnly();
                Os.chmod(hotfixSo.getAbsolutePath(), 0444);
                writeTextFile(marker, activeSha);
                System.load(hotfixSo.getAbsolutePath());
                activeHotfixSoPath = hotfixSo.getAbsolutePath();
                String srcNote = stageFromExt ? "Download/BOTWRecompHotfix" : "imported SAF";
                hotfixBadge = "[HOTFIX " + activeShort + "]";
                hotfixLog = "[hotfix] loaded " + hotfixBadge + " from " + srcNote + " (size=" + hotfixSo.length() + ", sha256=" + activeShort + ")";
                hotfixStatus = hotfixBadge + " (" + srcNote + ", " + (hotfixSo.length() / 1024) + " KB)";
                javaBootLog(this, hotfixLog);
            } catch (Throwable t) {
                marker.delete();
                if (!activeSha.isEmpty()) {
                    try { writeTextFile(failedShaFile, activeSha); } catch (Throwable ignored) {}
                }
                unlinkSo(hotfixSo);
                meta.delete();
                activeHotfixSoPath = null;
                hotfixBadge = "[BUNDLED]";
                hotfixLog = "[hotfix] System.load failed for sha256=" + activeShort + "; rolled back to super.loadLibraries()";
                hotfixStatus = "Fallback to bundled [BUNDLED] (load failed: " + t.getClass().getSimpleName() + ")";
                javaBootLogErr(this, hotfixLog, t);
                super.loadLibraries();
            }
        }

        try {
            Os.setenv("LARECOMP_HOTFIX_LOG", hotfixLog, true);
            Os.setenv("LARECOMP_HOTFIX_STATUS", hotfixStatus, true);
            Os.setenv("LARECOMP_HOTFIX_BADGE", hotfixBadge, true);
            Os.setenv("LARECOMP_HOTFIX_DIR",
                      new File(android.os.Environment.getExternalStorageDirectory(), "Download/BOTWRecompHotfix").getAbsolutePath(), true);
        } catch (ErrnoException e) {
            javaBootLogErr(this, "[hotfix] failed setting LARECOMP_HOTFIX_* env", e);
        }
    }

    @Override
    protected void onCreate(Bundle state) {
        try {
            File res = new File(getFilesDir(), "res");
            copyAssets("res", res);
            setenv("LARECOMP_RES_DIR", res.getAbsolutePath());
            unpackBundledDir("ui_assets", new File(res, "ui_assets"));
            unpackBundledDir("config", new File(res, "config"));
            unpackBundledDir("patches", new File(res, "patches"));
            File games = new File(getExternalFilesDir(null), "extracted");
            copyIfChanged(new File(games, "botwgame.so"), new File(res, "botwgame.so"));
            copyIfChanged(new File(games, "botwgame.so.id"), new File(res, "botwgame.so.id"));
            setenv("LARECOMP_NATIVE_LIB_DIR", getApplicationInfo().nativeLibraryDir);
            setenv("LARECOMP_APP", appLine());
            setenv("LARECOMP_LAST_EXIT", lastExit());
            setenv("LARECOMP_BOOT_STATE", bootState());
            File gen = new File(getFilesDir(), "gen");
            unpackGen(gen);
            setenv("LARECOMP_GEN_DIR", gen.getAbsolutePath());
            if (getIntent() != null && SYSTEM_DRIVER.equals(getIntent().getAction())) dropCustomDriver();
            File driver = customDriver();
            setenv("LARECOMP_VK_DRIVER", driver != null ? driver.getAbsolutePath() : "");
            // testing: the runtime's LARECOMP_* switches from the launch intent, separated by commas (adb shell drops
            // the quotes around spaces), e.g. LARECOMP_VK_DRIVER= is the system driver:
            // adb shell am start -n com.botwrecomp.android/com.botwrecompandroid.BOTWRecompAndroidActivity --es env LARECOMP_NO_LAUNCHER=1,LARECOMP_VK_DRIVER=
            String env = getIntent() != null ? getIntent().getStringExtra("env") : null;
            // Opened again from the recent apps, Android hands back that test launch's intent: keep only which game
            // version it ran (a scripted input left in it ignored the touch screen - the menu looked frozen)
            boolean recents = getIntent() != null && (getIntent().getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0;
            if (env != null) {  // (a piece without '=' continues the previous value: LARECOMP_GPUPROF_AT=1500,1750)
                String name = null, value = null;
                for (String kv : env.trim().split("[,\\s]+")) {
                    int eq = kv.indexOf('=');
                    if (eq > 0) {
                        if (name != null && (!recents || KEEP_FROM_RECENTS.contains(name))) setenv(name, value);
                        name = kv.substring(0, eq);
                        value = kv.substring(eq + 1);
                    } else if (name != null) value += "," + kv;
                }
                if (name != null && (!recents || KEEP_FROM_RECENTS.contains(name))) setenv(name, value);
                // (debugging) the game code built on the phone, out where adb can read it: a crash's host addresses
                if (env.contains("LARECOMP_EXPORT_GAMELIB")) {
                    File lib = new File(res, "botwgame.so");
                    if (lib.exists()) try (InputStream in = new FileInputStream(lib)) {
                        copy(in, new File(getExternalFilesDir(null), "botwgame-export.so"));
                    }
                }
            }
        } catch (IOException | ErrnoException e) {
            Log.e(TAG, "setup: " + e);
        }
        self = this;
        setShowWhenLocked(true);
        setTurnScreenOn(true);
        super.onCreate(state);
        // SDL's own immersive full screen (no status / navigation bar, the camera cutout used): SDL's onCreate asks
        // for the windowed style, and keeps the bars hidden once its full screen mode is on
        setWindowStyle(true);
        watchMap = new WatchMapServer(this);
        coopVoiceTest = new CoopVoiceTest(this);
        coopVoiceRoom = new CoopVoiceRoom(this);
        android.hardware.input.InputManager im = (android.hardware.input.InputManager) getSystemService(Context.INPUT_SERVICE);
        if (im != null) im.registerInputDeviceListener(rawPadListener, stats);
        if (getIntent() != null && WatchMapServer.ACTION.equals(getIntent().getAction()))
            stats.post(() -> watchMap.showSettings());
    }

    @Override
    protected void onResume() {
        super.onResume();
        stats.post(report);
        if (watchMap != null) watchMap.resume();
        if (coopVoiceRoom != null) coopVoiceRoom.foreground(true);
        if (gameOn) GameKeepAlive.ensure(this);  // (refused from the background earlier: asked again while the screen shows)
    }

    @Override
    protected void onPause() {
        stats.removeCallbacks(report);
        if (coopVoiceTest != null) coopVoiceTest.close();
        if (coopVoiceRoom != null) coopVoiceRoom.foreground(false);
        if (watchMap != null) watchMap.pause();
        super.onPause();
    }

    public int coopVoiceCommand(int action, int player, int value) {
        return coopVoiceRoom == null ? 0 : coopVoiceRoom.command(action, player, value);
    }

    @Override
    protected void onDestroy() {
        gameOn = false;
        GameKeepAlive.stop(this);
        android.hardware.input.InputManager im = (android.hardware.input.InputManager) getSystemService(Context.INPUT_SERVICE);
        if (im != null) im.unregisterInputDeviceListener(rawPadListener);
        if (coopVoiceRoom != null) coopVoiceRoom.close();
        if (coopVoiceTest != null) coopVoiceTest.close();
        super.onDestroy();
    }

    public void showCoopVoiceTest() {
        runOnUiThread(() -> {
            if (coopVoiceTest != null && hasWindowFocus()) coopVoiceTest.show();
        });
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!hasFocus && coopVoiceTest != null) coopVoiceTest.interrupt();
        if (coopVoiceRoom != null) coopVoiceRoom.windowFocus(hasFocus);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        if (requestCode == CoopVoiceTest.MICROPHONE_REQUEST) {
            if (coopVoiceTest != null) coopVoiceTest.permissionResult();
            return;
        }
        if (requestCode == CoopVoiceRoom.MICROPHONE_REQUEST) {
            if (coopVoiceRoom != null) coopVoiceRoom.permissionResult();
            return;
        }
        super.onRequestPermissionsResult(requestCode, permissions, results);
    }

    // Battery temperature, charge and power draw, and Android's thermal state (runtime/platform/android.c).
    private void reportDeviceStats() {
        try {
            Intent b = registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            float temp = -1, pct = -1, watts = 0;
            int plugged = -1;
            if (b != null) {
                temp = b.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -10) / 10f;
                plugged = b.getIntExtra(BatteryManager.EXTRA_PLUGGED, -1);
                int level = b.getIntExtra(BatteryManager.EXTRA_LEVEL, -1), scale = b.getIntExtra(BatteryManager.EXTRA_SCALE, -1);
                if (level >= 0 && scale > 0) pct = level * 100f / scale;
                int mv = b.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0);
                BatteryManager bm = getSystemService(BatteryManager.class);
                long now = bm != null ? Math.abs(bm.getLongProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)) : 0;
                if (now > 0 && now < 20000) now *= 1000;  // (some devices report mA instead of uA)
                watts = now * (float) mv / 1e9f;
            }
            PowerManager pm = getSystemService(PowerManager.class);
            int thermal = pm != null ? pm.getCurrentThermalStatus() : -1;
            float headroom = pm != null ? pm.getThermalHeadroom(10) : -1;
            nativeDeviceStats(temp, pct, watts, thermal, Float.isNaN(headroom) ? -1 : headroom, plugged);
        } catch (Throwable t) {  // (also before libmain is loaded: UnsatisfiedLinkError)
            Log.w(TAG, "device stats: " + t);
        }
    }

    // ---- the game code's builder: assets/gen, unpacked only when its bundled content changes (runtime/gamebuild.c)
    private void unpackGen(File dir) throws IOException {
        String[] top = getAssets().list("gen");
        if (top == null || top.length == 0) return;  // (an APK without it: android/deps/build_gen_deps.sh not run)
        String stamp;
        try (InputStream in = getAssets().open("gen.id")) {
            stamp = "sha256:" + new String(readAll(in), java.nio.charset.StandardCharsets.US_ASCII).trim();
        } catch (IOException missingFingerprint) {
            // Compatibility with APKs built before gen.id was introduced.
            try {
                stamp = "install:" + getPackageManager().getPackageInfo(getPackageName(), 0).lastUpdateTime;
            } catch (Exception e) {
                throw new IOException("Could not identify the bundled game builder", e);
            }
        }
        File st = new File(dir, ".stamp");
        if (st.exists() && stamp.equals(readSmall(st))) return;
        deleteTree(dir);
        copyAssetTree("gen", dir);
        try (OutputStream o = new FileOutputStream(st)) {
            o.write(stamp.getBytes());
        }
        Log.i(TAG, "unpacked the game code builder to " + dir);
    }

    private void unpackBundledDir(String assetDir, File dst) throws IOException {
        String[] entries = getAssets().list(assetDir);
        if (entries == null || entries.length == 0) return;
        String stamp;
        try {
            android.content.pm.PackageInfo pi = getPackageManager().getPackageInfo(getPackageName(), 0);
            stamp = pi.getLongVersionCode() + ":" + pi.lastUpdateTime;
        } catch (Exception e) {
            stamp = "v1";
        }
        File st = new File(dst, ".stamp");
        if (st.exists() && stamp.equals(readSmall(st))) return;
        deleteTree(dst);
        copyAssetTree(assetDir, dst);
        try (OutputStream o = new FileOutputStream(st)) {
            o.write(stamp.getBytes());
        }
        Log.i(TAG, "unpacked bundled " + assetDir + " to " + dst);
    }

    private void copyAssetTree(String from, File to) throws IOException {
        AssetManager am = getAssets();
        String[] names = am.list(from);
        if (names == null || names.length == 0) {  // a file (or an empty folder)
            try (InputStream in = am.open(from)) {
                to.getParentFile().mkdirs();
                copy(in, to);
            } catch (IOException e) {
                to.mkdirs();
            }
            return;
        }
        to.mkdirs();
        for (String n : names) copyAssetTree(from + "/" + n, new File(to, n));
    }

    // ---- the game code build's foreground service (BuildService; runtime/ui/launcher.mm build_game_code)
    public static void buildServiceStart() {
        if (android.os.Build.VERSION.SDK_INT >= 33 &&
            self.checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != android.content.pm.PackageManager.PERMISSION_GRANTED)
            self.runOnUiThread(() -> self.requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, 0x4c4b));
        BuildService.start(self);
    }

    public static void buildServiceStop() { BuildService.stop(self); }

    // ---- the game running (runtime/platform/android.c plat_game_running, from main(): true after Play, false back on
    // the start screen): the keep-alive foreground service (GameKeepAlive) follows. Any thread.
    private static volatile boolean gameOn;

    public static void gameRunning(boolean on) {
        gameOn = on;
        BOTWRecompAndroidActivity a = self;
        if (a == null) return;
        if (on) GameKeepAlive.ensure(a);
        else GameKeepAlive.stop(a);
    }

    public static void buildServiceProgress(int percent) { BuildService.progress(self, percent); }

    // ---- pickers (called from the start screen, on SDL's thread)
    private static volatile boolean importInPlace;  // (the next game folder picked: its romfs/ used where it is)

    public static void pickGameFolder() {
        importInPlace = false;
        self.runOnUiThread(() -> {
            try {
                self.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_GAME);
            } catch (Exception e) {
                Log.e(TAG, "folder picker: " + e);
                nativeImportDone(1);
            }
        });
    }

    public static void pickGameUpdateFolder() {
        importInPlace = false;
        self.runOnUiThread(() -> {
            try {
                self.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_GAME_UPDATE);
            } catch (Exception e) {
                Log.e(TAG, "update folder picker: " + e);
                nativeImportDone(1);
            }
        });
    }

    public static void requestAllFilesAccess() {
        if (android.os.Build.VERSION.SDK_INT >= 30 && !android.os.Environment.isExternalStorageManager()) {
            self.runOnUiThread(() -> {
                try {
                    self.startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                            Uri.parse("package:" + self.getPackageName())));
                } catch (Exception e) {
                    self.startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                }
            });
        }
    }

    // Game files used in place (Game Files > Game files: Use them in place): the native side reads the picked romfs/ by
    // its path (runtime/services/fs.c, romfs.link), which Android allows only with the access to all files. Without it,
    // the system's page for it opens and the setup waits for the folder to be chosen again.
    public static void pickGameFolderInPlace() {
        if (android.os.Build.VERSION.SDK_INT >= 30 && !android.os.Environment.isExternalStorageManager()) {
            requestAllFilesAccess();
            nativeImportDetail("Allow BOTWRecompAndroid to access all files (the page Android just opened), then choose the folder again");
            nativeImportDone(5);
            return;
        }
        pickGameFolder();
        importInPlace = true;
    }

    public static void pickGameUpdateFolderInPlace() {
        if (android.os.Build.VERSION.SDK_INT >= 30 && !android.os.Environment.isExternalStorageManager()) {
            requestAllFilesAccess();
            nativeImportDetail("Allow BOTWRecompAndroid to access all files (the page Android just opened), then choose the folder again");
            nativeImportDone(5);
            return;
        }
        pickGameUpdateFolder();
        importInPlace = true;
    }

    // A folder the file picker gave (its document id: "primary:Download/BOTW", "1A2B-3C4D:Games/BOTW", "raw:/storage/...")
    // as a path the native side can open, or null (a cloud provider, or no such folder)
    private static String documentPath(String id) {
        if (id == null) return null;
        String path;
        if (id.startsWith("raw:")) path = id.substring(4);
        else {
            int c = id.indexOf(':');
            if (c < 0) return null;
            String vol = id.substring(0, c), rel = id.substring(c + 1);
            File base = "primary".equalsIgnoreCase(vol) ? android.os.Environment.getExternalStorageDirectory() : new File("/storage/" + vol);
            path = rel.isEmpty() ? base.getPath() : new File(base, rel).getPath();
        }
        return new File(path).isDirectory() ? path : null;
    }

    public static void pickDriver() {
        self.runOnUiThread(() -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            try {
                self.startActivityForResult(i, REQ_DRIVER);
            } catch (Exception e) {
                Log.e(TAG, "file picker: " + e);
            }
        });
    }

    // Back to the system's Vulkan driver: the chosen package and its unpacked copy go (from the next start on)
    public static void useSystemDriver() {
        new Thread(() -> {
            self.dropCustomDriver();
            nativeDriverPicked("-");
        }, "driver").start();
    }

    private void dropCustomDriver() {
        deleteTree(new File(getExternalFilesDir(null), "drivers"));
        deleteTree(new File(getFilesDir(), "drivers"));
    }

    // The app icon's long-press shortcut (res/xml/shortcuts.xml): the system driver, settings out of reach or not - a
    // custom driver that draws garbage (Turnip_v26.3.0-R6 on an Adreno 830: stripes, the menus unreadable) or crashes.
    // Before the driver loads when it starts the app; a running one (a single instance) drops it and starts again.
    static final String SYSTEM_DRIVER = "com.botwrecompandroid.action.SYSTEM_DRIVER";
    // (android/run_ver.sh: the game version a test launch ran, and its own start without the launcher)
    static final List<String> KEEP_FROM_RECENTS = Arrays.asList("LARECOMP_DATA_ROOT", "LARECOMP_GAME_LIB",
            "LARECOMP_SAVE_SEED", "LARECOMP_NO_LAUNCHER");

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (intent != null && WatchMapServer.ACTION.equals(intent.getAction()) && watchMap != null)
            watchMap.showSettings();
        if (intent != null && SYSTEM_DRIVER.equals(intent.getAction())) {
            Log.i(TAG, "shortcut: back to the system driver");
            dropCustomDriver();
            restartApp();
        }
    }

    // a new process: the driver is loaded once, at start
    public static void restartApp() {
        self.runOnUiThread(() -> {
            Intent i = self.getPackageManager().getLaunchIntentForPackage(self.getPackageName());
            if (i != null) {
                i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
                self.startActivity(i);
            }
            System.exit(0);
        });
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        if (req == REQ_GAME) {
            Uri tree = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (tree == null) nativeImportDone(1);
            else new Thread(() -> importGame(tree), "import").start();
            return;
        }
        if (req == REQ_GAME_UPDATE) {
            Uri tree = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (tree == null) nativeImportDone(1);
            else new Thread(() -> importGameUpdate(tree), "import-update").start();
            return;
        }
        if (req == REQ_MOD) {
            Uri tree = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (tree == null) nativeModImportDone("2|");
            else new Thread(() -> importMod(tree), "mod-import").start();
            return;
        }
        if (req == REQ_GFX_MOD) {
            Uri f = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (f == null) nativeGfxModImported(1, "");
            else new Thread(() -> importGraphicsMod(f), "gfx-mod").start();
            return;
        }
        if (req == REQ_BNP) {
            Uri f = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (f == null) nativeModImportDone("2|");
            else new Thread(() -> importBnpFile(f), "bnp-import").start();
            return;
        }
        if (req == REQ_DRIVER) {
            Uri f = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (f != null) new Thread(() -> importDriver(f), "driver").start();
            return;
        }
        if (req == REQ_DRIVER_RECOVER) {
            Uri f = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (f == null) showDriverError(null);
            else new Thread(() -> {
                if (!installDriver(this, f).isEmpty()) restartApp();
                else runOnUiThread(() -> showDriverError(getString(R.string.driver_not_a_package)));
            }, "driver").start();
            return;
        }
        if (req == REQ_DLC) {
            Uri tree = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (tree == null) nativeDlcDone(DLC_CANCELLED, "");
            else new Thread(() -> importDlc(tree), "dlc").start();
            return;
        }
        if (req == REQ_SAVE_IN || req == REQ_SAVE_OUT || req == REQ_SAVE_IN_TREE) {
            Uri u = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (u == null) nativeSaveDone(SAVE_CANCELLED, "");
            else new Thread(() -> {
                if (req == REQ_SAVE_IN) importSaveZip(u);
                else if (req == REQ_SAVE_IN_TREE) importSave(u);
                else exportSaveZip(u);
            }, "saves").start();
            return;
        }
        if (req == REQ_LSFG) {
            Uri f = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (f == null) nativeLsfgImported(1, "");
            else new Thread(() -> importLsfgDll(f), "lsfg-dll").start();
            return;
        }
        if (req == REQ_HOTFIX_SO) {
            Uri f = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (f == null) nativeHotfixImported(1, "");
            else new Thread(() -> importHotfixSo(f), "hotfix-so-import").start();
            return;
        }
        if (req == REQ_LOG) {
            Uri tree = result == Activity.RESULT_OK && data != null ? data.getData() : null;
            if (tree != null) {
                try {
                    getContentResolver().takePersistableUriPermission(tree,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
                    getSharedPreferences("botwrecomp", MODE_PRIVATE).edit().putString("logTree", tree.toString()).apply();
                } catch (Exception e) {
                    Log.e(TAG, "log folder permission", e);
                }
            }
            nativeLogFolderPicked(logFolderName());  // ("": cancelled, or no write access)
            return;
        }
        super.onActivityResult(req, result, data);
    }

    // ---- the log file (Settings > Prelaunch > Driver compatibility, runtime/platform/android.c; LASRecompAndroid's)
    // goes to a folder the player picks (Android keeps Android/data/ out of reach of file managers): botwrecomp-log.txt,
    // the run before's kept as botwrecomp-log-previous.txt, both openable on the phone and sendable with a bug report
    private static final String LOG_NAME = "botwrecomp-log.txt", LOG_PREVIOUS = "botwrecomp-log-previous.txt";

    public static void pickLogFolder() {
        self.runOnUiThread(() -> {
            try {
                self.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_LOG);
            } catch (Exception e) {
                Log.e(TAG, "log folder picker", e);
                nativeLogFolderPicked("");
            }
        });
    }

    private static Uri logTree() {  // the picked folder while the app may still write there (and it's still there)
        String s = self.getSharedPreferences("botwrecomp", MODE_PRIVATE).getString("logTree", null);
        if (s == null) return null;
        Uri tree = Uri.parse(s);
        boolean allowed = false;
        for (android.content.UriPermission p : self.getContentResolver().getPersistedUriPermissions())
            allowed |= p.getUri().equals(tree) && p.isWritePermission();
        if (!allowed) return null;
        Uri dir = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
        try (Cursor c = self.getContentResolver().query(dir, new String[] {DocumentsContract.Document.COLUMN_DOCUMENT_ID},
                                                        null, null, null)) {
            return c != null && c.moveToFirst() ? tree : null;
        } catch (Exception e) {  // (the folder was deleted)
            return null;
        }
    }

    // The folder's name for the settings page ("Download/BOTWRecomp"); "" with none
    public static String appVersion() {  // versionName ("0.2.0-beta"), for the start screen's corner
        try {
            return self.getPackageManager().getPackageInfo(self.getPackageName(), 0).versionName;
        } catch (Exception e) {
            return "";
        }
    }

    // The start screen's banner (runtime/ui/launcher.mm banner_thread, on its own thread, never the UI's): url (https,
    // or a file:// one for tests) saved to dst, at most maxBytes. false on any failure (offline, 404, too big): dst is
    // then left as it was.
    public static boolean download(String url, String dst, int maxBytes) {
        File part = new File(dst + ".part");
        try {
            java.net.URLConnection c = new java.net.URL(url).openConnection();
            c.setConnectTimeout(8000);
            c.setReadTimeout(8000);
            c.setUseCaches(false);
            c.setRequestProperty("User-Agent", "BOTWRecompAndroid/" + appVersion());
            if (c instanceof java.net.HttpURLConnection && ((java.net.HttpURLConnection) c).getResponseCode() != 200) {
                ((java.net.HttpURLConnection) c).disconnect();
                return false;
            }
            try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(part)) {
                byte[] buf = new byte[65536];
                long total = 0;
                for (int n; (n = in.read(buf)) > 0;) {
                    if ((total += n) > maxBytes) throw new IOException("over " + maxBytes + " bytes");
                    out.write(buf, 0, n);
                }
            }
            if (!part.renameTo(new File(dst))) throw new IOException("rename");
            return true;
        } catch (Exception e) {
            Log.i(TAG, "banner: " + url + ": " + e);
            part.delete();
            return false;
        }
    }

    // A file the SDL dialog picked, as the content:// URI it hands back (the start screen's Import fonts,
    // runtime/ui/launcher.mm import_fonts): its name - the URI ends in a document id - and a copy of it at dst, an
    // absolute path (fopen can't open the URI; issue #122). "" / false when it can't be read.
    public static String documentName(String uri) {
        try (Cursor c = self.getContentResolver().query(Uri.parse(uri), new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getString(0);
        } catch (Exception ignored) {
        }
        return "";
    }

    public static boolean copyDocument(String uri, String dst) {
        try (InputStream in = self.getContentResolver().openInputStream(Uri.parse(uri))) {
            if (in == null) return false;
            copy(in, new File(dst));
            return true;
        } catch (Exception e) {
            Log.e(TAG, "copy " + uri + " to " + dst, e);
            return false;
        }
    }

    public static String logFolderName() {
        Uri tree = logTree();
        if (tree == null) return "";
        String id = DocumentsContract.getTreeDocumentId(tree);  // e.g. "primary:Download/BOTWRecomp"
        int colon = id.indexOf(':');
        String path = colon >= 0 ? id.substring(colon + 1) : id;
        return path.isEmpty() ? "/" : path;
    }

    // A file descriptor to write the log to (native code owns it), -1 without a usable folder. first: the run's first
    // open - the last run's log becomes the previous one and a new file starts; otherwise this run's is appended to.
    public static int openLog(boolean first) {
        Uri tree = logTree();
        if (tree == null) return -1;
        try {
            ContentResolver cr = self.getContentResolver();
            String treeId = DocumentsContract.getTreeDocumentId(tree);
            List<Doc> kids = self.children(tree, treeId);
            Doc cur = named(kids, LOG_NAME), prev = named(kids, LOG_PREVIOUS);
            if (first && cur != null) {
                if (prev != null) DocumentsContract.deleteDocument(cr, DocumentsContract.buildDocumentUriUsingTree(tree, prev.id));
                DocumentsContract.renameDocument(cr, DocumentsContract.buildDocumentUriUsingTree(tree, cur.id), LOG_PREVIOUS);
                cur = null;
            }
            Uri file = cur != null ? DocumentsContract.buildDocumentUriUsingTree(tree, cur.id)
                : DocumentsContract.createDocument(cr, DocumentsContract.buildDocumentUriUsingTree(tree, treeId), "text/plain", LOG_NAME);
            if (file == null) return -1;
            android.os.ParcelFileDescriptor pfd = cr.openFileDescriptor(file, first ? "wt" : "wa");
            return pfd == null ? -1 : pfd.detachFd();
        } catch (Exception e) {
            Log.w(TAG, "log file in the picked folder", e);
            return -1;
        }
    }

    // ---- saves (the start screen's Settings > Saves): this version's save_0 lives in Android/data/, out of file managers'
    // reach (issue #49: edited there for cheats, the changes didn't stick), and players bring saves from emulators
    // (issue #40, the same layout: slots 0/ to 5/ with game_data.sav, option.sav). Export writes it as one .zip where
    // the player saves it; import makes the save in a .zip - or, from a folder, an emulator's - this version's, the one
    // before kept beside it.
    private static final int SAVE_IMPORTED = 0, SAVE_EXPORTED = 1, SAVE_CANCELLED = 2, SAVE_NONE = 3, SAVE_FAILED = 4,
                              SAVE_RESTORED = 5, SAVE_SAME = 6, SAVE_NO_COPY = 7;

    public static void pickSaveImport() {
        pick(REQ_SAVE_IN, () -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");  // (zip types vary by provider: application/zip, application/x-zip-compressed...)
            return i;
        });
    }

    // ---- frame generation's Lossless.dll (Video > Frame generation > Import Lossless.dll): a copy in the app's own
    // files, which the runtime reads without All files access (vulkan/lsfg/lsfg_present.c vk_fg_dll_path, #437 #385)
    public static void pickLsfgDll() {
        self.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                self.startActivityForResult(i, REQ_LSFG);
            } catch (Exception e) {
                Log.e(TAG, "Lossless.dll picker", e);
                nativeLsfgImported(2, e.toString());
            }
        });
    }

    private void importLsfgDll(Uri u) {
        File dir = getExternalFilesDir(null), tmp = new File(dir, "Lossless.dll.tmp"), dst = new File(dir, "Lossless.dll");
        try (InputStream in = getContentResolver().openInputStream(u)) {
            if (in == null) throw new IOException("can't open the file");
            copy(in, tmp);
            byte[] head = new byte[2];
            try (InputStream h = new java.io.FileInputStream(tmp)) {
                if (h.read(head) != 2 || head[0] != 'M' || head[1] != 'Z') throw new IOException("not a Windows DLL - pick Lossless.dll");
            }
            if (dst.exists() && !dst.delete()) throw new IOException("can't replace the copy before");
            if (!tmp.renameTo(dst)) throw new IOException("can't put the copy in place");
            Log.i(TAG, "Lossless.dll imported into " + dst + " (" + dst.length() + " bytes)");
            nativeLsfgImported(0, dst.getAbsolutePath());
        } catch (Exception e) {
            tmp.delete();
            Log.w(TAG, "Lossless.dll import", e);
            nativeLsfgImported(2, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }

    public static void pickSaveImportFolder() { pick(REQ_SAVE_IN_TREE, () -> new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)); }

    public static void pickSaveExport() {
        pick(REQ_SAVE_OUT, () -> {
            Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("application/zip");
            i.putExtra(Intent.EXTRA_TITLE, saveZipName());
            return i;
        });
    }

    private static void pick(int req, java.util.function.Supplier<Intent> intent) {
        self.runOnUiThread(() -> {
            try {
                self.startActivityForResult(intent.get(), req);
            } catch (Exception e) {
                Log.e(TAG, "save picker", e);
                nativeSaveDone(SAVE_FAILED, e.toString());
            }
        });
    }

    // "BOTW 1.8.2 save 2026-10-27 09.40.zip": the game version from the save's folder (v182/save/save_0; 1.0.0's has none)
    private static String saveZipName() {
        String dir = nativeSaveDir(), ver = "1.0.0";
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("/v(\\d)(\\d)(\\d)/save/").matcher(dir);
        if (m.find()) ver = m.group(1) + "." + m.group(2) + "." + m.group(3);
        return "BOTW " + ver + " save " +
                new java.text.SimpleDateFormat("yyyy-MM-dd HH.mm", java.util.Locale.ROOT).format(new java.util.Date()) + ".zip";
    }

    // The saves this version had before an import (issue #600): save_0.before-import-<date>-<time> beside save_0 - a
    // rename, so a copy that can't be made can't leave the saves half-replaced - the last 3 kept, newest first
    private static final int SAVE_BACKUPS = 3;

    private static File[] saveBackups(File dst) {
        File[] l = dst.getParentFile().listFiles((d, n) -> n.startsWith(dst.getName() + ".before-import"));
        if (l == null) return new File[0];
        java.util.ArrayList<File> dirs = new java.util.ArrayList<>();
        for (File f : l) if (f.isDirectory()) dirs.add(f);
        java.util.Collections.sort(dirs, (a, b) -> a.lastModified() != b.lastModified()
                ? Long.compare(b.lastModified(), a.lastModified()) : b.getName().compareTo(a.getName()));
        return dirs.toArray(new File[0]);
    }

    private static boolean sameTree(File a, File b) throws IOException {
        if (a.isDirectory() != b.isDirectory()) return false;
        if (!a.isDirectory()) {
            if (a.length() != b.length()) return false;
            try (InputStream x = new FileInputStream(a); InputStream y = new FileInputStream(b)) {
                byte[] p = new byte[1 << 16], q = new byte[1 << 16];
                for (int r; (r = x.read(p)) > 0; ) {
                    int got = 0;
                    while (got < r) {
                        int m = y.read(q, got, r - got);
                        if (m <= 0) return false;
                        got += m;
                    }
                    if (!Arrays.equals(Arrays.copyOf(p, r), Arrays.copyOf(q, r))) return false;
                }
            }
            return true;
        }
        String[] na = a.list(), nb = b.list();
        if (na == null || nb == null || na.length != nb.length) return false;
        Arrays.sort(na);
        Arrays.sort(nb);
        if (!Arrays.equals(na, nb)) return false;
        for (String n : na) if (!sameTree(new File(a, n), new File(b, n))) return false;
        return true;
    }

    // The new save (tmp, complete) in place of this version's. The ones there now (if any) are kept first as a copy
    // (not again when they are what the newest copy holds already: the same zip imported twice would push the older
    // copies out), and if that can't be done nothing is replaced. Then only the last 3 copies stay.
    private void installSave(File tmp, int result) throws IOException {
        String path = nativeSaveDir();
        if (path.isEmpty()) throw new IOException("no game version is set up");
        File dst = new File(path), parent = dst.getParentFile();
        String[] now = dst.list();
        boolean had = now != null && now.length > 0;  // (no saves yet - or no folder: nothing to keep)
        File[] old = saveBackups(dst);
        File keep = null;
        String kept = "";
        boolean same = false;
        if (had) {
            if (old.length > 0 && sameTree(dst, old[0])) {
                same = true;
                kept = old[0].getName();
                deleteTree(dst);
                if (dst.exists()) throw new IOException("can't remove the current save");
            } else {
                String stamp = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", java.util.Locale.ROOT).format(new java.util.Date());
                keep = new File(parent, dst.getName() + ".before-import-" + stamp);
                for (int n = 2; keep.exists() && n < 100; n++) keep = new File(parent, dst.getName() + ".before-import-" + stamp + "-" + n);
                if (!dst.renameTo(keep)) throw new IOException("can't keep a copy of the current saves, so nothing was replaced");
                keep.setLastModified(System.currentTimeMillis());
                kept = keep.getName();
            }
        } else if (dst.exists()) {
            deleteTree(dst);
        }
        if (!tmp.renameTo(dst)) {
            if (keep != null) keep.renameTo(dst);
            throw new IOException("can't put the new saves in place");
        }
        int left = SAVE_BACKUPS - (kept.isEmpty() ? 0 : 1);
        for (File f : saveBackups(dst)) {
            if (f.getName().equals(kept)) continue;
            if (left-- > 0) continue;
            deleteTree(f);
        }
        Log.i(TAG, "saves put in " + dst + (kept.isEmpty() ? "" : ", the ones before " + (same ? "are the copy " : "kept as ") + kept));
        nativeSaveDone(same && result == SAVE_IMPORTED ? SAVE_SAME : result, kept);
    }

    private void installSave(File tmp) throws IOException { installSave(tmp, SAVE_IMPORTED); }

    // Settings > Saves > Restore previous saves: the newest copy is put back, the saves now kept as a copy in turn (so
    // pressing it again undoes it)
    public static void restoreSaveBackup() {
        new Thread(() -> {
            File tmp = null, copy = null;
            try {
                String path = nativeSaveDir();
                if (path.isEmpty()) throw new IOException("no game version is set up");
                File[] b = saveBackups(new File(path));
                if (b.length == 0) {
                    nativeSaveDone(SAVE_NO_COPY, "");
                    return;
                }
                copy = b[0];
                tmp = self.importTmp();
                if (!copy.renameTo(tmp)) throw new IOException("can't take the copy out");
                self.installSave(tmp, SAVE_RESTORED);
            } catch (Exception e) {
                Log.e(TAG, "save restore", e);
                if (tmp != null && tmp.exists() && copy != null && !copy.exists()) tmp.renameTo(copy);  // (the copy stays a copy)
                nativeSaveDone(SAVE_FAILED, e.getMessage() != null ? e.getMessage() : e.toString());
            }
        }, "saves").start();
    }

    private File importTmp() {
        File dst = new File(nativeSaveDir());
        File tmp = new File(dst.getParentFile(), dst.getName() + ".importing");
        deleteTree(tmp);
        return tmp;
    }

    // A .zip's save: the folder (in it) holding a slot folder 0/ to 7/ with game_data.sav - at the zip's top (one
    // exported here) or below it (a zipped emulator folder). Read twice: the entries' names, then that folder's files.
    private void importSaveZip(Uri u) {
        try {
            String prefix = null;
            java.util.regex.Pattern slot = java.util.regex.Pattern.compile("(?:^|.*/)[0-7]/game_data\\.sav$");
            try (java.util.zip.ZipInputStream z = new java.util.zip.ZipInputStream(getContentResolver().openInputStream(u))) {
                for (java.util.zip.ZipEntry e; (e = z.getNextEntry()) != null; ) {
                    String n = e.getName().replace('\\', '/');
                    if (!slot.matcher(n).matches()) continue;
                    String p = n.substring(0, n.length() - "0/game_data.sav".length());
                    if (prefix == null || p.length() < prefix.length()) prefix = p;
                }
            }
            if (prefix == null) {
                nativeSaveDone(SAVE_NONE, "");
                return;
            }
            File tmp = importTmp();
            String root = tmp.getCanonicalPath() + File.separator;
            int files = 0;
            try (java.util.zip.ZipInputStream z = new java.util.zip.ZipInputStream(getContentResolver().openInputStream(u))) {
                for (java.util.zip.ZipEntry e; (e = z.getNextEntry()) != null; ) {
                    String n = e.getName().replace('\\', '/');
                    if (!n.startsWith(prefix) || n.length() == prefix.length()) continue;
                    File f = new File(tmp, n.substring(prefix.length()));
                    if (!f.getCanonicalPath().startsWith(root)) throw new IOException("a bad path in the zip: " + n);
                    if (e.isDirectory()) {
                        f.mkdirs();
                        continue;
                    }
                    f.getParentFile().mkdirs();
                    try (OutputStream o = new FileOutputStream(f)) {
                        byte[] buf = new byte[1 << 16];
                        for (int r; (r = z.read(buf)) > 0; ) o.write(buf, 0, r);
                    }
                    files++;
                }
            }
            Log.i(TAG, "save zip: " + files + " files from \"" + prefix + "\"");
            installSave(tmp);
        } catch (Exception e) {
            Log.e(TAG, "save import (zip)", e);
            nativeSaveDone(SAVE_FAILED, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }

    private void zipTree(java.util.zip.ZipOutputStream z, File dir, String prefix) throws IOException {
        File[] kids = dir.listFiles();
        if (kids == null) return;
        java.util.Arrays.sort(kids);
        for (File k : kids) {
            String n = prefix + k.getName();
            // (a file another app put in the save - a file manager with root, a save editor: #77 - keeps its owner,
            // and this app can't open it)
            if (!k.canRead())
                throw new IOException(n + " can't be read: another app put it there, and it keeps that app's owner. " +
                        "Bring a save in with Import saves instead (the folder there now is kept beside it).");
            if (k.isDirectory()) {
                z.putNextEntry(new java.util.zip.ZipEntry(n + "/"));
                z.closeEntry();
                zipTree(z, k, n + "/");
                continue;
            }
            z.putNextEntry(new java.util.zip.ZipEntry(n));
            try (InputStream in = new FileInputStream(k)) {
                byte[] buf = new byte[1 << 16];
                for (int r; (r = in.read(buf)) > 0; ) z.write(buf, 0, r);
            }
            z.closeEntry();
        }
    }

    private void exportSaveZip(Uri u) {
        try {
            File src = new File(nativeSaveDir());
            if (!src.isDirectory()) {
                nativeSaveDone(SAVE_NONE, "");
                return;
            }
            try (OutputStream o = getContentResolver().openOutputStream(u, "wt")) {
                if (o == null) throw new IOException("can't write there");
                java.util.zip.ZipOutputStream z = new java.util.zip.ZipOutputStream(o);
                zipTree(z, src, "");  // (the slots at the zip's top, as the save folder holds them)
                z.finish();
            }
            String name = u.getLastPathSegment();
            try (Cursor c = getContentResolver().query(u, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
                if (c != null && c.moveToFirst()) name = c.getString(0);
            } catch (Exception ignored) {
            }
            Log.i(TAG, "save exported from " + src + " as " + name);
            nativeSaveDone(SAVE_EXPORTED, name);
        } catch (Exception e) {
            Log.e(TAG, "save export", e);
            nativeSaveDone(SAVE_FAILED, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }

    private Doc treeRoot(Uri tree) {
        Doc root = new Doc();
        root.id = DocumentsContract.getTreeDocumentId(tree);
        root.dir = true;
        return root;
    }

    // The folder holding a save: a slot folder (0/ to 7/) with game_data.sav in it - the picked folder or a few levels
    // below it (an emulator's save path, a save_0/ inside, an exported folder's parent)
    private Doc findSave(Uri tree, Doc dir, int depth) {
        List<Doc> kids = children(tree, dir.id);
        for (Doc k : kids)
            if (k.dir && k.name != null && k.name.matches("[0-7]") && named(children(tree, k.id), "game_data.sav") != null)
                return dir;
        if (depth >= 4) return null;
        for (Doc k : kids) {
            if (!k.dir) continue;
            Doc s = findSave(tree, k, depth + 1);
            if (s != null) return s;
        }
        return null;
    }

    private void copySaveTree(Uri tree, Doc dir, File to) throws IOException {
        if (!to.mkdirs() && !to.isDirectory()) throw new IOException("can't make " + to);
        ContentResolver cr = getContentResolver();
        for (Doc k : children(tree, dir.id)) {
            File dst = new File(to, k.name);
            if (k.dir) {
                copySaveTree(tree, k, dst);
                continue;
            }
            try (InputStream in = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, k.id));
                 OutputStream o = new FileOutputStream(dst)) {
                byte[] buf = new byte[1 << 16];
                for (int r; (r = in.read(buf)) > 0; ) o.write(buf, 0, r);
            }
        }
    }

    private void importSave(Uri tree) {
        try {
            Doc s = findSave(tree, treeRoot(tree), 0);
            if (s == null) {
                nativeSaveDone(SAVE_NONE, "");
                return;
            }
            File tmp = importTmp();
            copySaveTree(tree, s, tmp);  // (all of it first: a copy cut short leaves the save as it was)
            installSave(tmp);
        } catch (Exception e) {
            Log.e(TAG, "save import", e);
            nativeSaveDone(SAVE_FAILED, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }

    // ---- the DLC (the start screen's Settings > DLC; runtime/services/fs.c open_aoc_storage): the Expansion Pass's data
    // is the RomFS of its larger pack (01007EF00011F001: the Master Trials' and the Champions' Ballad's content, 7,094
    // files); the other (01007EF00011F002) holds System/AocVersion.txt alone, the Ballad's unlock. The picked folder's
    // pack - System/AocVersion.txt with Pack/ beside it, the picked folder or a few levels below - becomes dlc/aoc.bin
    // as the game's own romfs.bin is made (nativeBuildDlc), the movies loose beside it.
    private static final int DLC_INSTALLED = 0, DLC_CANCELLED = 2, DLC_NONE = 3, DLC_FAILED = 4, DLC_BALLAD_ONLY = 5;

    public static void pickDlcFolder() {
        self.runOnUiThread(() -> {
            try {
                self.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_DLC);
            } catch (Exception e) {
                Log.e(TAG, "DLC folder picker", e);
                nativeDlcDone(DLC_FAILED, e.toString());
            }
        });
    }

    private boolean dlcBalladOnly;

    // The pack's romfs: a folder with System/AocVersion.txt and Pack/ (the game's own romfs has System/Version.txt)
    private Doc findDlc(Uri tree, Doc dir, int depth) {
        List<Doc> kids = children(tree, dir.id);
        Doc sys = named(kids, "System"), pack = named(kids, "Pack");
        if (sys != null && sys.dir && named(children(tree, sys.id), "AocVersion.txt") != null) {
            if (pack != null && pack.dir) return dir;
            dlcBalladOnly = true;  // (the Ballad's pack: its unlock only)
        }
        if (depth >= 4 || pack != null) return null;  // (a romfs: not into its ~7,000 files)
        for (Doc k : kids) {
            if (!k.dir) continue;
            Doc d = findDlc(tree, k, depth + 1);
            if (d != null) return d;
        }
        return null;
    }

    private void importDlc(Uri tree) {
        try {
            dlcBalladOnly = false;
            Doc d = findDlc(tree, treeRoot(tree), 0);
            if (d == null) {
                nativeDlcDone(dlcBalladOnly ? DLC_BALLAD_ONLY : DLC_NONE, "");
                return;
            }
            romfsTree = tree;
            romfsFiles.clear();
            romfsPaths.clear();
            listFiles(tree, d, "");
            Log.i(TAG, "DLC: " + romfsFiles.size() + " files");
            long[] sizes = new long[romfsFiles.size()];
            for (int i = 0; i < sizes.length; i++) sizes[i] = romfsFiles.get(i).size;
            String failed;
            try {
                failed = nativeBuildDlc(romfsPaths.toArray(new String[0]), sizes);
            } finally {
                closeRomfsClient();
                romfsFiles.clear();
                romfsPaths.clear();
            }
            if (failed != null) nativeDlcDone(DLC_FAILED, failed);
            else nativeDlcDone(DLC_INSTALLED, Integer.toString(sizes.length));
        } catch (Exception e) {
            Log.e(TAG, "DLC import", e);
            nativeDlcDone(DLC_FAILED, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }

    // A document in the picked tree: id, name, folder or not, size
    private static final class Doc {
        String id, name;
        boolean dir;
        long size;
    }

    // A folder's entries, each name once: a Huawei phone's file provider listed every file of the game twice (issue
    // #31: 79,356 files, twice 1.0.0's, a 28.84 GB image of a 14.44 GB folder, and the game then failed to allocate)
    private int listedTwice;  // (entries left out, since importGame began)

    private List<Doc> children(Uri tree, String id) {
        List<Doc> out = new ArrayList<>();
        java.util.HashSet<String> seen = new java.util.HashSet<>();
        Uri u = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        String[] cols = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                         DocumentsContract.Document.COLUMN_MIME_TYPE, DocumentsContract.Document.COLUMN_SIZE};
        try (Cursor c = getContentResolver().query(u, cols, null, null, null)) {
            while (c != null && c.moveToNext()) {
                Doc d = new Doc();
                d.id = c.getString(0);
                d.name = c.getString(1);
                d.dir = DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(2));
                d.size = c.isNull(3) ? -1 : c.getLong(3);  // (-1: the provider doesn't say - listFiles refuses it)
                if (d.name != null && !seen.add(d.name)) { listedTwice++; continue; }
                out.add(d);
            }
        }
        return out;
    }

    private static Doc named(List<Doc> l, String name) {
        for (Doc d : l) if (d.name != null && d.name.equals(name)) return d;
        return null;
    }

    // exefs: the folder with main and main.npdm; romfs: the folder with Pack - in the picked folder or a few
    // levels below it (as runtime/ui/launcher.mm find_game)
    private Doc exefs, romfs;
    // or a romfs.bin made already (on a PC: hactool's --romfs, from the game's own files) - one file to copy or use in
    // place instead of ~41,000 (a phone's file provider choked on them), and the folder that holds it
    private Doc romfsImage, romfsImageDir;
    private boolean packages;
    // A game code built already (botwgame.so with its .id, and .game: the game version it's for - a package made on a
    // PC from the same files), used instead of building it on the phone when it's for this version and this app
    private Doc preLib, preId, preGame;

    private int searched;  // (folders listed by find, since importGame began)

    private void find(Uri tree, Doc dir, int depth) {
        if (depth > 4 || (exefs != null && (romfs != null || romfsImage != null))) return;
        List<Doc> kids = children(tree, dir.id);
        if (++searched % 10 == 0) nativeImportSearched(searched);
        if (preLib == null && named(kids, "botwgame.so") != null && named(kids, "botwgame.so.id") != null &&
            named(kids, "botwgame.so.game") != null) {
            preLib = named(kids, "botwgame.so");
            preId = named(kids, "botwgame.so.id");
            preGame = named(kids, "botwgame.so.game");
        }
        if (exefs == null && named(kids, "main") != null && named(kids, "main.npdm") != null) exefs = dir;
        Doc rc = named(kids, "Pack");
        boolean anyRomfs = rc != null && rc.dir;
        if (romfs == null && anyRomfs) {  // (the game's has System/Version.txt; the DLC's, also with Pack, has
            Doc sys = named(kids, "System");  //  AocVersion.txt there instead - taken for the game's: issue #87)
            if (sys != null && sys.dir && named(children(tree, sys.id), "Version.txt") != null) romfs = dir;
        }
        Doc ri = named(kids, "romfs.bin");
        if (romfsImage == null && ri != null && !ri.dir) {
            romfsImage = ri;
            romfsImageDir = dir;
        }
        // (romfs/'s own folders hold no exefs: through the file provider, listing their ~40000 files took long enough
        // for the setup to look stuck - issue #17)
        if (anyRomfs || dir == exefs) return;
        for (Doc k : kids) {
            String n = k.name == null ? "" : k.name.toLowerCase();
            if (n.endsWith(".nsp") || n.endsWith(".xci") || n.endsWith(".nca") || n.endsWith(".nsz") || n.endsWith(".xcz") ||
                n.endsWith(".zip") || n.equals("prod.keys") || n.endsWith(".keys"))
                packages = true;
            if (k.dir && !"Pack".equals(k.name)) find(tree, k, depth + 1);
        }
    }

    private long treeBytes(Uri tree, Doc dir) {
        long n = 0;
        for (Doc k : children(tree, dir.id)) n += k.dir ? treeBytes(tree, k) : Math.max(k.size, 0);
        return n;
    }

    // romfs/'s files (relative paths): nativeBuildRomfs builds romfs.bin straight from them, no copy of the folder
    // (LASRecompAndroid's)
    private Uri romfsTree;
    private final List<Doc> romfsFiles = new ArrayList<>();
    private final List<String> romfsPaths = new ArrayList<>();

    private void listFiles(Uri tree, Doc dir, String prefix) throws IOException {
        for (Doc k : children(tree, dir.id)) {
            String rel = prefix + k.name;
            if (k.dir) {
                listFiles(tree, k, rel + "/");
                continue;
            }
            if (k.size < 0) throw new IOException("The file provider did not report a size for " + k.name +
                    ". Copy the extracted game files to a local folder and select it again.");
            romfsFiles.add(k);
            romfsPaths.add(rel);
        }
    }

    // (called by nativeBuildRomfs) file i's data as a descriptor the native side reads and closes; -1 when it can't be
    // opened, romfsOpenError saying why. Three tries: a setup stopped once in ~41000 opens with "can't read" (#17).
    // Through one client of the file provider for the whole image (ContentResolver's openFileDescriptor took and dropped
    // the provider for each file, and its descriptors held it until the garbage collector came by); unstable: the
    // provider dying fails an open (a new client, tried again), not this app.
    private String romfsOpenError;
    private android.content.ContentProviderClient romfsClient;

    @SuppressWarnings("unused")
    private int openRomfsFile(int i) {
        Uri u = DocumentsContract.buildDocumentUriUsingTree(romfsTree, romfsFiles.get(i).id);
        for (int attempt = 1; ; attempt++) {
            try {
                if (romfsClient == null) romfsClient = getContentResolver().acquireUnstableContentProviderClient(u);
                if (romfsClient == null) throw new IOException("no file provider for " + u.getAuthority());
                android.os.ParcelFileDescriptor pfd = romfsClient.openFile(u, "r");
                if (pfd == null) throw new IOException("the file provider gave no file");
                return pfd.detachFd();
            } catch (Exception e) {
                String why = e.getClass().getSimpleName() + (e.getMessage() != null ? ": " + e.getMessage() : "");
                Log.w(TAG, "opening " + romfsPaths.get(i) + ", try " + attempt + ": " + why);
                if (e instanceof android.os.RemoteException) closeRomfsClient();  // (the provider died: a new one)
                if (attempt == 3) {
                    romfsOpenError = why;
                    return -1;
                }
                try {
                    Thread.sleep(attempt * 1000L);
                } catch (InterruptedException ie) {
                    return -1;
                }
            }
        }
    }

    private void closeRomfsClient() {
        if (romfsClient != null) romfsClient.close();
        romfsClient = null;
    }

    private long copied, total, reported;

    private void copyTree(Uri tree, Doc dir, File to) throws IOException {
        to.mkdirs();
        ContentResolver cr = getContentResolver();
        for (Doc k : children(tree, dir.id)) {
            File dst = new File(to, k.name);
            if (k.dir) {
                copyTree(tree, k, dst);
                continue;
            }
            try (InputStream in = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, k.id));
                 OutputStream o = new FileOutputStream(dst)) {
                byte[] buf = new byte[1 << 20];
                for (int r; (r = in.read(buf)) > 0; ) {
                    o.write(buf, 0, r);
                    copied += r;
                    if (copied - reported > (16 << 20)) {
                        reported = copied;
                        nativeImportProgress(copied, total);
                    }
                }
            }
        }
    }

    private String readText(Uri tree, Doc d) {
        try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, d.id))) {
            byte[] b = new byte[64];
            int n = in.read(b);
            return n > 0 ? new String(b, 0, n, java.nio.charset.StandardCharsets.UTF_8) : "";
        } catch (Exception e) {
            return "";
        }
    }

    private void importGame(Uri tree) {
        int result;
        nativeImportLooking();
        try {
            exefs = romfs = romfsImage = romfsImageDir = null;
            preLib = preId = preGame = null;
            listedTwice = 0;
            searched = 0;
            packages = false;
            Doc root = new Doc();
            root.id = DocumentsContract.getTreeDocumentId(tree);
            root.dir = true;
            find(tree, root, 0);
            if (exefs == null || (romfs == null && romfsImage == null)) {
                nativeImportDone(packages ? 3 : 2);
                return;
            }
            Doc main = named(children(tree, exefs.id), "main");
            byte[] head = new byte[0x48];
            try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, main.id))) {
                int got = 0;
                for (int r; got < head.length && (r = in.read(head, got, head.length - got)) > 0; ) got += r;
            }
            int version = nativeGameVersion(head);  // (1.0.0, 1.6.0, 1.8.2: each set up in its own folder)
            if (version == 0) {
                nativeImportDone(4);
                return;
            }
            if (romfsImage != null) {  // (a romfs.bin beside exefs/: taken over a romfs/ folder, one file instead of thousands)
                importImage(tree, version);
                return;
            }
            // (listed before nativeImportBegin removes an earlier setup: a folder that can't be used leaves it alone)
            romfsTree = tree;
            romfsFiles.clear();
            romfsPaths.clear();
            listFiles(tree, romfs, "");
            if (listedTwice > 0) Log.w(TAG, "the file provider listed " + listedTwice + " entries twice: once each kept");
            int vt = romfsPaths.indexOf("System/Version.txt");  // (its version against the exefs/'s, and its file count)
            if (!nativeCheckRomfs(version, romfsPaths.toArray(new String[0]), vt >= 0 ? readText(tree, romfsFiles.get(vt)) : "")) {
                romfsFiles.clear();
                romfsPaths.clear();
                nativeImportDone(6);
                return;
            }
            long romfsBytes = 0;
            for (Doc d : romfsFiles) romfsBytes = Math.addExact(romfsBytes, d.size);
            String name = DocumentsContract.getTreeDocumentId(tree);
            File games = new File(nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), version));
            copied = reported = 0;
            total = Math.addExact(romfsBytes, treeBytes(tree, exefs));
            copyTree(tree, exefs, new File(games, "exefs"));
            if (preLib != null && Integer.toString(version).equals(readText(tree, preGame).trim())) {
                // (the native side checks its id against this app's and builds it on the phone when they differ)
                copyDoc(tree, preId, new File(games, "botwgame.so.id"));
                copyDoc(tree, preLib, new File(games, "botwgame.so"));
                Log.i(TAG, "game code from the picked folder: " + preLib.size + " bytes");
            }
            nativeImportProgress(copied, total);
            if (importInPlace) {  // the romfs/ where it is: its path noted, no image built (runtime/services/fs.c)
                String at = documentPath(romfs.id);
                romfsFiles.clear();
                romfsPaths.clear();
                if (at == null || !new File(at, "System/Version.txt").canRead()) {
                    nativeImportDetail("this folder can't be used in place (" + (at == null ? romfs.id : at) +
                            "): choose Copy them, or a folder on the phone's storage");
                    nativeImportDone(5);
                    return;
                }
                try (OutputStream o = new FileOutputStream(new File(games, "romfs.link"))) {
                    o.write((at + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
                Log.i(TAG, "game data used in place: " + at);
                nativeImportDone(0);
                return;
            }
            long[] sizes = new long[romfsFiles.size()];
            for (int i = 0; i < sizes.length; i++) sizes[i] = romfsFiles.get(i).size;
            romfsOpenError = null;
            String failed;
            try {
                failed = nativeBuildRomfs(romfsPaths.toArray(new String[0]), sizes);
            } finally {
                closeRomfsClient();
            }
            romfsFiles.clear();
            romfsPaths.clear();
            if (failed != null) {
                if (romfsOpenError != null) nativeImportDetail(failed + " - " + romfsOpenError);  // (in place of the native side's)
                Log.e(TAG, "game data image: " + failed);
                nativeImportDone(5);
                return;
            }
            result = 0;
        } catch (Exception e) {
            Log.e(TAG, "game files: " + e);
            nativeImportDetail(e.getClass().getSimpleName() + (e.getMessage() != null ? ": " + e.getMessage() : ""));
            result = 5;
        }
        nativeImportDone(result);
    }

    // Apply/layer an extracted BotW v1.9.0 update folder (exefs + romfs) on top of an installed Base (v1.0.0/v1.6.0/v1.8.2)
    // into v190/extracted (merging into romfs.bin, or using dual-layer romfs.link + romfs.update.link when in-place).
    private void importGameUpdate(Uri tree) {
        int result;
        nativeImportLooking();
        try {
            exefs = romfs = romfsImage = romfsImageDir = null;
            preLib = preId = preGame = null;
            listedTwice = 0;
            searched = 0;
            packages = false;
            Doc root = new Doc();
            root.id = DocumentsContract.getTreeDocumentId(tree);
            root.dir = true;
            find(tree, root, 0);
            if (exefs == null || (romfs == null && romfsImage == null)) {
                nativeImportDone(packages ? 3 : 2);
                return;
            }
            Doc main = named(children(tree, exefs.id), "main");
            byte[] head = new byte[0x48];
            try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, main.id))) {
                int got = 0;
                for (int r; got < head.length && (r = in.read(head, got, head.length - got)) > 0; ) got += r;
            }
            int version = nativeGameVersion(head);
            if (version != 190) {
                String vs = version == 100 ? "v1.0.0" : version == 160 ? "v1.6.0" : version == 182 ? "v1.8.2" : "unknown version";
                nativeImportDetail("Selected folder is BotW " + vs + ", not an extracted v1.9.0 update.");
                nativeImportDone(7);
                return;
            }
            if (romfs == null && romfsImage != null) {
                // If user picked a full merged romfs.bin through this button, install it cleanly as full v1.9.0
                importImage(tree, 190);
                return;
            }
            romfsTree = tree;
            romfsFiles.clear();
            romfsPaths.clear();
            listFiles(tree, romfs, "");
            if (listedTwice > 0) Log.w(TAG, "the file provider listed " + listedTwice + " entries twice: once each kept");
            int vt = romfsPaths.indexOf("System/Version.txt");
            String versionTxt = vt >= 0 ? readText(tree, romfsFiles.get(vt)) : "";
            String basePath = nativeFindBaseForV190();
            if (basePath == null || basePath.isEmpty()) {
                // If no Base exists yet, allow if this folder is actually a complete merged v1.9.0 dump
                if (!nativeCheckRomfs(190, romfsPaths.toArray(new String[0]), versionTxt)) {
                    romfsFiles.clear();
                    romfsPaths.clear();
                    nativeImportDetail("No Base game (v1.0.0, v1.6.0, or v1.8.2) found — select your Base game folder first, or select a fully merged v1.9.0 dump.");
                    nativeImportDone(8);
                    return;
                }
                long romfsBytes = 0;
                for (Doc d : romfsFiles) romfsBytes = Math.addExact(romfsBytes, d.size);
                String name = DocumentsContract.getTreeDocumentId(tree);
                File games = new File(nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), 190));
                copied = reported = 0;
                total = Math.addExact(romfsBytes, treeBytes(tree, exefs));
                copyTree(tree, exefs, new File(games, "exefs"));
                nativeImportProgress(copied, total);
                if (importInPlace) {
                    String at = documentPath(romfs.id);
                    romfsFiles.clear();
                    romfsPaths.clear();
                    if (at == null || !new File(at, "System/Version.txt").canRead()) {
                        nativeImportDetail("this folder can't be used in place (" + (at == null ? romfs.id : at) +
                                "): choose Copy them, or a folder on the phone's storage");
                        nativeImportDone(5);
                        return;
                    }
                    try (OutputStream o = new FileOutputStream(new File(games, "romfs.link"))) {
                        o.write((at + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    }
                    nativeImportDone(0);
                    return;
                }
                long[] sizes = new long[romfsFiles.size()];
                for (int i = 0; i < sizes.length; i++) sizes[i] = romfsFiles.get(i).size;
                romfsOpenError = null;
                String failed;
                try {
                    failed = nativeBuildRomfs(romfsPaths.toArray(new String[0]), sizes);
                } finally {
                    closeRomfsClient();
                }
                romfsFiles.clear();
                romfsPaths.clear();
                if (failed != null) {
                    if (romfsOpenError != null) nativeImportDetail(failed + " - " + romfsOpenError);
                    nativeImportDone(5);
                    return;
                }
                nativeImportDone(0);
                return;
            }
            String updAt = importInPlace ? documentPath(romfs.id) : null;
            boolean layeredInPlace = importInPlace && new File(basePath).isDirectory() && updAt != null &&
                                     new File(updAt).isDirectory() && new File(updAt, "Pack").isDirectory();
            if (layeredInPlace) {
                if (!nativeCheckLayeredDirs(190, basePath, updAt)) {
                    romfsFiles.clear();
                    romfsPaths.clear();
                    nativeImportDone(6);
                    return;
                }
                String name = DocumentsContract.getTreeDocumentId(tree);
                File games = new File(nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), 190));
                copied = reported = 0;
                total = treeBytes(tree, exefs);
                copyTree(tree, exefs, new File(games, "exefs"));
                nativeImportProgress(copied, total);
                try (OutputStream o = new FileOutputStream(new File(games, "romfs.link"))) {
                    o.write((basePath + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
                try (OutputStream o = new FileOutputStream(new File(games, "romfs.update.link"))) {
                    o.write((updAt + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
                romfsFiles.clear();
                romfsPaths.clear();
                Log.i(TAG, "game data layered in place: base=" + basePath + " update=" + updAt);
                nativeImportDone(0);
                return;
            }
            if (!nativeCheckMergedRomfs(190, basePath, romfsPaths.toArray(new String[0]), versionTxt)) {
                romfsFiles.clear();
                romfsPaths.clear();
                nativeImportDone(6);
                return;
            }
            long updBytes = 0;
            for (Doc d : romfsFiles) updBytes = Math.addExact(updBytes, d.size);
            String name = DocumentsContract.getTreeDocumentId(tree);
            File games = new File(nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), 190));
            copied = reported = 0;
            total = Math.addExact(updBytes, treeBytes(tree, exefs));
            copyTree(tree, exefs, new File(games, "exefs"));
            nativeImportProgress(copied, total);
            long[] sizes = new long[romfsFiles.size()];
            for (int i = 0; i < sizes.length; i++) sizes[i] = romfsFiles.get(i).size;
            romfsOpenError = null;
            String failed;
            try {
                failed = nativeMergeRomfs(basePath, romfsPaths.toArray(new String[0]), sizes);
            } finally {
                closeRomfsClient();
            }
            romfsFiles.clear();
            romfsPaths.clear();
            if (failed != null) {
                if (romfsOpenError != null) nativeImportDetail(failed + " - " + romfsOpenError);
                Log.e(TAG, "merged v1.9.0 image: " + failed);
                nativeImportDone(5);
                return;
            }
            result = 0;
        } catch (Exception e) {
            Log.e(TAG, "v1.9.0 update files: " + e);
            nativeImportDetail(e.getClass().getSimpleName() + (e.getMessage() != null ? ": " + e.getMessage() : ""));
            result = 5;
        }
        nativeImportDone(result);
    }

    // A document's data as a descriptor the native side reads and closes
    private int docFd(Uri tree, Doc d) throws IOException {
        android.os.ParcelFileDescriptor pfd =
                getContentResolver().openFileDescriptor(DocumentsContract.buildDocumentUriUsingTree(tree, d.id), "r");
        if (pfd == null) throw new IOException("Could not open " + d.name);
        return pfd.detachFd();
    }

    // The game files from exefs/ and a romfs.bin made already (importGame found them): the image checked from its own
    // tables (its version against exefs/'s, its file count), then copied whole - or, used in place, its path noted in
    // romfs.link (runtime/services/fs.c opens it) - and the movies taken out of it (opened by path: hle/movie.c).
    // Called from importGame's try: its exceptions end the setup there. (nativeImportDone here on every other end.)
    private void importImage(Uri tree, int version) throws IOException {
        if (!nativeCheckRomfsImage(version, docFd(tree, romfsImage))) {
            nativeImportDone(6);
            return;
        }
        String at = null;
        if (importInPlace) {  // (checked before nativeImportBegin removes an earlier setup)
            String dir = documentPath(romfsImageDir.id);
            at = dir == null ? null : new File(dir, romfsImage.name).getPath();
            if (at == null || !new File(at).canRead()) {
                nativeImportDetail("this romfs.bin can't be used in place (" + (at == null ? romfsImage.id : at) +
                        "): choose Copy them, or a folder on the phone's storage");
                nativeImportDone(5);
                return;
            }
        }
        String name = DocumentsContract.getTreeDocumentId(tree);
        File games = new File(nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), version));
        copied = reported = 0;
        total = Math.addExact(at == null ? Math.max(romfsImage.size, 0) : 0, treeBytes(tree, exefs));
        copyTree(tree, exefs, new File(games, "exefs"));
        if (preLib != null && Integer.toString(version).equals(readText(tree, preGame).trim())) {
            copyDoc(tree, preId, new File(games, "botwgame.so.id"));
            copyDoc(tree, preLib, new File(games, "botwgame.so"));
            Log.i(TAG, "game code from the picked folder: " + preLib.size + " bytes");
        }
        nativeImportProgress(copied, total);
        int movies;
        if (at != null) {
            try (OutputStream o = new FileOutputStream(new File(games, "romfs.link"))) {
                o.write((at + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
            Log.i(TAG, "game data used in place: " + at);
            movies = docFd(tree, romfsImage);
        } else {
            File img = new File(games, "romfs.bin");
            try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, romfsImage.id));
                 OutputStream o = new FileOutputStream(img)) {
                if (in == null) throw new IOException("Could not open " + romfsImage.name);
                byte[] buf = new byte[1 << 20];
                for (int r; (r = in.read(buf)) > 0; ) {
                    o.write(buf, 0, r);
                    copied += r;
                    if (copied - reported > (16 << 20)) {
                        reported = copied;
                        nativeImportProgress(copied, total);
                    }
                }
            }
            if (romfsImage.size >= 0 && img.length() != romfsImage.size)
                throw new IOException("romfs.bin copied " + img.length() + " of its " + romfsImage.size + " bytes: check free storage");
            Log.i(TAG, "game data copied: " + img.length() + " bytes");
            movies = android.os.ParcelFileDescriptor.open(img, android.os.ParcelFileDescriptor.MODE_READ_ONLY).detachFd();
        }
        nativeImportProgress(total, total);
        String failed = nativeImageLoose(movies);
        if (failed != null) {
            nativeImportDone(5);
            return;
        }
        nativeImportDone(0);
    }

    private void importDriver(Uri f) {
        nativeDriverPicked(installDriver(this, f));
    }

    // A driver package (.zip or .adpkg - a zip too -, or a bare .so) into <external files>/drivers, in place of any
    // there (customDriver loads it at the next start). Its name, or "" (not a driver package, or the copy failed).
    // Also DriverPickActivity's.
    static String installDriver(Context ctx, Uri f) {
        String name = "driver.zip";
        try (Cursor c = ctx.getContentResolver().query(f, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) name = c.getString(0);
        } catch (Exception ignored) {
        }
        if (!DRIVER_FILE.matcher(name).find()) return "";
        try {
            File dir = new File(ctx.getExternalFilesDir(null), "drivers");
            deleteTree(dir);
            dir.mkdirs();
            File dst = new File(dir, name);
            try (InputStream in = ctx.getContentResolver().openInputStream(f)) {
                copy(in, dst);
            }
            if (driverKind(dst) == 0) {  // (named like one, but neither a zip nor a library)
                deleteTree(dir);
                return "";
            }
            return name;
        } catch (Exception e) {
            Log.e(TAG, "driver: " + e);
            return "";
        }
    }

    // ---- a graphics driver error that stops the app (runtime/platform/android.c plat_fatal_notice): the driver is
    // loaded before the start screen, so the Settings rows that choose it can't be reached when it fails. This dialog
    // installs a driver package, or goes back to the system's driver, and starts the app again; else it closes. Blocks
    // the calling (native) thread until the player closes it. LAS Recomp for Android 1c05238, from
    // LASRecomp-Android-Plus (MIT); the app icon's long-press "Choose driver" (DriverPickActivity) does the same.
    private static final Object dlgLock = new Object();
    private static boolean dlgDone;
    private static String dlgText;

    // The fastest refresh the screen offers at its current resolution (vulkan/device.c, Frame rate 40 / 45): SDL knows
    // only the current mode, and HyperOS keeps a game at 60 Hz on a 120 Hz screen until the window asks for more. 0:
    // unknown.
    public static float maxRefreshRate() {
        BOTWRecompAndroidActivity a = self;
        if (a == null) return 0;
        try {
            android.view.Display d = a.getDisplay();
            if (d == null) return 0;
            android.view.Display.Mode cur = d.getMode();
            float best = 0;
            for (android.view.Display.Mode m : d.getSupportedModes())
                if (m.getPhysicalWidth() == cur.getPhysicalWidth() && m.getPhysicalHeight() == cur.getPhysicalHeight())
                    best = Math.max(best, m.getRefreshRate());
            return best;
        } catch (Throwable t) {
            Log.w("BOTWRecompAndroid", "maxRefreshRate: " + t);
            return 0;
        }
    }

    // Controls > Search for controller (ui/launcher.mm): the gamepads and joysticks Android itself lists, one per line as
    // "name<TAB>vendor:product (hex)<TAB>number of axes", so the app can tell "Android doesn't see one" from "Android
    // sees it and SDL doesn't". Also asks SDL's Java side to look at the devices again (a pad that came up after the
    // app started, or whose hot-plug event was missed). null: the device list can't be read.
    public static String findControllers() {
        try {
            try {   // (SDLControllerManager.pollInputDevices is package-private: reflection; it adds what SDL hasn't seen)
                Class<?> c = Class.forName("org.libsdl.app.SDLControllerManager");
                java.lang.reflect.Method m = c.getDeclaredMethod("pollInputDevices");
                m.setAccessible(true);
                m.invoke(null);
            } catch (Throwable t) {
                Log.w("BOTWRecompAndroid", "findControllers: rescan: " + t);
            }
            StringBuilder sb = new StringBuilder();
            for (int id : android.view.InputDevice.getDeviceIds()) {
                android.view.InputDevice d = android.view.InputDevice.getDevice(id);
                if (d == null || d.isVirtual()) continue;
                if (!d.supportsSource(android.view.InputDevice.SOURCE_GAMEPAD)
                        && !d.supportsSource(android.view.InputDevice.SOURCE_JOYSTICK)) continue;
                int axes = 0;
                for (android.view.InputDevice.MotionRange r : d.getMotionRanges())
                    if ((r.getSource() & android.view.InputDevice.SOURCE_CLASS_JOYSTICK) != 0) axes++;
                sb.append(d.getName().replace('\t', ' ').replace('\n', ' ')).append('\t')
                  .append(String.format("%04x:%04x", d.getVendorId(), d.getProductId())).append('\t')
                  .append(axes).append('\n');
            }
            return sb.toString();
        } catch (Throwable t) {
            Log.w("BOTWRecompAndroid", "findControllers: " + t);
            return null;
        }
    }

    // Android's Bluetooth settings, for a controller that has to be paired (Search for controller finds none)
    public static void openBluetoothSettings() {
        BOTWRecompAndroidActivity a = self;
        if (a == null) return;
        a.runOnUiThread(() -> {
            try {
                a.startActivity(new Intent(android.provider.Settings.ACTION_BLUETOOTH_SETTINGS));
            } catch (Exception e) {
                Log.w("BOTWRecompAndroid", "openBluetoothSettings: " + e);
            }
        });
    }

    // The game's vibration on the phone's (or a handheld's) own motor, where the controller has none (hle/input.c
    // input_rumble_apply, Controls > Vibration): a one-shot of ms at amplitude 1-255 the native side renews while the
    // game keeps vibrating, so a stalled game stops it; 0 stops it now.
    // Co-op room discovery (runtime/coop_net.c coop_net_discover): Wi-Fi drops broadcast / multicast datagrams unless
    // the app holds a MulticastLock. Taken while the multiplayer menu listens for rooms, released after.
    private static android.net.wifi.WifiManager.MulticastLock multicastLock;

    public static synchronized void setMulticastLock(boolean on) {
        BOTWRecompAndroidActivity a = self;
        if (a == null) return;
        try {
            if (on) {
                if (multicastLock == null) {
                    android.net.wifi.WifiManager wm = (android.net.wifi.WifiManager)
                        a.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
                    if (wm == null) return;
                    multicastLock = wm.createMulticastLock("botwrecomp-coop");
                    multicastLock.setReferenceCounted(false);
                }
                if (!multicastLock.isHeld()) multicastLock.acquire();
            } else if (multicastLock != null && multicastLock.isHeld()) {
                multicastLock.release();
            }
        } catch (Throwable t) {
            Log.w("BOTWRecompAndroid", "setMulticastLock: " + t);
        }
    }

    // Co-op (runtime/coop_net.c net_thread): Wi-Fi power save adds 100-300 ms spikes to the other players' packets. Held
    // while a room is on; low-latency mode (API 29) works only with the app in front and the screen on.
    private static android.net.wifi.WifiManager.WifiLock wifiLock;

    public static synchronized void setWifiLock(boolean on) {
        BOTWRecompAndroidActivity a = self;
        if (a == null) return;
        try {
            if (on) {
                if (wifiLock == null) {
                    android.net.wifi.WifiManager wm = (android.net.wifi.WifiManager)
                        a.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
                    if (wm == null) return;
                    int mode = android.os.Build.VERSION.SDK_INT >= 29 ? android.net.wifi.WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                                                                      : android.net.wifi.WifiManager.WIFI_MODE_FULL_HIGH_PERF;
                    wifiLock = wm.createWifiLock(mode, "botwrecomp-coop");
                    wifiLock.setReferenceCounted(false);
                }
                if (!wifiLock.isHeld()) wifiLock.acquire();
            } else if (wifiLock != null && wifiLock.isHeld()) {
                wifiLock.release();
            }
        } catch (Throwable t) {
            Log.w("BOTWRecompAndroid", "setWifiLock: " + t);
        }
    }

    public static void vibrateDevice(int amplitude, int ms) {
        BOTWRecompAndroidActivity a = self;
        if (a == null) return;
        try {
            android.os.Vibrator v;
            if (android.os.Build.VERSION.SDK_INT >= 31) {
                android.os.VibratorManager vm = (android.os.VibratorManager) a.getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
                v = vm != null ? vm.getDefaultVibrator() : null;
            } else {
                v = (android.os.Vibrator) a.getSystemService(Context.VIBRATOR_SERVICE);
            }
            if (v == null || !v.hasVibrator()) return;
            if (amplitude <= 0) { v.cancel(); return; }
            int amp = v.hasAmplitudeControl() ? Math.max(1, Math.min(255, amplitude)) : android.os.VibrationEffect.DEFAULT_AMPLITUDE;
            // as a game's (media), not the default touch feedback: with the phone's touch vibration off, HyperOS ignored
            // every one ("ignored_for_settings", usage TOUCH - POCO F7 Ultra, 2026-11-14)
            android.media.AudioAttributes aa = new android.media.AudioAttributes.Builder()
                .setUsage(android.media.AudioAttributes.USAGE_GAME).build();
            v.vibrate(android.os.VibrationEffect.createOneShot(ms, amp), aa);
        } catch (Throwable t) {
            Log.w("BOTWRecompAndroid", "vibrateDevice: " + t);
        }
    }

    public static boolean driverErrorDialog(String text) {
        BOTWRecompAndroidActivity a = self;
        if (a == null) return false;
        synchronized (dlgLock) { dlgDone = false; dlgText = text; }
        a.runOnUiThread(() -> a.showDriverError(null));
        synchronized (dlgLock) {
            while (!dlgDone) {
                try { dlgLock.wait(); } catch (InterruptedException e) { break; }
            }
        }
        return true;
    }

    private void showDriverError(String extra) {
        // (the native message is in English: what to do comes first, in the phone's language - issue #13)
        String msg = getString(R.string.driver_error_intro) + "\n" + dlgText + (extra != null ? "\n\n" + extra : "");
        AlertDialog.Builder b = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.driver_error_title).setMessage(msg).setCancelable(false)
            .setPositiveButton(R.string.driver_install, (d, w) -> {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                try {
                    startActivityForResult(i, REQ_DRIVER_RECOVER);
                } catch (Exception e) {
                    Log.e(TAG, "file picker: " + e);
                    showDriverError(getString(R.string.driver_not_a_package));
                }
            })
            .setNegativeButton(R.string.driver_close, (d, w) -> {
                synchronized (dlgLock) { dlgDone = true; dlgLock.notifyAll(); }
            });
        File[] custom = new File(getExternalFilesDir(null), "drivers").listFiles((dir, n) -> DRIVER_FILE.matcher(n).find());
        if (custom != null && custom.length > 0)
            b.setNeutralButton(R.string.driver_system, (d, w) -> { dropCustomDriver(); restartApp(); });
        b.show();
    }

    // driver packages by name, and by content: 1 a zip (adrenotools' .zip / .adpkg), 2 a library (ELF), 0 neither
    private static final java.util.regex.Pattern DRIVER_FILE =
            java.util.regex.Pattern.compile("\\.(so|zip|adpkg)$", java.util.regex.Pattern.CASE_INSENSITIVE);
    private static int driverKind(File f) throws IOException {
        byte[] m = new byte[4];
        try (InputStream in = new FileInputStream(f)) {
            if (in.read(m) != 4) return 0;
        }
        if (m[0] == 'P' && m[1] == 'K' && m[2] == 3 && m[3] == 4) return 1;
        if (m[0] == 0x7f && m[1] == 'E' && m[2] == 'L' && m[3] == 'F') return 2;
        return 0;
    }

    // (by size and date: the game code is ~100 MB)
    private static void copyIfChanged(File src, File dst) throws IOException {
        if (!src.exists()) return;
        if (dst.exists() && dst.length() == src.length() && dst.lastModified() >= src.lastModified()) return;
        try (InputStream in = new FileInputStream(src)) {
            copy(in, dst);
        }
        Log.i(TAG, "copied " + src + " -> " + dst);
    }

    // How the previous run ended (ApplicationExitInfo), for the log: a setup that vanished with nothing in the log was
    // the system closing the app - for memory or something else (issue #18). "" when unknown.
    // The log's first line: which build wrote it, on what ("0.4.0-beta (versionCode 39), Xiaomi 2510DPC44G, Android 16
    // (API 36)") - the reports' logs couldn't be told apart by version.
    private String appLine() {
        String v = "?";
        try {
            android.content.pm.PackageInfo p = getPackageManager().getPackageInfo(getPackageName(), 0);
            v = p.versionName + " (versionCode " + p.getLongVersionCode() + ")";
        } catch (Exception ignored) {
        }
        return v + ", " + android.os.Build.MANUFACTURER + " " + android.os.Build.MODEL + ", Android "
                + android.os.Build.VERSION.RELEASE + " (API " + android.os.Build.VERSION.SDK_INT + ")";
    }

    private static final String[] EXIT_REASONS = {"unknown", "exit self", "signaled", "low memory", "crash", "native crash",
            "not responding", "initialization failure", "permission change", "excessive resource usage", "user requested",
            "user stopped", "dependency died", "other", "freezer", "package state change", "package updated"};

    private String lastExit() {
        try {
            android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
            List<android.app.ApplicationExitInfo> l = am.getHistoricalProcessExitReasons(getPackageName(), 0, 1);
            if (l.isEmpty()) return "";
            android.app.ApplicationExitInfo e = l.get(0);
            int r = e.getReason();
            return String.format(java.util.Locale.ROOT, "%s (reason %d, status %d) at %tF %<tT, pss %d MB, rss %d MB: %s",
                    r >= 0 && r < EXIT_REASONS.length ? EXIT_REASONS[r] : "?", r, e.getStatus(), e.getTimestamp(),
                    e.getPss() / 1024, e.getRss() / 1024, e.getDescription());
        } catch (Exception e) {
            return "";
        }
    }

    // A device reboot may leave no process crash report. Preserve the previous boot count
    // once per process so activity recreation does not masquerade as a new test session.
    private synchronized String bootState() {
        if (bootState != null) return bootState;
        int current = -1;
        try { current = android.provider.Settings.Global.getInt(getContentResolver(),
                android.provider.Settings.Global.BOOT_COUNT, -1); }
        catch (Exception ignored) { /* Some firmware restricts access to this counter. */ }
        android.content.SharedPreferences p = getSharedPreferences("crash_diagnostics", MODE_PRIVATE);
        int previous = p.getInt("boot_count", -1);
        bootState = "boot count " + current + ", previous session " + previous + ", uptime "
                + android.os.SystemClock.elapsedRealtime() / 1000 + " s; "
                + (current >= 0 && previous >= 0 ? (current > previous ? "system rebooted between sessions"
                   : current == previous ? "same system boot" : "boot counter reset") : "reboot status unknown");
        if (!p.edit().putInt("boot_count", current).commit())
            Log.w(TAG, "could not persist boot counter for crash diagnostics");
        return bootState;
    }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        try {
            android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
            android.app.ActivityManager.MemoryInfo info = new android.app.ActivityManager.MemoryInfo();
            am.getMemoryInfo(info);
            android.os.Debug.MemoryInfo process = new android.os.Debug.MemoryInfo();
            android.os.Debug.getMemoryInfo(process);
            nativeMemoryPressure(level, info.availMem, info.totalMem, info.threshold, info.lowMemory, process.getTotalPss());
        } catch (Exception | UnsatisfiedLinkError e) {
            Log.w(TAG, "memory pressure level " + level + " (details unavailable)");
        }
    }

    private static void setenv(String name, String value) throws ErrnoException {
        Os.setenv(name, value, true);
    }

    private void copyAssets(String from, File to) throws IOException {
        AssetManager am = getAssets();
        String[] names = am.list(from);
        if (names == null) return;
        to.mkdirs();
        for (String n : names) {
            try (InputStream in = am.open(from + "/" + n)) {
                copy(in, new File(to, n));
            }
        }
    }

    // The first driver in <external files>/drivers, in internal storage (copied again only when it changed). A zip's
    // library is the one its meta.json names (adrenotools' libraryName: packages with support libraries beside it, as
    // RADV-Xclipse's), else one named like a Vulkan driver, else its only / last .so.
    private File customDriver() throws IOException {
        File src = new File(getExternalFilesDir(null), "drivers");
        src.mkdirs();
        File[] files = src.listFiles((d, n) -> DRIVER_FILE.matcher(n).find());
        if (files == null || files.length == 0) return null;
        Arrays.sort(files);
        File f = files[0];
        File dir = new File(getFilesDir(), "drivers/" + DRIVER_FILE.matcher(f.getName()).replaceAll(""));
        File stamp = new File(dir, ".source");  // (the package's size:date, then the library chosen in it)
        String id = f.length() + ":" + f.lastModified();
        String[] was = stamp.exists() ? readSmall(stamp).split("\n") : new String[0];
        File lib = was.length == 2 ? new File(dir, was[1]) : null;
        if (lib != null && id.equals(was[0]) && lib.exists()) return lib;
        deleteTree(dir);
        dir.mkdirs();
        int kind = driverKind(f);
        if (kind == 2) {
            try (InputStream in = new FileInputStream(f)) {
                lib = copy(in, new File(dir, f.getName().toLowerCase().endsWith(".so") ? f.getName() : "libvulkan_custom.so"));
            }
        } else if (kind == 1) {
            lib = null;
            File named = null, vulkan = null;
            String libraryName = null;
            try (ZipInputStream z = new ZipInputStream(new FileInputStream(f))) {
                for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                    String n = new File(e.getName()).getName();
                    if (e.isDirectory()) continue;
                    if (n.equals("meta.json")) {
                        try {
                            libraryName = new org.json.JSONObject(new String(readAll(z))).optString("libraryName", null);
                        } catch (org.json.JSONException bad) {
                            Log.w(TAG, "driver meta.json: " + bad);
                        }
                    } else if (n.endsWith(".so")) {
                        lib = copyNoClose(z, new File(dir, n));
                        if (n.contains("vulkan")) vulkan = lib;
                    }
                }
            }
            if (libraryName != null) named = new File(dir, new File(libraryName).getName());
            if (named != null && named.exists()) lib = named;
            else if (vulkan != null) lib = vulkan;
        } else {
            Log.w(TAG, "Vulkan driver: " + f.getName() + " is neither a zip nor a library");
            lib = null;
        }
        if (lib != null) {
            try (OutputStream o = new FileOutputStream(stamp)) {
                o.write((id + "\n" + lib.getName()).getBytes());
            }
        }
        Log.i(TAG, "Vulkan driver: " + f.getName() + " -> " + lib);
        return lib;
    }

    private static String readSmall(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return new String(readAll(in));
        }
    }

    // (InputStream.readAllBytes is Android 13+: on 11 and 12 the app died at launch, issue #3)
    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream o = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        for (int n; (n = in.read(buf)) > 0; ) o.write(buf, 0, n);
        return o.toByteArray();
    }

    private static File copy(InputStream in, File dst) throws IOException {
        return copyNoClose(in, dst);
    }

    private static File copyNoClose(InputStream in, File dst) throws IOException {
        try (OutputStream o = new FileOutputStream(dst)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) o.write(buf, 0, n);
        }
        return dst;
    }

    // ---- game mods (the menu's Mods page, runtime/ui/mods_tab.mm; runtime/mods.c; LASRecompAndroid's): a mod's folder
    // - the one with romfs/ in it, or a few levels above it - copied into <dir>/<its name>/ (dir: the running game
    // version's mods/): romfs/ and the notes (.txt) beside it. Answers nativeModImportDone "1|<name>" imported,
    // "0|<reason>" failed, "2|" cancelled.
    private static String modsDir;
    private static volatile boolean modInPlace;  // (its folder noted in <dir>/<name>.link, not copied: runtime/mods.c)

    public static void importModInPlace(String dir) {
        if (android.os.Build.VERSION.SDK_INT >= 30 && !android.os.Environment.isExternalStorageManager()) {
            self.runOnUiThread(() -> self.startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:" + self.getPackageName()))));
            nativeModImportDone("0|Allow BOTWRecompAndroid to access all files (the page Android just opened), then import the mod again.");
            return;
        }
        importMod(dir);
        modInPlace = true;
    }

    public static void importMod(String dir) {
        modInPlace = false;
        modsDir = dir;
        self.runOnUiThread(() -> {
            try {
                self.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_MOD);
            } catch (Exception e) {
                nativeModImportDone("0|" + e.getMessage());
            }
        });
    }

    // A BCML mod (.bnp, Switch): the file picked (ACTION_OPEN_DOCUMENT), copied in and unpacked into <dir>/<its name>/
    // (runtime/bnp.c: romfs/, bnp/logs...; merged with the game's files at the game's start). Answers as importMod.
    // ---- Graphics Mods (ReShade .zip / .fx / .ini): extracts Shaders, Textures, and Presets into reshade/
    public static void pickGraphicsMod() {
        self.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                self.startActivityForResult(i, REQ_GFX_MOD);
            } catch (Exception e) {
                Log.e(TAG, "Graphics mod picker", e);
                nativeGfxModImported(2, e.toString());
            }
        });
    }

    private String displayNameOf(Uri u) {
        try (android.database.Cursor c = getContentResolver().query(u,
                new String[]{android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                String n = c.getString(0);
                if (n != null && !n.isEmpty()) return n;
            }
        } catch (Exception ignored) {}
        String p = u.getLastPathSegment();
        if (p != null) {
            int s = p.lastIndexOf('/');
            return s >= 0 ? p.substring(s + 1) : p;
        }
        return "mod.zip";
    }

    private static String stripReshadePrefix(String rel, String folderMarker) {
        String low = rel.toLowerCase(java.util.Locale.ROOT);
        String m1 = "/" + folderMarker + "/";
        int idx = low.indexOf(m1);
        if (idx >= 0) return rel.substring(idx + m1.length());
        String m2 = folderMarker + "/";
        if (low.startsWith(m2)) return rel.substring(m2.length());
        return rel;
    }

    private static boolean writeSafeFile(File root, String rel, InputStream in) throws IOException {
        File dst = new File(root, rel);
        String rootCan = root.getCanonicalPath() + File.separator;
        String dstCan = dst.getCanonicalPath();
        if (!dstCan.startsWith(rootCan)) return false;
        File parent = dst.getParentFile();
        if (parent != null && !parent.exists()) parent.mkdirs();
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(dst)) {
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        }
        return true;
    }

    private static boolean isHeavyMobileTech(String spec) {
        String low = spec.toLowerCase(java.util.Locale.ROOT);
        return low.contains("rtglobalillumination") || low.contains("quint_rtgi") || low.contains("immerse_rtgi") ||
               low.contains("quint_ssr") || low.contains("ssr@") || low.contains("mxao") || low.contains("ppfx_ssdo");
    }

    private static boolean writePresetFile(File presetsDir, String base, InputStream in) throws IOException {
        java.io.ByteArrayOutputStream bos = new java.io.ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        int n;
        while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
        String text = bos.toString("UTF-8");
        String[] lines = text.split("\\r?\\n");
        StringBuilder out = new StringBuilder();
        String sortingLine = null;
        for (String line : lines) {
            if (line.startsWith("TechniqueSorting=")) sortingLine = line;
        }
        StringBuilder filteredTechs = new StringBuilder();
        StringBuilder allTechs = new StringBuilder();
        for (String line : lines) {
            if (line.startsWith("Techniques=")) {
                String val = line.substring("Techniques=".length());
                for (String tok : val.split(",")) {
                    String t = tok.trim();
                    if (t.isEmpty()) continue;
                    if (allTechs.length() > 0) allTechs.append(",");
                    allTechs.append(t);
                    if (!isHeavyMobileTech(t)) {
                        if (filteredTechs.length() > 0) filteredTechs.append(",");
                        filteredTechs.append(t);
                    }
                }
                out.append("Techniques=").append(filteredTechs).append("\n");
                if (sortingLine == null && allTechs.length() > 0) {
                    out.append("TechniqueSorting=").append(allTechs).append("\n");
                }
            } else {
                out.append(line).append("\n");
            }
        }
        return writeSafeFile(presetsDir, base, new java.io.ByteArrayInputStream(out.toString().getBytes("UTF-8")));
    }

    private void importGraphicsMod(Uri u) {
        String rootStr = nativeReshadeDir();
        File root = (rootStr != null && !rootStr.isEmpty())
                ? new File(rootStr) : new File(getExternalFilesDir(null), "reshade");
        File shadersDir = new File(root, "Shaders");
        File texturesDir = new File(root, "Textures");
        File presetsDir = new File(root, "Presets");
        shadersDir.mkdirs();
        texturesDir.mkdirs();
        presetsDir.mkdirs();

        String fname = displayNameOf(u);
        String lowName = fname.toLowerCase(java.util.Locale.ROOT);
        int nFx = 0, nTex = 0, nIni = 0;
        String firstPreset = "";

        try {
            if (lowName.endsWith(".zip")) {
                try (InputStream raw = getContentResolver().openInputStream(u);
                     ZipInputStream z = new ZipInputStream(new java.io.BufferedInputStream(raw))) {
                    java.util.zip.ZipEntry ze;
                    while ((ze = z.getNextEntry()) != null) {
                        if (ze.isDirectory()) continue;
                        String name = ze.getName().replace('\\', '/');
                        while (name.startsWith("/")) name = name.substring(1);
                        String low = name.toLowerCase(java.util.Locale.ROOT);
                        if (low.endsWith(".dll") || low.endsWith(".bat") || low.endsWith(".exe") ||
                            low.endsWith(".asi") || low.endsWith(".pdb") || low.endsWith(".json") ||
                            low.endsWith(".log") || low.endsWith(".url") || low.endsWith(".md")) {
                            continue;
                        }
                        if (low.endsWith(".fx") || low.endsWith(".fxh")) {
                            String rel = stripReshadePrefix(name, "shaders");
                            if (writeSafeFile(shadersDir, rel, z)) nFx++;
                        } else if (low.endsWith(".png") || low.endsWith(".dds") ||
                                   low.endsWith(".jpg") || low.endsWith(".jpeg") || low.endsWith(".tga")) {
                            String rel = stripReshadePrefix(name, "textures");
                            if (writeSafeFile(texturesDir, rel, z)) nTex++;
                        } else if (low.endsWith(".ini")) {
                            String base = new File(name).getName();
                            if (base.equalsIgnoreCase("ReShade.ini")) continue;
                            if (writePresetFile(presetsDir, base, z)) {
                                nIni++;
                                if (firstPreset.isEmpty() || base.equalsIgnoreCase("DefaultPreset.ini")) firstPreset = base;
                            }
                        }
                    }
                }
            } else if (lowName.endsWith(".fx") || lowName.endsWith(".fxh")) {
                try (InputStream in = getContentResolver().openInputStream(u)) {
                    if (in != null && writeSafeFile(shadersDir, fname, in)) nFx++;
                }
            } else if (lowName.endsWith(".ini")) {
                try (InputStream in = getContentResolver().openInputStream(u)) {
                    if (in != null && writePresetFile(presetsDir, fname, in)) {
                        nIni++;
                        firstPreset = fname;
                    }
                }
            } else if (lowName.endsWith(".png") || lowName.endsWith(".dds") ||
                       lowName.endsWith(".jpg") || lowName.endsWith(".jpeg")) {
                try (InputStream in = getContentResolver().openInputStream(u)) {
                    if (in != null && writeSafeFile(texturesDir, fname, in)) nTex++;
                }
            } else {
                throw new IOException("Unsupported file type: " + fname + " (pick .zip, .fx, .fxh, .ini, .png, or .dds)");
            }

            if (nFx == 0 && nTex == 0 && nIni == 0) {
                throw new IOException("No ReShade shaders, textures, or presets found in " + fname);
            }
            String summary = firstPreset + "|" + nFx + " shaders, " + nTex + " textures, " + nIni + " presets";
            Log.i(TAG, "Graphics mod imported: " + summary);
            nativeGfxModImported(0, summary);
        } catch (Exception e) {
            Log.w(TAG, "Graphics mod import", e);
            nativeGfxModImported(2, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }


    public static void importBnp(String dir) {
        modInPlace = false;
        modsDir = dir;
        self.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");  // (.bnp has no MIME type of its own)
                self.startActivityForResult(i, REQ_BNP);
            } catch (Exception e) {
                nativeModImportDone("0|" + e.getMessage());
            }
        });
    }

    private void importBnpFile(Uri f) {
        String name = null;
        try (Cursor c = getContentResolver().query(f, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) name = c.getString(0);
        } catch (Exception ignored) {
        }
        try (InputStream in = getContentResolver().openInputStream(f)) {
            if (in == null) throw new IOException("Could not open the file.");
            importBnpStream(in, name);
        } catch (Exception e) {
            Log.e(TAG, "bnp import", e);
            nativeModImportDone("0|" + e.getMessage());
        }
    }

    // the .bnp's bytes: copied beside the mods, unpacked into a staging folder, moved into place
    private void importBnpStream(InputStream in, String fileName) throws IOException {
        String name = fileName == null ? "mod" : fileName;
        if (name.toLowerCase().endsWith(".bnp")) name = name.substring(0, name.length() - 4);
        name = name.replaceAll("[^A-Za-z0-9 ._()\\-]", "_").trim();
        if (name.isEmpty() || name.startsWith(".")) name = "mod";
        if (name.length() > 80) name = name.substring(0, 80);
        File mods = new File(modsDir != null ? modsDir : new File(getExternalFilesDir(null), "mods").getPath());
        if (!mods.isDirectory() && !mods.mkdirs()) throw new IOException("Could not create the mods folder.");
        File file = new File(mods, ".import-" + name + ".bnp"), stage = new File(mods, ".import-" + name);
        try {
            copyNoClose(in, file);
            deleteTree(stage);
            String why = nativeBnpUnpack(file.getPath(), stage.getPath());
            if (why != null && !why.isEmpty()) {
                nativeModImportDone("0|" + why);
                return;
            }
            new File(mods, name + ".link").delete();  // (one noted before: the unpacked copy from now on)
            File dst = new File(mods, name);
            deleteTree(dst);
            if (!stage.renameTo(dst)) throw new IOException("Could not move the mod into place.");
            nativeModImportDone("1|" + name);
        } finally {
            file.delete();
            deleteTree(stage);
        }
    }

    // a .bnp in dir or a level below it (a folder picked that holds one instead of romfs/)
    private Doc bnpIn(Uri tree, Doc dir, int depth) {
        for (Doc k : children(tree, dir.id))
            if (!k.dir && k.name != null && k.name.toLowerCase().endsWith(".bnp")) return k;
        if (depth >= 1) return null;
        for (Doc k : children(tree, dir.id)) {
            if (!k.dir) continue;
            Doc b = bnpIn(tree, k, depth + 1);
            if (b != null) return b;
        }
        return null;
    }

    // the folder holding romfs/ or exefs/ (code mods: runtime/codemods.h): dir itself or one below it (3 levels at most)
    private Doc modFolder(Uri tree, Doc dir, int depth) {
        List<Doc> kids = children(tree, dir.id);
        Doc r = named(kids, "romfs"), x = named(kids, "exefs");
        if ((r != null && r.dir) || (x != null && x.dir)) return dir;
        if (depth >= 3) return null;
        for (Doc k : kids) {
            if (!k.dir) continue;
            Doc f = modFolder(tree, k, depth + 1);
            if (f != null) return f;
        }
        return null;
    }

    // A Cemu (Wii U) mod: content/ or aoc/ (the Wii U's game and DLC files) or a graphic pack's rules.txt, in dir or a
    // few levels below it
    private boolean cemuMod(Uri tree, Doc dir, int depth) {
        List<Doc> kids = children(tree, dir.id);
        Doc c = named(kids, "content"), a = named(kids, "aoc"), r = named(kids, "rules.txt");
        if ((c != null && c.dir) || (a != null && a.dir) || (r != null && !r.dir)) return true;
        if (depth >= 3) return false;
        for (Doc k : kids) if (k.dir && cemuMod(tree, k, depth + 1)) return true;
        return false;
    }

    private void copyDocs(Uri tree, Doc dir, File to) throws IOException {
        if (!to.isDirectory() && !to.mkdirs()) throw new IOException("Could not create " + to.getName());
        for (Doc k : children(tree, dir.id)) {
            if (k.name == null || k.name.contains("/")) continue;
            if (k.dir) copyDocs(tree, k, new File(to, k.name));
            else copyDoc(tree, k, new File(to, k.name));
        }
    }

    private void copyDoc(Uri tree, Doc d, File to) throws IOException {
        try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, d.id))) {
            if (in == null) throw new IOException("Could not open " + d.name);
            copy(in, to);
        }
    }

    private void importMod(Uri tree) {
        File stage = null;
        try {
            Doc root = new Doc();
            root.id = DocumentsContract.getTreeDocumentId(tree);
            root.dir = true;
            try (Cursor c = getContentResolver().query(DocumentsContract.buildDocumentUriUsingTree(tree, root.id),
                    new String[] {DocumentsContract.Document.COLUMN_DISPLAY_NAME}, null, null, null)) {
                if (c != null && c.moveToFirst()) root.name = c.getString(0);
            }
            Doc mod = modFolder(tree, root, 0);
            Doc bnp = mod == null ? bnpIn(tree, root, 0) : null;
            if (bnp != null) {  // (a BCML mod's .bnp in the folder)
                try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, bnp.id))) {
                    if (in == null) throw new IOException("Could not open " + bnp.name);
                    importBnpStream(in, bnp.name);
                }
                return;
            }
            if (mod == null) {
                nativeModImportDone(cemuMod(tree, root, 0)
                        ? "0|This mod is made for the Wii U (Cemu: a content folder or rules.txt). Its files don't work with the Switch's game files; look for the mod's Switch version, with a romfs folder."
                        : "0|No romfs or exefs folder in the selected folder.");
                return;
            }
            String name = mod.name == null ? "mod" : mod.name.replaceAll("[^A-Za-z0-9 ._()\\-]", "_").trim();
            if (name.isEmpty() || name.startsWith(".")) name = "mod";
            if (name.length() > 80) name = name.substring(0, 80);
            File mods = new File(modsDir != null ? modsDir : new File(getExternalFilesDir(null), "mods").getPath());
            if (!mods.isDirectory() && !mods.mkdirs()) throw new IOException("Could not create the mods folder.");
            if (modInPlace) {  // its folder where it is: noted, not copied
                String at = documentPath(mod.id);
                if (at == null || !(new File(at, "romfs").isDirectory() || new File(at, "exefs").isDirectory()))
                    throw new IOException("This folder can't be used in place; choose Game files: Copy them, or a folder on the phone's storage.");
                deleteTree(new File(mods, name));  // (a copy imported before: the noted folder from now on)
                try (OutputStream o = new FileOutputStream(new File(mods, name + ".link"))) {
                    o.write((at + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
                nativeModImportDone("1|" + name);
                return;
            }
            new File(mods, name + ".link").delete();  // (one noted before: the copy from now on)
            stage = new File(mods, ".import-" + name);
            deleteTree(stage);
            Doc romfsDoc = named(children(tree, mod.id), "romfs"), exefsDoc = named(children(tree, mod.id), "exefs");
            if (romfsDoc != null && romfsDoc.dir) copyDocs(tree, romfsDoc, new File(stage, "romfs"));
            if (exefsDoc != null && exefsDoc.dir) copyDocs(tree, exefsDoc, new File(stage, "exefs"));  // (code mods)
            for (Doc k : children(tree, mod.id))  // (its notes: the menu shows one as its description)
                if (!k.dir && k.name != null && k.name.toLowerCase().endsWith(".txt")) copyDoc(tree, k, new File(stage, k.name));
            File dst = new File(mods, name);
            deleteTree(dst);
            if (!stage.renameTo(dst)) throw new IOException("Could not move the mod into place.");
            stage = null;
            nativeModImportDone("1|" + name);
        } catch (Exception e) {
            Log.e(TAG, "mod import", e);
            nativeModImportDone("0|" + e.getMessage());
        } finally {
            if (stage != null) deleteTree(stage);
        }
    }

    private static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        f.delete();
    }
}
