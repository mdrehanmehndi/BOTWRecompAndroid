package com.botwrecompandroid.shell;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.Process;
import android.provider.Settings;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import org.libsdl.app.SDL;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * Android 16/17 read-only hotfix libmain.so manager with crash rollback and
 * shell_bridge.h ABI preflight verification.
 */
public final class HotfixSoManager {
    private static final String TAG = "BOTWRecompHotfix";
    public static final int REQ_HOTFIX_SO = 0x4c54;
    private static final String[] HOTFIX_SUBDIRS = {
            "Download/BOTWRecompHotfix/libmain.so",
            "Download/Botwrecomphotfix/libmain.so",
    };

    private static volatile String activeHotfixSoPath = null;

    public interface HostCallbacks {
        void onHotfixImported(int result, String detail);
        boolean verifyHotfixAbi();
        void callSuperLoadLibraries();
        String[] getLibraries();
    }

    private HotfixSoManager() {}

    public static String getMainSharedObject(String fallback) {
        String path = activeHotfixSoPath;
        if (path != null && !path.isEmpty()) return path;
        return fallback;
    }

    public static boolean hasAllFilesAccess() {
        return Build.VERSION.SDK_INT < 30 || Environment.isExternalStorageManager();
    }

    public static void seedHotfixDirs() {
        if (!hasAllFilesAccess()) return;
        File hub = new File(Environment.getExternalStorageDirectory(), "Download/BOTWRecompHotfix");
        String[] sub = {"config", "reshade", "reshade/Shaders", "reshade/Presets", "reshade/Textures", "mods", "skins", "logs"};
        for (String s : sub) new File(hub, s).mkdirs();
    }

