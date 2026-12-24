package com.ps2recomp.android;

import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageInfo;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;

final class UpdateChecker {

    static final String UPDATE_URL =
            "https://raw.githubusercontent.com/PotatoRecomp/MotoGP08-PS2Recomp/refs/heads/main/update.json";
    static final String DEFAULT_DOWNLOAD_URL =
            "https://github.com/PotatoRecomp/MotoGP08-PS2Recomp/releases/latest";

    static final class Info {
        final long versionCode;
        final String versionName;
        final String url;
        final String notesEn;
        final String notesId;

        Info(long versionCode, String versionName, String url, String notesEn, String notesId) {
            this.versionCode = versionCode;
            this.versionName = versionName;
            this.url = url;
            this.notesEn = notesEn;
            this.notesId = notesId;
        }
    }

    interface Callback {
        void onUpdateAvailable(Info info);
    }

    private static boolean checkedThisProcess;

    private UpdateChecker() {}

    static void checkOnce(Activity activity, Callback callback) {
        if (checkedThisProcess) return;
        checkedThisProcess = true;
        final Context app = activity.getApplicationContext();
        if (!isOnline(app)) return;
        final long installed = installedVersionCode(app);
        if (installed <= 0) return;
        Thread t = new Thread(() -> {
            Info info = fetch();
            if (info == null || info.versionCode <= installed) return;
            activity.runOnUiThread(() -> {
                if (!activity.isFinishing() && !activity.isDestroyed()) {
                    callback.onUpdateAvailable(info);
                }
            });
        }, "MotoGP08-UpdateCheck");
        t.setDaemon(true);
        t.start();
    }

    private static boolean isOnline(Context ctx) {
        try {
            ConnectivityManager cm = (ConnectivityManager) ctx.getSystemService(Context.CONNECTIVITY_SERVICE);
            if (cm == null) return false;
            Network n = cm.getActiveNetwork();
            if (n == null) return false;
            NetworkCapabilities caps = cm.getNetworkCapabilities(n);
            return caps != null && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static long installedVersionCode(Context ctx) {
        try {
            PackageInfo pi = ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), 0);
            return pi.getLongVersionCode();
        } catch (Throwable ignored) {
            return -1;
        }
    }

    private static Info fetch() {
        HttpURLConnection conn = null;
        try {
            conn = (HttpURLConnection) new URL(UPDATE_URL).openConnection();
            conn.setConnectTimeout(5000);
            conn.setReadTimeout(5000);
            conn.setUseCaches(false);
            conn.setRequestProperty("Cache-Control", "no-cache");
            if (conn.getResponseCode() != HttpURLConnection.HTTP_OK) return null;
            ByteArrayOutputStream buf = new ByteArrayOutputStream();
            try (InputStream in = conn.getInputStream()) {
                byte[] b = new byte[4096];
                int n;
                while ((n = in.read(b)) > 0 && buf.size() < 64 * 1024) buf.write(b, 0, n);
            }
            JSONObject o = new JSONObject(new String(buf.toByteArray(), StandardCharsets.UTF_8));
            long code = o.optLong("versionCode", -1);
            if (code <= 0) return null;
            String url = o.optString("url", DEFAULT_DOWNLOAD_URL);
            if (!url.startsWith("https://")) url = DEFAULT_DOWNLOAD_URL;
            JSONObject notes = o.optJSONObject("notes");
            String en = notes != null ? notes.optString("en", "") : "";
            String id = notes != null ? notes.optString("id", en) : "";
            return new Info(code, o.optString("versionName", ""), url, en, id);
        } catch (Throwable ignored) {
            return null;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }
}
