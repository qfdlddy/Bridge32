package com.zettabridge.launcher;

import android.app.Activity;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import android.view.Window;
import android.widget.FrameLayout;
import android.widget.TextView;

/**
 * An on-screen menu entry for a guest that predates the action bar.
 *
 * <p>A plugin that targets an SDK below Honeycomb never had an on-screen menu button: its menu
 * was the hardware MENU key, and the framework still answers that key with the legacy bottom
 * panel. A touch device has no such key, so the menu is unreachable even though the panel is
 * built from the plugin's own {@code onCreateOptionsMenu}. This adds the missing entry: a small
 * floating button in the content frame that opens and closes that same panel.
 *
 * <p>The panel itself has a platform bug on the reopen path that has to be worked around.
 * {@code PhoneWindow.closePanel} nulls {@code shownPanelView} but leaves {@code decorView} set
 * and {@code refreshDecorView} false; the next {@code openPanel} therefore skips
 * {@code initializePanelContent} and bails out at {@code hasPanelItems}, so a legacy options menu
 * opens exactly once per activity. Setting {@code refreshDecorView} before opening makes the next
 * open rebuild the panel view, which is what a configuration change already does. Nothing about
 * the guest is changed, and the fix is scoped to guests that have no action bar to begin with.
 */
final class GuestMenuCompat {
    private static final String TAG = "zb-launcher";
    private static final String BUTTON_TAG = "zb.menu.button";

    private static boolean logged;

    private GuestMenuCompat() {}

    /** Runs after the plugin's onCreate, once its content view exists. Never fails the launch. */
    static void afterContent(Activity activity, LoadedPlugin plugin) {
        if (plugin.appInfo == null
                || plugin.appInfo.targetSdkVersion >= Build.VERSION_CODES.HONEYCOMB) {
            return;
        }
        // A fullscreen guest owns the whole surface (a game); a button would sit on its picture.
        if (GuestWindowStyle.wantsFullWindow(activity)) return;
        // An activity that never declares an options menu has nothing to open; leaving the
        // button off it keeps screens such as settings free of a dead control.
        if (!declaresOptionsMenu(activity)) return;
        try {
            View content = activity.findViewById(android.R.id.content);
            if (!(content instanceof ViewGroup)) return;
            final ViewGroup parent = (ViewGroup) content;
            if (parent.findViewWithTag(BUTTON_TAG) != null) return;

            final TextView button = new TextView(activity);
            button.setTag(BUTTON_TAG);
            button.setText("\u22ee");  // vertical ellipsis, the modern overflow glyph
            button.setTextColor(0xFFFFFFFF);
            button.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
            button.setGravity(Gravity.CENTER);
            button.setContentDescription("Menu");
            button.setClickable(true);
            button.setFocusable(false);

            float density = activity.getResources().getDisplayMetrics().density;
            int size = Math.round(36 * density);
            int margin = Math.round(6 * density);
            GradientDrawable background = new GradientDrawable();
            background.setShape(GradientDrawable.OVAL);
            background.setColor(0xB3000000);
            background.setStroke(Math.max(1, Math.round(density)), 0x66FFFFFF);
            button.setBackground(background);

            final FrameLayout.LayoutParams lp =
                    new FrameLayout.LayoutParams(size, size, Gravity.TOP | Gravity.END);
            lp.topMargin = margin;
            lp.setMarginEnd(margin);
            button.setOnClickListener(v -> toggle(activity));
            parent.addView(button, lp);

            // A guest that sets its content again removes or covers the button; re-attach it if
            // detached and keep it on top, then unregister when the content container detaches.
            final ViewTreeObserver initialObserver = parent.getViewTreeObserver();
            final ViewTreeObserver.OnGlobalLayoutListener layoutListener = () -> {
                if (activity.isFinishing() || activity.isDestroyed()) return;
                if (parent.findViewWithTag(BUTTON_TAG) == null) {
                    if (button.getParent() == null) {
                        parent.addView(button, lp);
                    }
                    return;
                }
                if (button.getParent() == parent
                        && parent.getChildAt(parent.getChildCount() - 1) != button) {
                    button.bringToFront();
                }
            };
            initialObserver.addOnGlobalLayoutListener(layoutListener);
            parent.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
                @Override
                public void onViewAttachedToWindow(View v) {}

                @Override
                public void onViewDetachedFromWindow(View v) {
                    ViewTreeObserver current = v.getViewTreeObserver();
                    if (current.isAlive()) {
                        current.removeOnGlobalLayoutListener(layoutListener);
                    }
                    if (initialObserver != current && initialObserver.isAlive()) {
                        initialObserver.removeOnGlobalLayoutListener(layoutListener);
                    }
                    v.removeOnAttachStateChangeListener(this);
                }
            });

