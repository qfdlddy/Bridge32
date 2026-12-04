package com.zettabridge.launcher;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.Application;
import android.app.Instrumentation;
import android.content.ComponentName;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageInfo;
import android.os.Bundle;
import android.util.Log;
import android.view.ContextThemeWrapper;
import android.view.Window;

import java.io.IOException;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/** Plugin runtime of the :guest process: loaded plugins, intent routing and activity fixups. */
final class GuestRuntime {
    private static final String TAG = "zb-launcher";
    static final String EXTRA_PLUGIN = "com.zettabridge.launcher.PLUGIN";
    static final String EXTRA_ACTIVITY = "com.zettabridge.launcher.ACTIVITY";
    static final String EXTRA_SERVICE = "com.zettabridge.launcher.SERVICE";
    static final String EXTRA_INTENT = "com.zettabridge.launcher.INTENT";

    private static final GuestRuntime INSTANCE = new GuestRuntime();

    private final ConcurrentHashMap<String, LoadedPlugin> plugins = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, Object> loadLocks = new ConcurrentHashMap<>();
    private final Map<ComponentName, Class<? extends Activity>> singleTaskStubs = new HashMap<>();
    private final ConcurrentHashMap<String, Set<Activity>> liveActivities = new ConcurrentHashMap<>();
    private final Map<Activity, LoadedPlugin> activityPlugins = Collections.synchronizedMap(new IdentityHashMap<>());
    private Application host;
    private boolean installed;
    private volatile LoadedPlugin current;

    static GuestRuntime get() {
        return INSTANCE;
    }

    boolean isInstalled() {
        return installed;
    }

    void install(Application app) {
        host = app;
        try {
            RuntimeBundle.install(app);
        } catch (IOException e) {
            Diagnostics.report(app, "cannot install the Bridge32 runtime bundle", e, false);
            return;
        }
        HiddenApi.exemptAll();
        try {
            Class<?> activityThread = Class.forName("android.app.ActivityThread");
            Object thread = Reflect.method(activityThread, "currentActivityThread").invoke(null);
            Field field = Reflect.field(activityThread, "mInstrumentation");
            Instrumentation original = (Instrumentation) field.get(thread);
            if (!(original instanceof GuestInstrumentation)) {
                GuestInstrumentation guest = new GuestInstrumentation(this, original);
                try {
                    // Lets inherited, non-overridden methods see the ActivityThread like the original.
                    Method basicInit = Reflect.method(Instrumentation.class, "basicInit", activityThread);
                    basicInit.invoke(guest, thread);
                } catch (ReflectiveOperationException e) {
                    Log.w(TAG, "Instrumentation.basicInit unavailable: " + e);
                }
                field.set(thread, guest);
            }
            installed = true;
            if (!BuildConfig.DISABLE_DIAGNOSTICS) Log.i(TAG, "guest Instrumentation installed");
            PackageManagerHook.install(app, this);
            GuestCompat.install(app, this);
            GuestDeviceIdCompat.install(app, () -> {
                LoadedPlugin cur = current;
                return cur != null ? cur.packageName : null;
            }, !BuildConfig.DISABLE_DIAGNOSTICS);
        } catch (ReflectiveOperationException | RuntimeException e) {
            Log.e(TAG, "cannot install the guest Instrumentation; plugins will not launch", e);
        }
    }

    LoadedPlugin load(String packageName) throws Exception {
        LoadedPlugin existing = plugins.get(packageName);
        if (existing != null) {
            current = existing;
            return existing;
        }
        // Synchronize per package rather than on GuestRuntime so ContentProvider.onCreate() /
        // Application.onCreate() cannot deadlock background threads calling findComponent()/route().
        Object lock = loadLocks.computeIfAbsent(packageName, k -> new Object());
        synchronized (lock) {
            LoadedPlugin p = plugins.get(packageName);
            if (p != null) {
                current = p;
                return p;
            }
            PluginRecord record = PluginStore.find(host, packageName);
            if (record == null) throw new IllegalStateException(packageName + " is not imported");
            // current is set inside LoadedPlugin.load before the plugin Application runs, so its
            // package manager queries already see the plugin's meta-data. Roll back on failure so a
            // partially initialized plugin never remains published as current.
            LoadedPlugin previous = current;
            try {
                p = LoadedPlugin.load(host, record, loaded -> current = loaded);
            } catch (Throwable t) {
                current = previous;
                throw t;
            }
            plugins.put(packageName, p);
            ActivePlugin.record(host, packageName);
            return p;
        }
    }

