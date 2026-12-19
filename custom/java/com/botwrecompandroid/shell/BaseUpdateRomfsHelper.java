package com.botwrecompandroid.shell;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Helper for selecting, validating, and merging/layering an extracted BotW v1.9.0 update folder
 * on top of an installed Base (v1.0.0/v1.6.0/v1.8.2) dump or full merged v1.9.0 dump.
 */
public final class BaseUpdateRomfsHelper {
    private static final String TAG = "BOTWRecompUpdate";
    public static final int REQ_GAME_UPDATE_DIR = 0x4c55;

    public interface HostBridge {
        void setImportInPlace(boolean inPlace);
        boolean isImportInPlace();
        void nativeImportLooking();
        void nativeImportDone(int result);
        void nativeImportDetail(String what);
        int nativeGameVersion(byte[] head);
        String nativeImportBegin(String name, int version);
        void nativeImportProgress(long copied, long total);
        String nativeFindBaseForV190();
        boolean nativeCheckLayeredDirs(int version, String baseDir, String updDir);
        boolean nativeCheckMergedRomfs(int version, String basePath, String[] updPaths, String versionTxt);
        boolean nativeCheckRomfs(int version, String[] paths, String versionTxt);
        String nativeBuildRomfs(String[] paths, long[] sizes);
        String nativeMergeRomfs(String basePath, String[] updPaths, long[] updSizes);

        void scanTree(Uri tree);
        boolean hasExefs();
        boolean hasRomfsDir();
        boolean hasRomfsImage();
        boolean sawPackages();
        String getExefsMainDocId(Uri tree);
        String getRomfsDirDocId();
        long getExefsTotalBytes(Uri tree);
        void copyExefs(Uri tree, File dstDir) throws IOException;
        void resetProgress(long totalBytes);
        void reportProgressComplete();
        void importImageV190(Uri tree) throws IOException;

        void listRomfsFiles(Uri tree) throws IOException;
        int getListedTwiceCount();
        String[] getRomfsPathsArray();
        long[] getRomfsSizesArray();
        long getRomfsTotalBytes();
        String readRomfsVersionTxt(Uri tree);
        void clearRomfsLists();
        void closeRomfsClient();
        String getRomfsOpenError();
        String documentPath(String docId);
    }

    private BaseUpdateRomfsHelper() {}

