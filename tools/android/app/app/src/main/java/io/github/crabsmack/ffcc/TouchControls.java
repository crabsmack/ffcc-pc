package io.github.crabsmack.ffcc;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.hardware.input.InputManager;
import android.view.DisplayCutout;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;

import org.libsdl.app.SDLActivity;

import java.util.Arrays;

/**
 * The buttons on the screen, for a phone without a controller: a stick on the left, which moves to where the thumb lands,
 * and the GameCube's buttons as they lie on its controller. The native side makes a controller of them (android_app.cpp).
 * Options is a keyboard's Menu key, which opens the options menu as Android's Back does (port/p5/options_menu.cpp).
 */
final class TouchControls extends View implements InputManager.InputDeviceListener {
    /** buttons: a bit each, in Button's order; x and y: the stick, -32767 to 32767, right and down positive. */
    private static native void nativeTouch(boolean shown, int buttons, int x, int y);

    /** For a crash report's last inputs (port/debug/played_log.h). */
    private static native void nativeSaw(String what);

    private static final class Button {
        final String label;
        final char side;                   // where x counts from: the left or right edge, the middle
        final float x, y, w, h;            // its middle (y from the bottom edge; below 0, from the top) and its size: dp
        final RectF at = new RectF();

        Button(String label, char side, float x, float y, float w, float h) {
            this.label = label;
            this.side = side;
            this.x = x;
            this.y = y;
            this.w = w;
            this.h = h;
        }
    }

    // The order is android_app.cpp's kTouch, then Options. The game's menus are 4:3 in the middle, so nothing stands there but
    // the edges of B and the stick; the top corners stay free too: left the hearts, the commands and the game's prompts, and with
    // GBAs the player's own GBA screen (down to 200 dp on a phone 403 high), right the radar.
    private final Button[] buttons = {
        new Button("A", 'r', 108, 104, 80, 80),
        new Button("X", 'r', 40, 126, 56, 56),
        new Button("B", 'r', 178, 62, 58, 58),
        new Button("Y", 'r', 132, 176, 56, 56),
        new Button("Map", 'r', 88, -122, 50, 32),
        new Button("Start", 'r', 33, -122, 50, 32),
        new Button("L", 'l', 56, 181, 80, 36),
        new Button("R", 'r', 56, -170, 80, 44),
        new Button("Options", 'r', 150, -122, 64, 32),
    };
    private static final int OPTIONS = 1 << 8;
    private static final float STICK_LEFT = 112, STICK_BOTTOM = 99, STICK_R = 62, KNOB_R = 28;