    /** The plugin launched most recently; all plugins share the :guest process. */
    LoadedPlugin current() {
        return current;
    }

    /** An in-process plugin ContentProvider matching an authority, for ContentResolver / PackageManager hooks. */
    LoadedPlugin.LocalProvider findLocalProvider(String authority) {
        if (authority == null || authority.isEmpty()) return null;
        LoadedPlugin cur = current;
        if (cur != null) {
            LoadedPlugin.LocalProvider local = cur.providersByAuthority.get(authority);
            if (local != null) return local;
        }
        for (LoadedPlugin p : plugins.values()) {
            LoadedPlugin.LocalProvider local = p.providersByAuthority.get(authority);
            if (local != null) return local;
        }
        return null;
    }

    /** A plugin component by class name, for the IPackageManager method that asks for it. */
    android.content.pm.ComponentInfo findComponent(String method, String className) {
        LoadedPlugin cur = current;
        if (cur != null) {
            android.content.pm.ComponentInfo info = componentOf(cur, method, className);
            if (info != null) return info;
        }
        for (LoadedPlugin p : plugins.values()) {
            android.content.pm.ComponentInfo info = componentOf(p, method, className);
            if (info != null) return info;
        }
        return null;
    }

    private static android.content.pm.ComponentInfo componentOf(LoadedPlugin p, String method, String className) {
        switch (method) {
            case "getServiceInfo":
                return p.services.get(className);
            case "getActivityInfo":
                return p.activities.get(className);
            case "getReceiverInfo":
                return p.receivers.get(className);
            case "getProviderInfo":
                return p.providerInfos.get(className);
            default:
                return null;
        }
    }

    boolean isRunning(String packageName) {
        Set<Activity> set = liveActivities.get(packageName);
        if (set == null) return false;
        set.removeIf(a -> a == null || a.isFinishing() || a.isDestroyed());
        if (set.isEmpty()) {
            liveActivities.computeIfPresent(packageName, (k, s) -> s.isEmpty() ? null : s);
            return false;
        }
        return true;
    }

    /**
     * The imported plugin that declares a receiver class. A notification alarm wakes this process
     * from cold, so nothing is loaded yet: the manifest of every imported plugin is consulted,
     * from its cached parse, and the owner is then loaded normally.
     */
    LoadedPlugin pluginForReceiver(String className) throws Exception {
        for (LoadedPlugin p : plugins.values()) {
            if (p.receivers.containsKey(className)) return p;
        }
        for (PluginRecord record : PluginStore.list(host)) {
            PackageInfo info = PluginStore.loadPackageInfo(host, record);
            if (info == null || info.receivers == null) continue;
            for (ActivityInfo receiver : info.receivers) {
                if (className.equals(receiver.name)) return load(record.packageName);
            }
        }
        return null;
    }

    /** Rewrites an intent that names a plugin activity to the matching stub; others pass through. */
    Intent route(Intent intent) {
        if (intent == null || intent.getComponent() == null) return intent;
        ComponentName c = intent.getComponent();
        String targetPackage = c.getPackageName();
        String className = c.getClassName();
        String hostPackage = host.getPackageName();
        if (hostPackage.equals(targetPackage) && className.startsWith(Stubs.class.getName())) {
            return intent;  // already a stub intent
        }
        LoadedPlugin cur = current;
        if (cur != null && (hostPackage.equals(targetPackage) || cur.packageName.equals(targetPackage))) {
            ActivityInfo ai = cur.activities.get(className);
            if (ai != null) return stubIntent(cur, ai, intent);
        }
        for (LoadedPlugin p : plugins.values()) {
            if (!hostPackage.equals(targetPackage) && !p.packageName.equals(targetPackage)) continue;
            ActivityInfo ai = p.activities.get(className);
            if (ai != null) return stubIntent(p, ai, intent);
        }
        return intent;
    }