    public static void requestAllFilesAccess(Activity act) {
        if (act == null || Build.VERSION.SDK_INT < 30 || Environment.isExternalStorageManager()) return;
        act.runOnUiThread(() -> {
            try {
                act.startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        Uri.parse("package:" + act.getPackageName())));
            } catch (Exception e) {
                try {
                    act.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                } catch (Exception e2) {
                    Log.e(TAG, "all files access page: " + e2);
                }
            }
        });
    }

    public static void pickGameUpdateFolder(Activity act, HostBridge host) {
        if (act == null) return;
        host.setImportInPlace(false);
        act.runOnUiThread(() -> {
            try {
                act.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_GAME_UPDATE_DIR);
            } catch (Exception e) {
                Log.e(TAG, "update folder picker: " + e);
                host.nativeImportDone(1);
            }
        });
    }

    public static void pickGameUpdateFolderInPlace(Activity act, HostBridge host) {
        if (act == null) return;
        if (Build.VERSION.SDK_INT >= 30 && !Environment.isExternalStorageManager()) {
            requestAllFilesAccess(act);
            host.nativeImportDetail("Allow BOTWRecompAndroid to access all files (the page Android just opened), then choose the folder again");
            host.nativeImportDone(5);
            return;
        }
        pickGameUpdateFolder(act, host);
        host.setImportInPlace(true);
    }

    public static void importGameUpdate(Activity act, Uri tree, HostBridge host) {
        int result;
        host.nativeImportLooking();
        try {
            host.scanTree(tree);
            if (!host.hasExefs() || (!host.hasRomfsDir() && !host.hasRomfsImage())) {
                host.nativeImportDone(host.sawPackages() ? 3 : 2);
                return;
            }
            byte[] head = new byte[0x48];
            String mainDocId = host.getExefsMainDocId(tree);
            if (mainDocId == null) {
                host.nativeImportDone(2);
                return;
            }
            try (InputStream in = act.getContentResolver().openInputStream(
                    DocumentsContract.buildDocumentUriUsingTree(tree, mainDocId))) {
                if (in == null) throw new IOException("Could not open exefs/main");
                int got = 0;
                for (int r; got < head.length && (r = in.read(head, got, head.length - got)) > 0; ) got += r;
            }
            int version = host.nativeGameVersion(head);
            if (version != 190) {
                String vs = version == 100 ? "v1.0.0" : version == 160 ? "v1.6.0" : version == 182 ? "v1.8.2" : "unknown version";
                host.nativeImportDetail("Selected folder is BotW " + vs + ", not an extracted v1.9.0 update.");
                host.nativeImportDone(7);
                return;
            }
            if (!host.hasRomfsDir() && host.hasRomfsImage()) {
                host.importImageV190(tree);
                return;
            }

            host.listRomfsFiles(tree);
            if (host.getListedTwiceCount() > 0) {
                Log.w(TAG, "the file provider listed " + host.getListedTwiceCount() + " entries twice: once each kept");
            }
            String[] updPaths = host.getRomfsPathsArray();
            long[] updSizes = host.getRomfsSizesArray();
            String versionTxt = host.readRomfsVersionTxt(tree);
            String basePath = host.nativeFindBaseForV190();

            if (basePath == null || basePath.isEmpty()) {
                if (!host.nativeCheckRomfs(190, updPaths, versionTxt)) {
                    host.clearRomfsLists();
                    host.nativeImportDetail("No Base game (v1.0.0, v1.6.0, or v1.8.2) found — select your Base game folder first, or select a fully merged v1.9.0 dump.");
                    host.nativeImportDone(8);
                    return;
                }
                long romfsBytes = host.getRomfsTotalBytes();
                String name = DocumentsContract.getTreeDocumentId(tree);
                File games = new File(host.nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), 190));
                host.resetProgress(Math.addExact(romfsBytes, host.getExefsTotalBytes(tree)));
                host.copyExefs(tree, new File(games, "exefs"));
                host.reportProgressComplete();
                if (host.isImportInPlace()) {
                    String romfsDocId = host.getRomfsDirDocId();
                    String at = host.documentPath(romfsDocId);
                    host.clearRomfsLists();
                    if (at == null || !new File(at, "System/Version.txt").canRead()) {
                        host.nativeImportDetail("this folder can't be used in place (" + (at == null ? romfsDocId : at)
                                + "): choose Copy them, or a folder on the phone's storage");
                        host.nativeImportDone(5);
                        return;
                    }
                    try (OutputStream o = new FileOutputStream(new File(games, "romfs.link"))) {
                        o.write((at + "\n").getBytes(StandardCharsets.UTF_8));
                    }
                    host.nativeImportDone(0);
                    return;
                }
                String failed;
                try {
                    failed = host.nativeBuildRomfs(updPaths, updSizes);
                } finally {
                    host.closeRomfsClient();
                }
                host.clearRomfsLists();
                if (failed != null) {
                    String openErr = host.getRomfsOpenError();
                    if (openErr != null) host.nativeImportDetail(failed + " - " + openErr);
                    host.nativeImportDone(5);
                    return;
                }
                host.nativeImportDone(0);
                return;
            }

            String romfsDocId = host.getRomfsDirDocId();
            String updAt = host.isImportInPlace() ? host.documentPath(romfsDocId) : null;
            boolean layeredInPlace = host.isImportInPlace() && new File(basePath).isDirectory() && updAt != null
                    && new File(updAt).isDirectory() && new File(updAt, "Pack").isDirectory();
            if (layeredInPlace) {
                if (!host.nativeCheckLayeredDirs(190, basePath, updAt)) {
                    host.clearRomfsLists();
                    host.nativeImportDone(6);
                    return;
                }
                String name = DocumentsContract.getTreeDocumentId(tree);
                File games = new File(host.nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), 190));
                host.resetProgress(host.getExefsTotalBytes(tree));
                host.copyExefs(tree, new File(games, "exefs"));
                host.reportProgressComplete();
                try (OutputStream o = new FileOutputStream(new File(games, "romfs.link"))) {
                    o.write((basePath + "\n").getBytes(StandardCharsets.UTF_8));
                }
                try (OutputStream o = new FileOutputStream(new File(games, "romfs.update.link"))) {
                    o.write((updAt + "\n").getBytes(StandardCharsets.UTF_8));
                }
                host.clearRomfsLists();
                Log.i(TAG, "game data layered in place: base=" + basePath + " update=" + updAt);
                host.nativeImportDone(0);
                return;
            }

            if (!host.nativeCheckMergedRomfs(190, basePath, updPaths, versionTxt)) {
                host.clearRomfsLists();
                host.nativeImportDone(6);
                return;
            }
            long updBytes = host.getRomfsTotalBytes();
            String name = DocumentsContract.getTreeDocumentId(tree);
            File games = new File(host.nativeImportBegin(name.substring(name.lastIndexOf(':') + 1), 190));
            host.resetProgress(Math.addExact(updBytes, host.getExefsTotalBytes(tree)));
            host.copyExefs(tree, new File(games, "exefs"));
            host.reportProgressComplete();
            String failed;
            try {
                failed = host.nativeMergeRomfs(basePath, updPaths, updSizes);
            } finally {
                host.closeRomfsClient();
            }
            host.clearRomfsLists();
            if (failed != null) {
                String openErr = host.getRomfsOpenError();
                if (openErr != null) host.nativeImportDetail(failed + " - " + openErr);
                Log.e(TAG, "merged v1.9.0 image: " + failed);
                host.nativeImportDone(5);
                return;
            }
            result = 0;
        } catch (Exception e) {
            Log.e(TAG, "v1.9.0 update files: " + e);
            host.nativeImportDetail(e.getClass().getSimpleName() + (e.getMessage() != null ? ": " + e.getMessage() : ""));
            result = 5;
        }
        host.nativeImportDone(result);
    }
}
