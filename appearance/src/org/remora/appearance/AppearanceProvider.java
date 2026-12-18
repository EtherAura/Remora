package org.remora.appearance;

import android.app.WallpaperManager;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.provider.Settings;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

public final class AppearanceProvider extends ContentProvider {
    private static final String THEME = "theme_customization_overlay_packages";
    private static final String PALETTE = "android.theme.customization.system_palette";
    private static final String SOURCE = "android.theme.customization.color_source";
    private static final int HOME = WallpaperManager.FLAG_SYSTEM;
    private static final int MAX_WALLPAPER_BYTES = 16 * 1024 * 1024;

    static SharedPreferences preferences(Context context) {
        return context.getSharedPreferences("appearance", Context.MODE_PRIVATE);
    }

    private static void requireShell() {
        int caller = Binder.getCallingUid();
        if (caller != Process.SHELL_UID && caller != Process.ROOT_UID) {
            throw new SecurityException("Only the Remora ADB shell can send appearance updates");
        }
    }

    @Override
    public boolean onCreate() { return true; }

    private File incoming() {
        return new File(getContext().getCacheDir(), "incoming-wallpaper");
    }

    @Override
    public synchronized ParcelFileDescriptor openFile(Uri uri, String mode)
            throws FileNotFoundException {
        requireShell();
        if (!"/wallpaper".equals(uri.getPath()) || !"w".equals(mode)
                || !preferences(getContext()).getBoolean("enabled", false)) {
            throw new FileNotFoundException("Wallpaper sync is disabled or the request is invalid");
        }
        return ParcelFileDescriptor.open(incoming(), ParcelFileDescriptor.MODE_CREATE
                | ParcelFileDescriptor.MODE_TRUNCATE | ParcelFileDescriptor.MODE_WRITE_ONLY);
    }

    @Override
    public synchronized Bundle call(String method, String arg, Bundle extras) {
        requireShell();
        long identity = Binder.clearCallingIdentity();
        try {
            SharedPreferences prefs = preferences(getContext());
            if (!prefs.getBoolean("enabled", false)) return result("disabled");
            WallpaperManager wallpaper = WallpaperManager.getInstance(getContext());
            if ("status".equals(method)) return status(prefs, wallpaper);
            if (!"apply".equals(method) || extras == null) return result("invalid_request");

            String digest = extras.getString("wallpaper", "");
            String accent = extras.getString("accent", "");
            if ((!digest.isEmpty() && !digest.matches("[a-f0-9]{64}"))
                    || (!accent.isEmpty() && !accent.matches("[a-f0-9]{6}"))) {
                return result("invalid_request");
            }
            if (!digest.isEmpty()) applyWallpaper(prefs, wallpaper, digest);
            if (!accent.isEmpty()) applyAccent(accent);
            return status(prefs, wallpaper);
        } catch (IOException | JSONException | NoSuchAlgorithmException | SecurityException e) {
            android.util.Log.w("RemoraAppearance", "Appearance update failed", e);
            return result("apply_failed");
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }

    private static Bundle result(String status) {
        Bundle response = new Bundle();
        response.putString("status", status);
        response.putString("transfer", "single_process");
        return response;
    }

    private Bundle status(SharedPreferences prefs, WallpaperManager wallpaper) throws JSONException {
        Bundle response = result("ready");
        JSONObject theme = currentTheme();
        response.putString("wallpaper", appliedWallpaper(prefs, wallpaper));
        response.putString("accent", "preset".equals(theme.optString(SOURCE))
                ? theme.optString(PALETTE).replaceFirst("^#", "") : "");
        return response;
    }

    private String appliedWallpaper(SharedPreferences prefs, WallpaperManager wallpaper) {
        return prefs.getInt("wallpaper_id", 0) == wallpaper.getWallpaperId(HOME)
                ? prefs.getString("wallpaper_digest", "") : "";
    }

    private void applyWallpaper(SharedPreferences prefs, WallpaperManager wallpaper, String digest)
            throws IOException, NoSuchAlgorithmException {
        File file = incoming();
        if (digest.equals(appliedWallpaper(prefs, wallpaper))) {
            file.delete();
            return;
        }
        try (FileInputStream input = new FileInputStream(file)) {
            if (input.getChannel().size() > MAX_WALLPAPER_BYTES)
                throw new IOException("Invalid wallpaper size");
            byte[] image = input.readNBytes(MAX_WALLPAPER_BYTES + 1);
            if (image.length == 0 || image.length > MAX_WALLPAPER_BYTES)
                throw new IOException("Invalid wallpaper size");
            byte[] hash = MessageDigest.getInstance("SHA-256").digest(image);
            if (!digest.equals(java.util.HexFormat.of().formatHex(hash))) {
                throw new IOException("Incomplete wallpaper transfer");
            }
            int id = wallpaper.setStream(new ByteArrayInputStream(image), null, false, HOME);
            if (id <= 0) throw new IOException("Android rejected the wallpaper");
            if (!prefs.edit().putInt("wallpaper_id", id).putString("wallpaper_digest", digest).commit()) {
                throw new IOException("Could not record the applied wallpaper");
            }
        } finally {
            file.delete();
        }
    }

    private JSONObject currentTheme() throws JSONException {
        String value = Settings.Secure.getString(getContext().getContentResolver(), THEME);
        return value == null || value.isEmpty() ? new JSONObject() : new JSONObject(value);
    }

    private void applyAccent(String color) throws JSONException, IOException {
        JSONObject theme = currentTheme();
        if (color.equalsIgnoreCase(theme.optString(PALETTE)) && "preset".equals(theme.optString(SOURCE))) {
            return;
        }
        theme.put(PALETTE, color);
        theme.put(SOURCE, "preset");
        theme.remove("android.theme.customization.color_index");
        theme.put("_applied_timestamp", System.currentTimeMillis());
        if (!Settings.Secure.putString(getContext().getContentResolver(), THEME, theme.toString())) {
            throw new IOException("Could not write the Android accent");
        }
    }

    @Override public Cursor query(Uri uri, String[] p, String s, String[] a, String o) { return null; }
    @Override public String getType(Uri uri) { return null; }
    @Override public Uri insert(Uri uri, ContentValues values) { return null; }
    @Override public int delete(Uri uri, String selection, String[] args) { return 0; }
    @Override public int update(Uri uri, ContentValues values, String selection, String[] args) { return 0; }
}