            if (!logged && !BuildConfig.DISABLE_DIAGNOSTICS) {
                logged = true;
                Log.i(TAG, "legacy menu button added for " + plugin.packageName);
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot add the legacy menu button: " + e);
        }
    }

    /**
     * True when the activity or one of its own superclasses declares an options menu. The SDK
     * default lives on {@link Activity}, so any other declaring class means the guest has items.
     */
    private static boolean declaresOptionsMenu(Activity activity) {
        return declares(activity, "onCreateOptionsMenu") || declares(activity, "onPrepareOptionsMenu");
    }

    private static boolean declares(Activity activity, String name) {
        try {
            java.lang.reflect.Method method =
                    activity.getClass().getMethod(name, android.view.Menu.class);
            return method.getDeclaringClass() != Activity.class;
        } catch (NoSuchMethodException e) {
            return false;
        }
    }

    /** Opens the guest's own options panel, or closes it when it is already showing. */
    private static void toggle(Activity activity) {
        try {
            Window window = activity.getWindow();
            Object state = optionsPanelState(window);
            boolean open = state != null && readBoolean(state, "isOpen");
            if (open && panelIsShowing(state)) {
                activity.closeOptionsMenu();
                return;
            }
            // A panel can be flagged open while nothing of it is on screen: the framework leaves
            // that flag behind when a MENU key press opens the panel and a second one is ignored.
            // Closing it first clears the stale state so this tap still shows the panel.
            if (open) activity.closeOptionsMenu();
            if (state != null) writeBoolean(state, "refreshDecorView", true);
            activity.openOptionsMenu();
        } catch (Throwable t) {
            // A reflection failure only costs the reopen fix, not the first open.
            Log.w(TAG, "cannot toggle the guest options menu: " + t);
            try {
                activity.openOptionsMenu();
            } catch (RuntimeException ignored) {
                // The window is gone; nothing to open.
            }
        }
    }

    /** True when the panel's own view is attached and visible, not merely flagged open. */
    private static boolean panelIsShowing(Object state) {
        try {
            Object view = Reflect.field(state.getClass(), "shownPanelView").get(state);
            return view instanceof View && ((View) view).isShown();
        } catch (Exception e) {
            // Cannot tell; trust the flag rather than closing and reopening in one tap.
            return true;
        }
    }

    /** The {@code PanelFeatureState} of {@code FEATURE_OPTIONS_PANEL} (index 0), or null. */
    private static Object optionsPanelState(Window window) throws Exception {
        if (window == null) return null;
        Class<?> phoneWindow = Class.forName("com.android.internal.policy.PhoneWindow");
        Object value = Reflect.field(phoneWindow, "mPanels").get(window);
        if (!(value instanceof Object[])) return null;
        Object[] states = (Object[]) value;
        return states.length > 0 ? states[0] : null;
    }

    private static boolean readBoolean(Object state, String name) throws Exception {
        return Reflect.field(state.getClass(), name).getBoolean(state);
    }

    private static void writeBoolean(Object state, String name, boolean value) throws Exception {
        Reflect.field(state.getClass(), name).setBoolean(state, value);
    }
}
