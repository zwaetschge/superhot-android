package ch.plum.superhot;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/** Localized (EN/DE) SUPERHOT launcher & game data importer. */
public class Launcher extends Activity {
    private static final int PICK_FOLDER = 1, PICK_PACK = 2, PICK_VK_DRIVER = 3, EXPORT_LOG = 4;
    static final String PREFS = "superhot";
    static final String PREF_FULL_RES = "full_res";
    static final String PREF_TOUCH_HUD = "touch_hud";
    static final String PREF_TOUCH_MODE = "touch_mode";

    static int loadTouchMode(SharedPreferences prefs) {
        if (prefs.contains(PREF_TOUCH_MODE)) {
            int m = prefs.getInt(PREF_TOUCH_MODE, PadView.TOUCH_MODE_AUTO);
            if (m >= PadView.TOUCH_MODE_AUTO && m <= PadView.TOUCH_MODE_OFF) return m;
        }
        return prefs.getBoolean(PREF_TOUCH_HUD, true) ? PadView.TOUCH_MODE_AUTO : PadView.TOUCH_MODE_OFF;
    }

    private TextView status;
    private ProgressBar bar;
    private Button play, importBtn, packBtn, vkImportBtn, vkRemoveBtn, copyLogBtn, exportLogBtn;
    private Spinner vkSpinner;
    private List<VulkanDriverManager.Option> vkOptions;
    private boolean vkSpinnerBinding = false;
    private ParcelFileDescriptor packFd;
    private GameImporter importer;
    private final Handler ui = new Handler(Looper.getMainLooper());

    static File importDir(Activity a) { return new File(a.getExternalFilesDir(null), "game"); }
    static File obbDir(Activity a) { return a.getObbDir(); }
    static File gameDir(Activity a) {
        File imp = importDir(a);
        if (GameImporter.installed(imp)) return imp;
        File obb = obbDir(a);
        if (obb != null && GameImporter.installed(obb)) return obb;
        return imp;
    }
    static File userDir(Activity a) { return new File(a.getExternalFilesDir(null), "user"); }

    private int dp(int v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (!isTaskRoot() && Intent.ACTION_MAIN.equals(getIntent().getAction())
                && getIntent().hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        importDir(this).mkdirs();
        userDir(this).mkdirs();

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(32), dp(26), dp(32), dp(26));
        col.setBackgroundColor(Color.rgb(245, 245, 245));

        TextView title = new TextView(this);
        title.setText(R.string.launcher_title);
        title.setTextColor(Color.rgb(212, 22, 22));
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 34);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setLetterSpacing(0.14f);
        col.addView(title);

        TextView sub = new TextView(this);
        sub.setText(getString(GameActivity.hasBundledAot(this)
                ? R.string.launcher_subtitle_aot : R.string.launcher_subtitle, BuildConfig.VERSION_NAME));
        sub.setTextColor(Color.rgb(65, 65, 70));
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        sub.setPadding(0, dp(2), 0, dp(18));
        col.addView(sub);

