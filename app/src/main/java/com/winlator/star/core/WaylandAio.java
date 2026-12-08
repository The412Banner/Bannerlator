package com.winlator.star.core;

import android.content.Context;
import android.util.Log;

import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.security.MessageDigest;

/**
 * The bundled Wayland game driver: Banners-AIO Turnip built for Wayland (one driver for every Adreno
 * 6xx / 7xx / 710-722 / 8xx, current Mesa with Wayland colour management, so HDR10 works). It replaced
 * the eight Wayland Turnip variants the Proton layers carry: every "Bundled ..." choice and the
 * fallback when the adapter cannot run (System / Qualcomm driver) now resolve to it.
 *
 * Ships inside the APK under {@value #ASSET_DIR} ({@value #LIB_NAME}, {@value #LIBDRM_NAME},
 * {@value #META_NAME} from the Banners-Turnip "Banners-AIO-Wayland" zip). Installed on first use to
 * <pre>
 *   files/wayland_aio/&lt;first 12 hex of the library's sha256&gt;/
 *       libvulkan_freedreno.so, libdrm.so, meta.json   the assets
 *       icd.json                                        generated; library_path = the .so's ABSOLUTE path
 * </pre>
 * the same layout as an imported Wayland game driver ({@code WaylandGameDriverManager}), handed to the
 * Proton through {@code BANNER_WAYLAND_VK_ICD}. A new asset lands in a new folder; older ones are removed.
 */
public final class WaylandAio {
    private WaylandAio() {}

    private static final String TAG = "WaylandAio";

    public static final String ASSET_DIR = "wayland/aio";
    public static final String LIB_NAME = "libvulkan_freedreno.so";
    public static final String LIBDRM_NAME = "libdrm.so";
    public static final String META_NAME = "meta.json";
    public static final String ICD_NAME = "icd.json";
    public static final String DIR_NAME = "wayland_aio";

    private static String cachedIcdPath;
    private static String cachedVersion;

    /** The build's name from its meta.json, e.g. "Banners-AIO (all SoC) v27.0.0-20261207-r4-Wayland" ("" when unreadable). */
    public static synchronized String version(Context context) {
        if (cachedVersion == null) {
            String v = "";
            try {
                v = new JSONObject(FileUtils.readString(context, ASSET_DIR + "/" + META_NAME)).optString("name", "");
            } catch (Exception ignored) {}
            cachedVersion = v;
        }
        return cachedVersion;
    }

    /** Whether the APK carries the bundled driver at all (cheap; no install). */
    public static boolean isBundled(Context context) {
        try (InputStream in = context.getAssets().open(ASSET_DIR + "/" + LIB_NAME)) {
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    /**
     * Install the bundled driver if this APK's copy isn't in place yet and return its icd.json's absolute
     * path, or null when the APK carries none or the install failed (logged). File I/O on the first call
     * per process: call it off the UI thread (the launch path already is).
     */
    public static synchronized String ensureInstalled(Context context) {
        if (cachedIcdPath != null && new File(cachedIcdPath).isFile()) return cachedIcdPath;
        File root = new File(context.getFilesDir(), DIR_NAME);
        try {
            String id = assetId(context);
            if (id == null) return null;
            File dir = new File(root, id);
            File lib = new File(dir, LIB_NAME);
            File icd = new File(dir, ICD_NAME);
            if (!lib.isFile() || !icd.isFile()) {
                if (!root.isDirectory() && !root.mkdirs()) throw new IOException("cannot create " + root);
                File tmp = new File(root, ".tmp-" + System.currentTimeMillis());
                FileUtils.delete(tmp);
                if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
                try {
                    for (String name : new String[]{LIB_NAME, LIBDRM_NAME, META_NAME}) {
                        File out = new File(tmp, name);
                        try (InputStream in = context.getAssets().open(ASSET_DIR + "/" + name);
                             OutputStream os = new FileOutputStream(out)) {
                            byte[] buf = new byte[1 << 16];
                            int r;
                            while ((r = in.read(buf)) > 0) os.write(buf, 0, r);
                        } catch (IOException e) {
                            if (name.equals(LIB_NAME)) throw e;
                            continue; // libdrm.so / meta.json are optional
                        }
                        // The guest dlopen()s the libraries by absolute path: readable + executable for the app's uid.
                        out.setReadable(true, false);
                        out.setExecutable(true, false);
                    }
                    writeIcd(new File(tmp, ICD_NAME), lib);
                    FileUtils.delete(dir);
                    if (!tmp.renameTo(dir)) throw new IOException("cannot move into " + dir);
                } finally {
                    FileUtils.delete(tmp);
                }
                Log.i(TAG, "installed the bundled Wayland driver " + version(context) + " (" + id + ") -> " + dir);
            }
            File[] old = root.listFiles();
            if (old != null) for (File f : old) if (!f.getName().equals(id)) FileUtils.delete(f);
            cachedIcdPath = icd.getAbsolutePath();
            return cachedIcdPath;
        } catch (Exception e) {
            Log.e(TAG, "could not install the bundled Wayland driver", e);
            return null;
        }
    }

    /** Plain slashes, as WaylandGameDriverManager writes them, so winewayland can pin the library. */
    private static void writeIcd(File icd, File lib) throws Exception {
        JSONObject body = new JSONObject();
        body.put("library_path", lib.getAbsolutePath());
        body.put("api_version", "1.4.0");
        JSONObject manifest = new JSONObject();
        manifest.put("file_format_version", "1.0.0");
        manifest.put("ICD", body);
        if (!FileUtils.writeString(icd, manifest.toString(2).replace("\\/", "/")))
            throw new IOException("cannot write icd.json");
    }

    private static String assetId(Context context) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        try (InputStream in = context.getAssets().open(ASSET_DIR + "/" + LIB_NAME)) {
            byte[] buf = new byte[1 << 16];
            int r;
            while ((r = in.read(buf)) > 0) md.update(buf, 0, r);
        } catch (IOException e) {
            Log.w(TAG, "no bundled Wayland driver (" + ASSET_DIR + "/" + LIB_NAME + ")");
            return null;
        }
        StringBuilder sb = new StringBuilder();
        byte[] d = md.digest();
        for (int i = 0; i < 6; i++) sb.append(String.format("%02x", d[i] & 0xff));
        return sb.toString();
    }
}