    public static void requestHotfixFolderAccess(Activity act, HostCallbacks cb) {
        if (act == null) return;
        if (!hasAllFilesAccess()) {
            act.runOnUiThread(() -> {
                try {
                    act.startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                            Uri.parse("package:" + act.getPackageName())));
                } catch (Exception e) {
                    act.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                }
            });
            if (cb != null) {
                cb.onHotfixImported(0, "Allow All Files Access on the page Android opened, then tap Reload / restart.");
            }
        } else {
            seedHotfixDirs();
            if (cb != null) {
                cb.onHotfixImported(0, "Hotfix folder ready: /storage/emulated/0/Download/BOTWRecompHotfix/");
            }
        }
    }

    public static void pickHotfixSo(Activity act, HostCallbacks cb) {
        if (act == null) return;
        act.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                act.startActivityForResult(i, REQ_HOTFIX_SO);
            } catch (Exception e) {
                Log.e(TAG, "Hotfix picker", e);
                if (cb != null) cb.onHotfixImported(2, e.toString());
            }
        });
    }

    public static void resetHotfixSo(Context ctx, HostCallbacks cb) {
        if (ctx == null) return;
        File hotfixDir = new File(ctx.getFilesDir(), "hotfix");
        new File(hotfixDir, "boot_in_progress").delete();
        new File(hotfixDir, "hotfix.meta").delete();
        new File(hotfixDir, "failed.sha256").delete();
        new File(hotfixDir, "last_state.txt").delete();
        unlinkSo(new File(hotfixDir, "libmain.so"));
        activeHotfixSoPath = null;
        javaBootLog(ctx, "[hotfix] reset to bundled libmain.so by user");
        if (cb != null) cb.onHotfixImported(0, "Reset to bundled libmain.so. Restart to apply.");
    }

    public static void markHotfixBootOk(Context ctx) {
        if (ctx == null) return;
        File hotfixDir = new File(ctx.getFilesDir(), "hotfix");
        File marker = new File(hotfixDir, "boot_in_progress");
        File failedShaFile = new File(hotfixDir, "failed.sha256");
        boolean cleared = marker.exists() && marker.delete();
        if (failedShaFile.exists()) failedShaFile.delete();
        if (cleared) javaBootLog(ctx, "[hotfix] markHotfixBootOk(): SDL_main started cleanly; boot_in_progress cleared");
    }

    public static void importHotfixSo(Activity act, Uri u, HostCallbacks cb) {
        try {
            File hotfixDir = new File(act.getFilesDir(), "hotfix");
            hotfixDir.mkdirs();
            File tmp = new File(hotfixDir, "libmain.so.tmp");
            File dst = new File(hotfixDir, "libmain.so");
            if (tmp.exists()) unlinkSo(tmp);
            try (InputStream in = act.getContentResolver().openInputStream(u)) {
                if (in == null) throw new IOException("Could not open selected file");
                copyWithSync(in, tmp);
            }
            if (tmp.length() < 4096 || !isElf64Aarch64(tmp)) {
                unlinkSo(tmp);
                throw new IOException("Selected file is not a valid ELF64 aarch64 shared library");
            }
            installReadOnlySo(tmp, dst);
            String fullSha = sha256Hex(dst);
            new File(hotfixDir, "failed.sha256").delete();
            new File(hotfixDir, "boot_in_progress").delete();
            new File(hotfixDir, "last_state.txt").delete();
            writeTextFile(new File(hotfixDir, "hotfix.meta"), "saf:" + dst.length() + "\n" + fullSha + "\nSAF");
            javaBootLog(act, "[hotfix] SAF imported libmain.so (" + dst.length() + " B, sha256=" + shortSha(fullSha) + ")");
            if (cb != null) {
                cb.onHotfixImported(0, "Imported [HOTFIX " + shortSha(fullSha) + "] (" + (dst.length() / 1024) + " KB). Restart to apply.");
            }
        } catch (Exception e) {
            javaBootLogErr(act, "[hotfix] SAF import failed", e);
            if (cb != null) cb.onHotfixImported(2, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }

    public static void loadLibraries(Activity act, HostCallbacks cb) {
        try {
            File ext = act.getExternalFilesDir(null);
            if (ext != null) {
                File cur = new File(ext, "java-boot.log");
                File prev = new File(ext, "java-boot-previous.log");
                if (cur.exists()) {
                    prev.delete();
                    cur.renameTo(prev);
                }
            }
        } catch (Throwable ignored) {}
        if (hasAllFilesAccess()) seedHotfixDirs();
        javaBootLog(act, "loadLibraries() start (allFilesAccess=" + hasAllFilesAccess() + ")");

        File hotfixDir = new File(act.getFilesDir(), "hotfix");
        hotfixDir.mkdirs();
        File hotfixSo = new File(hotfixDir, "libmain.so");
        File hotfixTmp = new File(hotfixDir, "libmain.so.tmp");
        File marker = new File(hotfixDir, "boot_in_progress");
        File meta = new File(hotfixDir, "hotfix.meta");
        File failedShaFile = new File(hotfixDir, "failed.sha256");
        File apkVerFile = new File(hotfixDir, "apk_version.txt");
        File lastStateFile = new File(hotfixDir, "last_state.txt");
        File extSo = findExternalHotfixSo();

        long curVerCode = 0;
        try {
            curVerCode = act.getPackageManager().getPackageInfo(act.getPackageName(), 0).getLongVersionCode();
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
            javaBootLog(act, "[hotfix] APK updated (" + prevVerCode + " -> " + curVerCode + "); cleared stale SAF hotfix");
        }
        if (curVerCode > 0) {
            try { writeTextFile(apkVerFile, Long.toString(curVerCode)); } catch (Throwable ignored) {}
        }

        boolean rolledBack = false;
        String hotfixLog = "";
        String hotfixState = "none";
        String hotfixStatus = "Active: Bundled";
        String hotfixBadge = "[BUNDLED]";

        if (marker.exists()) {
            String crashedSha = readTextFile(marker);
            if (crashedSha.isEmpty()) crashedSha = readMetaSha(meta);
            if (!crashedSha.isEmpty()) {
                try { writeTextFile(failedShaFile, crashedSha); }
                catch (Throwable e) { javaBootLogErr(act, "[hotfix] failed writing failed.sha256", e); }
            }
            marker.delete();
            unlinkSo(hotfixSo);
            meta.delete();
            rolledBack = true;
            hotfixState = "failed:crashed_before_SDL_main:" + shortSha(crashedSha);
            hotfixLog = "[hotfix] previous boot with hotfix (sha256=" + shortSha(crashedSha) + ") crashed before SDL_main; rolled back";
            hotfixStatus = "Active: Bundled (rolled back crashed " + shortSha(crashedSha) + ")";
            try { writeTextFile(lastStateFile, hotfixState); } catch (Throwable ignored) {}
            javaBootLog(act, hotfixLog);
        }

        String badSha = readTextFile(failedShaFile);
        boolean extExists = extSo.exists() && extSo.isFile() && extSo.length() > 4096;
        boolean extReadable = extExists && extSo.canRead();
        if (extExists && !extReadable) {
            hotfixState = "failed:external_unreadable:" + extSo.getAbsolutePath();
            javaBootLog(act, "[hotfix] " + extSo.getAbsolutePath() + " exists (" + extSo.length()
                    + " B) but unreadable (allFilesAccess=" + hasAllFilesAccess() + ")");
        }

        boolean stageFromExt = false;
        if (extReadable) {
            if (!isElf64Aarch64(extSo)) {
                hotfixState = "failed:invalid_elf64_aarch64:" + extSo.getAbsolutePath();
                javaBootLog(act, "[hotfix] ignoring " + extSo.getAbsolutePath() + " (not a valid ELF64 aarch64 shared library)");
            } else {
                String extSha = sha256Hex(extSo);
                if (!badSha.isEmpty() && extSha.equals(badSha)) {
                    rolledBack = true;
                    hotfixState = "failed:skipped_crashed_sha:" + shortSha(extSha);
                    hotfixStatus = "Active: Bundled (skipped crashed " + shortSha(extSha) + ")";
                    javaBootLog(act, "[hotfix] ignoring " + extSo.getAbsolutePath() + " (matches crashed sha256=" + shortSha(extSha) + ")");
                } else {
                    if (!badSha.isEmpty()) {
                        failedShaFile.delete();
                        badSha = "";
                        rolledBack = false;
                        javaBootLog(act, "[hotfix] new SHA-256 detected (" + shortSha(extSha) + "); cleared rollback guard");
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
                            javaBootLog(act, "[hotfix] staged " + extSo.getAbsolutePath() + " (" + hotfixSo.length() + " B, sha256=" + shortSha(extSha) + ")");
                        } catch (Throwable e) {
                            if (hotfixTmp.exists()) unlinkSo(hotfixTmp);
                            hotfixState = "failed:" + formatException(e);
                            javaBootLogErr(act, "[hotfix] failed staging " + extSo.getAbsolutePath(), e);
                        }
                    } else {
                        javaBootLog(act, "[hotfix] hotfix/libmain.so matches " + extSo.getAbsolutePath() + " (sha256=" + shortSha(extSha) + ")");
                    }
                }
            }
        }

        if (!stageFromExt && hotfixSo.exists() && meta.exists()) {
            String metaRaw = readTextFile(meta);
            if (!metaRaw.endsWith("SAF")) {
                unlinkSo(hotfixSo);
                meta.delete();
                javaBootLog(act, "[hotfix] cleared stale cached hotfix; using bundled APK libmain.so");
            }
        }

        if (hotfixSo.exists()) {
            String curSha = sha256Hex(hotfixSo);
            if (!badSha.isEmpty() && curSha.equals(badSha)) {
                unlinkSo(hotfixSo);
                meta.delete();
                activeHotfixSoPath = null;
                rolledBack = true;
                hotfixState = "failed:removed_crashed_sha:" + shortSha(badSha);
                javaBootLog(act, "[hotfix] removed staged libmain.so matching failed sha256=" + shortSha(badSha));
            }
        }

        boolean haveHotfix = !rolledBack && hotfixSo.exists() && hotfixSo.isFile() && hotfixSo.length() > 4096 && isElf64Aarch64(hotfixSo);
        if (!haveHotfix) {
            activeHotfixSoPath = null;
            if ("none".equals(hotfixState) && lastStateFile.exists()) {
                String prev = readTextFile(lastStateFile);
                if (!prev.isEmpty()) {
                    hotfixState = prev;
                    lastStateFile.delete();
                }
            }
            javaBootLog(act, "[hotfix] loading bundled APK libmain.so via super.loadLibraries() (state=" + hotfixState + ")");
            cb.callSuperLoadLibraries();
            if (hotfixLog.isEmpty()) hotfixLog = "[hotfix] using bundled APK libmain.so (state=" + hotfixState + ")";
        } else {
            String activeSha = sha256Hex(hotfixSo);
            String activeShort = shortSha(activeSha);
            String loadPath = hotfixSo.getAbsolutePath();
            try { loadPath = hotfixSo.getCanonicalPath(); } catch (Throwable ignored) {}
            boolean dlLoaded = false;
            try {
                SDL.setContext(act);
                String[] optDeps = {"c++_shared", "avutil", "avcodec", "avformat", "swscale"};
                for (String dep : optDeps) {
                    try { System.loadLibrary(dep); } catch (Throwable ignored) {}
                }
                for (String lib : cb.getLibraries()) {
                    if (!"main".equals(lib)) System.loadLibrary(lib);
                }
                hotfixSo.setWritable(false, false);
                hotfixSo.setReadOnly();
                Os.chmod(loadPath, 0444);
                writeTextFile(marker, activeSha);
                System.load(loadPath);
                dlLoaded = true;

                boolean abiOk = false;
                Throwable abiErr = null;
                try {
                    abiOk = cb.verifyHotfixAbi();
                } catch (UnsatisfiedLinkError ule) {
                    abiErr = ule;
                } catch (Throwable t) {
                    abiErr = t;
                }
                if (!abiOk) {
                    marker.delete();
                    if (!activeSha.isEmpty()) {
                        try { writeTextFile(failedShaFile, activeSha); } catch (Throwable ignored) {}
                    }
                    unlinkSo(hotfixSo);
                    meta.delete();
                    activeHotfixSoPath = null;
                    String reason = abiErr != null ? formatException(abiErr) : "ABI_mismatch";
                    String failState = "failed:abi_preflight:" + reason;
                    try { writeTextFile(lastStateFile, failState); } catch (Throwable ignored) {}
                    setHotfixEnv(failState,
                            "[hotfix] ABI preflight failed (" + reason + ") for sha256=" + activeShort + "; rolling back",
                            "Active: Bundled (ABI failed: " + reason + ")",
                            "[BUNDLED]", act);
                    javaBootLogErr(act, "[hotfix] ABI preflight failed (" + reason + ") for sha256=" + activeShort + "; rolling back", abiErr);
                    restartCleanOntoBundled(act);
                    return;
                }

                lastStateFile.delete();
                activeHotfixSoPath = loadPath;
                String srcNote = stageFromExt ? "Download/BOTWRecompHotfix" : "imported SAF";
                hotfixBadge = "[HOTFIX " + activeShort + "]";
                hotfixState = "loaded:" + loadPath + ":" + activeShort;
                hotfixLog = "[hotfix] loaded " + hotfixBadge + " from " + srcNote + " (path=" + loadPath + ", size=" + hotfixSo.length() + ", sha256=" + activeShort + ")";
                hotfixStatus = "Active: Hotfix (" + activeShort + ", " + srcNote + ", " + (hotfixSo.length() / 1024) + " KB)";
                javaBootLog(act, hotfixLog);
            } catch (Throwable t) {
                marker.delete();
                if (!activeSha.isEmpty()) {
                    try { writeTextFile(failedShaFile, activeSha); } catch (Throwable ignored) {}
                }
                unlinkSo(hotfixSo);
                meta.delete();
                activeHotfixSoPath = null;
                String exactErr = formatException(t);
                hotfixState = "failed:" + exactErr;
                hotfixBadge = "[BUNDLED]";
                hotfixLog = "[hotfix] System.load failed for sha256=" + activeShort + " (" + exactErr + "); rolled back to super.loadLibraries()";
                hotfixStatus = "Active: Bundled (load failed: " + exactErr + ")";
                try { writeTextFile(lastStateFile, hotfixState); } catch (Throwable ignored) {}
                javaBootLogErr(act, hotfixLog, t);
                if (dlLoaded) {
                    setHotfixEnv(hotfixState, hotfixLog, hotfixStatus, hotfixBadge, act);
                    restartCleanOntoBundled(act);
                    return;
                }
                cb.callSuperLoadLibraries();
            }
        }

        setHotfixEnv(hotfixState, hotfixLog, hotfixStatus, hotfixBadge, act);
    }

    private static void setHotfixEnv(String state, String log, String status, String badge, Context ctx) {
        try {
            Os.setenv("LARECOMP_HOTFIX_STATE", state, true);
            Os.setenv("LARECOMP_HOTFIX_LOG", log, true);
            Os.setenv("LARECOMP_HOTFIX_STATUS", status, true);
            Os.setenv("LARECOMP_HOTFIX_BADGE", badge, true);
            Os.setenv("LARECOMP_HOTFIX_DIR",
                    new File(Environment.getExternalStorageDirectory(), "Download/BOTWRecompHotfix").getAbsolutePath(), true);
        } catch (ErrnoException e) {
            javaBootLogErr(ctx, "[hotfix] failed setting LARECOMP_HOTFIX_* env", e);
        }
    }

    private static File findExternalHotfixSo() {
        File extRoot = Environment.getExternalStorageDirectory();
        for (String rel : HOTFIX_SUBDIRS) {
            File f = new File(extRoot, rel);
            if (f.exists() && f.isFile()) return f;
        }
        return new File(extRoot, HOTFIX_SUBDIRS[0]);
    }

    private static String formatException(Throwable t) {
        if (t == null) return "unknown";
        String msg = t.getMessage();
        if (msg == null) msg = "";
        msg = msg.replace('\n', ' ').replace('\r', ' ').trim();
        if (msg.length() > 160) msg = msg.substring(0, 160) + "...";
        return msg.isEmpty() ? t.getClass().getSimpleName() : (t.getClass().getSimpleName() + ": " + msg);
    }

    private static void restartCleanOntoBundled(Activity act) {
        Intent launch = act.getPackageManager().getLaunchIntentForPackage(act.getPackageName());
        if (launch == null) launch = new Intent(act, act.getClass());
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
        act.startActivity(launch);
        act.finish();
        Process.killProcess(Process.myPid());
        System.exit(0);
    }

    private static String sha256Hex(File f) {
        try (InputStream in = new FileInputStream(f)) {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) > 0) md.update(buf, 0, n);
            byte[] dig = md.digest();
            StringBuilder sb = new StringBuilder(dig.length * 2);
            for (byte b : dig) sb.append(String.format(Locale.US, "%02x", b));
            return sb.toString();
        } catch (Throwable e) {
            return "";
        }
    }

    private static String shortSha(String fullSha) {
        if (fullSha == null || fullSha.isEmpty()) return "unknown";
        return fullSha.length() > 8 ? fullSha.substring(0, 8) : fullSha;
    }

    private static boolean isElf64Aarch64(File f) {
        if (f == null || !f.isFile() || f.length() < 64) return false;
        byte[] hdr = new byte[20];
        try (InputStream in = new FileInputStream(f)) {
            int got = 0;
            while (got < hdr.length) {
                int n = in.read(hdr, got, hdr.length - got);
                if (n <= 0) return false;
                got += n;
            }
            // ELF magic, EI_CLASS=ELFCLASS64(2), EI_DATA=ELFDATA2LSB(1), e_type=ET_DYN(3), e_machine=EM_AARCH64(183=0xB7)
            int eType = (hdr[16] & 0xFF) | ((hdr[17] & 0xFF) << 8);
            int eMachine = (hdr[18] & 0xFF) | ((hdr[19] & 0xFF) << 8);
            return hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F'
                    && hdr[4] == 2 && hdr[5] == 1 && eType == 3 && eMachine == 183;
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
            out.write(s.getBytes(StandardCharsets.UTF_8));
            out.flush();
            out.getFD().sync();
        }
    }

    private static String readTextFile(File f) {
        if (f == null || !f.exists()) return "";
        try (InputStream in = new FileInputStream(f)) {
            byte[] b = new byte[(int) Math.min(f.length(), 4096)];
            int n = in.read(b);
            return n > 0 ? new String(b, 0, n, StandardCharsets.UTF_8).trim() : "";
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
        if (!dst.delete()) Log.w(TAG, "[hotfix] failed to unlink " + dst.getAbsolutePath());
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
        String msg = new SimpleDateFormat("HH:mm:ss.SSS", Locale.US).format(new Date()) + " " + line + "\n";
        Log.i(TAG, "[boot] " + line);
        try {
            File ext = ctx.getExternalFilesDir(null);
            if (ext != null) {
                ext.mkdirs();
                try (FileOutputStream fos = new FileOutputStream(new File(ext, "java-boot.log"), true)) {
                    fos.write(msg.getBytes(StandardCharsets.UTF_8));
                    fos.flush();
                }
            }
        } catch (Throwable ignored) {}
        try {
            File hubLogs = new File(Environment.getExternalStorageDirectory(), "Download/BOTWRecompHotfix/logs");
            if (hubLogs.exists() || (hasAllFilesAccess() && hubLogs.mkdirs())) {
                try (FileOutputStream fos = new FileOutputStream(new File(hubLogs, "java-boot.log"), true)) {
                    fos.write(msg.getBytes(StandardCharsets.UTF_8));
                    fos.flush();
                }
            }
        } catch (Throwable ignored) {}
    }
}