    private final InputManager input;
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), line = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final float dp;
    private float baseX, baseY, dx, dy;   // the stick: its middle, the knob's way from it
    private int stick = -1, held;         // the finger on the stick; the buttons down
    private final boolean wanted;         // the start screen's Touch controls
    private boolean controller, menu;     // one is connected; the options menu is open

    TouchControls(Context c, boolean wanted) {
        super(c);
        this.wanted = wanted;
        dp = getResources().getDisplayMetrics().density;
        input = (InputManager) c.getSystemService(Context.INPUT_SERVICE);
        line.setStyle(Paint.Style.STROKE);
        line.setStrokeWidth(1.5f * dp);
        text.setTextAlign(Paint.Align.CENTER);
        text.setTypeface(Typeface.DEFAULT_BOLD);
        text.setShadowLayer(2 * dp, 0, 0, 0xC0000000);
    }

    // ---- where -----------------------------------------------------------------------------------------
    private void place() {
        float l = 0, r = 0;
        WindowInsets in = getRootWindowInsets();
        DisplayCutout cut = in != null ? in.getDisplayCutout() : null;
        if (cut != null) {
            l = cut.getSafeInsetLeft();
            r = cut.getSafeInsetRight();
        }
        for (Button b : buttons) {
            float x = b.side == 'r' ? getWidth() - r - b.x * dp : (b.side == 'm' ? getWidth() / 2f : l) + b.x * dp;
            float y = b.y > 0 ? getHeight() - b.y * dp : -b.y * dp;
            b.at.set(x - b.w * dp / 2, y - b.h * dp / 2, x + b.w * dp / 2, y + b.h * dp / 2);
        }
        if (stick < 0) {
            baseX = l + STICK_LEFT * dp;
            baseY = getHeight() - STICK_BOTTOM * dp;
        }
        // a thumb that comes in from the side is on the stick or a button, not Android's Back; Android allows 200 dp of each side
        int w = getWidth(), h = getHeight(), side = Math.round(48 * dp), top = h - Math.round(200 * dp);
        setSystemGestureExclusionRects(Arrays.asList(new Rect(0, top, side, h), new Rect(w - side, top, w, h)));
        invalidate();
    }

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        place();
    }

    @Override
    public WindowInsets onApplyWindowInsets(WindowInsets in) {
        place();
        return super.onApplyWindowInsets(in);
    }

    // ---- fingers ---------------------------------------------------------------------------------------
    @Override
    public boolean onTouchEvent(MotionEvent e) {
        int what = e.getActionMasked(), i = e.getActionIndex();
        boolean up = what == MotionEvent.ACTION_UP || what == MotionEvent.ACTION_POINTER_UP;
        if (what == MotionEvent.ACTION_CANCEL) {
            nativeSaw("the fingers taken away");   // the shade or another window
            letGo();
            return true;
        }
        if (what == MotionEvent.ACTION_DOWN || what == MotionEvent.ACTION_POINTER_DOWN) {
            float x = e.getX(i), y = e.getY(i);
            if (stick < 0 && on(x, y) == 0 && x < getWidth() * 0.4f && y > getHeight() * 0.25f) {
                stick = e.getPointerId(i);
                float r = STICK_R * dp;
                baseX = Math.max(x, r);
                baseY = Math.min(y, getHeight() - r);
            }
        }
        if (up || what == MotionEvent.ACTION_DOWN || what == MotionEvent.ACTION_POINTER_DOWN) {
            int hit = on(e.getX(i), e.getY(i));
            nativeSaw("finger " + (up ? "up" : "down") + " at " + Math.round(e.getX(i)) + "," + Math.round(e.getY(i)) + ": "
                    + (e.getPointerId(i) == stick ? "the stick" : hit != 0 ? buttons[Integer.numberOfTrailingZeros(hit)].label : "nothing"));
        }
        int now = 0;
        for (int k = 0; k < e.getPointerCount(); k++) {
            boolean gone = up && k == i;
            float x = e.getX(k), y = e.getY(k);
            if (e.getPointerId(k) == stick) {
                float r = STICK_R * dp, far = (float) Math.hypot(x - baseX, y - baseY), s = far > r ? r / far : 1;
                dx = (x - baseX) * s;
                dy = (y - baseY) * s;
                if (gone) {
                    stick = -1;
                    dx = dy = 0;
                    place();
                }
            } else if (!gone) {
                now |= on(x, y);   // a finger that slides onto a button presses it
            }
        }
        boolean options = (held & OPTIONS) != 0 && (now & OPTIONS) == 0 && up;
        held = now;
        send();
        if (options) {
            SDLActivity.onNativeKeyDown(KeyEvent.KEYCODE_MENU);
            SDLActivity.onNativeKeyUp(KeyEvent.KEYCODE_MENU);
        }
        return true;
    }

    /** The button at a place, as its bit. */
    private int on(float x, float y) {
        float spare = 8 * dp;
        for (int b = 0; b < buttons.length; b++) {
            RectF at = buttons[b].at;
            if (x > at.left - spare && x < at.right + spare && y > at.top - spare && y < at.bottom + spare) return 1 << b;
        }
        return 0;
    }

    private void letGo() {
        stick = -1;
        held = 0;
        dx = dy = 0;
        place();
        send();
    }

    private void send() {
        float r = STICK_R * dp;
        nativeTouch(wanted && !controller, held & OPTIONS - 1, Math.round(dx / r * 32767), Math.round(dy / r * 32767));
        invalidate();
    }

    // ---- a controller or the options menu takes their place --------------------------------------------
    void menu(boolean open) {
        menu = open;
        show();
    }

    private void show() {
        setVisibility(wanted && !controller && !menu ? VISIBLE : GONE);
        letGo();
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        input.registerInputDeviceListener(this, null);
        controllers();
    }

    @Override
    protected void onDetachedFromWindow() {
        input.unregisterInputDeviceListener(this);
        super.onDetachedFromWindow();
    }

    private void controllers() {
        boolean one = false;
        for (int id : input.getInputDeviceIds()) {
            InputDevice d = input.getInputDevice(id);
            one |= d != null && !d.isVirtual() && (d.supportsSource(InputDevice.SOURCE_GAMEPAD) || d.supportsSource(InputDevice.SOURCE_JOYSTICK));
        }
        controller = one;
        show();
    }

    @Override
    public void onInputDeviceAdded(int id) {
        controllers();
    }

    @Override
    public void onInputDeviceRemoved(int id) {
        controllers();
    }

    @Override
    public void onInputDeviceChanged(int id) {
        controllers();
    }

    // ---- the look --------------------------------------------------------------------------------------
    @Override
    protected void onDraw(Canvas c) {
        for (int b = 0; b < buttons.length; b++) {
            Button u = buttons[b];
            boolean down = (held & 1 << b) != 0;
            float r = Math.min(u.at.width(), u.at.height()) / 2;
            fill.setColor(down ? 0x80FFFFFF : 0x30000000);
            line.setColor(0x90FFFFFF);
            c.drawRoundRect(u.at, r, r, fill);
            c.drawRoundRect(u.at, r, r, line);
            text.setTextSize(u.label.length() > 1 ? 13 * dp : r * 0.8f);
            text.setColor(0xD0FFFFFF);
            c.drawText(u.label, u.at.centerX(), u.at.centerY() - (text.ascent() + text.descent()) / 2, text);
        }
        fill.setColor(0x30000000);
        line.setColor(0x90FFFFFF);
        c.drawCircle(baseX, baseY, STICK_R * dp, fill);
        c.drawCircle(baseX, baseY, STICK_R * dp, line);
        fill.setColor(stick >= 0 ? 0x80FFFFFF : 0x50FFFFFF);
        c.drawCircle(baseX + dx, baseY + dy, KNOB_R * dp, fill);
    }
}
