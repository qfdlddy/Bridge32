package com.zettabridge.launcher;

import android.app.Activity;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.util.Log;
import android.view.View;
import android.view.ViewTreeObserver;

/**
 * Narrow view fixes for a guest screen whose own layout relies on a focus state this platform
 * never gives it.
 *
 * <p>com.cyberon.CTDic paints its translation pane (the layout block that holds the word, the
 * pronunciation and the explanations) with {@code Color.rgb(255,128,64)} while its {@code
 * DetailView} has focus, and black while it does not. The explanation text is black in both
 * states, so with nothing focused the pane is black on black: the headword and buttons show, the
 * explanation does not. Only a d-pad/trackball reaches the detail view through {@code
 * requestFocus()}; a touch user must know to tap the pane first, and any tap on the search box
 * puts it back to black. The pane is therefore kept in the plugin's own focused colour, so the
 * text is readable whether or not it has focus. Nothing else is changed, and the rule only runs
 * for this one package.
 */
final class GuestUiCompat {
    private static final String TAG = "zb-launcher";
    private static final String CYBERON_DICTIONARY = "com.cyberon.CTDic";
    private static final String PANE_ID = "LayoutBlock2";
    /** Color.rgb(255,128,64): the colour the guest itself paints when the detail view is focused. */
    private static final int FOCUSED_PANE_COLOR = 0xFFFF8040;

    private static boolean logged;

    private GuestUiCompat() {}

    /** Runs after the plugin's onCreate, once its content view exists. Never fails the launch. */
    static void afterContent(Activity activity, LoadedPlugin plugin) {
        if (!CYBERON_DICTIONARY.equals(plugin.packageName)) return;
        try {
            final View pane = findPane(activity, plugin);
            if (pane == null) return;
            keepReadable(pane);
            final View root = pane.getRootView();
            if (root == pane) return;
            // The two guest focus handlers repaint the pane black on every focus loss; both
            // dispatch before the global focus callback, so running last restores the colour.
            final ViewTreeObserver initialObserver = root.getViewTreeObserver();
            final ViewTreeObserver.OnGlobalFocusChangeListener focusListener =
                    (oldFocus, newFocus) -> keepReadable(pane);
            final ViewTreeObserver.OnGlobalLayoutListener layoutListener =
                    () -> keepReadable(pane);
            initialObserver.addOnGlobalFocusChangeListener(focusListener);
            initialObserver.addOnGlobalLayoutListener(layoutListener);
            pane.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
                @Override
                public void onViewAttachedToWindow(View v) {}

                @Override
                public void onViewDetachedFromWindow(View v) {
                    ViewTreeObserver current = root.getViewTreeObserver();
                    if (current.isAlive()) {
                        current.removeOnGlobalFocusChangeListener(focusListener);
                        current.removeOnGlobalLayoutListener(layoutListener);
                    }
                    if (initialObserver != current && initialObserver.isAlive()) {
                        initialObserver.removeOnGlobalFocusChangeListener(focusListener);
                        initialObserver.removeOnGlobalLayoutListener(layoutListener);
                    }
                    v.removeOnAttachStateChangeListener(this);
                }
            });
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot keep the CTDic detail pane readable: " + e);
        }
    }

    private static View findPane(Activity activity, LoadedPlugin plugin) {
        int id = plugin.resources.getIdentifier(PANE_ID, "id", plugin.packageName);
        // A rename or a different layout version leaves the pane alone rather than guessing.
        return id == 0 ? null : activity.findViewById(id);
    }

    private static void keepReadable(View pane) {
        Drawable background = pane.getBackground();
        if (background instanceof ColorDrawable
                && ((ColorDrawable) background).getColor() == FOCUSED_PANE_COLOR) {
            return;
        }
        pane.setBackgroundColor(FOCUSED_PANE_COLOR);
        if (logged) return;
        logged = true;
        if (!BuildConfig.DISABLE_DIAGNOSTICS) Log.i(TAG, "CTDic detail pane kept readable");
    }
}