    private Intent stubIntent(LoadedPlugin p, ActivityInfo ai, Intent original) {
        Intent stub = new Intent(host, stubFor(p, ai));
        stub.setFlags(original.getFlags());
        stub.putExtra(EXTRA_PLUGIN, p.packageName);
        stub.putExtra(EXTRA_ACTIVITY, ai.name);
        stub.putExtra(EXTRA_INTENT, new Intent(original));
        return stub;
    }

    private Class<? extends Activity> stubFor(LoadedPlugin p, ActivityInfo ai) {
        switch (ai.launchMode) {
            case ActivityInfo.LAUNCH_SINGLE_TOP:
                return Stubs.SingleTop.class;
            case ActivityInfo.LAUNCH_SINGLE_TASK:
                // Android reuses singleTask activities by their manifest component, so two guest
                // classes sharing one stub would receive each other's intents. A guest component
                // keeps its slot for the lifetime of the guest process.
                ComponentName guest = new ComponentName(p.packageName, ai.name);
                synchronized (singleTaskStubs) {
                    return singleTaskStubs.computeIfAbsent(guest, component -> {
                        int index = singleTaskStubs.size();
                        if (index >= Stubs.SINGLE_TASK.size()) {
                            Log.w(TAG, "No singleTask slot for " + component + "; launching as standard");
                            return Stubs.Standard.class;
                        }
                        return Stubs.SINGLE_TASK.get(index);
                    });
                }
            case ActivityInfo.LAUNCH_SINGLE_INSTANCE:
                return Stubs.SingleInstance.class;
            default:
                break;
        }
        switch (ai.screenOrientation) {
            case ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE:
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE:
            case ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE:
            case ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE:
                return Stubs.Landscape.class;
            case ActivityInfo.SCREEN_ORIENTATION_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_USER_PORTRAIT:
                return Stubs.Portrait.class;
            default:
                return Stubs.Standard.class;
        }
    }

    /** Called from Instrumentation.newActivity: the plugin activity for a stub intent, or null. */
    Activity instantiatePluginActivity(Intent intent) {
        if (intent == null) return null;
        String packageName;
        String activity;
        try {
            intent.setExtrasClassLoader(GuestRuntime.class.getClassLoader());
            packageName = intent.getStringExtra(EXTRA_PLUGIN);
            activity = intent.getStringExtra(EXTRA_ACTIVITY);
        } catch (RuntimeException e) {
            return null;
        }
        if (packageName == null || activity == null) return null;
        try {
            LoadedPlugin p = load(packageName);
            Activity instance = (Activity) p.classLoader.loadClass(activity).getDeclaredConstructor().newInstance();
            activityPlugins.put(instance, p);
            return instance;
        } catch (Throwable t) {
            Diagnostics.report(host, "cannot instantiate " + packageName + "/" + activity, t, true);
            return null;
        }
    }

    private LoadedPlugin pluginOf(Activity activity) {
        if (activity == null || activity instanceof Stubs.Base) return null;
        LoadedPlugin tracked = activityPlugins.get(activity);
        if (tracked != null) return tracked;
        ClassLoader cl = activity.getClass().getClassLoader();
        for (LoadedPlugin p : plugins.values()) {
            if (p.classLoader == cl) return p;
        }
        // Framework-loaded activities such as android.app.NativeActivity have BootClassLoader;
        // fall back to EXTRA_PLUGIN on the stub intent if the instance map was not populated.
        Intent intent = activity.getIntent();
        if (intent != null) {
            try {
                intent.setExtrasClassLoader(GuestRuntime.class.getClassLoader());
                String pkg = intent.getStringExtra(EXTRA_PLUGIN);
                if (pkg != null) {
                    LoadedPlugin p = plugins.get(pkg);
                    if (p != null) {
                        activityPlugins.put(activity, p);
                        return p;
                    }
                }
            } catch (RuntimeException ignored) {
                // Already unwrapped or contains guest Parcelables.
            }
        }
        return null;
    }

