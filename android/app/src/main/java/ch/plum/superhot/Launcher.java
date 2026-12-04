package ch.plum.superhot;

import android.app.Activity;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;

/** Localized (EN/DE) SUPERHOT launcher & game data importer. */
public class Launcher extends Activity {
    private static final int PICK_FOLDER = 1, PICK_PACK = 2;
    static final String PREFS = "superhot";
    static final String PREF_FULL_RES = "full_res";
    static final String PREF_TOUCH_HUD = "touch_hud";

    private TextView status;
    private ProgressBar bar;
    private Button play, importBtn, packBtn;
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
        sub.setText(getString(R.string.launcher_subtitle, BuildConfig.VERSION_NAME));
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

        CheckBox touchHud = new CheckBox(this);
        touchHud.setText(R.string.opt_touch_controls);
        touchHud.setTextColor(Color.rgb(30, 30, 34));
        touchHud.setPadding(dp(4), dp(4), 0, 0);
        touchHud.setChecked(prefs.getBoolean(PREF_TOUCH_HUD, true));
        touchHud.setOnCheckedChangeListener((v, on) -> prefs.edit().putBoolean(PREF_TOUCH_HUD, on).apply());
        col.addView(touchHud);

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