        status = new TextView(this);
        status.setTextColor(Color.rgb(24, 24, 28));
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        status.setPadding(0, 0, 0, dp(10));
        col.addView(status);

        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setVisibility(View.GONE);
        col.addView(bar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(14)));

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(10), 0, 0);

        play = new Button(this);
        play.setText(R.string.btn_play);
        play.setTextColor(Color.WHITE);
        play.setBackgroundColor(Color.rgb(212, 22, 22));
        play.setTypeface(Typeface.DEFAULT_BOLD);
        play.setOnClickListener(v -> startGame());

        importBtn = new Button(this);
        importBtn.setText(R.string.btn_pick_folder);
        importBtn.setOnClickListener(v -> pickFolder());

        packBtn = new Button(this);
        packBtn.setText(R.string.btn_pick_pack);
        packBtn.setOnClickListener(v -> pickPack());

        LinearLayout.LayoutParams pPlay = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.85f);
        pPlay.setMargins(0, 0, dp(8), 0);
        LinearLayout.LayoutParams pImp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.05f);
        pImp.setMargins(0, 0, dp(8), 0);
        LinearLayout.LayoutParams pPack = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.05f);
        row.addView(play, pPlay);
        row.addView(importBtn, pImp);
        row.addView(packBtn, pPack);
        col.addView(row);

        SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);

        CheckBox fullRes = new CheckBox(this);
        fullRes.setText(getString(R.string.opt_full_res, GameActivity.RENDER_HEIGHT_DEFAULT));
        fullRes.setTextColor(Color.rgb(30, 30, 34));
        fullRes.setPadding(dp(4), dp(12), 0, 0);
        fullRes.setChecked(prefs.getBoolean(PREF_FULL_RES, false));
        fullRes.setOnCheckedChangeListener((v, on) -> prefs.edit().putBoolean(PREF_FULL_RES, on).apply());
        col.addView(fullRes);

        TextView touchLabel = new TextView(this);
        touchLabel.setText(R.string.opt_touch_controls);
        touchLabel.setTextColor(Color.rgb(40, 40, 46));
        touchLabel.setTypeface(Typeface.DEFAULT_BOLD);
        touchLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        touchLabel.setPadding(dp(4), dp(12), 0, dp(4));
        col.addView(touchLabel);

        Spinner touchSpinner = new Spinner(this);
        String[] touchLabels = new String[] {
            getString(R.string.touch_mode_auto),
            getString(R.string.touch_mode_on),
            getString(R.string.touch_mode_off)
        };
        ArrayAdapter<String> touchAd = new ArrayAdapter<>(this, android.R.layout.simple_spinner_item, touchLabels);
        touchAd.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        touchSpinner.setAdapter(touchAd);
        touchSpinner.setSelection(loadTouchMode(prefs), false);
        touchSpinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                prefs.edit().putInt(PREF_TOUCH_MODE, pos)
                     .putBoolean(PREF_TOUCH_HUD, pos != PadView.TOUCH_MODE_OFF).apply();
            }
            @Override public void onNothingSelected(AdapterView<?> parent) {}
        });
        col.addView(touchSpinner);

        TextView vkLabel = new TextView(this);
        vkLabel.setText(R.string.vk_section_title);
        vkLabel.setTextColor(Color.rgb(40, 40, 46));
        vkLabel.setTypeface(Typeface.DEFAULT_BOLD);
        vkLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        vkLabel.setPadding(dp(4), dp(14), 0, dp(4));
        col.addView(vkLabel);

        vkSpinner = new Spinner(this);
        vkSpinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                if (vkSpinnerBinding || vkOptions == null || pos < 0 || pos >= vkOptions.size()) return;
                VulkanDriverManager.setMode(Launcher.this, PREFS, vkOptions.get(pos).mode);
            }
            @Override public void onNothingSelected(AdapterView<?> parent) {}
        });
        col.addView(vkSpinner);

        LinearLayout vkRow = new LinearLayout(this);
        vkRow.setOrientation(LinearLayout.HORIZONTAL);
        vkRow.setPadding(0, dp(6), 0, 0);
        vkImportBtn = new Button(this);
        vkImportBtn.setText(R.string.vk_btn_import);
        vkImportBtn.setOnClickListener(v -> pickVulkanDriver());
        vkRemoveBtn = new Button(this);
        vkRemoveBtn.setText(R.string.vk_btn_remove);
        vkRemoveBtn.setOnClickListener(v -> {
            VulkanDriverManager.removeCustomDriver(this, PREFS);
            refreshVulkanDriverUi();
            status.setText(R.string.vk_status_removed);
        });
        LinearLayout.LayoutParams pVkImp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.3f);
        pVkImp.setMargins(0, 0, dp(6), 0);
        LinearLayout.LayoutParams pVkRem = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        vkRow.addView(vkImportBtn, pVkImp);
        vkRow.addView(vkRemoveBtn, pVkRem);
        col.addView(vkRow);

        LinearLayout logRow = new LinearLayout(this);
        logRow.setOrientation(LinearLayout.HORIZONTAL);
        logRow.setPadding(0, dp(4), 0, 0);
        copyLogBtn = new Button(this);
        copyLogBtn.setText(R.string.btn_copy_log);
        copyLogBtn.setOnClickListener(v -> copyDiagnosticLog());
        exportLogBtn = new Button(this);
        exportLogBtn.setText(R.string.btn_export_log);
        exportLogBtn.setOnClickListener(v -> startExportLog());
        LinearLayout.LayoutParams pCopy = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        pCopy.setMargins(0, 0, dp(6), 0);
        LinearLayout.LayoutParams pExp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.3f);
        logRow.addView(copyLogBtn, pCopy);
        logRow.addView(exportLogBtn, pExp);
        col.addView(logRow);
        refreshVulkanDriverUi();

        TextView help = new TextView(this);
        help.setTextColor(Color.rgb(75, 75, 82));
        help.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        help.setPadding(0, dp(16), 0, 0);
        help.setText(getString(R.string.launcher_help, importDir(this).getAbsolutePath()));
        col.addView(help);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.rgb(245, 245, 245));
        scroll.addView(col);
        setContentView(scroll);
        refresh();
    }

    @Override protected void onResume() {
        super.onResume();
        if (importer == null) refresh();
    }

    @Override protected void onDestroy() {
        if (importer != null) importer.cancel();
        closePackFd();
        super.onDestroy();
    }

    private void closePackFd() {
        if (packFd != null) {
            try { packFd.close(); } catch (Exception ignored) { }
            packFd = null;
        }
    }

    private void refresh() {
        File gd = gameDir(this);
        boolean ready = GameImporter.installed(gd);
        play.setEnabled(ready);
        play.setAlpha(ready ? 1.0f : 0.4f);
        importBtn.setEnabled(true);
        packBtn.setEnabled(true);
        bar.setVisibility(View.GONE);
        if (ready) {
            status.setText(getString(R.string.status_ready, gd.getAbsolutePath()));
            return;
        }
        File pack = GameImporter.findPack(importDir(this), obbDir(this), getExternalFilesDir(null), GameImporter.HUB_FALLBACK);
        if (pack != null) {
            status.setText(getString(R.string.status_pack_found, pack.getName(), pack.length() / 1e9));
            runUnpack(pack);
            return;
        }
        double freeGb = GameImporter.freeBytes(importDir(this)) / 1e9;
        status.setText(getString(R.string.status_missing, freeGb));
    }

    private void startGame() {
        startActivity(new Intent(this, GameActivity.class));
    }

    private void pickFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startActivityForResult(i, PICK_FOLDER);
    }

    private void refreshVulkanDriverUi() {
        VulkanDriverManager.Config cfg = VulkanDriverManager.load(this, PREFS);
        vkOptions = VulkanDriverManager.buildOptions(this, cfg);
        String[] labels = new String[vkOptions.size()];
        int sel = 0;
        for (int i = 0; i < vkOptions.size(); i++) {
            labels[i] = vkOptions.get(i).label;
            if (vkOptions.get(i).mode.equals(cfg.mode)) sel = i;
        }
        vkSpinnerBinding = true;
        ArrayAdapter<String> ad = new ArrayAdapter<>(this, android.R.layout.simple_spinner_item, labels);
        ad.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        vkSpinner.setAdapter(ad);
        vkSpinner.setSelection(sel, false);
        vkSpinnerBinding = false;
        vkRemoveBtn.setEnabled(VulkanDriverManager.hasCustomDriver(cfg));
    }

    private void pickVulkanDriver() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startActivityForResult(i, PICK_VK_DRIVER);
    }

    private static String probeGpuLabel() {
        try {
            File f = new File("/sys/class/kgsl/kgsl-3d0/gpu_model");
            if (f.isFile() && f.canRead()) {
                try (BufferedReader br = new BufferedReader(new java.io.FileReader(f))) {
                    String line = br.readLine();
                    if (line != null && !line.trim().isEmpty()) return line.trim();
                }
            }
        } catch (Throwable ignored) {}
        String soc = Build.VERSION.SDK_INT >= 31 ? Build.SOC_MODEL : "";
        return (soc != null && !soc.isEmpty()) ? (Build.HARDWARE + " (" + soc + ")") : Build.HARDWARE;
    }

    private String buildDiagnosticLog(boolean fullForExport) {
        SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        VulkanDriverManager.Config cfg = VulkanDriverManager.load(this, PREFS);
        StringBuilder sb = new StringBuilder();
        sb.append("=== SUPERHOT Android Diagnostic Header ===\n");
        sb.append("APK: v").append(BuildConfig.VERSION_NAME).append(" (code ").append(BuildConfig.VERSION_CODE)
          .append(", ").append(GameActivity.hasBundledAot(this) ? "AOT+JIT" : "Lazy JIT").append(")\n");
        sb.append("Device: ").append(Build.MANUFACTURER).append(" ").append(Build.MODEL)
          .append(" (Android ").append(Build.VERSION.RELEASE).append(", API ").append(Build.VERSION.SDK_INT).append(")\n");
        sb.append("GPU: ").append(probeGpuLabel()).append("\n");
        sb.append("Vulkan Driver: ").append(VulkanDriverManager.describeActive(this, cfg)).append("\n");
        int tm = loadTouchMode(prefs);
        String tmStr = (tm == PadView.TOUCH_MODE_ON) ? "Always On" : (tm == PadView.TOUCH_MODE_OFF ? "Off" : "Auto");
        sb.append("Resolution: ").append(prefs.getBoolean(PREF_FULL_RES, false)
                ? "Native" : (GameActivity.RENDER_HEIGHT_DEFAULT + "p"))
          .append(" | Touch: ").append(tmStr).append(" | Gamepad: evdev Xbox 360\n\n");
        File logFile = new File(userDir(this), "unity.log");
        long maxBytes = fullForExport ? (4L * 1024L * 1024L) : (256L * 1024L);
        if (logFile.isFile() && logFile.length() > 0) {
            try (RandomAccessFile raf = new RandomAccessFile(logFile, "r")) {
                long len = raf.length();
                long start = Math.max(0L, len - maxBytes);
                raf.seek(start);
                byte[] buf = new byte[(int) (len - start)];
                raf.readFully(buf);
                sb.append(start > 0 ? "--- unity.log tail ---\n" : "--- unity.log ---\n");
                for (String line : new String(buf, StandardCharsets.UTF_8).split("\n")) {
                    if (line.contains("VirtualFree") || line.contains("DeleteCriticalSection")) continue;
                    sb.append(line).append('\n');
                }
            } catch (Throwable ignored) {}
        }
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"logcat", "-d", "-t", fullForExport ? "300" : "200",
                    "-s", "SUPERHOT:V", "AndroidRuntime:E", "DEBUG:V"});
            try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                sb.append("--- logcat ---\n");
                String line;
                while ((line = br.readLine()) != null) sb.append(line).append('\n');
            }
        } catch (Throwable ignored) {}
        return sb.toString();
    }

    private void copyDiagnosticLog() {
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("SUPERHOT Log", buildDiagnosticLog(false)));
        }
        Toast.makeText(this, R.string.msg_log_copied, Toast.LENGTH_SHORT).show();
    }

    private void startExportLog() {
        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "superhot-log-" + ts + ".txt");
        startActivityForResult(i, EXPORT_LOG);
    }

    private void pickPack() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/octet-stream" });
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startActivityForResult(i, PICK_PACK);
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        if (res != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        if (req == EXPORT_LOG) {
            exportLogBtn.setEnabled(false);
            new Thread(() -> {
                String err = null;
                try (OutputStream os = getContentResolver().openOutputStream(uri)) {
                    if (os == null) throw new java.io.IOException("cannot open output stream");
                    os.write(buildDiagnosticLog(true).getBytes(StandardCharsets.UTF_8));
                    os.flush();
                } catch (Throwable t) {
                    err = t.getMessage();
                }
                final String fErr = err;
                ui.post(() -> {
                    exportLogBtn.setEnabled(true);
                    if (fErr == null) {
                        Toast.makeText(this, R.string.msg_log_exported, Toast.LENGTH_SHORT).show();
                    } else {
                        Toast.makeText(this, getString(R.string.err_log_export_failed, fErr), Toast.LENGTH_LONG).show();
                    }
                });
            }, "sh-log-export").start();
            return;
        }
        if (req == PICK_VK_DRIVER) {
            vkImportBtn.setEnabled(false);
            new Thread(() -> {
                String okName = null;
                String err = null;
                try {
                    okName = VulkanDriverManager.importFromUri(this, PREFS, uri);
                } catch (Throwable t) {
                    err = t.getMessage();
                }
                final String fName = okName;
                final String fErr = err;
                ui.post(() -> {
                    vkImportBtn.setEnabled(true);
                    refreshVulkanDriverUi();
                    if (fName != null) {
                        status.setText(getString(R.string.vk_status_imported, fName));
                    } else {
                        status.setText(getString(R.string.vk_err_import_failed, String.valueOf(fErr)));
                    }
                });
            }, "sh-vk-import").start();
            return;
        }
        if (req == PICK_FOLDER) {
            beginWork(getString(R.string.status_importing_folder));
            GameImporter imp = importer;
            new Thread(() -> finishWork(imp.importTree(uri)), "sh-import").start();
        } else if (req == PICK_PACK) {
            try {
                closePackFd();
                packFd = getContentResolver().openFileDescriptor(uri, "r");
                if (packFd == null) {
                    status.setText(getString(R.string.status_cannot_open_file, uri.toString()));
                    return;
                }
                beginWork(getString(R.string.status_unpacking, uri.getLastPathSegment()));
                GameImporter imp = importer;
                ParcelFileDescriptor fd = packFd;
                new Thread(() -> {
                    GameImporter.Result r;
                    try (FileInputStream fis = new FileInputStream(fd.getFileDescriptor())) {
                        r = imp.extractPack(fis.getChannel(), null);
                    } catch (Exception e) {
                        r = new GameImporter.Result(false, getString(R.string.err_unpack_failed, e.getMessage()));
                    } finally {
                        closePackFd();
                    }
                    finishWork(r);
                }, "sh-unpack-uri").start();
            } catch (Exception e) {
                status.setText(getString(R.string.status_cannot_open_file, e.getMessage()));
            }
        }
    }

    private void runUnpack(File pack) {
        beginWork(getString(R.string.status_unpacking, pack.getName()));
        GameImporter imp = importer;
        new Thread(() -> finishWork(imp.extractPack(pack, null)), "sh-unpack").start();
    }

    private void beginWork(String label) {
        play.setEnabled(false);
        play.setAlpha(0.4f);
        importBtn.setEnabled(false);
        packBtn.setEnabled(false);
        bar.setVisibility(View.VISIBLE);
        bar.setProgress(0);
        status.setText(label);
        importer = new GameImporter(this, importDir(this), (file, done, total, bps) -> ui.post(() -> {
            int pct = total > 0 ? (int) ((done * 100L) / total) : 0;
            bar.setProgress(total > 0 ? (int) ((done * 1000L) / total) : 0);
            status.setText(getString(R.string.status_progress, file, done / 1e9, total / 1e9, pct, bps / 1e6));
        }));
    }

    private void finishWork(GameImporter.Result r) {
        ui.post(() -> {
            importer = null;
            refresh();
            if (r != null && r.message != null) status.setText(r.message);
        });
    }
}
