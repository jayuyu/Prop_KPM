package com.gaiji.ctrl;

import android.app.Activity;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.BitmapDrawable;
import android.graphics.drawable.Drawable;
import android.os.Build;
import android.os.Bundle;
import android.util.Base64;
import android.util.Log;
import android.view.ViewGroup;
import android.webkit.ConsoleMessage;
import android.webkit.JavascriptInterface;
import android.webkit.WebChromeClient;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * 控制台：WebView 加载 assets/console.html，通过 Native 桥读写配置并调用 root 助手。
 */
public class MainActivity extends Activity {

    private static final String TAG = "GaijiCtrl";
    private static final int MAX_PKGS = 64;      // 与内核 MAX_PKGS/MAX_UIDS 对齐（128 上限，留余量）
    private static final int MAX_KEY_LEN = 91;   // KPM 属性键表上限（KEY_LEN 92，含终止符）
    private static final int MAX_VAL_LEN = 91;   // Android 属性值上限
    private static final String[] CTXS = {
            "u:object_r:build_prop:s0",
            "u:object_r:system_prop:s0",
            "u:object_r:default_prop:s0"
    };

    private WebView web;
    private final Map<String, String> iconCache = new HashMap<>();
    private String appsJsonCache;
    private long appsJsonAt;
    private final StringBuilder logBuf = new StringBuilder();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().setStatusBarColor(0xFFFBFAF9);
        getWindow().getDecorView().setSystemUiVisibility(
                android.view.View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR);
        web = new WebView(this);
        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        s.setAllowFileAccess(true);
        web.setBackgroundColor(0xFFFBFAF9);
        web.addJavascriptInterface(new Bridge(), "Native");
        web.setWebViewClient(new WebViewClient());
        web.setWebChromeClient(new WebChromeClient() {
            @Override
            public boolean onConsoleMessage(ConsoleMessage m) {
                Log.d(TAG, "js: " + m.message() + " @" + m.lineNumber());
                return true;
            }
        });
        setContentView(web, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        web.loadUrl("file:///android_asset/console.html");
        startBuildWatch();
    }

    /** 调试用：cache/buildwatch 存在时，每 2 秒把本进程的 Build.* 打到 logcat。
     * 用来验证属性层伪装是否连带影响了 Build 常量。 */
    private void startBuildWatch() {
        try {
            if (!new File(getCacheDir(), "buildwatch").exists()) return;
            new Thread(new Runnable() {
                @Override
                public void run() {
                    while (true) {
                        Log.d(TAG, "BUILDWATCH model=" + Build.MODEL
                                + " manuf=" + Build.MANUFACTURER
                                + " brand=" + Build.BRAND
                                + " device=" + Build.DEVICE);
                        try { Thread.sleep(2000); } catch (InterruptedException ignored) { }
                    }
                }
            }, "buildwatch").start();
        } catch (Throwable ignored) { }
    }

    @Override
    public void onBackPressed() {
        if (web != null && web.canGoBack()) web.goBack();
        else super.onBackPressed();
    }

    // ------------------------------------------------------------------ bridge

    class Bridge {

        @JavascriptInterface
        public String apps() {
            try {
                long now = System.currentTimeMillis();
                if (appsJsonCache != null && now - appsJsonAt < 10000) return appsJsonCache;
                JSONArray out = new JSONArray();
                PackageManager pm = getPackageManager();
                Set<String> shown = new HashSet<>();
                Intent main = new Intent(Intent.ACTION_MAIN);
                main.addCategory(Intent.CATEGORY_LAUNCHER);
                List<ResolveInfo> acts = pm.queryIntentActivities(main, 0);
                List<ApplicationInfo> list = new ArrayList<>();
                for (ResolveInfo ri : acts) {
                    if (ri.activityInfo == null || ri.activityInfo.applicationInfo == null) continue;
                    ApplicationInfo ai = ri.activityInfo.applicationInfo;
                    if (!shown.add(ai.packageName)) continue;
                    list.add(ai);
                }
                Collections.sort(list, new Comparator<ApplicationInfo>() {
                    @Override
                    public int compare(ApplicationInfo a, ApplicationInfo b) {
                        return a.packageName.compareToIgnoreCase(b.packageName);
                    }
                });
                for (ApplicationInfo ai : list) {
                    JSONObject o = new JSONObject();
                    o.put("pkg", ai.packageName);
                    o.put("label", String.valueOf(pm.getApplicationLabel(ai)));
                    o.put("icon", icon(ai));
                    o.put("sys", (ai.flags & ApplicationInfo.FLAG_SYSTEM) != 0);
                    out.put(o);
                }
                appsJsonCache = out.toString();
                appsJsonAt = System.currentTimeMillis();
                return appsJsonCache;
            } catch (Throwable t) {
                Log.e(TAG, "apps failed", t);
                return "[]";
            }
        }

