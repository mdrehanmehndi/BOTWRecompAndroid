package com.botwrecompandroid.shell;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.util.Log;

import java.io.BufferedInputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * SAF importer for ReShadeFX graphics mods (.zip / .fx / .fxh / .ini / .png / .dds / .jpg / .tga).
 * Uses REQ_GFX_MOD = 0x4c56 to avoid colliding with REQ_CHEAT (0x4c51), REQ_HOTFIX_SO (0x4c54),
 * and REQ_GAME_UPDATE_DIR (0x4c55).
 */
public final class GfxModPickerHelper {
    private static final String TAG = "BOTWRecompGfxMod";
    public static final int REQ_GFX_MOD = 0x4c56;

    public interface Callbacks {
        String getReshadeDir();
        void onGfxModImported(int result, String detail);
    }

    private GfxModPickerHelper() {}

    public static void pickGraphicsMod(Activity act, Callbacks cb) {
        if (act == null) return;
        act.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                act.startActivityForResult(i, REQ_GFX_MOD);
            } catch (Exception e) {
                Log.e(TAG, "Graphics mod picker", e);
                if (cb != null) cb.onGfxModImported(2, e.toString());
            }
        });
    }

    private static String displayNameOf(Activity act, Uri u) {
        try (Cursor c = act.getContentResolver().query(u, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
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
        String low = rel.toLowerCase(Locale.ROOT);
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
        try (FileOutputStream out = new FileOutputStream(dst)) {
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        }
        return true;
    }

    private static boolean isHeavyMobileTech(String spec) {
        String low = spec.toLowerCase(Locale.ROOT);
        return low.contains("rtglobalillumination") || low.contains("quint_rtgi") || low.contains("immerse_rtgi") ||
               low.contains("quint_ssr") || low.contains("ssr@") || low.contains("mxao") || low.contains("ppfx_ssdo");
    }

    private static boolean writePresetFile(File presetsDir, String base, InputStream in) throws IOException {
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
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
        return writeSafeFile(presetsDir, base, new ByteArrayInputStream(out.toString().getBytes("UTF-8")));
    }

    public static void importGraphicsMod(Activity act, Uri u, Callbacks cb) {
        if (act == null || u == null) return;
        String rootStr = cb != null ? cb.getReshadeDir() : null;
        File root = (rootStr != null && !rootStr.isEmpty())
                ? new File(rootStr) : new File(act.getExternalFilesDir(null), "reshade");
        File shadersDir = new File(root, "Shaders");
        File texturesDir = new File(root, "Textures");
        File presetsDir = new File(root, "Presets");
        shadersDir.mkdirs();
        texturesDir.mkdirs();
        presetsDir.mkdirs();

        String fname = displayNameOf(act, u);
        String lowName = fname.toLowerCase(Locale.ROOT);
        int nFx = 0, nTex = 0, nIni = 0;
        String firstPreset = "";

        try {
            if (lowName.endsWith(".zip")) {
                try (InputStream raw = act.getContentResolver().openInputStream(u);
                     ZipInputStream z = new ZipInputStream(new BufferedInputStream(raw))) {
                    ZipEntry ze;
                    while ((ze = z.getNextEntry()) != null) {
                        if (ze.isDirectory()) continue;
                        String name = ze.getName().replace('\\', '/');
                        while (name.startsWith("/")) name = name.substring(1);
                        String low = name.toLowerCase(Locale.ROOT);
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
                try (InputStream in = act.getContentResolver().openInputStream(u)) {
                    if (in != null && writeSafeFile(shadersDir, fname, in)) nFx++;
                }
            } else if (lowName.endsWith(".ini")) {
                try (InputStream in = act.getContentResolver().openInputStream(u)) {
                    if (in != null && writePresetFile(presetsDir, fname, in)) {
                        nIni++;
                        firstPreset = fname;
                    }
                }
            } else if (lowName.endsWith(".png") || lowName.endsWith(".dds") ||
                       lowName.endsWith(".jpg") || lowName.endsWith(".jpeg")) {
                try (InputStream in = act.getContentResolver().openInputStream(u)) {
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
            if (cb != null) cb.onGfxModImported(0, summary);
        } catch (Exception e) {
            Log.w(TAG, "Graphics mod import", e);
            if (cb != null) cb.onGfxModImported(2, e.getMessage() != null ? e.getMessage() : e.toString());
        }
    }
}
