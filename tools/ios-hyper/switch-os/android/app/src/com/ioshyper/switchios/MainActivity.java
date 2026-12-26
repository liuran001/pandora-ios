package com.ioshyper.switchios;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsetsController;
import android.widget.Button;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/*
 * Modern HyperOS <-> iOS 27 Root Toolbox for Xiaomi 17 Pro Max (popsicle)
 * Author: Miles
 * v2.4:
 *  - Exported logs default to /sdcard/Documents
 *  - Header attribution: Miles
 *  - Automatic bilingual UI (Chinese / English by system locale)
 *  - Simplified "From Download" button & refined rounded corners with ripple
 *  - Day / Night theme toggle beside Refresh (persisted via SharedPreferences)
 *  - Open-source GitHub credits section at bottom (clickable links)
 */
public class MainActivity extends Activity {
    private static final int REQ_PICK_IMG = 1001;
    private static final long BOOT_B_SIZE = 100663296L; // 96 MiB
    private static final String LOG_EXPORT_DIR = "/sdcard/Documents";
    private static final String PREFS_NAME = "ios_hyper_prefs";
    private static final String KEY_DARK_MODE = "dark_mode";
    private static final String APP_VERSION = "v2.6";

    // Theme palette (switched dynamically by darkMode)
    private boolean darkMode = true;
    private boolean isZh = true;
    private int bgPage, bgCard, bgCardAlt, bgTerm, border;
    private int textPri, textSec, textTerm;
    private int accent, green, amber, red, violet;
    private int onAccent, onGreen, onAmber, rippleColor;

    private TextView tvSlotBadge;
    private TextView tvRootBadge;
    private TextView tvBatteryInfo;
    private TextView tvBootbInfo;
    private TextView tvStatus;
    private TextView tvLogView;
    private LinearLayout chipRow;
    private final List<TextView> chips = new ArrayList<>();

    // Cached view state so theme/locale toggles rebuild instantaneously without re-running su
    private boolean busy = false;
    private String currentSlot = "?";
    private boolean rootOk = false;
    private boolean rootChecked = false;
    private String lastBootbInfo = "";
    private String lastBatteryInfo = "";
    private String lastStatusMsg = "";
    private int lastStatusKind = 1; // 0=accent, 1=green, 2=amber, 3=red
    private LogParser.ParsedLog parsedLog = null;
    private File lastLogBin = null;
    private String lastHyperFg = "";
    private int currentCat = 0;
    private final StringBuilder appLogBuf = new StringBuilder();
    private File appLogFile = null;

    private String t(String zh, String en) {
        return isZh ? zh : en;
    }

    private void detectLocale() {
        String lang = Locale.getDefault().getLanguage();
        isZh = "zh".equalsIgnoreCase(lang);
    }

    private void loadThemePref() {
        SharedPreferences sp = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        if (sp.contains(KEY_DARK_MODE)) {
            darkMode = sp.getBoolean(KEY_DARK_MODE, true);
        } else {
            int uiMode = getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK;
            darkMode = (uiMode != Configuration.UI_MODE_NIGHT_NO);
        }
        applyPalette();
    }

    private void applyPalette() {
        if (darkMode) {
            bgPage = 0xFF0A0E17;
            bgCard = 0xFF141B29;
            bgCardAlt = 0xFF1B2436;
            bgTerm = 0xFF080C13;
            border = 0xFF253047;
            textPri = 0xFFF1F5F9;
            textSec = 0xFF94A3B8;
            textTerm = 0xFFCBD5E1;
            accent = 0xFF38BDF8;
            green = 0xFF22C55E;
            amber = 0xFFF59E0B;
            red = 0xFFEF4444;
            violet = 0xFFA78BFA;
            onAccent = 0xFF04131E;
            onGreen = 0xFF051B0D;
            onAmber = 0xFF1F1300;
            rippleColor = 0x33FFFFFF;
        } else {
            bgPage = 0xFFF3F6FA;
            bgCard = 0xFFFFFFFF;
            bgCardAlt = 0xFFEEF2F7;
            bgTerm = 0xFFF8FAFC;
            border = 0xFFDCE3EC;
            textPri = 0xFF0F172A;
            textSec = 0xFF64748B;
            textTerm = 0xFF1E293B;
            accent = 0xFF0284C7;
            green = 0xFF16A34A;
            amber = 0xFFD97706;
            red = 0xFFDC2626;
            violet = 0xFF7C3AED;
            onAccent = 0xFFFFFFFF;
            onGreen = 0xFFFFFFFF;
            onAmber = 0xFFFFFFFF;
            rippleColor = 0x1F0F172A;
        }
    }

    private void applySystemBars() {
        try {
            Window w = getWindow();
            if (w == null) return;
            try { w.setStatusBarColor(bgPage); } catch (Throwable ignored) {}
            try { w.setNavigationBarColor(bgPage); } catch (Throwable ignored) {}
            View decor = w.peekDecorView();
            if (decor == null) return;
            decor.post(() -> {
                try {
                    WindowInsetsController ic = w.getInsetsController();
                    if (ic != null) {
                        int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                            | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                        ic.setSystemBarsAppearance(darkMode ? 0 : mask, mask);
                    }
                } catch (Throwable ignored) {}
            });
        } catch (Throwable ignored) {}
    }

    private int statusColor(int kind) {
        switch (kind) {
            case 0: return accent;
            case 1: return green;
            case 2: return amber;
            case 3: return red;
            default: return textSec;
        }
    }

    private int dialogTheme() {
        return darkMode
            ? android.R.style.Theme_DeviceDefault_Dialog_Alert
            : android.R.style.Theme_DeviceDefault_Light_Dialog_Alert;
    }

    private void toggleTheme() {
        darkMode = !darkMode;
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit().putBoolean(KEY_DARK_MODE, darkMode).apply();
        applyPalette();
        setContentView(buildUi());
        applySystemBars();
        restoreCachedUiState();
    }

    private void restoreCachedUiState() {
        if (!rootChecked) {
            setBadge(tvSlotBadge, t("槽位检测中…", "Checking slot…"), accent);
            setBadge(tvRootBadge, t("Root 检测中…", "Checking Root…"), amber);
        } else if (!rootOk) {
            setBadge(tvRootBadge, t("Root 未授权", "Root Denied"), red);
            setBadge(tvSlotBadge, t("槽位未知", "Slot Unknown"), amber);
        } else {
            setBadge(tvRootBadge, t("Root 已就绪", "Root Ready"), green);
            setBadge(tvSlotBadge,
                t("当前槽位: ", "Slot: ") + currentSlot + ("_a".equals(currentSlot) ? " (HyperOS)" : " ⚠"),
                "_a".equals(currentSlot) ? green : red);
        }
        if (!lastBootbInfo.isEmpty()) tvBootbInfo.setText(lastBootbInfo);
        if (!lastBatteryInfo.isEmpty()) tvBatteryInfo.setText(lastBatteryInfo);
        if (!lastStatusMsg.isEmpty()) {
            tvStatus.setText(lastStatusMsg);
            tvStatus.setTextColor(statusColor(lastStatusKind));
        }
        if (parsedLog != null) {
            tvLogView.setText(LogParser.formatCategory(parsedLog, currentCat, lastHyperFg, isZh));
        }
    }

