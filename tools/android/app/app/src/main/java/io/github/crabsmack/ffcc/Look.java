package io.github.crabsmack.ffcc;

import android.app.Activity;
import android.content.res.ColorStateList;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.LayerDrawable;
import android.graphics.drawable.StateListDrawable;
import android.widget.Button;

/** The launcher's look without a disc (port/online/skin.cpp, where g_art is false), for the screen before it: its pictures come from the disc. */
final class Look {
    static final int GROUND = 0xFF4A6256, INK = 0xFF33230F, TITLE = 0xFF7A3210;
    private final float dp;

    Look(Activity a) {
        dp = a.getResources().getDisplayMetrics().density;
    }

    int px(float n) {
        return Math.round(n * dp);
    }

    /** A brown frame round parchment; what lies in it keeps 30 dp off its edge. */
    Drawable panel() {
        LayerDrawable d = new LayerDrawable(new Drawable[] { box(0x46000000, 0, 0, 10), box(0xFF685828, 0xFF382E12, 2, 10), box(0xFFCDB083, 0x8C463012, 2, 4) });
        d.setLayerInset(0, 0, px(4), 0, 0);
        d.setLayerInset(1, 0, 0, 0, px(4));
        d.setLayerInset(2, px(14), px(14), px(14), px(18));
        return d;
    }

    /** go: the green one. A controller's choice has a white edge. */
    void dress(Button b, boolean go) {
        StateListDrawable s = new StateListDrawable();
        s.addState(new int[] { android.R.attr.state_pressed }, pill(go, go ? 0xFF86AA32 : 0xFFD2B06A, false));
        s.addState(new int[] { android.R.attr.state_focused }, pill(go, go ? 0xFFB4DA58 : 0xFFF8DC9C, true));
        s.addState(new int[0], pill(go, go ? 0xFF9CC43C : 0xFFECCB80, false));
        b.setBackground(s);
        b.setTextColor(ColorStateList.valueOf(go ? 0xFF20300A : 0xFF3B2205));
        b.setStateListAnimator(null);   // no shadow of Android's
        b.setMinHeight(px(50));
        b.setPadding(px(18), px(6), px(18), px(9));
    }

    private Drawable pill(boolean go, int face, boolean chosen) {
        LayerDrawable d = new LayerDrawable(new Drawable[] { box(go ? 0xFF4C6A18 : 0xFF8A6424, 0, 0, 14),
                box(face, chosen ? 0xFFFFFFFF : go ? 0xCC4F6F18 : 0xCC7B5619, chosen ? 3 : 1, 14) });
        d.setLayerInset(0, 0, px(3), 0, 0);
        d.setLayerInset(1, 0, 0, 0, px(3));
        return d;
    }

    private GradientDrawable box(int fill, int edge, float wide, float round) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(fill);
        g.setCornerRadius(px(round));
        if (wide > 0) g.setStroke(px(wide), edge);
        return g;
    }
}
