package com.botwrecompandroid.shell;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.res.AssetManager;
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
 * Unpacks bundled assets/fsr4/* (Hexagon HTP v75 DSP skeleton + fsr412_lite SPIR-V & INT8 weights)
 * into app-private files/fsr4/ once per installed version and configures ADSP_LIBRARY_PATH,
 * FSR4_ASSET_DIR, and WINLATOR_FSR4_NATIVELIB_DIR before native initialization.
 *
 * Builds without -PnxFsr4Files still work cleanly (missing files fall back to SGSR 2 / stock).
 */
public final class Fsr4Payload {
    private static final String TAG = "Fsr4Payload";
    private static final String MARK = ".payload";

    private Fsr4Payload() {}

    public static void ensure(Context ctx) {
        if (ctx == null) return;
        try {
            File dir = new File(ctx.getFilesDir(), "fsr4");
            File adsp = new File(dir, "adsp");
            String nativeLibDir = ctx.getApplicationInfo().nativeLibraryDir;

            try {
                Os.setenv("FSR4_ASSET_DIR", dir.getAbsolutePath(), true);
                if (nativeLibDir != null && !nativeLibDir.isEmpty()) {
                    Os.setenv("WINLATOR_FSR4_NATIVELIB_DIR", nativeLibDir, true);
                }
                String adspPath = adsp.getAbsolutePath()
                        + ";/vendor/dsp/cdsp;/vendor/lib/rfsa/adsp;/system/lib/rfsa/adsp";
                Os.setenv("ADSP_LIBRARY_PATH", adspPath, true);
            } catch (Throwable t) {
                Log.w(TAG, "setenv failed: " + t);
            }

            AssetManager am = ctx.getAssets();
            String[] top = am.list("fsr4");
            if (top == null || top.length == 0) return;

            PackageInfo pi = ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), 0);
            String stamp = pi.versionName + "/" + pi.getLongVersionCode() + "/" + pi.lastUpdateTime;
            File mark = new File(dir, MARK);
            if (mark.isFile() && stamp.equals(read(mark))
                    && new File(dir, "fsr412_lite/weights.bin").isFile()
                    && adsp.isDirectory()) {
                return;
            }
            long t0 = System.nanoTime();
            int n = copyTree(am, "fsr4", dir);
            write(mark, stamp);
            Log.i(TAG, n + " files unpacked into " + dir + " in " + ((System.nanoTime() - t0) / 1000000L) + " ms");
        } catch (Throwable t) {
            Log.w(TAG, "FSR 4.1.2 Lite payload unpack skipped: " + t);
        }
    }

    private static int copyTree(AssetManager am, String asset, File to) throws IOException {
        String[] names = am.list(asset);
        if (names == null) return 0;
        if (names.length > 0) {
            if (!to.isDirectory() && !to.mkdirs()) throw new IOException("mkdirs failed: " + to);
            to.setReadable(true, false);
            to.setExecutable(true, false);
            int n = 0;
            for (String name : names) {
                n += copyTree(am, asset + "/" + name, new File(to, name));
            }
            return n;
        }
        File tmp = new File(to.getParentFile(), to.getName() + ".part");
        try (InputStream in = am.open(asset); OutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[1 << 16];
            int r;
            while ((r = in.read(buf)) > 0) out.write(buf, 0, r);
        }
        tmp.setReadable(true, false);
        if (to.exists() && !to.delete()) throw new IOException("cannot replace " + to);
        if (!tmp.renameTo(to)) throw new IOException("cannot rename " + tmp + " -> " + to);
        return 1;
    }

    private static String read(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            byte[] b = new byte[(int) Math.min(f.length(), 256)];
            int n = 0, r;
            while (n < b.length && (r = in.read(b, n, b.length - n)) > 0) n += r;
            return new String(b, 0, n, StandardCharsets.UTF_8);
        }
    }

    private static void write(File f, String s) throws IOException {
        try (OutputStream out = new FileOutputStream(f)) {
            out.write(s.getBytes(StandardCharsets.UTF_8));
        }
    }
}