        /**
         * 属性列表（键 + 真值）。整机模式下 App 自己 getprop 也会被模块伪装，
         * 所以优先让 root 助手读；助手不可用时退回本地 getprop。
         */
        @JavascriptInterface
        public String props() {
            try {
                String raw = null;
                String viaDaemon = request("realprops", 20000);
                if (viaDaemon != null && viaDaemon.contains("]: [")) raw = viaDaemon;
                if (raw == null) raw = execGetprop();
                JSONArray out = new JSONArray();
                for (String line : raw.split("\n")) {
                    line = line.trim();
                    if (!line.startsWith("[")) continue;
                    int b = line.indexOf("]: [");
                    if (b < 0) continue;
                    String k = line.substring(1, b);
                    String v = line.substring(b + 4);
                    if (v.endsWith("]")) v = v.substring(0, v.length() - 1);
                    JSONObject o = new JSONObject();
                    o.put("k", k);
                    o.put("v", v);
                    out.put(o);
                }
                return out.toString();
            } catch (Throwable t) {
                Log.e(TAG, "props failed", t);
                return "[]";
            }
        }

        private String execGetprop() throws Exception {
            StringBuilder sb = new StringBuilder();
            Process p = Runtime.getRuntime().exec("getprop");
            BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()));
            String line;
            while ((line = r.readLine()) != null) sb.append(line).append('\n');
            r.close();
            return sb.toString();
        }

        @JavascriptInterface
        public String config() {
            String r = request("getconf", 30000);
            if (r != null && r.startsWith("超时")) {
                try { Thread.sleep(800); } catch (InterruptedException ignored) { }
                r = request("getconf", 30000);
            }
            return r;
        }

        @JavascriptInterface
        public String fieldmap() {
            try {
                File f = new File(getCacheDir(), "build_fields.map");
                if (f.exists() && f.length() > 0) {
                    String s = readAll(f);
                    if (s != null && s.contains("MAP ")) return s;
                }
                InputStream in = getAssets().open("build_fields.map");
                ByteArrayOutputStream bos = new ByteArrayOutputStream();
                byte[] buf = new byte[4096];
                int n;
                while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
                in.close();
                String s = new String(bos.toByteArray(), "UTF-8");
                if (s.contains("MAP ")) return s;
            } catch (Throwable ignored) { }
            return request("fieldmap", 20000);
        }

        @JavascriptInterface
        public String save(String pkgsJson, String fieldsJson) {
            return save(pkgsJson, fieldsJson, "app", false);
        }

        @JavascriptInterface
        public String save(String pkgsJson, String fieldsJson, String scope) {
            return save(pkgsJson, fieldsJson, scope, false);
        }

        @JavascriptInterface
        public String save(String pkgsJson, String fieldsJson, String scope, boolean autoRestart) {
            // 兼容旧页面：没带 buildmem 时沿用当前配置里的值
            boolean bm = false;
            String cur0 = request("getconf");
            if (cur0 != null) {
                for (String line : cur0.split("\n"))
                    if (line.trim().equals("buildmem=1")) { bm = true; break; }
            }
            return save(pkgsJson, fieldsJson, scope, autoRestart, bm);
        }

        @JavascriptInterface
        public String save(String pkgsJson, String fieldsJson, String scope, boolean autoRestart,
                           boolean buildmem) {
            try {
                JSONArray pkgs = new JSONArray(pkgsJson);
                JSONObject fields = new JSONObject(fieldsJson);
                boolean global = "all".equals(scope);
                if (pkgs.length() > MAX_PKGS)
                    return "！最多 " + MAX_PKGS + " 个应用（当前 " + pkgs.length() + " 个）";
                if (fields.length() == 0) return "！没有修改任何字段";

                StringBuilder bad = new StringBuilder();
                Iterator<String> kit = fields.keys();
                while (kit.hasNext()) {
                    String k = kit.next();
                    String v = fields.optString(k, "");
                    if (k.length() > MAX_KEY_LEN) bad.append("key 太长: ").append(k).append('\n');
                    else if (v.getBytes("UTF-8").length > MAX_VAL_LEN)
                        bad.append("值超过 ").append(MAX_VAL_LEN).append(" 字节: ").append(k).append('\n');
                }
                if (bad.length() > 0) return "！以下字段不符合 Android 属性限制\n" + bad;

                StringBuilder sb = new StringBuilder();
                sb.append("# generated by GaijiCtrl\n");
                sb.append("scope=").append(global ? "all" : "app").append('\n');
                sb.append("buildmem=").append(buildmem ? "1" : "0").append('\n');
                for (String c : CTXS) sb.append("ctx=").append(c).append('\n');
                // 保留扫描配置（pid/range 由 root 侧生成，App 不覆盖）
                String cur = request("getconf");
                if (cur != null) {
                    for (String line : cur.split("\n")) {
                        String t = line.trim();
                        if (t.startsWith("pid=") || t.startsWith("range=")) sb.append(t).append('\n');
                    }
                }
                // 整机模式也保留包名列表：内核在 scope=all 时忽略它，
                // 但切回「仅选中 App」时选择不会丢。
                for (int i = 0; i < pkgs.length(); i++) {
                    sb.append("package=").append(pkgs.getString(i)).append('\n');
                }
                Iterator<String> it = fields.keys();
                while (it.hasNext()) {
                    String k = it.next();
                    String v = fields.optString(k, "");
                    if (k.trim().isEmpty() || v.isEmpty()) continue;
                    sb.append(k).append('=').append(v).append('\n');
                }

                File f = new File(getCacheDir(), "prop_area.conf");
                if (f.exists() && !f.delete()) Log.w(TAG, "old conf delete failed");
                FileOutputStream fos = new FileOutputStream(f);
                fos.write(sb.toString().getBytes("UTF-8"));
                fos.close();

                File ar = new File(getCacheDir(), "autorestart");
                if (autoRestart) {
                    if (!ar.exists()) ar.createNewFile();
                } else if (ar.exists()) {
                    ar.delete();
                }

                Log.d(TAG, "conf written " + sb.length() + " bytes");
                return request("reload");
            } catch (Throwable t) {
                Log.e(TAG, "save failed", t);
                return "保存失败: " + t;
            }
        }

        @JavascriptInterface
        public String reload() {
            return request("reload");
        }

        @JavascriptInterface
        public String load() {
            try {
                File f = new File(getCacheDir(), "prop_area.kpm");
                // 每次都从 assets 覆盖：否则升级 APK 后点“加载”仍会装到缓存里的旧模块
                InputStream is = getAssets().open("prop_area.kpm");
                FileOutputStream fos = new FileOutputStream(f);
                byte[] buf = new byte[8192];
                int n;
                while ((n = is.read(buf)) > 0) fos.write(buf, 0, n);
                fos.close();
                is.close();
                // 同步带一份 ART 字段布局小工具，root 助手会用它现场生成 build_layout.conf
                try {
                    File lf = new File(getCacheDir(), "build_layout.dex");
                    InputStream lis = getAssets().open("build_layout.dex");
                    FileOutputStream lfos = new FileOutputStream(lf);
                    while ((n = lis.read(buf)) > 0) lfos.write(buf, 0, n);
                    lfos.close();
                    lis.close();
                } catch (Throwable ignored) {
                }
                for (String extra : new String[]{"build_fields.map", "key_rules.conf"}) {
                    try {
                        File ef = new File(getCacheDir(), extra);
                        InputStream eis = getAssets().open(extra);
                        FileOutputStream efos = new FileOutputStream(ef);
                        while ((n = eis.read(buf)) > 0) efos.write(buf, 0, n);
                        efos.close();
                        eis.close();
                    } catch (Throwable ignored) {
                    }
                }
                return request("load");
            } catch (Throwable t) {
                return "加载失败: " + t;
            }
        }

        @JavascriptInterface
        public String unload() {
            return request("unload");
        }

        @JavascriptInterface
        public String reboot() {
            // root 助手执行重启；用长超时，避免设备重启前请求被判失败
            return request("reboot", 15000);
        }

        @JavascriptInterface
        public String status() {
            return request("status", 15000);
        }

        /** 重启一个或多个包（用户主动点「重启目标应用」时才调） */
        @JavascriptInterface
        public String restart(String pkgsCsv) {
            if (pkgsCsv == null || pkgsCsv.isEmpty()) return "无目标";
            StringBuilder sb = new StringBuilder();
            for (String p : pkgsCsv.split(",")) {
                p = p.trim();
                if (p.isEmpty()) continue;
                sb.append(request("restart:" + p)).append('\n');
            }
            return sb.length() == 0 ? "无目标" : sb.toString();
        }

        @JavascriptInterface
        public void log(String msg) {
            if (msg == null) return;
            logBuf.append(msg).append('\n');
            if (logBuf.length() > 16000) logBuf.delete(0, logBuf.length() - 16000);
            Log.d(TAG, "app: " + msg);
        }

        /**
         * 异步命令：name=config/status/save/load/unload/reload/restart/apps/props，
         * 完成后回调 window.__cb(cbId, result)。避免同步阻塞 JS 线程导致界面卡死。
         */
        @JavascriptInterface
        public void cmd(final String name, final String arg, final String cbId) {
            new Thread(new Runnable() {
                @Override
                public void run() {
                    String r;
                    try {
                        if ("config".equals(name)) {
                            r = config();
                        } else if ("fieldmap".equals(name)) {
                            r = fieldmap();
                        } else if ("status".equals(name)) {
                            r = status();
                        } else if ("apps".equals(name)) {
                            r = apps();
                        } else if ("props".equals(name)) {
                            r = props();
                        } else if ("save".equals(name)) {
                            JSONObject o = new JSONObject(arg == null ? "{}" : arg);
                            String sj = o.optJSONArray("pkgs") == null ? "[]" : o.optJSONArray("pkgs").toString();
                            String fj = o.optJSONObject("fields") == null ? "{}" : o.optJSONObject("fields").toString();
                            if (o.has("buildmem"))
                                r = save(sj, fj, o.optString("scope", "app"),
                                        o.optBoolean("autorestart", false), o.optBoolean("buildmem", false));
                            else
                                r = save(sj, fj, o.optString("scope", "app"),
                                        o.optBoolean("autorestart", false));
                        } else if ("reboot".equals(name)) {
                            // 重启命令发出后设备就没了，不要再补 load()
                            r = reboot();
                        } else if ("unload".equals(name)) {
                            r = unload();
                        } else if ("reload".equals(name)) {
                            r = reload();
                        } else if ("restart".equals(name)) {
                            r = restart(arg);
                        } else {
                            r = "unknown cmd: " + name;
                        }
                    } catch (Throwable t) {
                        r = "ERR: " + t;
                    }
                    final String out = r == null ? "" : r;
                    String q;
                    try {
                        q = "window.__cb&&window.__cb(" + JSONObject.quote(cbId) + ","
                                + JSONObject.quote(out) + ")";
                    } catch (Throwable t) {
                        q = null;
                    }
                    final String jsCall = q;
                    if (jsCall == null) return;
                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            try {
                                web.evaluateJavascript(jsCall, null);
                            } catch (Throwable ignored) { }
                        }
                    });
                }
            }, "gaiji-cmd").start();
        }
    }

    // ------------------------------------------------------------------ util

    private String icon(ApplicationInfo ai) {
        String cached = iconCache.get(ai.packageName);
        if (cached != null) return cached;
        String b64 = "";
        try {
            Drawable d = getPackageManager().getApplicationIcon(ai);
            Bitmap bm;
            if (d instanceof BitmapDrawable) {
                bm = ((BitmapDrawable) d).getBitmap();
            } else {
                bm = Bitmap.createBitmap(64, 64, Bitmap.Config.ARGB_8888);
                Canvas c = new Canvas(bm);
                d.setBounds(0, 0, 64, 64);
                d.draw(c);
            }
            if (bm.getWidth() > 64 || bm.getHeight() > 64) {
                bm = Bitmap.createScaledBitmap(bm, 64, 64, true);
            }
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            bm.compress(Bitmap.CompressFormat.PNG, 100, bos);
            b64 = Base64.encodeToString(bos.toByteArray(), Base64.NO_WRAP);
        } catch (Throwable t) {
            Log.w(TAG, "icon failed " + ai.packageName);
        }
        iconCache.put(ai.packageName, b64);
        return b64;
    }

    private synchronized String request(String cmd) { return request(cmd, 45000); }

    private synchronized String request(String cmd, long timeoutMs) {
        File cache = getCacheDir();
        File req = new File(cache, "req");
        File resp = new File(cache, "resp");
        if (resp.exists()) resp.delete();
        try {
            FileOutputStream fos = new FileOutputStream(req);
            fos.write(cmd.getBytes("UTF-8"));
            fos.close();
        } catch (Exception e) {
            return "写请求失败: " + e;
        }
        long end = System.currentTimeMillis() + timeoutMs;
        while (System.currentTimeMillis() < end) {
            if (resp.exists()) {
                String s = readAll(resp);
                resp.delete();
                return s;
            }
            try { Thread.sleep(40); } catch (InterruptedException ignored) { }
        }
        req.delete();
        return "超时：root 助手未响应（检查 /data/adb/service.d/gaiji_ctrld.sh）";
    }

    private String readAll(File f) {
        StringBuilder sb = new StringBuilder();
        try {
            BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(f)));
            String line;
            while ((line = r.readLine()) != null) sb.append(line).append('\n');
            r.close();
        } catch (Exception e) {
            sb.append("读失败: ").append(e);
        }
        return sb.toString();
    }
}
