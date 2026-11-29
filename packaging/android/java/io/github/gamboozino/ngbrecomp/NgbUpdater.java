package io.github.gamboozino.ngbrecomp;

import android.Manifest;
import android.app.AlertDialog;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.ProgressDialog;
import android.content.ClipData;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;
import java.io.*;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.*;
import org.json.JSONObject;

/** Release updater; network and archive verification never run on SDL's UI thread. */
final class NgbUpdater {
    private static final String REPO = "https://github.com/stevenmx2/ngbrecomp-mobile/releases/download/";
    private static final String FEED = "https://raw.githubusercontent.com/stevenmx2/ngbrecomp-mobile/updates/update.json";
    private static final String APK = "NinjaGaidenBlack-android-arm64.apk";
    private static final String CHANNEL = "ngb_updates";
    private static final int NOTIFICATION = 840;
    private static final long MAX_APK = 200L * 1024 * 1024;
    private final NgbActivity activity;
    private boolean resumed, started, checking, downloading, cancelled, installPending, prompted;
    private volatile boolean cancelDownload;
    private Update candidate;
    private File verified;
    private ProgressDialog progress;
    private int percent;

    NgbUpdater(NgbActivity activity) { this.activity = activity; }
    private static final class Update {
        final long code, size;
        final String tag, version, url, hash, notes;
        Update(JSONObject j) throws Exception {
            if (j.getInt("schema") != 1) throw new IOException("Unsupported update feed");
            tag = j.getString("tag");
            version = j.getString("versionName");
            code = j.getLong("versionCode");
            size = j.getLong("size");
            url = j.getString("url");
            hash = j.getString("sha256");
            notes = j.optString("notes");
            if (!tag.matches("build-[0-9]+-[0-9]+") || code < 1 || code > 2100000000L ||
                size < 1 || size > MAX_APK || !hash.matches("[0-9a-fA-F]{64}") ||
                !url.equals(REPO + tag + "/" + APK)) throw new IOException("Invalid update metadata");
        }
    }
    private long installed() throws Exception {
        return activity.getPackageManager().getPackageInfo(activity.getPackageName(), 0).getLongVersionCode();
    }
    private static HttpURLConnection connect(String address) throws Exception {
        URL url = new URL(address);
        for (int i = 0; i < 6; i++) {
            String host = url.getHost().toLowerCase(Locale.ROOT);
            if (!"https".equals(url.getProtocol()) || url.getUserInfo() != null ||
                (url.getPort() != -1 && url.getPort() != 443) ||
                !Arrays.asList("raw.githubusercontent.com", "github.com", "release-assets.githubusercontent.com",
                    "objects.githubusercontent.com").contains(host)) throw new IOException("Untrusted update host");
            HttpURLConnection c = (HttpURLConnection) url.openConnection();
            c.setConnectTimeout(15000); c.setReadTimeout(30000);
            c.setInstanceFollowRedirects(false);
            c.setRequestProperty("User-Agent", "NGB-Android");
            try {
                int status = c.getResponseCode();
                if (status == 200) return c;
                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    String location = c.getHeaderField("Location");
                    if (location == null) throw new IOException("Missing redirect");
                    url = new URL(url, location);
                    c.disconnect();
                    continue;
                }
                throw new IOException("Update server HTTP " + status);
            } catch (Exception e) { c.disconnect(); throw e; }
        }
        throw new IOException("Too many redirects");
    }
    private Update fetch() throws Exception {
        HttpURLConnection c = connect(FEED);
        try (InputStream in = c.getInputStream(); ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] buf = new byte[4096];
            for (int n; (n = in.read(buf)) != -1;) {
                if (out.size() + n > 65536) throw new IOException("Update feed too large");
                out.write(buf, 0, n);
            }
            return new Update(new JSONObject(new String(out.toByteArray(), StandardCharsets.UTF_8)));
        } finally { c.disconnect(); }
    }
    void resume() {
        resumed = true;
        if (!started) { started = true; check(false); }
        else if (installPending) { installPending = false; if (verified != null) showReady(); }
        else if (verified != null && !prompted) showReady();
        else if (candidate != null && !prompted && !downloading) showCandidate();
    }
    void pause() { resumed = false; }
    void check(boolean manual) {
        if (downloading) { if (manual) showProgress(); return; }
        if (verified != null) { if (manual) showReady(); return; }
        if (checking) return;
        checking = true;
        new Thread(() -> {
            try {
                Update update = fetch();
                boolean newer = update.code > installed();
                activity.runOnUiThread(() -> {
                    checking = false;
                    if (newer) { candidate = update; prompted = false; if (resumed) showCandidate(); }
                    else if (manual) message("Updates", "You're up to date.");
                });
            } catch (Exception e) {
                activity.runOnUiThread(() -> { checking = false; if (manual) message("Update check failed", e.getMessage()); });
            }
        }, "ngb-update-check").start();
    }
    private boolean canShow() { return resumed && !activity.isFinishing() && !activity.isDestroyed(); }
    private void message(String title, String body) {
        if (canShow()) new AlertDialog.Builder(activity).setTitle(title).setMessage(body).setPositiveButton("OK", null).show();
    }
    private void showCandidate() {
        if (!canShow() || candidate == null) return;
        prompted = true;
        Update u = candidate;
        new AlertDialog.Builder(activity).setTitle("Update available")
            .setMessage(u.version + "\n" + String.format(Locale.US, "%.1f MB", u.size / 1048576.0) + "\n\n" + u.notes)
            .setPositiveButton("Download", (d, w) -> download(u)).setNegativeButton("Later", null).show();
    }
    private void showProgress() {
        if (!canShow() || !downloading || (progress != null && progress.isShowing())) return;
        progress = new ProgressDialog(activity);
        progress.setTitle("Downloading update");
        progress.setProgressStyle(ProgressDialog.STYLE_HORIZONTAL);
        progress.setMax(100);
        progress.setProgress(percent);
        progress.setCancelable(false);
        progress.setButton(ProgressDialog.BUTTON_NEGATIVE, "Minimize", (d,w) -> {});
        progress.setButton(ProgressDialog.BUTTON_NEUTRAL, "Cancel", (d,w) -> cancelDownload = true);
        progress.show();
    }
    private void notifyProgress(String text, int value, boolean done) {
        try {
            if (Build.VERSION.SDK_INT >= 33 && activity.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) return;
            NotificationManager nm = activity.getSystemService(NotificationManager.class);
            nm.createNotificationChannel(new NotificationChannel(CHANNEL, "Game updates", NotificationManager.IMPORTANCE_LOW));
            Intent open = new Intent(activity, NgbActivity.class).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
            PendingIntent pi = PendingIntent.getActivity(activity, 0, open, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
            Notification.Builder b = new Notification.Builder(activity, CHANNEL).setSmallIcon(android.R.drawable.stat_sys_download)
                .setContentTitle("Ninja Gaiden Black").setContentText(text).setContentIntent(pi)
                .setOngoing(!done).setAutoCancel(done).setOnlyAlertOnce(true);
            if (!done) b.setProgress(100, value, false);
            nm.notify(NOTIFICATION, b.build());
        } catch (Exception ignored) {}
    }
    private static String hex(byte[] data) {
        StringBuilder s = new StringBuilder();
        for (byte v : data) s.append(String.format(Locale.ROOT, "%02x", v & 255));
        return s.toString();
    }
    private Set<String> signers(PackageInfo info) throws Exception {
        Set<String> result = new HashSet<>();
        if (info.signingInfo != null) for (Signature s : info.signingInfo.getApkContentsSigners())
            result.add(hex(MessageDigest.getInstance("SHA-256").digest(s.toByteArray())));
        return result;
    }
    private void verify(File file, Update u) throws Exception {
        PackageManager pm = activity.getPackageManager();
        PackageInfo current = pm.getPackageInfo(activity.getPackageName(), PackageManager.GET_SIGNING_CERTIFICATES);
        PackageInfo next = pm.getPackageArchiveInfo(file.getAbsolutePath(), PackageManager.GET_SIGNING_CERTIFICATES);
        if (next == null || !current.packageName.equals(next.packageName) ||
            next.getLongVersionCode() != u.code || u.code <= current.getLongVersionCode())
            throw new IOException("APK package or version mismatch");
        Set<String> expected = signers(current);
        if (expected.isEmpty() || !expected.equals(signers(next))) throw new IOException("APK signing certificate differs");
    }
    private void download(Update u) {
        if (downloading) return;
        downloading = true; cancelDownload = false; percent = 0; prompted = false;
        if (Build.VERSION.SDK_INT >= 33 && activity.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
            activity.requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 840);
        showProgress();
        new Thread(() -> {
            File dir = new File(activity.getCacheDir(), "updates");
            File part = new File(dir, "update.part.apk");
            File apk = new File(dir, "update.apk");
            try {
                if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("Cannot create update folder");
                HttpURLConnection c = connect(u.url);
                MessageDigest digest = MessageDigest.getInstance("SHA-256");
                long received = 0; int reported = -1;
                try (InputStream in = c.getInputStream(); OutputStream out = new BufferedOutputStream(new FileOutputStream(part))) {
                    byte[] buf = new byte[65536];
                    for (int n; (n = in.read(buf)) != -1;) {
                        if (cancelDownload) throw new InterruptedIOException("Cancelled");
                        received += n;
                        if (received > u.size) throw new IOException("Unexpected APK size");
                        out.write(buf,0,n); digest.update(buf,0,n);
                        int p = (int)(received * 100 / u.size);
                        if (p != reported) {
                            reported = p;
                            activity.runOnUiThread(() -> {
                                percent = p;
                                if (progress != null && progress.isShowing()) progress.setProgress(p);
                                notifyProgress("Downloading update: " + p + "%", p, false);
                            });
                        }
                    }
                } finally { c.disconnect(); }
                if (cancelDownload || received != u.size || !hex(digest.digest()).equalsIgnoreCase(u.hash))
                    throw new IOException("Incomplete or invalid APK");
                verify(part,u);
                if (apk.exists() && !apk.delete()) throw new IOException("Cannot replace old update");
                if (!part.renameTo(apk)) throw new IOException("Cannot save update");
                activity.runOnUiThread(() -> {
                    finishDownload(); verified = apk; prompted = false;
                    notifyProgress("Update verified. Open the game to install.", 100, true);
                    if (canShow()) showReady();
                });
            } catch (Exception e) {
                activity.runOnUiThread(() -> {
                    finishDownload();
                    activity.getSystemService(NotificationManager.class).cancel(NOTIFICATION);
                    if (!cancelDownload) message("Download failed", e.getMessage());
                });
            } finally { part.delete(); }
        }, "ngb-update-download").start();
    }
    private void finishDownload() {
        downloading = false;
        if (progress != null) { progress.dismiss(); progress = null; }
    }
    private void showReady() {
        if (!canShow() || verified == null) return;
        prompted = true;
        new AlertDialog.Builder(activity).setTitle("Update ready")
            .setMessage("Download verified. Install the update? Your game data and saves are kept if the signing key matches.")
            .setPositiveButton("Install", (d,w) -> install()).setNegativeButton("Later", null).show();
    }
    private void install() {
        try {
            if (!activity.getPackageManager().canRequestPackageInstalls()) {
                installPending = true;
                activity.startActivity(new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:" + activity.getPackageName())));
                return;
            }
            Uri uri = Uri.parse("content://" + activity.getPackageName() + ".updates/update.apk");
            Intent i = new Intent(Intent.ACTION_VIEW).setDataAndType(uri, "application/vnd.android.package-archive");
            i.setClipData(ClipData.newRawUri("NGB update", uri));
            i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            activity.startActivity(i);
        } catch (Exception e) { message("Installation failed", e.getMessage()); }
    }
}
