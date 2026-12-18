package com.botwrecompandroid.shell;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.res.AssetManager;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Unpacks bundled custom shell resources (ui_assets/, config/, patches/) into
 * files/res/ on app install/update and exports LARECOMP_RES_DIR for native code.
 */
public final class ShellAssetUnpacker {
    private static final String TAG = "BOTWShellAssets";
    private static final String[] BUNDLED_DIRS = {"ui_assets", "config", "patches"};

    private ShellAssetUnpacker() {}

    public static void unpackIfNeeded(Context ctx, File resDir) {
        try {
            Os.setenv("LARECOMP_RES_DIR", resDir.getAbsolutePath(), true);
        } catch (ErrnoException e) {
            Log.w(TAG, "setenv LARECOMP_RES_DIR failed", e);
        }

        String stamp = buildStamp(ctx);
        AssetManager am = ctx.getAssets();
        for (String dir : BUNDLED_DIRS) {
            try {
                unpackDir(am, dir, new File(resDir, dir), stamp);
            } catch (IOException e) {
                Log.w(TAG, "Failed to unpack bundled asset dir " + dir, e);
            }
        }
    }

    private static String buildStamp(Context ctx) {
        try {
            PackageInfo pi = ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), 0);
            return pi.getLongVersionCode() + ":" + pi.lastUpdateTime;
        } catch (Exception e) {
            return "v1";
        }
    }

    private static void unpackDir(AssetManager am, String assetDir, File dst, String stamp) throws IOException {
        String[] entries = am.list(assetDir);
        if (entries == null || entries.length == 0) {
            return;
        }
        File stampFile = new File(dst, ".stamp");
        if (stampFile.exists() && stamp.equals(readSmall(stampFile))) {
            return;
        }
        deleteTree(dst);
        copyAssetTree(am, assetDir, dst);
        try (OutputStream out = new FileOutputStream(stampFile)) {
            out.write(stamp.getBytes(StandardCharsets.UTF_8));
        }
        Log.i(TAG, "Unpacked bundled " + assetDir + " to " + dst);
    }

    private static void copyAssetTree(AssetManager am, String from, File to) throws IOException {
        String[] names = am.list(from);
        if (names != null && names.length > 0) {
            if (!to.exists() && !to.mkdirs()) {
                throw new IOException("mkdirs failed: " + to);
            }
            for (String n : names) {
                copyAssetTree(am, from + "/" + n, new File(to, n));
            }
            return;
        }
        File parent = to.getParentFile();
        if (parent != null && !parent.exists() && !parent.mkdirs()) {
            throw new IOException("mkdirs failed: " + parent);
        }
        try (InputStream in = am.open(from); OutputStream out = new FileOutputStream(to)) {
            byte[] buf = new byte[16384];
            int r;
            while ((r = in.read(buf)) > 0) {
                out.write(buf, 0, r);
            }
        }
    }

    private static String readSmall(File f) {
        try (InputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[128];
            int n = in.read(buf);
            return n > 0 ? new String(buf, 0, n, StandardCharsets.UTF_8).trim() : "";
        } catch (IOException e) {
            return "";
        }
    }

    private static void deleteTree(File f) {
        if (f == null || !f.exists()) return;
        File[] children = f.listFiles();
        if (children != null) {
            for (File c : children) {
                deleteTree(c);
            }
        }
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }
}