    private void showCrashScreen(Throwable err) {
        try {
            StringBuilder sb = new StringBuilder();
            sb.append(err.getClass().getName()).append(": ").append(err.getMessage()).append('\n');
            for (StackTraceElement el : err.getStackTrace()) {
                sb.append("  at ").append(el.toString()).append('\n');
            }
            Throwable cause = err.getCause();
            if (cause != null) {
                sb.append("Caused by: ").append(cause.getClass().getName()).append(": ").append(cause.getMessage()).append('\n');
                for (StackTraceElement el : cause.getStackTrace()) {
                    sb.append("  at ").append(el.toString()).append('\n');
                }
            }
            String trace = sb.toString();
            appendAppLog("FATAL:\n" + trace);

            ScrollView sv = new ScrollView(this);
            sv.setBackgroundColor(0xFF1A0E10);
            LinearLayout box = new LinearLayout(this);
            box.setOrientation(LinearLayout.VERTICAL);
            box.setPadding(dp(16), dp(24), dp(16), dp(24));

            TextView title = new TextView(this);
            title.setText("iOS-Hyper Toolbox " + APP_VERSION + " 启动异常");
            title.setTextColor(0xFFFF6B6B);
            title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
            title.setTypeface(Typeface.DEFAULT_BOLD);
            box.addView(title);

            Button copy = new Button(this);
            copy.setText("复制崩溃堆栈");
            copy.setOnClickListener(v -> {
                ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) cm.setPrimaryClip(ClipData.newPlainText("crash", trace));
                Toast.makeText(this, "已复制崩溃信息", Toast.LENGTH_SHORT).show();
            });
            box.addView(copy);

            TextView body = new TextView(this);
            body.setText(trace);
            body.setTextColor(0xFFF1F5F9);
            body.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
            body.setTypeface(Typeface.MONOSPACE);
            body.setTextIsSelectable(true);
            body.setPadding(0, dp(12), 0, 0);
            box.addView(body);

            sv.addView(box);
            setContentView(sv);
        } catch (Throwable ignored) {}
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        try { requestWindowFeature(Window.FEATURE_NO_TITLE); } catch (Throwable ignored) {}
        initAppLog();
        try {
            detectLocale();
            loadThemePref();
            lastStatusMsg = t("就绪", "Ready");
            setContentView(buildUi());
            applySystemBars();
            refreshStatus();
            loadLatestCachedLog();
        } catch (Throwable err) {
            showCrashScreen(err);
        }
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        try {
            boolean prevZh = isZh;
            detectLocale();
            SharedPreferences sp = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
            boolean themeChanged = false;
            if (!sp.contains(KEY_DARK_MODE)) {
                int uiMode = newConfig.uiMode & Configuration.UI_MODE_NIGHT_MASK;
                boolean sysDark = (uiMode != Configuration.UI_MODE_NIGHT_NO);
                if (sysDark != darkMode) {
                    darkMode = sysDark;
                    applyPalette();
                    themeChanged = true;
                }
            }
            if (prevZh != isZh || themeChanged) {
                setContentView(buildUi());
                applySystemBars();
                restoreCachedUiState();
            }
        } catch (Throwable err) {
            appendAppLog("onConfigurationChanged error: " + err);
        }
    }

    private void initAppLog() {
        try {
            File shareDir = new File(getCacheDir(), "share");
            if (!shareDir.exists()) shareDir.mkdirs();
            appLogFile = new File(shareDir, "ios-hyper-app.log");
            appendAppLog("==== iOS-Hyper Toolbox " + APP_VERSION + " by Miles started ====");
        } catch (Exception ignored) {}
    }

    private synchronized void appendAppLog(String msg) {
        String ts = new SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.US).format(new Date());
        String line = "[" + ts + "] " + msg + "\n";
        appLogBuf.append(line);
        if (appLogBuf.length() > 128 * 1024) {
            appLogBuf.delete(0, appLogBuf.length() - 64 * 1024);
        }
        if (appLogFile != null) {
            try (FileOutputStream fos = new FileOutputStream(appLogFile, true)) {
                fos.write(line.getBytes(StandardCharsets.UTF_8));
            } catch (Exception ignored) {}
        }
    }

    private void exportAppLog() {
        if (appLogFile == null || !appLogFile.exists()) {
            showMsg(t("暂无 App 日志", "No App Log"), t("请先执行一次操作后再导出。", "Run an action first, then export."));
            return;
        }
        new Thread(() -> {
            String dst = LOG_EXPORT_DIR + "/ios-hyper-app-" +
                new SimpleDateFormat("MMdd-HHmmss", Locale.US).format(new Date()) + ".log";
            runSu("mkdir -p " + shQuote(LOG_EXPORT_DIR) + " && cp -f " + shQuote(appLogFile.getAbsolutePath()) + " " + shQuote(dst));
            runOnUiThread(() -> {
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(t("App 运行日志", "App Runtime Log"))
                    .setMessage(t("已保存至：\n", "Saved to:\n") + dst + "\n\n（" + appLogFile.length() + (isZh ? " 字节）" : " bytes)"))
                    .setPositiveButton(t("分享日志", "Share"), (d, w) -> {
                        Intent share = new Intent(Intent.ACTION_SEND);
                        share.setType("text/plain");
                        share.putExtra(Intent.EXTRA_STREAM, ShareProvider.uriFor(appLogFile));
                        share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                        startActivity(Intent.createChooser(share, t("分享 App 运行日志", "Share App Log")));
                    })
                    .setNeutralButton(t("预览内容", "Preview"), (d, w) -> {
                        String all = appLogBuf.toString();
                        int s = Math.max(0, all.length() - 4000);
                        showMsg(t("App 日志末尾", "App Log Tail"), all.substring(s));
                    })
                    .setNegativeButton(t("关闭", "Close"), null)
                    .show();
            });
        }).start();
    }

    private int dp(int v) {
        return (int) TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private GradientDrawable roundBg(int fill, int stroke, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (stroke != 0) d.setStroke(dp(1), stroke);
        return d;
    }

    private RippleDrawable rippleBg(int fill, int stroke, int radiusDp) {
        GradientDrawable content = roundBg(fill, stroke, radiusDp);
        GradientDrawable mask = roundBg(0xFFFFFFFF, 0, radiusDp);
        return new RippleDrawable(ColorStateList.valueOf(rippleColor), content, mask);
    }

    private LinearLayout card() {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(roundBg(bgCard, border, 20));
        c.setPadding(dp(16), dp(15), dp(16), dp(15));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(12);
        c.setLayoutParams(lp);
        return c;
    }

    private TextView label(String text, int sp, int color, boolean bold) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        tv.setTextColor(color);
        if (bold) tv.setTypeface(Typeface.DEFAULT_BOLD);
        return tv;
    }

    private TextView badge(String text, int color) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        tv.setTextColor(color);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setPadding(dp(10), dp(4), dp(10), dp(4));
        int bg = (color & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        int st = (color & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        tv.setBackground(roundBg(bg, st, 999));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(8);
        tv.setLayoutParams(lp);
        return tv;
    }

    private Button actionBtn(String text, int fill, int textColor, int radiusDp, Runnable onClick) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setSingleLine(true);
        b.setEllipsize(TextUtils.TruncateAt.END);
        b.setTextColor(textColor);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setElevation(0f);
        b.setStateListAnimator(null);
        b.setBackground(rippleBg(fill, fill == bgCardAlt ? border : 0, radiusDp));
        b.setPadding(dp(14), dp(10), dp(14), dp(10));
        b.setMinimumHeight(dp(44));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setOnClickListener(v -> onClick.run());
        return b;
    }

    private LinearLayout btnRow(Button left, Button right) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(10);
        row.setLayoutParams(lp);
        LinearLayout.LayoutParams l1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        if (right != null) l1.rightMargin = dp(5);
        left.setLayoutParams(l1);
        row.addView(left);
        if (right != null) {
            LinearLayout.LayoutParams l2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            l2.leftMargin = dp(5);
            right.setLayoutParams(l2);
            row.addView(right);
        }
        return row;
    }

    private View creditItem(String index, String title, String subtitle, String url) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setBackground(rippleBg(bgCardAlt, border, 14));
        row.setPadding(dp(12), dp(10), dp(12), dp(10));
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.topMargin = dp(8);
        row.setLayoutParams(rlp);

        TextView num = new TextView(this);
        num.setText(index);
        num.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        num.setTypeface(Typeface.DEFAULT_BOLD);
        num.setTextColor(accent);
        num.setGravity(Gravity.CENTER);
        int nb = (accent & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        num.setBackground(roundBg(nb, 0, 999));
        LinearLayout.LayoutParams nlp = new LinearLayout.LayoutParams(dp(24), dp(24));
        nlp.rightMargin = dp(10);
        num.setLayoutParams(nlp);
        row.addView(num);

        LinearLayout info = new LinearLayout(this);
        info.setOrientation(LinearLayout.VERTICAL);
        info.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        info.addView(label(title, 13, textPri, true));
        TextView sub = label(subtitle, 11, textSec, false);
        sub.setSingleLine(true);
        sub.setEllipsize(TextUtils.TruncateAt.MIDDLE);
        sub.setPadding(0, dp(2), 0, 0);
        info.addView(sub);
        row.addView(info);

        TextView arrow = label("↗", 14, accent, true);
        arrow.setPadding(dp(8), 0, dp(2), 0);
        row.addView(arrow);

        row.setOnClickListener(v -> openUrl(url));
        return row;
    }

    private void openUrl(String url) {
        try {
            Intent i = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
            startActivity(i);
        } catch (Exception e) {
            ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm != null) {
                cm.setPrimaryClip(ClipData.newPlainText("github-url", url));
            }
            Toast.makeText(this, t("已复制链接：", "Copied URL: ") + url, Toast.LENGTH_SHORT).show();
        }
    }

    private View buildUi() {
        chips.clear();
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(bgPage);
        scroll.setFillViewport(true);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(14), dp(18), dp(14), dp(28));
        scroll.addView(root);

        // Header with Miles attribution + Day/Night toggle beside Refresh
        LinearLayout hdr = new LinearLayout(this);
        hdr.setOrientation(LinearLayout.HORIZONTAL);
        hdr.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams hlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hlp.bottomMargin = dp(14);
        hdr.setLayoutParams(hlp);

        LinearLayout titleBox = new LinearLayout(this);
        titleBox.setOrientation(LinearLayout.VERTICAL);
        titleBox.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        LinearLayout titleLine = new LinearLayout(this);
        titleLine.setOrientation(LinearLayout.HORIZONTAL);
        titleLine.setGravity(Gravity.CENTER_VERTICAL);
        TextView tvTitle = label(t("iOS-Hyper 工具箱", "iOS-Hyper Toolbox"), 20, textPri, true);
        tvTitle.setSingleLine(true);
        tvTitle.setEllipsize(TextUtils.TruncateAt.END);
        titleLine.addView(tvTitle);

        TextView tvAuthor = label("Miles", 10, accent, true);
        tvAuthor.setPadding(dp(7), dp(2), dp(7), dp(2));
        int abg = (accent & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        int ast = (accent & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        tvAuthor.setBackground(roundBg(abg, ast, 999));
        LinearLayout.LayoutParams alp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        alp.leftMargin = dp(8);
        tvAuthor.setLayoutParams(alp);
        titleLine.addView(tvAuthor);
        titleBox.addView(titleLine);

        TextView sub = label("Xiaomi 17 Pro Max · popsicle · " + APP_VERSION, 11, textSec, false);
        sub.setPadding(0, dp(3), 0, 0);
        titleBox.addView(sub);
        hdr.addView(titleBox);

        // Theme toggle pill right next to Refresh
        Button themeBtn = actionBtn(darkMode ? "☀" : "☾", bgCardAlt, darkMode ? amber : violet, 999, this::toggleTheme);
        themeBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        themeBtn.setPadding(0, 0, 0, 0);
        themeBtn.setContentDescription(t("切换白天/夜晚模式", "Toggle light/dark theme"));
        LinearLayout.LayoutParams thlp = new LinearLayout.LayoutParams(dp(38), dp(38));
        thlp.rightMargin = dp(8);
        themeBtn.setLayoutParams(thlp);
        hdr.addView(themeBtn);

        Button refreshBtn = actionBtn(t("刷新", "Refresh"), bgCardAlt, accent, 999, this::refreshStatus);
        refreshBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        refreshBtn.setPadding(dp(14), 0, dp(14), 0);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, dp(38));
        refreshBtn.setLayoutParams(rlp);
        hdr.addView(refreshBtn);
        root.addView(hdr);

        // Live status card
        LinearLayout statusCard = card();
        LinearLayout badgeRow = new LinearLayout(this);
        badgeRow.setOrientation(LinearLayout.HORIZONTAL);
        tvSlotBadge = badge(t("槽位检测中…", "Checking slot…"), accent);
        tvRootBadge = badge(t("Root 检测中…", "Checking Root…"), amber);
        badgeRow.addView(tvSlotBadge);
        badgeRow.addView(tvRootBadge);
        statusCard.addView(badgeRow);

        tvBootbInfo = label(t("boot_b: 读取中…", "boot_b: reading…"), 12, textSec, false);
        tvBootbInfo.setPadding(0, dp(10), 0, dp(2));
        statusCard.addView(tvBootbInfo);

        tvBatteryInfo = label(t("HyperOS 电池: 读取中…", "HyperOS Battery: reading…"), 12, textPri, false);
        tvBatteryInfo.setPadding(0, dp(2), 0, 0);
        statusCard.addView(tvBatteryInfo);

        tvStatus = label(t("就绪", "Ready"), 12, green, false);
        tvStatus.setPadding(0, dp(8), 0, 0);
        statusCard.addView(tvStatus);
        statusCard.addView(btnRow(
            actionBtn(t("查看 / 导出 App 运行日志", "View / Export App Log"), bgCardAlt, textSec, 14, this::exportAppLog),
            null
        ));
        root.addView(statusCard);

        // Switch OS card
        LinearLayout switchCard = card();
        switchCard.addView(label(t("双系统切换", "Dual-Boot Switch"), 15, textPri, true));
        TextView swDesc = label(
            t("跳过启动菜单直进 iOS 27；回澎湃 OS 请在 iOS「设置」底部操作。",
              "Skip boot menu straight into iOS 27. Return via iOS Settings footer."),
            12, textSec, false);
        swDesc.setPadding(0, dp(4), 0, 0);
        switchCard.addView(swDesc);
        switchCard.addView(btnRow(
            actionBtn(t("立即重启到 iOS 27", "Reboot to iOS 27"), accent, onAccent, 14, this::confirmSwitchToIos),
            null
        ));
        root.addView(switchCard);

        // Boot_b flash card
        LinearLayout flashCard = card();
        flashCard.addView(label(t("安全刷入 B 槽镜像（脱离电脑）", "Safe boot_b Flasher"), 15, textPri, true));
        TextView flDesc = label(
            t("自动校验槽位=_a、96 MiB、IOSHBOOT 魔数与 SHA-256；刷前自动备份 boot_b，刷后回读校验。",
              "Verifies slot=_a, 96 MiB, IOSHBOOT magic & SHA-256; auto-backs up boot_b and readback-verifies."),
            12, textSec, false);
        flDesc.setPadding(0, dp(4), 0, 0);
        flashCard.addView(flDesc);
        flashCard.addView(btnRow(
            actionBtn(t("从 Download 选", "From Download"), green, onGreen, 14, this::pickFromDownload),
            actionBtn(t("浏览其他文件…", "Browse files…"), bgCardAlt, textPri, 14, this::pickViaSaf)
        ));
        flashCard.addView(btnRow(
            actionBtn(t("查看 system/DSU 卷状态（只读）", "Inspect system/DSU (Read-Only)"), bgCardAlt, violet, 14, this::inspectDsuReadOnly),
            null
        ));
        root.addView(flashCard);

        // Log extraction & categorized viewer card
        LinearLayout logCard = card();
        logCard.addView(label(t("iOS 日志提取与分类查看", "iOS Log Extractor & Viewer"), 15, textPri, true));
        TextView lgDesc = label(
            t("默认导出至 Documents（文档）文件夹，含 boot_b 尾部 3 MB 与 HyperOS 电量参数，本地秒级分类。",
              "Exports to Documents by default (boot_b 3 MB tail + HyperOS battery stats) with instant category filtering."),
            12, textSec, false);
        lgDesc.setPadding(0, dp(4), 0, 0);
        logCard.addView(lgDesc);
        logCard.addView(btnRow(
            actionBtn(t("一键提取最新日志", "Extract Latest Log"), amber, onAmber, 14, this::extractLog),
            actionBtn(t("打开已有 .bin 日志", "Open .bin Log"), bgCardAlt, textPri, 14, this::pickExistingBin)
        ));
        logCard.addView(btnRow(
            actionBtn(t("分享原始 .bin + 电量", "Share .bin + FG"), bgCardAlt, accent, 14, this::shareRawBundle),
            actionBtn(t("复制 / 导出当前分类", "Copy / Export Tab"), bgCardAlt, textPri, 14, this::exportOrCopyCategory)
        ));

        // Category chips
        HorizontalScrollView hscroll = new HorizontalScrollView(this);
        hscroll.setHorizontalScrollBarEnabled(false);
        LinearLayout.LayoutParams hslp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hslp.topMargin = dp(12);
        hslp.bottomMargin = dp(8);
        hscroll.setLayoutParams(hslp);

        chipRow = new LinearLayout(this);
        chipRow.setOrientation(LinearLayout.HORIZONTAL);
        String[] catNames = LogParser.catNames(isZh);
        for (int i = 0; i < catNames.length; i++) {
            final int cat = i;
            TextView chip = new TextView(this);
            chip.setText(catNames[i]);
            chip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            chip.setPadding(dp(12), dp(6), dp(12), dp(6));
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            clp.rightMargin = dp(6);
            chip.setLayoutParams(clp);
            chip.setOnClickListener(v -> selectCategory(cat));
            chips.add(chip);
            chipRow.addView(chip);
        }
        hscroll.addView(chipRow);
        logCard.addView(hscroll);

        // Embedded monospace viewer
        tvLogView = new TextView(this);
        tvLogView.setText(t(
            "尚未加载日志。\n点击「一键提取最新日志」导出至文档文件夹并自动分类。",
            "No log loaded yet.\nTap \"Extract Latest Log\" to export to Documents and classify."));
        tvLogView.setTextColor(textTerm);
        tvLogView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f);
        tvLogView.setTypeface(Typeface.MONOSPACE);
        tvLogView.setTextIsSelectable(true);
        tvLogView.setPadding(dp(12), dp(10), dp(12), dp(10));

        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, dp(330));
        HorizontalScrollView termH = new HorizontalScrollView(this);
        ScrollView termV = new ScrollView(this);
        termV.setLayoutParams(tlp);
        termV.setBackground(roundBg(bgTerm, border, 14));
        tvLogView.setLayoutParams(new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        tvLogView.setBackground(null);
        termH.addView(tvLogView);
        termV.addView(termH);
        logCard.addView(termV);
        root.addView(logCard);

        // Credits / Thanks card
        LinearLayout creditsCard = card();
        creditsCard.addView(label(t("致谢 · GitHub 项目提供者", "Credits · GitHub Contributors"), 15, textPri, true));
        TextView crDesc = label(
            t("感谢以下开源项目的作者与贡献者（点击打开 GitHub）：",
              "Thanks to the open-source authors and contributors below (tap to open):"),
            12, textSec, false);
        crDesc.setPadding(0, dp(4), 0, dp(2));
        creditsCard.addView(crDesc);

        creditsCard.addView(creditItem(
            "1",
        creditsCard.addView(creditItem(
            "2",
            "melvincarroz / ios-hyper",
            "https://github.com/melvincarroz/ios-hyper",
            "https://github.com/melvincarroz/ios-hyper"));
        creditsCard.addView(creditItem(
            "3",
            "jiuyan660 / ios-hyper",
            "https://github.com/jiuyan660/ios-hyper",
            "https://github.com/jiuyan660/ios-hyper"));
        root.addView(creditsCard);

        updateChipStyles();
        return scroll;
    }

    private void updateChipStyles() {
        for (int i = 0; i < chips.size(); i++) {
            TextView c = chips.get(i);
            boolean sel = (i == currentCat);
            c.setTextColor(sel ? onAccent : textSec);
            c.setTypeface(sel ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            c.setBackground(roundBg(sel ? accent : bgCardAlt, sel ? 0 : border, 999));
        }
    }

    private void selectCategory(int cat) {
        currentCat = cat;
        updateChipStyles();
        tvLogView.setText(LogParser.formatCategory(parsedLog, currentCat, lastHyperFg, isZh));
    }

    private void setStatus(String msg, int kind) {
        lastStatusMsg = msg;
        lastStatusKind = kind;
        runOnUiThread(() -> {
            if (tvStatus != null) {
                tvStatus.setText(msg);
                tvStatus.setTextColor(statusColor(kind));
            }
        });
    }

    private void setBadge(TextView tv, String text, int color) {
        if (tv == null) return;
        int bg = (color & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        int st = (color & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        tv.setText(text);
        tv.setTextColor(color);
        tv.setBackground(roundBg(bg, st, 999));
    }

    private static class CmdResult {
        int code;
        String out;
        CmdResult(int code, String out) {
            this.code = code;
            this.out = out;
        }
    }

    private CmdResult runSu(String script) {
        String preview = script.length() > 140 ? script.substring(0, 140).replace('\n', ' ') + "..." : script.replace('\n', ' ');
        appendAppLog("SU> " + preview);
        try {
            Process p = new ProcessBuilder("su", "-c", script)
                .redirectErrorStream(true)
                .start();
            StringBuilder sb = new StringBuilder();
            try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = br.readLine()) != null) {
                    sb.append(line).append('\n');
                }
            }
            int code = p.waitFor();
            String out = sb.toString().trim();
            String outPreview = out.length() > 600 ? out.substring(0, 600) + "...(truncated)" : out;
            appendAppLog("SU< code=" + code + (outPreview.isEmpty() ? "" : "\n" + outPreview));
            return new CmdResult(code, out);
        } catch (Exception e) {
            String err = e.getMessage() == null ? e.toString() : e.getMessage();
            appendAppLog("SU! exception: " + err);
            return new CmdResult(-1, err);
        }
    }

    private void refreshStatus() {
        setStatus(t("正在读取槽位 / Root / 电池状态…", "Reading slot / Root / battery status…"), 0);
        new Thread(() -> {
            CmdResult r = runSu(
                "echo SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "echo CAP=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)\n" +
                "echo VOLT=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)\n" +
                "echo CURR=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)\n" +
                "echo TEMP=$(cat /sys/class/power_supply/battery/temp 2>/dev/null)\n" +
                "echo CYC=$(cat /sys/class/power_supply/battery/cycle_count 2>/dev/null)\n" +
                "echo MHEX=$(dd if=/dev/block/by-name/boot_b bs=1M skip=8 count=1 2>/dev/null | od -An -tx1 -N16 | tr -d ' \\n')\n" +
                "echo BSIZE=$(blockdev --getsize64 /dev/block/by-name/boot_b 2>/dev/null)\n" +
                "echo HAS_SW=$( [ -f /data/adb/ios-hyper/restart-to-ios.sh ] && echo yes || echo no )\n"
            );
            runOnUiThread(() -> {
                rootChecked = true;
                if (r.code != 0) {
                    rootOk = false;
                    setBadge(tvRootBadge, t("Root 未授权", "Root Denied"), red);
                    setBadge(tvSlotBadge, t("槽位未知", "Slot Unknown"), amber);
                    lastBootbInfo = t("请在 KernelSU / Magisk 中授予 Root 权限后点「刷新」。",
                        "Grant Root in KernelSU / Magisk, then tap Refresh.");
                    tvBootbInfo.setText(lastBootbInfo);
                    setStatus(t("Root 调用失败 (code=", "Root call failed (code=") + r.code + ")", 3);
                    return;
                }
                rootOk = true;
                String slot = "?", cap = "?", volt = "0", curr = "0", temp = "0", cyc = "?", bsize = "?", hasSw = "no", mhex = "";
                for (String line : r.out.split("\n")) {
                    if (line.startsWith("SLOT=")) slot = line.substring(5).trim();
                    else if (line.startsWith("CAP=")) cap = line.substring(4).trim();
                    else if (line.startsWith("VOLT=")) volt = line.substring(5).trim();
                    else if (line.startsWith("CURR=")) curr = line.substring(5).trim();
                    else if (line.startsWith("TEMP=")) temp = line.substring(5).trim();
                    else if (line.startsWith("CYC=")) cyc = line.substring(4).trim();
                    else if (line.startsWith("BSIZE=")) bsize = line.substring(6).trim();
                    else if (line.startsWith("HAS_SW=")) hasSw = line.substring(7).trim();
                    else if (line.startsWith("MHEX=")) mhex = line.substring(5).trim();
                }
                currentSlot = slot;
                setBadge(tvRootBadge, t("Root 已就绪", "Root Ready"), green);
                setBadge(tvSlotBadge,
                    t("当前槽位: ", "Slot: ") + slot + ("_a".equals(slot) ? " (HyperOS)" : " ⚠"),
                    "_a".equals(slot) ? green : red);
                long bs = parseLong(bsize);
                boolean hasIosh = mhex.startsWith("494f5348424f4f54");
                lastBootbInfo = "boot_b: " + (bs > 0 ? (bs / (1024 * 1024)) + " MiB" : "?")
                    + "  |  " + t("切iOS: ", "Switch: ")
                    + ("yes".equals(hasSw) ? t("外部脚本✓", "Script✓") : t("内置引擎✓", "Built-in✓"))
                    + (hasIosh ? "  |  IOSHBOOT✓" : "");
                tvBootbInfo.setText(lastBootbInfo);
                double vV = parseLong(volt) / 1e6;
                double cMa = parseLong(curr) / 1e3;
                double tC = parseLong(temp) / 10.0;
                lastBatteryInfo = String.format(Locale.US,
                    isZh ? "HyperOS 电池: %s%%  ·  %.3f V  ·  %.0f mA  ·  %.1f °C  ·  循环 %s"
                         : "HyperOS Battery: %s%%  ·  %.3f V  ·  %.0f mA  ·  %.1f °C  ·  Cyc %s",
                    cap, vV, cMa, tC, cyc);
                tvBatteryInfo.setText(lastBatteryInfo);
                lastHyperFg = String.format(Locale.US,
                    "/sys/class/power_supply/battery/capacity:%s\nvoltage_now:%s\ncurrent_now:%s\ntemp:%s\ncycle_count:%s",
                    cap, volt, curr, temp, cyc);
                setStatus(t("状态已刷新", "Status refreshed"), 1);
            });
        }).start();
    }

    private long parseLong(String s) {
        try { return Long.parseLong(s.trim()); } catch (Exception e) { return 0L; }
    }

    private void loadLatestCachedLog() {
        new Thread(() -> {
            CmdResult r = runSu("ls -1t /sdcard/Documents/ios-log*.bin /sdcard/Download/ios-log*.bin 2>/dev/null | head -n 1");
            if (r.code == 0 && !r.out.isEmpty()) {
                File f = new File(r.out.split("\n")[0].trim());
                parseFileViaSu(f, false, false);
            }
        }).start();
    }

    private void confirmSwitchToIos() {
        if (busy) return;
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("切换到 iOS 27", "Switch to iOS 27"))
            .setMessage(t(
                "手机将立即重启并跳过启动菜单直接进入 iOS 27。\n\n（如需回到澎湃 OS，在 iOS「设置」底部点击「切回澎湃 OS」即可）",
                "The phone will reboot immediately straight into iOS 27.\n\n(To return, tap the HyperOS option at the bottom of iOS Settings.)"))
            .setPositiveButton(t("立即切换", "Reboot Now"), (d, w) -> doSwitchToIos())
            .setNegativeButton(t("取消", "Cancel"), null)
            .show();
    }

    private void doSwitchToIos() {
        busy = true;
        setStatus(t("正在写入 IOSHNEXTios 并切换到 iOS 27…", "Writing IOSHNEXTios and rebooting to iOS 27…"), 0);
        Toast.makeText(this, t("正在切换到 iOS 27…", "Switching to iOS 27…"), Toast.LENGTH_SHORT).show();
        appendAppLog("doSwitchToIos: start");
        new Thread(() -> {
            String cmd =
                "if [ -f /data/adb/ios-hyper/restart-to-ios.sh ]; then\n" +
                "  echo 'mode=external_script'\n" +
                "  exec sh /data/adb/ios-hyper/restart-to-ios.sh\n" +
                "fi\n" +
                "set -e\n" +
                "echo 'mode=builtin'\n" +
                "SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "case \"$SLOT\" in\n" +
                "  _a) M=b; N=1 ;;\n" +
                "  _b) M=a; N=0 ;;\n" +
                "  *) echo \"unknown slot: $SLOT\"; exit 1 ;;\n" +
                "esac\n" +
                "DEV=/dev/block/by-name/boot_$M\n" +
                "[ -e \"$DEV\" ] || { echo \"no $DEV\"; exit 1; }\n" +
                "MAGIC=$(dd if=\"$DEV\" bs=1M skip=8 count=1 2>/dev/null | head -c 8)\n" +
                "MHEX=$(dd if=\"$DEV\" bs=1M skip=8 count=1 2>/dev/null | od -An -tx1 -N16 | tr -d ' \\n')\n" +
                "echo \"target=$DEV magic=$MAGIC hex=$MHEX\"\n" +
                "if [ \"$MAGIC\" != \"IOSHBOOT\" ] && [ \"$(echo \"$MHEX\" | cut -c1-16)\" != \"494f5348424f4f54\" ]; then\n" +
                "  echo \"boot_$M has no IOSHBOOT image (magic='$MAGIC' hex='$MHEX')\"\n" +
                "  echo \"head0=$(dd if=\"$DEV\" bs=4096 count=1 2>/dev/null | od -An -tx1 -N16 | tr -d ' \\n')\"\n" +
                "  echo \"dd_err=$(dd if=\"$DEV\" bs=1M skip=8 count=1 of=/dev/null 2>&1)\"\n" +
                "  exit 1\n" +
                "fi\n" +
                "TMP=/data/local/tmp/ios-hyper-next.bin\n" +
                "dd if=/dev/zero of=\"$TMP\" bs=4096 count=1 2>/dev/null\n" +
                "printf 'IOSHNEXTios' | dd of=\"$TMP\" conv=notrunc 2>/dev/null\n" +
                "dd if=\"$TMP\" of=\"$DEV\" bs=4096 seek=$((95 * 256)) count=1 conv=fsync 2>/dev/null\n" +
                "sync\n" +
                "BACK=$(dd if=\"$DEV\" bs=4096 skip=$((95 * 256)) count=1 2>/dev/null | head -c 11)\n" +
                "rm -f \"$TMP\"\n" +
                "echo \"wish_readback=$BACK\"\n" +
                "[ \"$BACK\" = \"IOSHNEXTios\" ] || { echo \"wish readback mismatch\"; exit 1; }\n" +
                "S=android.hardware.boot.IBootControl/default\n" +
                "SET_OUT=$(service call $S 9 i32 $N 2>&1 || true)\n" +
                "echo \"bootctl_set=$SET_OUT\"\n" +
                "SAID=$(service call $S 1 2>&1 || true)\n" +
                "echo \"bootctl_get=$SAID\"\n" +
                "case \"$SAID\" in\n" +
                "  *\"00000000 0000000$N\"*) ;;\n" +
                "  *) echo \"slot $M could not be made active ($SAID)\"; exit 1 ;;\n" +
                "esac\n" +
                "echo 'restarting to iOS...'\n" +
                "sync\n" +
                "svc power reboot 2>/dev/null || reboot\n";
            CmdResult r = runSu(cmd);
            busy = false;
            if (r.code != 0) {
                runOnUiThread(() -> {
                    new AlertDialog.Builder(this, dialogTheme())
                        .setTitle(t("切换失败 (code=", "Switch failed (code=") + r.code + ")")
                        .setMessage(r.out.isEmpty() ? t("(无输出)", "(no output)") : r.out)
                        .setPositiveButton(t("导出 App 日志", "Export App Log"), (d, w) -> exportAppLog())
                        .setNegativeButton(t("知道了", "OK"), null)
                        .show();
                });
                setStatus(t("切换失败 (code=", "Switch failed (code=") + r.code + ")", 3);
            }
        }).start();
    }

    private void pickFromDownload() {
        if (busy) return;
        setStatus(t("正在扫描 /sdcard/Download/*.img …", "Scanning /sdcard/Download/*.img…"), 0);
        new Thread(() -> {
            CmdResult r = runSu(
                "ls -1t /sdcard/Download/*.img 2>/dev/null | head -n 20 | while read f; do " +
                "  sz=$(stat -c %s \"$f\" 2>/dev/null || echo 0); " +
                "  mt=$(date -r \"$f\" '+%m-%d %H:%M' 2>/dev/null || echo ''); " +
                "  echo \"$sz|$mt|$f\"; " +
                "done"
            );
            runOnUiThread(() -> {
                if (r.code != 0 || r.out.isEmpty()) {
                    showMsg(t("未找到镜像", "No Image Found"),
                        t("请先把 boot_b-avb.img 放到 /sdcard/Download/ 目录（或点「浏览其他文件」）。",
                          "Place boot_b-avb.img into /sdcard/Download/ first, or tap \"Browse files…\"."));
                    setStatus(t("Download 中无 .img 文件", "No .img in Download"), 2);
                    return;
                }
                String[] rows = r.out.split("\n");
                String[] labels = new String[rows.length];
                String[] paths = new String[rows.length];
                for (int i = 0; i < rows.length; i++) {
                    String[] p = rows[i].split("\\|", 3);
                    long sz = p.length > 0 ? parseLong(p[0]) : 0;
                    String mt = p.length > 1 ? p[1] : "";
                    String fp = p.length > 2 ? p[2] : rows[i];
                    paths[i] = fp;
                    String name = new File(fp).getName();
                    labels[i] = name + "\n" + String.format(Locale.US, "%.1f MB  ·  %s", sz / (1024.0 * 1024.0), mt);
                }
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(t("选择要刷入 boot_b 的镜像", "Select Image for boot_b"))
                    .setItems(labels, (d, idx) -> precheckAndConfirmFlash(paths[idx]))
                    .setNegativeButton(t("取消", "Cancel"), null)
                    .show();
                setStatus(t("请选择镜像", "Select an image"), 0);
            });
        }).start();
    }

    private void pickViaSaf() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, REQ_PICK_IMG);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_PICK_IMG && resultCode == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            setStatus(t("正在导入选中文件到临时缓存…", "Copying selected file to cache…"), 0);
            new Thread(() -> {
                try {
                    File dst = new File(getCacheDir(), "flash_candidate.img");
                    try (InputStream is = getContentResolver().openInputStream(uri);
                         FileOutputStream fos = new FileOutputStream(dst)) {
                        byte[] buf = new byte[1024 * 1024];
                        int r;
                        while ((r = is.read(buf)) > 0) {
                            fos.write(buf, 0, r);
                        }
                    }
                    runOnUiThread(() -> precheckAndConfirmFlash(dst.getAbsolutePath()));
                } catch (Exception e) {
                    runOnUiThread(() -> showMsg(t("读取文件失败", "Read Failed"), e.getMessage()));
                    setStatus(t("读取失败", "Read failed"), 3);
                }
            }).start();
        }
    }

    private void precheckAndConfirmFlash(String path) {
        setStatus(t("正在预检镜像与计算 SHA-256…", "Checking image & computing SHA-256…"), 0);
        new Thread(() -> {
            String esc = shQuote(path);
            CmdResult r = runSu(
                "SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "echo SLOT=$SLOT\n" +
                "SZ=$(stat -c %s " + esc + " 2>/dev/null || echo 0)\n" +
                "echo SZ=$SZ\n" +
                "SHA=$(sha256sum " + esc + " 2>/dev/null | awk '{print $1}')\n" +
                "echo SHA=$SHA\n" +
                "MAG=$(dd if=" + esc + " bs=1M skip=8 count=1 2>/dev/null | head -c 8)\n" +
                "MHEX=$(dd if=" + esc + " bs=1M skip=8 count=1 2>/dev/null | od -An -tx1 -N8 | tr -d ' \\n')\n" +
                "if [ \"$MHEX\" = \"494f5348424f4f54\" ]; then MAG=IOSHBOOT; fi\n" +
                "echo MAG=$MAG\n" +
                "SUMF=$(dirname " + esc + ")/SHA256SUMS\n" +
                "if [ -f \"$SUMF\" ]; then echo SUM=$(grep \"$(basename " + esc + ")\" \"$SUMF\" | head -n1); fi\n"
            );
            String slot = "?", sha = "?", mag = "", sum = "";
            long sz = 0;
            for (String line : r.out.split("\n")) {
                if (line.startsWith("SLOT=")) slot = line.substring(5).trim();
                else if (line.startsWith("SZ=")) sz = parseLong(line.substring(3));
                else if (line.startsWith("SHA=")) sha = line.substring(4).trim();
                else if (line.startsWith("MAG=")) mag = line.substring(4).trim();
                else if (line.startsWith("SUM=")) sum = line.substring(4).trim();
            }
            final String fSlot = slot, fSha = sha, fMag = mag, fSum = sum;
            final long fSz = sz;
            runOnUiThread(() -> {
                if (!"_a".equals(fSlot)) {
                    showMsg(t("安全拦截", "Safety Block"),
                        t("当前槽位是 " + fSlot + "（不是 _a），为防止覆盖当前 HyperOS，已禁止写入 boot_b！",
                          "Current slot is " + fSlot + " (not _a). Flashing boot_b is blocked to protect HyperOS."));
                    setStatus(t("已拦截：槽位非 _a", "Blocked: slot != _a"), 3);
                    return;
                }
                if (fSz != BOOT_B_SIZE) {
                    showMsg(t("安全拦截", "Safety Block"),
                        t("镜像大小异常：" + fSz + " 字节（boot_b-avb.img 必须为 100663296 字节 / 96 MiB）。",
                          "Invalid image size: " + fSz + " bytes (must be 100663296 bytes / 96 MiB)."));
                    setStatus(t("已拦截：大小不匹配", "Blocked: wrong size"), 3);
                    return;
                }
                boolean hasMagic = fMag.contains("IOSHBOOT");
                boolean sumMatch = !fSum.isEmpty() && fSum.toLowerCase(Locale.US).contains(fSha.toLowerCase(Locale.US));
                String msg = t("文件: ", "File: ") + new File(path).getName() + "\n"
                    + t("大小: ", "Size: ") + fSz + " B (96 MiB ✓)\n"
                    + t("IOSHBOOT 魔数: ", "IOSHBOOT Magic: ")
                    + (hasMagic ? t("✓ 已检测到", "✓ Detected") : t("⚠ 未检测到（请确认来源！）", "⚠ Missing (verify source!)")) + "\n"
                    + "SHA-256:\n" + fSha + "\n";
                if (!fSum.isEmpty()) {
                    msg += "\n" + t("SHA256SUMS 校验: ", "SHA256SUMS Check: ")
                        + (sumMatch ? t("✓ 一致", "✓ Match") : t("✗ 不一致！", "✗ Mismatch!"));
                }
                msg += t(
                    "\n\n刷写流程：\n1. 自动备份当前 boot_b 到 Download\n2. dd bs=4M conv=fsync 写入 boot_b\n3. 全盘回读校验 SHA-256",
                    "\n\nFlash plan:\n1. Backup current boot_b to Download\n2. dd bs=4M conv=fsync to boot_b\n3. Full readback SHA-256 verify");
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(t("确认刷入 boot_b？", "Flash boot_b?"))
                    .setMessage(msg)
                    .setPositiveButton(t("备份并刷入", "Backup & Flash"), (d, w) -> doFlashBootB(path, fSha))
                    .setNegativeButton(t("取消", "Cancel"), null)
                    .show();
                setStatus(t("等待确认刷入", "Awaiting confirmation"), 2);
            });
        }).start();
    }

    private void doFlashBootB(String path, String expSha) {
        if (busy) return;
        busy = true;
        setStatus(t("正在备份旧 boot_b 并写入校验…（约 5–10 秒）", "Backing up & flashing boot_b… (~5–10 s)"), 2);
        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        String backup = "/sdcard/Download/boot_b-backup-" + ts + ".img";
        String esc = shQuote(path);
        new Thread(() -> {
            CmdResult r = runSu(
                "set -e\n" +
                "[ \"$(getprop ro.boot.slot_suffix)\" = \"_a\" ] || { echo 'ABORT: slot != _a'; exit 1; }\n" +
                "dd if=/dev/block/by-name/boot_b of=" + shQuote(backup) + " bs=1M status=none\n" +
                "dd if=" + esc + " of=/dev/block/by-name/boot_b bs=4M conv=fsync status=none\n" +
                "sync\n" +
                "CHK=$(dd if=/dev/block/by-name/boot_b bs=1M count=96 status=none | sha256sum | awk '{print $1}')\n" +
                "echo CHK=$CHK\n" +
                "if [ \"$CHK\" != " + shQuote(expSha) + " ]; then echo 'ERROR: SHA mismatch'; exit 2; fi\n" +
                "echo BACKUP=" + backup + "\n" +
                "echo FLASH_OK=1\n"
            );
            busy = false;
            runOnUiThread(() -> {
                if (r.code == 0 && r.out.contains("FLASH_OK=1")) {
                    setStatus(t("boot_b 刷入并回读校验通过 ✓", "boot_b flashed & verified ✓"), 1);
                    refreshStatus();
                    new AlertDialog.Builder(this, dialogTheme())
                        .setTitle(t("刷入成功 ✓", "Flash Complete ✓"))
                        .setMessage(t(
                            "回读 SHA-256 校验通过！\n旧 boot_b 已备份至：\n" + backup + "\n\n是否立即重启进入 iOS 27？",
                            "Readback SHA-256 verified!\nOld boot_b backed up to:\n" + backup + "\n\nReboot into iOS 27 now?"))
                        .setPositiveButton(t("立即重启到 iOS", "Reboot to iOS"), (d, w) -> doSwitchToIos())
                        .setNegativeButton(t("稍后", "Later"), null)
                        .show();
                } else {
                    setStatus(t("刷入失败 (code=", "Flash failed (code=") + r.code + ")", 3);
                    showMsg(t("刷入失败", "Flash Failed"), r.out);
                }
            });
        }).start();
    }

    private void inspectDsuReadOnly() {
        setStatus(t("正在只读检查 DSU / system 卷…", "Inspecting DSU / system volumes…"), 0);
        new Thread(() -> {
            CmdResult r = runSu(
                "echo '=== /data/gsi/dsu ==='\n" +
                "ls -lh /data/gsi/dsu /data/gsi/dsu/* 2>/dev/null || echo '(none)'\n" +
                "echo '\n=== df -h /data ==='\n" +
                "df -h /data\n" +
                "echo '\n=== /sdcard/Download/*.apfs ==='\n" +
                "ls -lh /sdcard/Download/*.apfs 2>/dev/null || echo '(none)'\n"
            );
            runOnUiThread(() -> {
                showMsg(t("system / DSU 状态（只读）", "system / DSU Status (Read-Only)"),
                    t("说明：system27.apfs 为 5.5 GB 动态卷镜像，不能用 dd 裸写。\n确认实际部署路径后可再接入安全写入。\n\n",
                      "Note: system27.apfs is a 5.5 GB dynamic volume and must not be raw-dd'd.\n\n") + r.out);
                setStatus(t("DSU 只读检查完成", "DSU inspection done"), 1);
            });
        }).start();
    }

    private void extractLog() {
        if (busy) return;
        busy = true;
        setStatus(t("正在从 boot_b 提取日志至文档文件夹…", "Extracting boot_b log to Documents…"), 0);
        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        String binPath = LOG_EXPORT_DIR + "/ios-log-" + ts + ".bin";
        String fgPath = LOG_EXPORT_DIR + "/hyperos-fg-" + ts + ".txt";
        new Thread(() -> {
            CmdResult r = runSu(
                "set -e\n" +
                "mkdir -p " + shQuote(LOG_EXPORT_DIR) + "\n" +
                "dd if=/dev/block/by-name/boot_b bs=1M skip=92 count=3 of=" + shQuote(binPath) + " status=none\n" +
                "{\n" +
                "  for f in capacity voltage_now current_now temp cycle_count; do\n" +
                "    printf '%s:' \"/sys/class/power_supply/battery/$f\"\n" +
                "    cat \"/sys/class/power_supply/battery/$f\"\n" +
                "  done\n" +
                "} > " + shQuote(fgPath) + "\n" +
                "cat " + shQuote(fgPath) + "\n"
            );
            busy = false;
            if (r.code != 0) {
                runOnUiThread(() -> showMsg(t("提取失败 (code=", "Extract failed (code=") + r.code + ")", r.out));
                setStatus(t("提取失败", "Extract failed"), 3);
                return;
            }
            lastHyperFg = r.out.trim();
            lastLogBin = new File(binPath);
            parseFileViaSu(lastLogBin, true, true);
        }).start();
    }

    private void pickExistingBin() {
        new Thread(() -> {
            CmdResult r = runSu("ls -1t /sdcard/Documents/*.bin /sdcard/Download/*.bin 2>/dev/null | head -n 20");
            runOnUiThread(() -> {
                if (r.code != 0 || r.out.isEmpty()) {
                    showMsg(t("未找到 .bin 日志", "No .bin Logs Found"),
                        t("请先点击「一键提取最新日志」。", "Tap \"Extract Latest Log\" first."));
                    return;
                }
                String[] paths = r.out.split("\n");
                String[] names = new String[paths.length];
                for (int i = 0; i < paths.length; i++) {
                    File f = new File(paths[i].trim());
                    String dir = f.getParentFile() != null ? f.getParentFile().getName() + "/" : "";
                    names[i] = dir + f.getName();
                }
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(t("选择 .bin 日志查看", "Open .bin Log"))
                    .setItems(names, (d, idx) -> {
                        File f = new File(paths[idx].trim());
                        lastLogBin = f;
                        parseFileViaSu(f, true, false);
                    })
                    .setNegativeButton(t("取消", "Cancel"), null)
                    .show();
            });
        }).start();
    }

    private void parseFileViaSu(File srcBin, boolean toast, boolean savedToDocs) {
        new Thread(() -> {
            try {
                File shareDir = new File(getCacheDir(), "share");
                if (!shareDir.exists()) shareDir.mkdirs();
                File localBin = new File(shareDir, srcBin.getName());
                CmdResult cp = runSu("cp -f " + shQuote(srcBin.getAbsolutePath()) + " " + shQuote(localBin.getAbsolutePath())
                    + " && chmod 644 " + shQuote(localBin.getAbsolutePath()));
                if (cp.code != 0) {
                    setStatus(t("读取日志失败", "Failed to read log"), 3);
                    return;
                }
                LogParser.ParsedLog p = LogParser.parse(localBin);
                parsedLog = p;
                lastLogBin = localBin;
                runOnUiThread(() -> {
                    tvLogView.setText(LogParser.formatCategory(p, currentCat, lastHyperFg, isZh));
                    setStatus(
                        isZh ? ("已加载 " + srcBin.getName() + "（" + p.lines.size() + " 行 · 崩溃 " + p.errCount + "）")
                             : ("Loaded " + srcBin.getName() + " (" + p.lines.size() + " lines · " + p.errCount + " crashes)"),
                        p.hasMagic ? 1 : 2);
                    if (toast) {
                        String prefix = savedToDocs
                            ? t("已保存至文档并解析：", "Saved to Documents & parsed: ")
                            : t("已解析：", "Parsed: ");
                        Toast.makeText(this, prefix + srcBin.getName(), Toast.LENGTH_SHORT).show();
                    }
                });
            } catch (Exception e) {
                setStatus(t("解析异常: ", "Parse error: ") + e.getMessage(), 3);
            }
        }).start();
    }

    private void shareRawBundle() {
        if (lastLogBin == null || !lastLogBin.exists()) {
            showMsg(t("暂无日志", "No Log Loaded"), t("请先点击「一键提取最新日志」。", "Tap \"Extract Latest Log\" first."));
            return;
        }
        try {
            File shareDir = new File(getCacheDir(), "share");
            if (!shareDir.exists()) shareDir.mkdirs();
            ArrayList<Uri> uris = new ArrayList<>();
            uris.add(ShareProvider.uriFor(lastLogBin));
            if (lastHyperFg != null && !lastHyperFg.isEmpty()) {
                File fg = new File(shareDir, "hyperos-fg-latest.txt");
                try (FileOutputStream fos = new FileOutputStream(fg)) {
                    fos.write(lastHyperFg.getBytes(StandardCharsets.UTF_8));
                }
                uris.add(ShareProvider.uriFor(fg));
            }
            Intent share = new Intent(Intent.ACTION_SEND_MULTIPLE);
            share.setType("*/*");
            share.putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
            share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            startActivity(Intent.createChooser(share, t("分享日志 (.bin + 电量)", "Share Log (.bin + FG)")));
        } catch (Exception e) {
            showMsg(t("分享失败", "Share Failed"), e.getMessage());
        }
    }

    private void exportOrCopyCategory() {
        if (parsedLog == null) {
            showMsg(t("暂无日志", "No Log Loaded"), t("请先点击「一键提取最新日志」。", "Tap \"Extract Latest Log\" first."));
            return;
        }
        String text = LogParser.formatCategory(parsedLog, currentCat, lastHyperFg, isZh);
        String catName = LogParser.catNames(isZh)[currentCat];
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("当前分类：", "Category: ") + catName)
            .setItems(new String[]{
                t("复制到剪贴板", "Copy to clipboard"),
                t("导出 .txt 到文档文件夹并分享", "Export .txt to Documents & share")
            }, (d, which) -> {
                if (which == 0) {
                    ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                    if (cm != null) {
                        cm.setPrimaryClip(ClipData.newPlainText("ios-hyper-log", text));
                        Toast.makeText(this, t("已复制当前分类内容", "Copied category content"), Toast.LENGTH_SHORT).show();
                    }
                } else {
                    new Thread(() -> {
                        try {
                            File shareDir = new File(getCacheDir(), "share");
                            if (!shareDir.exists()) shareDir.mkdirs();
                            String name = "ios-log-cat" + currentCat + "-" +
                                new SimpleDateFormat("MMdd-HHmmss", Locale.US).format(new Date()) + ".txt";
                            File out = new File(shareDir, name);
                            try (FileOutputStream fos = new FileOutputStream(out)) {
                                fos.write(text.getBytes(StandardCharsets.UTF_8));
                            }
                            runSu("mkdir -p " + shQuote(LOG_EXPORT_DIR) + " && cp -f " + shQuote(out.getAbsolutePath())
                                + " " + shQuote(LOG_EXPORT_DIR + "/" + name));
                            runOnUiThread(() -> {
                                Intent share = new Intent(Intent.ACTION_SEND);
                                share.setType("text/plain");
                                share.putExtra(Intent.EXTRA_STREAM, ShareProvider.uriFor(out));
                                share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                                startActivity(Intent.createChooser(share, t("分享分类日志", "Share Category Log")));
                            });
                        } catch (Exception e) {
                            runOnUiThread(() -> showMsg(t("导出失败", "Export Failed"), e.getMessage()));
                        }
                    }).start();
                }
            })
            .setNegativeButton(t("取消", "Cancel"), null)
            .show();
    }

    private void showMsg(String title, String body) {
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(title)
            .setMessage(body)
            .setPositiveButton(t("知道了", "OK"), null)
            .show();
    }

    private static String shQuote(String s) {
        return "'" + s.replace("'", "'\"'\"'") + "'";
    }
}
