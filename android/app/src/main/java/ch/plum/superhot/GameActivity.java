package ch.plum.superhot;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.hardware.input.InputManager;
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
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.Locale;

/**
 * Hosts the native Vulkan SurfaceView and forwards touch, keyboard, mouse, and
 * native Xbox 360 evdev gamepad input to libsuperhot.so.
 */
public class GameActivity extends Activity implements SurfaceHolder.Callback, InputManager.InputDeviceListener {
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
    private static native void nativeSetPadConnected(boolean connected);
    private static native void nativePadState(int buttons, float lx, float ly, float rx, float ry, float lt, float rt);
    private static native long nativeGetFrameCount();

    /* Bitmask matching runtime/src/x11_vk_shim.c sh_set_pad_state() */
    private static final int PAD_A          = 1 << 0;
    private static final int PAD_B          = 1 << 1;
    private static final int PAD_X          = 1 << 2;
    private static final int PAD_Y          = 1 << 3;
    private static final int PAD_LB         = 1 << 4;
    private static final int PAD_RB         = 1 << 5;
    private static final int PAD_BACK       = 1 << 6;
    private static final int PAD_START      = 1 << 7;
    private static final int PAD_GUIDE      = 1 << 8;
    private static final int PAD_LS         = 1 << 9;
    private static final int PAD_RS         = 1 << 10;
    private static final int PAD_DPAD_UP    = 1 << 11;
    private static final int PAD_DPAD_DOWN  = 1 << 12;
    private static final int PAD_DPAD_LEFT  = 1 << 13;
    private static final int PAD_DPAD_RIGHT = 1 << 14;
    private static final int PAD_DPAD_MASK  = PAD_DPAD_UP | PAD_DPAD_DOWN | PAD_DPAD_LEFT | PAD_DPAD_RIGHT;

    private int renderW = 1280, renderH = 720;
    private boolean started = false;
    private PadView padView;
    private InputManager inputManager;

    /* Native Xbox 360 evdev gamepad state */
    private int gpButtons = 0;
    private float gpLX = 0f, gpLY = 0f, gpRX = 0f, gpRY = 0f;
    private float gpLTAnalog = 0f, gpRTAnalog = 0f;
    private boolean gpL2Digital = false, gpR2Digital = false;
    private boolean gpHatActive = false;

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        SharedPreferences prefs = getSharedPreferences(Launcher.PREFS, MODE_PRIVATE);
        boolean fullRes = prefs.getBoolean(Launcher.PREF_FULL_RES, false);
        int touchMode = Launcher.loadTouchMode(prefs);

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
        padView.setTouchMode(touchMode);
        root.addView(padView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        setContentView(root);
        hideSystemUi();

        inputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
        if (inputManager != null) {
            inputManager.registerInputDeviceListener(this, null);
        }
        syncControllerPresence();
    }

    @Override protected void onDestroy() {
        if (inputManager != null) {
            inputManager.unregisterInputDeviceListener(this);
        }
        super.onDestroy();
    }

    @Override public void onInputDeviceAdded(int deviceId)   { syncControllerPresence(); }
    @Override public void onInputDeviceRemoved(int deviceId) { syncControllerPresence(); }
    @Override public void onInputDeviceChanged(int deviceId) { syncControllerPresence(); }

    /**
     * Filters out phantom Android/Xiaomi/POCO sensors (fingerprint, fpc, goodix, uinput-)
     * that advertise SOURCE_GAMEPAD/SOURCE_JOYSTICK without real gamepad buttons/axes.
     */
    private static boolean isRealGamepad(InputDevice dev) {
        if (dev == null || dev.getId() <= 0 || dev.isVirtual()) return false;
        int src = dev.getSources();
        boolean hasGp = (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD;
        boolean hasJoy = (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
        if (!hasGp && !hasJoy) return false;

        String name = dev.getName();
        if (name != null) {
            String low = name.toLowerCase(Locale.ROOT);
            if (low.contains("fingerprint") || low.contains("fpc") || low.contains("goodix")
                    || low.contains("uinput-") || low.contains("hall") || low.contains("gpio")
                    || low.contains("sensor") || low.contains("touchscreen") || low.contains("qwerty")) {
                return false;
            }
        }

        boolean[] ab = dev.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B);
        if (ab.length >= 2 && ab[0] && ab[1]) return true;

        boolean hasAxes = dev.getMotionRange(MotionEvent.AXIS_X, InputDevice.SOURCE_JOYSTICK) != null
                && dev.getMotionRange(MotionEvent.AXIS_Y, InputDevice.SOURCE_JOYSTICK) != null;
        return hasGp && hasAxes;
    }

    private boolean hasRealGamepadConnected() {
        for (int id : InputDevice.getDeviceIds()) {
            if (isRealGamepad(InputDevice.getDevice(id))) return true;
        }
        return false;
    }

    private void syncControllerPresence() {
        boolean present = hasRealGamepadConnected();
        nativeSetPadConnected(present);
        if (padView != null) {
            padView.setControllerPresent(present);
        }
        if (!present) {
            gpButtons = 0;
            gpLX = gpLY = gpRX = gpRY = gpLTAnalog = gpRTAnalog = 0f;
            gpL2Digital = gpR2Digital = gpHatActive = false;
        }
    }

    private void pushPadState() {
        float lt = gpL2Digital ? 1.0f : gpLTAnalog;
        float rt = gpR2Digital ? 1.0f : gpRTAnalog;
        nativePadState(gpButtons, gpLX, gpLY, gpRX, gpRY, lt, rt);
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

    static boolean hasBundledAot(Context ctx) {
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list != null) {
                for (String f : list) {
                    if (f != null && f.endsWith(".bin")) return true;
                }
            }
        } catch (Throwable ignored) {}
        return false;
    }

