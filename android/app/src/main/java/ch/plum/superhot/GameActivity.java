package ch.plum.superhot;

import android.app.Activity;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.os.Build;
import android.os.Bundle;
import android.util.DisplayMetrics;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;

import java.io.File;

/** Hosts the native Vulkan SurfaceView and forwards touch/keyboard/gamepad input to libsuperhot.so. */
public class GameActivity extends Activity implements SurfaceHolder.Callback {
    static final int RENDER_HEIGHT_DEFAULT = 720;

    static {
        System.loadLibrary("superhot");
    }

    private static native void nativeSetSurface(Surface surface, int width, int height);
    private static native void nativeConfigureVulkanDriver(String mode, String dir, String lib, String name, String tempDir);
    static native String nativeGetVulkanDriverSummary();
    private static native void nativeStart(String gameDir, String userDir, int width, int height);
    private static native void nativeKey(int keysym, int scancode, boolean pressed);
    private static native void nativeMouseMove(int x, int y, float relDx, float relDy);
    private static native void nativeMouseDelta(float dx, float dy);
    private static native void nativeMouseButton(int button, boolean pressed);
    private static native long nativeGetFrameCount();

    private int renderW = 1280, renderH = 720;
    private boolean started = false;
    private PadView padView;

    private boolean padW, padA, padS, padD;

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        SharedPreferences prefs = getSharedPreferences(Launcher.PREFS, MODE_PRIVATE);
        boolean fullRes = prefs.getBoolean(Launcher.PREF_FULL_RES, false);
        boolean showHud = prefs.getBoolean(Launcher.PREF_TOUCH_HUD, true);

        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int dw = Math.max(dm.widthPixels, dm.heightPixels);
        int dh = Math.min(dm.widthPixels, dm.heightPixels);
        if (fullRes || dh <= RENDER_HEIGHT_DEFAULT) {
            renderW = dw;
            renderH = dh;
        } else {
            renderH = RENDER_HEIGHT_DEFAULT;
            renderW = Math.max(640, (int) Math.round((double) dw * RENDER_HEIGHT_DEFAULT / dh));
            renderW = (renderW + 1) & ~1;
        }

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        SurfaceView sv = new SurfaceView(this);
        sv.getHolder().setFixedSize(renderW, renderH);
        sv.getHolder().addCallback(this);
        root.addView(sv, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        padView = new PadView(this, new PadView.Listener() {
            @Override public void onKey(int keysym, int scancode, boolean pressed) {
                nativeKey(keysym, scancode, pressed);
            }
            @Override public void onMouseDelta(float dx, float dy) {
                nativeMouseDelta(dx, dy);
            }
            @Override public void onMouseAbs(int x, int y) {
                nativeMouseMove(x, y, 0f, 0f);
            }
            @Override public void onMouseButton(int button, boolean pressed) {
                nativeMouseButton(button, pressed);
            }
        });
        padView.setGameSize(renderW, renderH);
        padView.setHudVisible(showHud);
        root.addView(padView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        setContentView(root);
        hideSystemUi();
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemUi();
    }

    private void hideSystemUi() {
        if (Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        nativeSetSurface(holder.getSurface(), renderW, renderH);
        if (!started) {
            started = true;
            File gd = Launcher.gameDir(this);
            File ud = Launcher.userDir(this);
            ud.mkdirs();
            VulkanDriverManager.Config vkCfg = VulkanDriverManager.load(this, Launcher.PREFS);
            nativeConfigureVulkanDriver(vkCfg.mode, vkCfg.dir, vkCfg.lib, vkCfg.name,
                    VulkanDriverManager.tempDir(this).getAbsolutePath());
            nativeStart(gd.getAbsolutePath(), ud.getAbsolutePath(), renderW, renderH);
        }
    }

    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        nativeSetSurface(holder.getSurface(), renderW, renderH);
    }

    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        nativeSetSurface(null, renderW, renderH);
    }

