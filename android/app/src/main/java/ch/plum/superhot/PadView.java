package ch.plum.superhot;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.MotionEvent;
import android.view.View;

/**
 * Clean FPS touch overlay for SUPERHOT:
 * - Left thumbstick -> WASD movement
 * - Right-side touch drag -> relative mouse look (quick tap -> LMB click / shoot)
 * - Combat cluster (bottom-right): FIRE (LMB), THROW (RMB), JUMP (Space), SWITCH / Hotswitch (E)
 * - Top bar: ESC (Pause), RESTART / Reload (R, supports hold), ENTER (piOS confirm), PAD (toggle)
 * - Supports Auto (auto-hide on physical controller, restore on touch) | Always On | Off
 */
final class PadView extends View {
    static final int TOUCH_MODE_AUTO = 0;
    static final int TOUCH_MODE_ON   = 1;
    static final int TOUCH_MODE_OFF  = 2;

    interface Listener {
        void onKey(int keysym, int scancode, boolean pressed);
        void onMouseDelta(float dx, float dy);
        void onMouseAbs(int x, int y);
        void onMouseButton(int button, boolean pressed);
    }

    /* X11 evdev keycodes + keysyms matching x11_vk_shim.c */
    private static final int KC_ESC = 9,   KS_ESC = 0xff1b;
    private static final int KC_W   = 25,  KS_W   = 'w';
    private static final int KC_E   = 26,  KS_E   = 'e';
    private static final int KC_R   = 27,  KS_R   = 'r';
    private static final int KC_A   = 38,  KS_A   = 'a';
    private static final int KC_S   = 39,  KS_S   = 's';
    private static final int KC_D   = 40,  KS_D   = 'd';
    private static final int KC_SPC = 65,  KS_SPC = ' ';
    private static final int KC_RET = 36,  KS_RET = 0xff0d;

    private static final class Btn {
        final String label;
        final int kind;   /* 0=key, 1=mouseBtn, 2=toggleHud */
        final int accent; /* 0=normal, 1=red(fire), 2=amber(hotswitch) */
        final int a, b;
        final RectF rect = new RectF();
        int pointerId = -1;
        Btn(String label, int kind, int accent, int a, int b) {
            this.label = label; this.kind = kind; this.accent = accent; this.a = a; this.b = b;
        }
    }

    private final Listener listener;
    private final Btn[] buttons;
    private final Btn toggleBtn;
    private int touchMode = TOUCH_MODE_AUTO;
    private boolean hudVisible = true;
    private boolean autoHidden = false;

    private final Paint pFill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint pStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint pText = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint pStick = new Paint(Paint.ANTI_ALIAS_FLAG);

    /* Left virtual stick state */
    private int stickPid = -1;
    private float stickCx, stickCy, stickR;
    private float stickKx, stickKy;
    private boolean keyW, keyA, keyS, keyD;

    /* Right-half look / tap state */
    private int lookPid = -1;
    private float lookLastX, lookLastY;
    private float lookStartX, lookStartY;
    private long lookDownMs;
    private boolean lookMoved;

    private int gameW = 1280, gameH = 720;

    PadView(Context ctx, Listener listener) {
        super(ctx);
        this.listener = listener;
        toggleBtn = new Btn(ctx.getString(R.string.pad_toggle), 2, 0, 0, 0);
        buttons = new Btn[] {
            new Btn(ctx.getString(R.string.pad_fire),      1, 1, 1, 0),
            new Btn(ctx.getString(R.string.pad_throw),     1, 0, 3, 0),
            new Btn(ctx.getString(R.string.pad_jump),      0, 0, KS_SPC, KC_SPC),
            new Btn(ctx.getString(R.string.pad_hotswitch), 0, 2, KS_E,   KC_E),
            new Btn(ctx.getString(R.string.pad_restart),   0, 0, KS_R,   KC_R),
            new Btn(ctx.getString(R.string.pad_enter),     0, 0, KS_RET, KC_RET),
            new Btn(ctx.getString(R.string.pad_menu),      0, 0, KS_ESC, KC_ESC),
            toggleBtn,
        };
        pFill.setStyle(Paint.Style.FILL);
        pStroke.setStyle(Paint.Style.STROKE);
        pStroke.setStrokeWidth(3f);
        pText.setTextAlign(Paint.Align.CENTER);
        pText.setFakeBoldText(true);
        pText.setShadowLayer(2.5f, 0f, 1f, Color.argb(200, 0, 0, 0));
        pStick.setStyle(Paint.Style.FILL);
    }

    void setGameSize(int w, int h) {
        if (w > 0) gameW = w;
        if (h > 0) gameH = h;
    }

    void setTouchMode(int mode) {
        this.touchMode = mode;
        if (mode == TOUCH_MODE_OFF) {
            releaseAllInputs();
            hudVisible = false;
            autoHidden = false;
        } else if (mode == TOUCH_MODE_ON) {
            hudVisible = true;
            autoHidden = false;
        } else {
            hudVisible = !autoHidden;
        }
        invalidate();
    }

