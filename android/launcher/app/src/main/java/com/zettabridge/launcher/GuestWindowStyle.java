package com.zettabridge.launcher;

import android.app.ActionBar;
import android.app.Activity;
import android.content.res.TypedArray;
import android.os.Build;
import android.util.Log;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

/**
 * Applies a plugin activity's window decoration the way the plugin's own theme asks for it.
 *
 * Three things do not happen by themselves for a plugin. The activity's window was created from
 * the launcher's stub theme before the plugin theme was swapped in, so an action bar or title can
 * survive; a fullscreen guest hides the navigation bar with setSystemUiVisibility, which newer
 * Android releases ignore; and a guest that is not fullscreen is drawn behind the system bars,
 * because the window carries the launcher's targetSdk 35 and Android 15 forces edge-to-edge on it.
 * All three are handled here, so nothing is hidden that the guest did not ask to hide and no old
 * layout loses its top row under the status bar.
 */
final class GuestWindowStyle {
    private static final String TAG = "zb-launcher";

    private GuestWindowStyle() {}

    /**
     * The theme the framework would pick for an app that declares none, by its targetSdk. The old
     * default is a dark, title-bar theme; using a modern light one instead left a grey action bar
     * above games that never asked for one.
     */
    static int defaultTheme(int targetSdk) {
        if (targetSdk >= Build.VERSION_CODES.ICE_CREAM_SANDWICH) return android.R.style.Theme_DeviceDefault;
        if (targetSdk >= Build.VERSION_CODES.HONEYCOMB) return android.R.style.Theme_Holo;
        return android.R.style.Theme;
    }

