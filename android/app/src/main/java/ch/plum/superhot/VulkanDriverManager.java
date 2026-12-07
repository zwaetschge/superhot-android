package ch.plum.superhot;

import android.content.Context;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;

import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Manages Custom Vulkan Driver import (Adrenotools .zip with meta.json + .so, or raw .so),
 * storage in app-private files/drivers/, mode selection (Auto / Bundled Turnip / System / Custom),
 * and diagnostic reporting.
 */
final class VulkanDriverManager {
    static final String MODE_AUTO   = "auto";
    static final String MODE_TURNIP = "turnip";
    static final String MODE_SYSTEM = "system";
    static final String MODE_CUSTOM = "custom";

    private static final String PREF_MODE = "vk_driver_mode";
    private static final String PREF_DIR  = "vk_driver_dir";
    private static final String PREF_LIB  = "vk_driver_lib";
    private static final String PREF_NAME = "vk_driver_name";

    static final class Config {
        final String mode;
        final String dir;
        final String lib;
        final String name;
        Config(String mode, String dir, String lib, String name) {
            this.mode = mode;
            this.dir = dir;
            this.lib = lib;
            this.name = name;
        }
    }

    static final class Option {
        final String mode;
        final String label;
        Option(String mode, String label) {
            this.mode = mode;
            this.label = label;
        }
    }

    static File driversRoot(Context ctx) {
        return new File(ctx.getFilesDir(), "drivers");
    }

    static File tempDir(Context ctx) {
        File d = new File(ctx.getCacheDir(), "adrenotools_tmp");
        d.mkdirs();
        return d;
    }

    static boolean hasBundledTurnip(Context ctx) {
        String nat = ctx.getApplicationInfo().nativeLibraryDir;
        if (nat == null || nat.isEmpty()) return false;
        File f = new File(nat, "libvulkan_turnip.so");
        return f.isFile() && f.length() > 0;
    }