    void setControllerPresent(boolean connected) {
        if (touchMode != TOUCH_MODE_AUTO) return;
        if (connected) {
            if (!autoHidden) {
                releaseAllInputs();
                autoHidden = true;
                invalidate();
            }
        } else {
            if (autoHidden) {
                autoHidden = false;
                hudVisible = true;
                invalidate();
            }
        }
    }

    void onControllerActivity() {
        if (touchMode == TOUCH_MODE_AUTO && !autoHidden) {
            releaseAllInputs();
            autoHidden = true;
            invalidate();
        }
    }

    private boolean isControlsActive() {
        if (touchMode == TOUCH_MODE_OFF) return false;
        if (touchMode == TOUCH_MODE_AUTO && autoHidden) return false;
        return hudVisible;
    }

    private boolean isToggleVisible() {
        if (touchMode == TOUCH_MODE_OFF) return false;
        if (touchMode == TOUCH_MODE_AUTO && autoHidden) return false;
        return true;
    }

    private void releaseAllInputs() {
        if (stickPid >= 0) {
            stickPid = -1;
            stickKx = stickCx;
            stickKy = stickCy;
            setWasd(false, false, false, false);
        }
        lookPid = -1;
        for (int i = 0; i < buttons.length - 1; i++) {
            Btn b = buttons[i];
            if (b.pointerId >= 0) {
                b.pointerId = -1;
                if (b.kind == 0) listener.onKey(b.a, b.b, false);
                else if (b.kind == 1) listener.onMouseButton(b.a, false);
            }
        }
    }

    @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        float u = Math.min(w, h) / 100f;
        stickR = u * 15f;
        stickCx = u * 19f;
        stickCy = h - u * 24f;
        stickKx = stickCx;
        stickKy = stickCy;

        float big = u * 16f;
        float med = u * 13f;
        float smH = u * 7.5f;
        float escW = u * 11.5f;
        float rstW = u * 16.5f;
        float padW = u * 11.5f;
        float entW = u * 14f;
        float m = u * 3f;

        /* Bottom-right 2x2 combat cluster */
        /* 0: FIRE (bottom-right) */
        buttons[0].rect.set(w - m - big, h - m - big, w - m, h - m);
        /* 1: THROW (left of FIRE) */
        buttons[1].rect.set(w - m * 2 - big - med, h - m - med, w - m * 2 - big, h - m);
        /* 2: JUMP (above FIRE) */
        buttons[2].rect.set(w - m - med, h - m * 2 - big - med, w - m, h - m * 2 - big);
        /* 3: HOTSWITCH / E (above THROW) */
        buttons[3].rect.set(w - m * 2 - big - med, h - m * 2 - big - med, w - m * 2 - big, h - m * 2 - big);

        /* Top bar: ESC + RESTART (top-left), ENTER + PAD (top-right) */
        /* 6: ESC */
        buttons[6].rect.set(m, m, m + escW, m + smH);
        /* 4: RESTART / R */
        buttons[4].rect.set(m * 2 + escW, m, m * 2 + escW + rstW, m + smH);
        /* 7: PAD toggle */
        toggleBtn.rect.set(w - m - padW, m, w - m, m + smH);
        /* 5: ENTER (left of PAD) */
        buttons[5].rect.set(w - m * 2 - padW - entW, m, w - m * 2 - padW, m + smH);