    /**
     * Runs after the plugin's own onCreate. Old games ask for fullscreen there, by the time our
     * theme pass is long over, so honour what the window says now.
     */
    static void afterCreate(Activity activity) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()
                || !isDecorInstalled(activity)) {
            return;
        }
        try {
            Window window = activity.getWindow();
            if (window == null) return;
            if (!wantsFullWindow(activity)) {
                fitSystemBars(activity);
                return;
            }
            hideActionBar(activity);
            hideSystemBars(activity);
            final View decor = window.getDecorView();
            decor.getViewTreeObserver().addOnWindowFocusChangeListener(focused -> {
                if (focused && !activity.isFinishing() && !activity.isDestroyed()) {
                    hideSystemBars(activity);
                }
            });
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot apply post-create window style: " + e);
        }
    }

    /**
     * True when the guest asked for the whole panel: the fullscreen window flag, or the legacy
     * layout-fullscreen system UI bits a game uses instead of the flag. Such a guest keeps the
     * edge-to-edge window; insetting it would shrink the surface it draws into.
     */
    @SuppressWarnings("deprecation")
    static boolean wantsFullWindow(Activity activity) {
        Window window = activity.getWindow();
        if (window == null) return false;
        if ((window.getAttributes().flags & WindowManager.LayoutParams.FLAG_FULLSCREEN) != 0) {
            return true;
        }
        View decor = window.peekDecorView();
        if (decor == null) return false;
        final int layoutFullscreen = View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
        final int hideBars = View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION;
        return (decor.getSystemUiVisibility() & (layoutFullscreen | hideBars)) != 0;
    }

    /**
     * Puts the content back between the system bars, the way a window that targets an old SDK is
     * laid out. Only the bars are used, never the IME: a plugin that opens the keyboard keeps the
     * old resize/pan behaviour instead of the list jumping.
     */
    private static void fitSystemBars(Activity activity) {
        View content = activity.findViewById(android.R.id.content);
        if (content == null || content.getFitsSystemWindows()) return;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            InsetsR.attach(content);
        } else {
            InsetsLegacy.attach(content);
        }
    }

    /** API 30+: the bars and the display cutout, which is a separate inset there. */
    private static final class InsetsR {
        private InsetsR() {}

        static void attach(View content) {
            content.setOnApplyWindowInsetsListener((view, insets) -> {
                int mask = WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout();
                android.graphics.Insets bars = insets.getInsets(mask);
                view.setPadding(bars.left, bars.top, bars.right, bars.bottom);
                return new WindowInsets.Builder(insets)
                        .setInsets(mask, android.graphics.Insets.NONE)
                        .build();
            });
            content.requestApplyInsets();
        }
    }

    /** API 26-29: the pre-Type system window insets, which include the cutout. */
    @SuppressWarnings("deprecation")
    private static final class InsetsLegacy {
        private InsetsLegacy() {}

        static void attach(View content) {
            content.setOnApplyWindowInsetsListener((view, insets) -> {
                view.setPadding(
                        insets.getSystemWindowInsetLeft(),
                        insets.getSystemWindowInsetTop(),
                        insets.getSystemWindowInsetRight(),
                        insets.getSystemWindowInsetBottom());
                return insets.consumeSystemWindowInsets();
            });
            content.requestApplyInsets();
        }
    }

    static void apply(Activity activity, boolean translated) {
        Window window = activity.getWindow();
        if (window == null) return;
        boolean noTitle = false;
        boolean actionBar = true;
        boolean fullscreen = false;
        try {
            TypedArray a = activity.getTheme().obtainStyledAttributes(new int[] {
                android.R.attr.windowNoTitle,
                android.R.attr.windowActionBar,
                android.R.attr.windowFullscreen,
            });
            noTitle = a.getBoolean(0, false);
            actionBar = a.getBoolean(1, true);
            fullscreen = a.getBoolean(2, false);
            a.recycle();
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot read the plugin window theme: " + e);
        }

        // Requesting it here is the only thing that works: the feature has to be set before the
        // plugin's onCreate calls setContentView. Honour the plugin's own theme attributes rather
        // than stripping title/ActionBar unconditionally for translated apps.
        if (noTitle || !actionBar || fullscreen) {
            try {
                window.requestFeature(Window.FEATURE_NO_TITLE);
            } catch (RuntimeException e) {
                Log.w(TAG, "cannot drop the title bar: " + e);
            }
            hideActionBar(activity);
        }
        if (!fullscreen) return;

        window.setFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN,
                WindowManager.LayoutParams.FLAG_FULLSCREEN);
        hideSystemBars(activity);
    }

    /**
     * Hides the action bar if the window has one.
     *
     * <p>Activity.getActionBar() installs the window decor as a side effect, and
     * PhoneWindow can only build that decor while the activity still resolves framework resources:
     * generateLayout() inflates a platform layout and looks for its content container afterwards.
     * In prepareActivity the plugin's resources are already in place, so that inflation finds no
     * container and throws "Window couldn't find content container view" before the plugin's
     * onCreate ever runs. The bar is therefore only hidden when the decor is already installed;
     * a window that has not built its decor yet gets the feature request instead, which is what
     * actually prevents the bar.
     */
    private static void hideActionBar(Activity activity) {
        if (!isDecorInstalled(activity)) return;
        try {
            ActionBar bar = activity.getActionBar();
            if (bar != null) bar.hide();
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot hide the action bar: " + e);
        }
    }

    /** True once PhoneWindow has built its decor, read from the window without building it. */
    private static boolean isDecorInstalled(Activity activity) {
        Window window = activity.getWindow();
        return window != null && window.peekDecorView() != null;
    }

    @SuppressWarnings("deprecation")
    private static void hideSystemBars(Activity activity) {
        Window window = activity.getWindow();
        if (window == null) return;
        // getDecorView() / getInsetsController() builds the decor, which is only safe once the
        // plugin has created its content view (see hideActionBar).
        if (!isDecorInstalled(activity)) return;
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                window.setDecorFitsSystemWindows(false);
                WindowInsetsController controller = window.getInsetsController();
                if (controller != null) {
                    controller.hide(WindowInsets.Type.systemBars());
                    controller.setSystemBarsBehavior(
                            WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                }
            } else {
                window.getDecorView().setSystemUiVisibility(
                        View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                                | View.SYSTEM_UI_FLAG_FULLSCREEN
                                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot hide the system bars: " + e);
        }
    }
}