    /** Unwraps a routed stub intent before delivering it to a reused plugin activity's onNewIntent. */
    Intent unwrapNewIntent(Activity activity, Intent intent) {
        if (intent == null) return null;
        LoadedPlugin p = pluginOf(activity);
        if (p == null) return intent;
        intent.setExtrasClassLoader(p.classLoader);
        try {
            Intent original = intent.getParcelableExtra(EXTRA_INTENT);
            if (original != null) {
                original.setExtrasClassLoader(p.classLoader);
                return original;
            }
        } catch (RuntimeException ignored) {
            // Keep intent with plugin classLoader if EXTRA_INTENT is absent or non-Intent.
        }
        return intent;
    }

    /**
     * Runs after Activity.attach and before onCreate. attach() gave the activity the stub's
     * context, and creating its window already cached launcher resources and theme, so those
     * caches are cleared before the plugin theme is applied.
     */
    void prepareActivity(Activity activity, Bundle icicle) {
        LoadedPlugin p = pluginOf(activity);
        if (p == null) return;
        liveActivities.compute(p.packageName, (k, set) -> {
            if (set == null) set = Collections.newSetFromMap(new ConcurrentHashMap<>());
            set.add(activity);
            return set;
        });
        ActivityInfo ai = p.activities.get(activity.getClass().getName());

        Reflect.trySet(ContextWrapper.class, activity, "mBase", new PluginContext(activity.getBaseContext(), p));
        Reflect.trySet(ContextThemeWrapper.class, activity, "mResources", null);
        Reflect.trySet(ContextThemeWrapper.class, activity, "mTheme", null);
        Reflect.trySet(ContextThemeWrapper.class, activity, "mInflater", null);
        Reflect.trySet(Window.class, activity.getWindow(), "mWindowStyle", null);
        if (p.application != null) Reflect.trySet(Activity.class, activity, "mApplication", p.application);

        int theme = ai != null ? ai.getThemeResource() : p.appInfo.theme;
        activity.setTheme(theme != 0 ? theme : GuestWindowStyle.defaultTheme(p.appInfo.targetSdkVersion));

        GuestWindowStyle.apply(activity, p.record != null && p.record.isTranslated());

        Intent stubIntent = activity.getIntent();
        if (stubIntent != null) {
            Intent original = null;
            try {
                stubIntent.setExtrasClassLoader(GuestRuntime.class.getClassLoader());
                original = stubIntent.getParcelableExtra(EXTRA_INTENT);
            } catch (RuntimeException ignored) {
                // Already unwrapped or contains custom guest Parcelables.
            }
            if (original != null) {
                original.setExtrasClassLoader(p.classLoader);
                activity.setIntent(original);
            } else {
                stubIntent.setExtrasClassLoader(p.classLoader);
            }
        }
        if (icicle != null) icicle.setClassLoader(p.classLoader);

        CharSequence title = p.label;
        if (ai != null) {
            if (ai.screenOrientation != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED) {
                activity.setRequestedOrientation(ai.screenOrientation);
            }
            if (ai.softInputMode != 0) activity.getWindow().setSoftInputMode(ai.softInputMode);
            if (ai.labelRes != 0) {
                try {
                    title = p.resources.getText(ai.labelRes);
                } catch (RuntimeException ignored) {
                    // keep the application label
                }
            } else if (ai.nonLocalizedLabel != null) {
                title = ai.nonLocalizedLabel;
            }
        }
        activity.setTitle(title);
        activity.setTaskDescription(new ActivityManager.TaskDescription(p.label, p.icon()));
    }

    /** Runs after onCreate when the plugin's window decor and content view have been built. */
    void prepareActivityContent(Activity activity) {
        LoadedPlugin p = pluginOf(activity);
        if (p == null) return;
        GuestWindowStyle.afterCreate(activity);
        if (p.record != null && p.record.hideAds) AdHider.attach(activity);
        GuestUiCompat.afterContent(activity, p);
        GuestMenuCompat.afterContent(activity, p);
    }

    void onActivityDestroyed(Activity activity) {
        LoadedPlugin p = activityPlugins.remove(activity);
        if (p == null) p = pluginOf(activity);
        if (p == null) return;
        liveActivities.computeIfPresent(p.packageName, (k, set) -> {
            set.remove(activity);
            return set.isEmpty() ? null : set;
        });
    }
}