        pText.setTextSize(u * 2.5f);
    }

    @Override protected void onDraw(Canvas c) {
        if (!isToggleVisible()) return;
        drawBtn(c, toggleBtn);
        if (!isControlsActive()) return;

        /* Left stick base */
        pFill.setColor(Color.argb(90, 18, 18, 22));
        pStroke.setColor(Color.argb(175, 255, 255, 255));
        c.drawCircle(stickCx, stickCy, stickR, pFill);
        c.drawCircle(stickCx, stickCy, stickR, pStroke);

        /* Stick knob */
        pStick.setColor(stickPid >= 0 ? Color.argb(200, 220, 32, 32) : Color.argb(155, 255, 255, 255));
        c.drawCircle(stickKx, stickKy, stickR * 0.42f, pStick);

        for (int i = 0; i < buttons.length - 1; i++) {
            drawBtn(c, buttons[i]);
        }
    }

    private void drawBtn(Canvas c, Btn b) {
        boolean down = b.pointerId >= 0;
        if (b.accent == 1) {
            pFill.setColor(down ? Color.argb(215, 224, 28, 28) : Color.argb(135, 200, 24, 24));
            pStroke.setColor(Color.argb(220, 255, 210, 210));
        } else if (b.accent == 2) {
            pFill.setColor(down ? Color.argb(215, 215, 128, 16) : Color.argb(130, 175, 96, 12));
            pStroke.setColor(Color.argb(215, 255, 232, 180));
        } else {
            pFill.setColor(down ? Color.argb(185, 220, 32, 32) : Color.argb(115, 18, 18, 22));
            pStroke.setColor(Color.argb(180, 255, 255, 255));
        }
        float rad = Math.min(b.rect.width(), b.rect.height()) * 0.28f;
        c.drawRoundRect(b.rect, rad, rad, pFill);
        c.drawRoundRect(b.rect, rad, rad, pStroke);
        pText.setColor(Color.argb(240, 255, 255, 255));
        float ty = b.rect.centerY() - (pText.descent() + pText.ascent()) * 0.5f;
        c.drawText(b.label, b.rect.centerX(), ty, pText);
    }

    private void setWasd(boolean w, boolean a, boolean s, boolean d) {
        if (w != keyW) { keyW = w; listener.onKey(KS_W, KC_W, w); }
        if (a != keyA) { keyA = a; listener.onKey(KS_A, KC_A, a); }
        if (s != keyS) { keyS = s; listener.onKey(KS_S, KC_S, s); }
        if (d != keyD) { keyD = d; listener.onKey(KS_D, KC_D, d); }
    }

    private void updateStick(float x, float y) {
        float dx = x - stickCx;
        float dy = y - stickCy;
        float dist = (float) Math.hypot(dx, dy);
        if (dist > stickR) {
            dx = dx / dist * stickR;
            dy = dy / dist * stickR;
        }
        stickKx = stickCx + dx;
        stickKy = stickCy + dy;
        float nx = dx / stickR;
        float ny = dy / stickR;
        float dz = 0.26f;
        setWasd(ny < -dz, nx < -dz, ny > dz, nx > dz);
    }

    @Override public boolean onTouchEvent(MotionEvent ev) {
        int action = ev.getActionMasked();
        int idx = ev.getActionIndex();
        int pid = ev.getPointerId(idx);

        if (touchMode == TOUCH_MODE_AUTO && autoHidden
                && (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN)) {
            autoHidden = false;
            hudVisible = true;
            invalidate();
        }

        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                float x = ev.getX(idx), y = ev.getY(idx);
                if (isToggleVisible() && toggleBtn.rect.contains(x, y)) {
                    hudVisible = !hudVisible;
                    if (!hudVisible) releaseAllInputs();
                    invalidate();
                    return true;
                }
                if (isControlsActive()) {
                    for (int i = 0; i < buttons.length - 1; i++) {
                        Btn b = buttons[i];
                        if (b.rect.contains(x, y)) {
                            b.pointerId = pid;
                            if (b.kind == 0) listener.onKey(b.a, b.b, true);
                            else if (b.kind == 1) listener.onMouseButton(b.a, true);
                            invalidate();
                            return true;
                        }
                    }
                    if (x < getWidth() * 0.42f && stickPid < 0) {
                        stickPid = pid;
                        updateStick(x, y);
                        invalidate();
                        return true;
                    }
                }
                if (lookPid < 0) {
                    lookPid = pid;
                    lookLastX = lookStartX = x;
                    lookLastY = lookStartY = y;
                    lookDownMs = System.currentTimeMillis();
                    lookMoved = false;
                    int gx = (int) (x * gameW / Math.max(1, getWidth()));
                    int gy = (int) (y * gameH / Math.max(1, getHeight()));
                    listener.onMouseAbs(gx, gy);
                }
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                for (int p = 0; p < ev.getPointerCount(); p++) {
                    int id = ev.getPointerId(p);
                    float x = ev.getX(p), y = ev.getY(p);
                    if (id == stickPid) {
                        updateStick(x, y);
                        invalidate();
                    } else if (id == lookPid) {
                        float dx = x - lookLastX;
                        float dy = y - lookLastY;
                        lookLastX = x;
                        lookLastY = y;
                        if (Math.hypot(x - lookStartX, y - lookStartY) > 12f) lookMoved = true;
                        float scale = 1.6f;
                        listener.onMouseDelta(dx * scale, dy * scale);
                    }
                }
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_CANCEL: {
                if (pid == stickPid || action == MotionEvent.ACTION_CANCEL) {
                    stickPid = -1;
                    stickKx = stickCx;
                    stickKy = stickCy;
                    setWasd(false, false, false, false);
                    invalidate();
                }
                if (pid == lookPid || action == MotionEvent.ACTION_CANCEL) {
                    if (action != MotionEvent.ACTION_CANCEL && !lookMoved
                            && (System.currentTimeMillis() - lookDownMs) < 260) {
                        listener.onMouseButton(1, true);
                        postDelayed(() -> listener.onMouseButton(1, false), 60);
                    }
                    lookPid = -1;
                }
                for (int i = 0; i < buttons.length - 1; i++) {
                    Btn b = buttons[i];
                    if (b.pointerId == pid || action == MotionEvent.ACTION_CANCEL) {
                        if (b.pointerId >= 0) {
                            b.pointerId = -1;
                            if (b.kind == 0) listener.onKey(b.a, b.b, false);
                            else if (b.kind == 1) listener.onMouseButton(b.a, false);
                            invalidate();
                        }
                    }
                }
                return true;
            }
        }
        return true;
    }
}