    static Config load(Context ctx, String prefsName) {
        SharedPreferences p = ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE);
        String mode = p.getString(PREF_MODE, MODE_AUTO);
        String dir = p.getString(PREF_DIR, "");
        String lib = p.getString(PREF_LIB, "");
        String name = p.getString(PREF_NAME, "");
        if (!dir.isEmpty() && !lib.isEmpty()) {
            File f = new File(dir, lib);
            if (!f.isFile() || f.length() == 0) {
                dir = "";
                lib = "";
                name = "";
                if (MODE_CUSTOM.equals(mode)) mode = MODE_AUTO;
            }
        } else if (MODE_CUSTOM.equals(mode)) {
            mode = MODE_AUTO;
        }
        if (MODE_TURNIP.equals(mode) && !hasBundledTurnip(ctx)) {
            mode = MODE_AUTO;
        }
        return new Config(mode, dir, lib, name);
    }

    static boolean hasCustomDriver(Config c) {
        return c != null && !c.dir.isEmpty() && !c.lib.isEmpty() && new File(c.dir, c.lib).isFile();
    }

    static void setMode(Context ctx, String prefsName, String mode) {
        ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE)
            .edit().putString(PREF_MODE, mode).apply();
    }

    static void removeCustomDriver(Context ctx, String prefsName) {
        deleteRecursive(driversRoot(ctx));
        SharedPreferences p = ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE);
        String cur = p.getString(PREF_MODE, MODE_AUTO);
        SharedPreferences.Editor ed = p.edit()
            .remove(PREF_DIR)
            .remove(PREF_LIB)
            .remove(PREF_NAME);
        if (MODE_CUSTOM.equals(cur)) ed.putString(PREF_MODE, MODE_AUTO);
        ed.apply();
    }

    static List<Option> buildOptions(Context ctx, Config cfg) {
        List<Option> opts = new ArrayList<>();
        opts.add(new Option(MODE_AUTO, ctx.getString(R.string.vk_mode_auto)));
        if (hasBundledTurnip(ctx)) {
            opts.add(new Option(MODE_TURNIP, ctx.getString(R.string.vk_mode_turnip)));
        }
        opts.add(new Option(MODE_SYSTEM, ctx.getString(R.string.vk_mode_system)));
        if (hasCustomDriver(cfg)) {
            String nm = cfg.name.isEmpty() ? cfg.lib : cfg.name;
            opts.add(new Option(MODE_CUSTOM, ctx.getString(R.string.vk_mode_custom, nm)));
        }
        return opts;
    }

    static String describeActive(Context ctx, Config cfg) {
        if (MODE_CUSTOM.equals(cfg.mode) && hasCustomDriver(cfg)) {
            String nm = cfg.name.isEmpty() ? cfg.lib : cfg.name;
            return "Custom (" + nm + ") [" + new File(cfg.dir, cfg.lib).getAbsolutePath() + "]";
        }
        if (MODE_TURNIP.equals(cfg.mode) && hasBundledTurnip(ctx)) {
            return "Bundled Turnip";
        }
        if (MODE_SYSTEM.equals(cfg.mode)) {
            return "System";
        }
        return hasBundledTurnip(ctx) ? "Auto (Adreno 6xx -> Turnip, else System)" : "Auto (System)";
    }

    static String importFromUri(Context ctx, String prefsName, Uri uri) throws Exception {
        String displayName = queryDisplayName(ctx, uri);
        if (displayName == null || displayName.isEmpty()) displayName = "driver";

        File stage = new File(driversRoot(ctx), "staging_" + System.currentTimeMillis());
        File target = new File(driversRoot(ctx), "active");
        deleteRecursive(stage);
        if (!stage.mkdirs()) throw new java.io.IOException("mkdir failed");

        try {
            byte[] magic = new byte[4];
            int mn;
            try (InputStream is = ctx.getContentResolver().openInputStream(uri)) {
                if (is == null) throw new java.io.IOException("openInputStream returned null");
                mn = readFully(is, magic);
            }
            if (mn < 4) throw new java.io.IOException(ctx.getString(R.string.vk_err_invalid_driver));

            boolean isZip = (magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4);
            boolean isElf = (magic[0] == 0x7F && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');

            String driverName;
            String libraryName;

            if (isElf) {
                String safeLib = sanitizeFileName(displayName);
                if (!safeLib.toLowerCase(Locale.ROOT).endsWith(".so")) safeLib = safeLib + ".so";
                File outSo = new File(stage, safeLib);
                try (InputStream is = ctx.getContentResolver().openInputStream(uri);
                     FileOutputStream fos = new FileOutputStream(outSo)) {
                    copyStream(is, fos);
                }
                outSo.setReadable(true, false);
                outSo.setExecutable(true, false);
                libraryName = safeLib;
                driverName = safeLib.endsWith(".so") ? safeLib.substring(0, safeLib.length() - 3) : safeLib;
            } else if (isZip) {
                String metaJsonStr = null;
                List<String> extractedSos = new ArrayList<>();
                try (InputStream is = ctx.getContentResolver().openInputStream(uri);
                     ZipInputStream zis = new ZipInputStream(new BufferedInputStream(is, 65536))) {
                    ZipEntry ze;
                    while ((ze = zis.getNextEntry()) != null) {
                        if (ze.isDirectory()) continue;
                        String raw = ze.getName().replace('\\', '/');
                        if (raw.contains("..") || raw.startsWith("__MACOSX/")) continue;
                        String base = raw.contains("/") ? raw.substring(raw.lastIndexOf('/') + 1) : raw;
                        if (base.isEmpty()) continue;
                        if (base.equalsIgnoreCase("meta.json")) {
                            ByteArrayOutputStream baos = new ByteArrayOutputStream();
                            copyStream(zis, baos);
                            metaJsonStr = new String(baos.toByteArray(), StandardCharsets.UTF_8);
                        } else if (base.toLowerCase(Locale.ROOT).endsWith(".so")) {
                            File outSo = new File(stage, base);
                            try (FileOutputStream fos = new FileOutputStream(outSo)) {
                                copyStream(zis, fos);
                            }
                            if (isElfFile(outSo)) {
                                outSo.setReadable(true, false);
                                outSo.setExecutable(true, false);
                                extractedSos.add(base);
                            } else {
                                outSo.delete();
                            }
                        }
                    }
                }
                if (extractedSos.isEmpty()) {
                    throw new java.io.IOException(ctx.getString(R.string.vk_err_invalid_driver));
                }
                String metaName = "";
                String metaLib = "";
                if (metaJsonStr != null && !metaJsonStr.trim().isEmpty()) {
                    try {
                        JSONObject jo = new JSONObject(metaJsonStr);
                        metaName = jo.optString("name", "").trim();
                        metaLib = jo.optString("libraryName", "").trim();
                    } catch (Throwable ignored) {}
                }
                if (!metaLib.isEmpty() && new File(stage, metaLib).isFile()) {
                    libraryName = metaLib;
                } else {
                    String pick = extractedSos.get(0);
                    for (String s : extractedSos) {
                        if (s.toLowerCase(Locale.ROOT).contains("vulkan")) {
                            pick = s;
                            break;
                        }
                    }
                    libraryName = pick;
                }
                driverName = !metaName.isEmpty() ? metaName : stripExt(displayName);
            } else {
                throw new java.io.IOException(ctx.getString(R.string.vk_err_invalid_driver));
            }

            deleteRecursive(target);
            if (!stage.renameTo(target)) {
                throw new java.io.IOException("rename failed");
            }
            ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE).edit()
                .putString(PREF_MODE, MODE_CUSTOM)
                .putString(PREF_DIR, target.getAbsolutePath())
                .putString(PREF_LIB, libraryName)
                .putString(PREF_NAME, driverName)
                .apply();
            return driverName;
        } catch (Throwable t) {
            deleteRecursive(stage);
            throw (t instanceof Exception) ? (Exception) t : new Exception(t);
        }
    }

    private static boolean isElfFile(File f) {
        if (!f.isFile() || f.length() < 16) return false;
        byte[] b = new byte[4];
        try (FileInputStream fis = new FileInputStream(f)) {
            return readFully(fis, b) == 4 && b[0] == 0x7F && b[1] == 'E' && b[2] == 'L' && b[3] == 'F';
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static int readFully(InputStream is, byte[] buf) throws Exception {
        int off = 0;
        while (off < buf.length) {
            int n = is.read(buf, off, buf.length - off);
            if (n <= 0) break;
            off += n;
        }
        return off;
    }

    private static void copyStream(InputStream is, java.io.OutputStream os) throws Exception {
        byte[] buf = new byte[65536];
        int n;
        while ((n = is.read(buf)) > 0) os.write(buf, 0, n);
    }

    private static String queryDisplayName(Context ctx, Uri uri) {
        try (Cursor c = ctx.getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0 && !c.isNull(idx)) return c.getString(idx);
            }
        } catch (Throwable ignored) {}
        String lp = uri.getLastPathSegment();
        if (lp == null) return "";
        int slash = lp.lastIndexOf('/');
        return slash >= 0 ? lp.substring(slash + 1) : lp;
    }

    private static String sanitizeFileName(String s) {
        String out = s.replaceAll("[^A-Za-z0-9._-]", "_");
        return out.isEmpty() ? "libvulkan_custom.so" : out;
    }

    private static String stripExt(String s) {
        int dot = s.lastIndexOf('.');
        return dot > 0 ? s.substring(0, dot) : s;
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) {
                for (File k : kids) deleteRecursive(k);
            }
        }
        f.delete();
    }
}