    private boolean mapAndroidKey(int keyCode, boolean down) {
        int ks = 0, kc = 0;
        switch (keyCode) {
            case KeyEvent.KEYCODE_W: case KeyEvent.KEYCODE_DPAD_UP:    ks = 'w'; kc = 25; break;
            case KeyEvent.KEYCODE_A: case KeyEvent.KEYCODE_DPAD_LEFT:  ks = 'a'; kc = 38; break;
            case KeyEvent.KEYCODE_S: case KeyEvent.KEYCODE_DPAD_DOWN:  ks = 's'; kc = 39; break;
            case KeyEvent.KEYCODE_D: case KeyEvent.KEYCODE_DPAD_RIGHT: ks = 'd'; kc = 40; break;
            case KeyEvent.KEYCODE_SPACE: case KeyEvent.KEYCODE_BUTTON_A: ks = ' '; kc = 65; break;
            case KeyEvent.KEYCODE_ENTER: case KeyEvent.KEYCODE_NUMPAD_ENTER: ks = 0xff0d; kc = 36; break;
            case KeyEvent.KEYCODE_ESCAPE: case KeyEvent.KEYCODE_BACK: case KeyEvent.KEYCODE_BUTTON_START:
                ks = 0xff1b; kc = 9; break;
            case KeyEvent.KEYCODE_E: case KeyEvent.KEYCODE_BUTTON_X: ks = 'e'; kc = 26; break;
            case KeyEvent.KEYCODE_R: ks = 'r'; kc = 27; break;
            case KeyEvent.KEYCODE_Q: ks = 'q'; kc = 24; break;
            case KeyEvent.KEYCODE_SHIFT_LEFT: case KeyEvent.KEYCODE_SHIFT_RIGHT: ks = 0xffe1; kc = 50; break;
            case KeyEvent.KEYCODE_CTRL_LEFT: case KeyEvent.KEYCODE_CTRL_RIGHT: ks = 0xffe3; kc = 37; break;
            case KeyEvent.KEYCODE_BUTTON_R1: case KeyEvent.KEYCODE_BUTTON_R2:
                nativeMouseButton(1, down); return true;
            case KeyEvent.KEYCODE_BUTTON_L1: case KeyEvent.KEYCODE_BUTTON_L2: case KeyEvent.KEYCODE_BUTTON_B:
                nativeMouseButton(3, down); return true;
            default:
                if (keyCode >= KeyEvent.KEYCODE_A && keyCode <= KeyEvent.KEYCODE_Z) {
                    ks = 'a' + (keyCode - KeyEvent.KEYCODE_A);
                    kc = 38;
                }
                break;
        }
        if (ks != 0) {
            nativeKey(ks, kc, down);
            return true;
        }
        return false;
    }

    @Override public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (event.getRepeatCount() == 0 && mapAndroidKey(keyCode, true)) return true;
        return super.onKeyDown(keyCode, event);
    }

    @Override public boolean onKeyUp(int keyCode, KeyEvent event) {
        if (mapAndroidKey(keyCode, false)) return true;
        return super.onKeyUp(keyCode, event);
    }

    @Override public boolean onGenericMotionEvent(MotionEvent event) {
        if ((event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
            float lx = event.getAxisValue(MotionEvent.AXIS_X);
            float ly = event.getAxisValue(MotionEvent.AXIS_Y);
            float rx = event.getAxisValue(MotionEvent.AXIS_Z);
            float ry = event.getAxisValue(MotionEvent.AXIS_RZ);
            boolean nw = ly < -0.3f, ns = ly > 0.3f, na = lx < -0.3f, nd = lx > 0.3f;
            if (nw != padW) { padW = nw; nativeKey('w', 25, nw); }
            if (ns != padS) { padS = ns; nativeKey('s', 39, ns); }
            if (na != padA) { padA = na; nativeKey('a', 38, na); }
            if (nd != padD) { padD = nd; nativeKey('d', 40, nd); }
            if (Math.abs(rx) > 0.12f || Math.abs(ry) > 0.12f) {
                nativeMouseDelta(rx * 18f, ry * 18f);
            }
            return true;
        }
        if ((event.getSource() & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) {
            int gx = (int) (event.getX() * renderW / Math.max(1, getWindow().getDecorView().getWidth()));
            int gy = (int) (event.getY() * renderH / Math.max(1, getWindow().getDecorView().getHeight()));
            nativeMouseMove(gx, gy, 0f, 0f);
            return true;
        }
        return super.onGenericMotionEvent(event);
    }
}