    static void seedBundledAotCache(Context ctx, File cacheDir) {
        if (ctx == null || cacheDir == null) return;
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list == null || list.length == 0) return;
            if (!cacheDir.exists()) cacheDir.mkdirs();
            byte[] buf = new byte[262144];
            for (String name : list) {
                if (name == null || !name.endsWith(".bin")) continue;
                File out = new File(cacheDir, name);
                long assetLen = -1;
                try (android.content.res.AssetFileDescriptor afd = ctx.getAssets().openFd("aot/" + name)) {
                    assetLen = afd.getLength();
                } catch (Throwable ignored) {}
                if (out.exists() && assetLen > 0 && out.length() >= assetLen) continue;
                File tmp = new File(cacheDir, name + ".tmp");
                try (InputStream is = ctx.getAssets().open("aot/" + name);
                     FileOutputStream fos = new FileOutputStream(tmp)) {
                    int n;
                    while ((n = is.read(buf)) > 0) fos.write(buf, 0, n);
                }
                if (out.exists()) out.delete();
                tmp.renameTo(out);
            }
        } catch (Throwable ignored) {}
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        nativeSetSurface(holder.getSurface(), renderW, renderH);
        if (!started) {
            started = true;
            syncControllerPresence();
            File gd = Launcher.gameDir(this);
            File ud = Launcher.userDir(this);
            ud.mkdirs();
            seedBundledAotCache(this, new File(ud, "jit_cache"));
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

    private int mapGamepadButtonBit(int keyCode, boolean fromGamepad) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A:      return PAD_A;
            case KeyEvent.KEYCODE_BUTTON_B:      return PAD_B;
            case KeyEvent.KEYCODE_BUTTON_X:      return PAD_X;
            case KeyEvent.KEYCODE_BUTTON_Y:      return PAD_Y;
            case KeyEvent.KEYCODE_BUTTON_L1:     return PAD_LB;
            case KeyEvent.KEYCODE_BUTTON_R1:     return PAD_RB;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return PAD_BACK;
            case KeyEvent.KEYCODE_BUTTON_START:  return PAD_START;
            case KeyEvent.KEYCODE_BUTTON_MODE:   return PAD_GUIDE;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return PAD_LS;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return PAD_RS;
            case KeyEvent.KEYCODE_DPAD_UP:       return fromGamepad ? PAD_DPAD_UP : 0;
            case KeyEvent.KEYCODE_DPAD_DOWN:     return fromGamepad ? PAD_DPAD_DOWN : 0;
            case KeyEvent.KEYCODE_DPAD_LEFT:     return fromGamepad ? PAD_DPAD_LEFT : 0;
            case KeyEvent.KEYCODE_DPAD_RIGHT:    return fromGamepad ? PAD_DPAD_RIGHT : 0;
            case KeyEvent.KEYCODE_BACK:          return fromGamepad ? PAD_BACK : 0;
            default:                             return 0;
        }
    }

    private boolean mapKeyboardKey(int keyCode, boolean down) {
        int ks = 0, kc = 0;
        switch (keyCode) {
            case KeyEvent.KEYCODE_W: case KeyEvent.KEYCODE_DPAD_UP:    ks = 'w'; kc = 25; break;
            case KeyEvent.KEYCODE_A: case KeyEvent.KEYCODE_DPAD_LEFT:  ks = 'a'; kc = 38; break;
            case KeyEvent.KEYCODE_S: case KeyEvent.KEYCODE_DPAD_DOWN:  ks = 's'; kc = 39; break;
            case KeyEvent.KEYCODE_D: case KeyEvent.KEYCODE_DPAD_RIGHT: ks = 'd'; kc = 40; break;
            case KeyEvent.KEYCODE_SPACE: ks = ' '; kc = 65; break;
            case KeyEvent.KEYCODE_ENTER: case KeyEvent.KEYCODE_NUMPAD_ENTER: ks = 0xff0d; kc = 36; break;
            case KeyEvent.KEYCODE_ESCAPE: case KeyEvent.KEYCODE_BACK: ks = 0xff1b; kc = 9; break;
            case KeyEvent.KEYCODE_E: ks = 'e'; kc = 26; break;
            case KeyEvent.KEYCODE_R: ks = 'r'; kc = 27; break;
            case KeyEvent.KEYCODE_Q: ks = 'q'; kc = 24; break;
            case KeyEvent.KEYCODE_SHIFT_LEFT: case KeyEvent.KEYCODE_SHIFT_RIGHT: ks = 0xffe1; kc = 50; break;
            case KeyEvent.KEYCODE_CTRL_LEFT: case KeyEvent.KEYCODE_CTRL_RIGHT: ks = 0xffe3; kc = 37; break;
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

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        int keyCode = event.getKeyCode();
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN
                || keyCode == KeyEvent.KEYCODE_VOLUME_MUTE || keyCode == KeyEvent.KEYCODE_POWER) {
            return super.dispatchKeyEvent(event);
        }

        int action = event.getAction();
        boolean down = (action == KeyEvent.ACTION_DOWN);
        boolean up = (action == KeyEvent.ACTION_UP);
        if (!down && !up) return super.dispatchKeyEvent(event);

        InputDevice dev = event.getDevice();
        boolean fromGamepad = isRealGamepad(dev);

        /* Handle digital L2/R2 triggers from controllers natively */
        if (fromGamepad && (keyCode == KeyEvent.KEYCODE_BUTTON_L2 || keyCode == KeyEvent.KEYCODE_BUTTON_R2)) {
            if (keyCode == KeyEvent.KEYCODE_BUTTON_L2) gpL2Digital = down;
            else gpR2Digital = down;
            if (padView != null) padView.onControllerActivity();
            pushPadState();
            return true;
        }

        /* Route physical controller buttons natively to virtual Linux evdev Xbox 360 gamepad */
        int padBit = mapGamepadButtonBit(keyCode, fromGamepad);
        if (padBit != 0 && (fromGamepad || KeyEvent.isGamepadButton(keyCode))) {
            if (event.getRepeatCount() == 0) {
                if (down) gpButtons |= padBit;
                else gpButtons &= ~padBit;
                if (padView != null) padView.onControllerActivity();
                pushPadState();
            }
            return true;
        }

        /* Hardware keyboard & phone Back button -> X11 */
        if (down && event.getRepeatCount() > 0) return true;
        if (mapKeyboardKey(keyCode, down)) return true;
        return super.dispatchKeyEvent(event);
    }

    @Override public boolean onGenericMotionEvent(MotionEvent event) {
        InputDevice dev = event.getDevice();
        if ((event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                && isRealGamepad(dev)) {
            float lx = event.getAxisValue(MotionEvent.AXIS_X);
            float ly = event.getAxisValue(MotionEvent.AXIS_Y);

            boolean hasZ = dev.getMotionRange(MotionEvent.AXIS_Z, InputDevice.SOURCE_JOYSTICK) != null;
            boolean hasRZ = dev.getMotionRange(MotionEvent.AXIS_RZ, InputDevice.SOURCE_JOYSTICK) != null;
            float rx = hasZ ? event.getAxisValue(MotionEvent.AXIS_Z) : event.getAxisValue(MotionEvent.AXIS_RX);
            float ry = hasRZ ? event.getAxisValue(MotionEvent.AXIS_RZ) : event.getAxisValue(MotionEvent.AXIS_RY);

            float lt = Math.max(event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
                                event.getAxisValue(MotionEvent.AXIS_BRAKE));
            float rt = Math.max(event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
                                event.getAxisValue(MotionEvent.AXIS_GAS));
            float hx = event.getAxisValue(MotionEvent.AXIS_HAT_X);
            float hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y);

            gpLX = lx;
            gpLY = ly;
            gpRX = rx;
            gpRY = ry;
            gpLTAnalog = lt;
            gpRTAnalog = rt;

            if (hx != 0f || hy != 0f || gpHatActive) {
                gpButtons &= ~PAD_DPAD_MASK;
                if (hy < -0.5f) gpButtons |= PAD_DPAD_UP;
                if (hy >  0.5f) gpButtons |= PAD_DPAD_DOWN;
                if (hx < -0.5f) gpButtons |= PAD_DPAD_LEFT;
                if (hx >  0.5f) gpButtons |= PAD_DPAD_RIGHT;
                gpHatActive = (hx != 0f || hy != 0f);
            }

            if (padView != null && (Math.abs(lx) > 0.15f || Math.abs(ly) > 0.15f
                    || Math.abs(rx) > 0.15f || Math.abs(ry) > 0.15f
                    || lt > 0.15f || rt > 0.15f || gpHatActive)) {
                padView.onControllerActivity();
            }

            pushPadState();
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
