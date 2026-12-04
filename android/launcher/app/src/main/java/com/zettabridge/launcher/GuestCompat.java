package com.zettabridge.launcher;

import android.app.ActivityManager;
import android.app.PendingIntent;
import android.content.ContentProvider;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ProviderInfo;
import android.os.Build;
import android.util.Log;

import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Compatibility behavior that a pre-API-31 guest needs from the platform.
 *
 * <p>The guest runs inside the launcher's package, so the framework applies the launcher's
 * targetSdk (35) to it. A guest compiled against an old SDK knows nothing about that: {@code
 * NotifyingService.AddNotify} calls {@code PendingIntent.getActivity(this, 0, intent, 0)} with no
 * mutability flag, which API 31+ rejects through {@code
 * android.compat.Compatibility.isChangeEnabled(160794467L)}.
 *
 * <p>Simply disabling that check would create implicit mutable {@link PendingIntent}s owned by the
 * launcher UID, which is a security hazard and crashes on Android 14+ ({@code
 * BLOCK_MUTABLE_IMPLICIT_PENDING_INTENT}). Instead, on API 31+ we first hook {@code
 * IActivityManager.getIntentSender*} to inject {@link PendingIntent#FLAG_IMMUTABLE} whenever
 * neither mutability flag is set, and only after that hook is in place do we relax the client-side
 * {@code PENDING_INTENT_EXPLICIT_MUTABILITY_REQUIRED} check so legacy calls reach our hook and
 * become immutable before crossing the binder.
 */
final class GuestCompat {
    private static final String TAG = "zb-launcher";

    /** Change id of PENDING_INTENT_EXPLICIT_MUTABILITY_REQUIRED (Android 12). */
    private static final long PENDING_INTENT_EXPLICIT_MUTABILITY_REQUIRED = 160794467L;
    private static final int FLAG_MUTABLE_BIT = 1 << 25;
    private static final int FLAG_IMMUTABLE_BIT = PendingIntent.FLAG_IMMUTABLE;

    private static boolean installed;
    private static volatile Field contentProviderHolderLocalField;
    private static volatile boolean contentProviderHolderLocalChecked;

    private GuestCompat() {}

    /** Injects FLAG_IMMUTABLE when neither mutability flag is specified. */
    static int normalizePendingIntentFlags(int flags) {
        if ((flags & (FLAG_IMMUTABLE_BIT | FLAG_MUTABLE_BIT)) == 0) {
            return flags | FLAG_IMMUTABLE_BIT;
        }
        return flags;
    }

    /** Strips any leading {@code <userId>@} prefix from an Android ContentProvider authority. */
    static String stripUserIdFromAuthority(String authority) {
        if (authority == null) return null;
        int at = authority.lastIndexOf('@');
        return at >= 0 ? authority.substring(at + 1) : authority;
    }

    /**
     * Extracts the target ContentProvider authority from {@code IActivityManager.getContentProvider*}
     * across API 26-35 parameter layouts, or returns null for all other methods.
     */
    static String extractProviderAuthority(Method method, Object[] args) {
        if (method == null || args == null || args.length == 0) return null;
        String name = method.getName();
        Class<?>[] params = method.getParameterTypes();
        if ("getContentProvider".equals(name)) {
            // API 29+: (IApplicationThread caller, String callingPackage, String name, int userId, boolean stable)
            if (params.length >= 4 && params[1] == String.class && params[2] == String.class
                    && params[3] == int.class && args[2] instanceof String) {
                return stripUserIdFromAuthority((String) args[2]);
            }
            // API 26-28: (IApplicationThread caller, String name, int userId, boolean stable)
            if (params.length >= 3 && params[1] == String.class && params[2] == int.class
                    && args[1] instanceof String) {
                return stripUserIdFromAuthority((String) args[1]);
            }
        } else if ("getContentProviderExternal".equals(name)) {
            if (params.length >= 2 && params[0] == String.class && params[1] == int.class
                    && args[0] instanceof String) {
                return stripUserIdFromAuthority((String) args[0]);
            }
        }
        return null;
    }

    /** Installs the guest compatibility hooks once using the singleton {@link GuestRuntime}. */
    static synchronized void install(Context context) {
        install(context, GuestRuntime.get());
    }

    /**
     * Installs the IActivityManager hook (in-process plugin ContentProvider resolution on API 26+
     * and immutable PendingIntent fallback) plus the API 31+ PendingIntent mutability delegate.
     */
    static synchronized void install(Context context, GuestRuntime runtime) {
        if (installed) return;
        installed = true;
        boolean amHookInstalled = false;
        try {
            amHookInstalled = installActivityManagerHook(runtime);
            if (!amHookInstalled) {
                Diagnostics.report(context,
                        "cannot hook IActivityManager for guest compatibility",
                        new IllegalStateException("IActivityManagerSingleton unavailable"), false);
            }
        } catch (Throwable t) {
            Diagnostics.report(context, "cannot install IActivityManager guest hook", t, false);
        }
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return;
        if (!amHookInstalled) return;
        try {
            Class<?> compatibility = Class.forName("android.compat.Compatibility");
            Class<?> delegate = Class.forName("android.compat.Compatibility$BehaviorChangeDelegate");
            Object previous = Reflect.method(compatibility, "getBehaviorChangeDelegate").invoke(null);
            Object proxy = Proxy.newProxyInstance(GuestCompat.class.getClassLoader(),
                    new Class<?>[] {delegate}, new GuestDelegate(previous));
            Reflect.method(compatibility, "setBehaviorChangeDelegate", delegate).invoke(null, proxy);
            if (!BuildConfig.DISABLE_DIAGNOSTICS) {
                Log.i(TAG, "guest compatibility: legacy PendingIntents default to FLAG_IMMUTABLE");
            }
        } catch (Throwable t) {
            Diagnostics.report(context, "cannot install the guest compatibility delegate", t, false);
        }
    }

    private static boolean installActivityManagerHook(GuestRuntime runtime) throws Exception {
        Object real = Reflect.invoke(Reflect.method(ActivityManager.class, "getService"), null);
        if (real == null) return false;
        if (Proxy.isProxyClass(real.getClass())
                && Proxy.getInvocationHandler(real) instanceof ActivityManagerHook) {
            ActivityManagerHook existing = (ActivityManagerHook) Proxy.getInvocationHandler(real);
            if (existing.runtime == null && runtime != null) {
                existing.runtime = runtime;
            }
            return true;
        }
        Class<?> iamType = Class.forName("android.app.IActivityManager");
        Object singleton = Reflect.field(ActivityManager.class, "IActivityManagerSingleton").get(null);
        if (singleton == null) return false;
        Field instanceField = Reflect.field(singleton.getClass(), "mInstance");
        Object proxy = Proxy.newProxyInstance(iamType.getClassLoader(),
                new Class<?>[] {iamType}, new ActivityManagerHook(real, runtime));
        instanceField.set(singleton, proxy);
        return true;
    }

    private static Object createLocalProviderHolder(LoadedPlugin.LocalProvider local) throws Exception {
        Object iProvider = Reflect.method(ContentProvider.class, "getIContentProvider")
                .invoke(local.provider);
        if (iProvider == null) return null;
        Class<?> holderClass = Class.forName("android.app.ContentProviderHolder");
        Object holder = holderClass.getConstructor(ProviderInfo.class)
                .newInstance(new ProviderInfo(local.info));
        Reflect.field(holderClass, "provider").set(holder, iProvider);
        Reflect.field(holderClass, "noReleaseNeeded").set(holder, Boolean.TRUE);
        Field localField = resolveHolderLocalField(holderClass);
        if (localField != null) {
            localField.set(holder, Boolean.TRUE);
        }
        return holder;
    }

    private static Field resolveHolderLocalField(Class<?> holderClass) {
        if (!contentProviderHolderLocalChecked) {
            try {
                contentProviderHolderLocalField = Reflect.field(holderClass, "mLocal");
            } catch (NoSuchFieldException ignored) {
                contentProviderHolderLocalField = null;
            }
            contentProviderHolderLocalChecked = true;
        }
        return contentProviderHolderLocalField;
    }

    private static int findPendingIntentFlagsIndex(Method method) {
        String name = method.getName();
        if (!name.startsWith("getIntentSender")) return -1;
        Class<?>[] params = method.getParameterTypes();
        for (int i = 0; i + 2 < params.length; i++) {
            if (params[i] == Intent[].class && params[i + 1] == String[].class
                    && params[i + 2] == int.class) {
                return i + 2;
            }
        }
        return -1;
    }

    private static final class ActivityManagerHook implements InvocationHandler {
        private final Object real;
        private volatile GuestRuntime runtime;
        private final Set<String> loggedAuthorities = ConcurrentHashMap.newKeySet();

        ActivityManagerHook(Object real, GuestRuntime runtime) {
            this.real = real;
            this.runtime = runtime;
        }

        @Override
        public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
            if (method.getDeclaringClass() == Object.class) {
                String name = method.getName();
                if ("equals".equals(name)) {
                    return args != null && args.length == 1 && (proxy == args[0] || real.equals(args[0]));
                }
                if ("hashCode".equals(name)) {
                    return System.identityHashCode(proxy);
                }
                if ("toString".equals(name)) {
                    return "GuestCompat.ActivityManagerHook(" + real + ")";
                }
            }
            if (args != null) {
                GuestRuntime rt = runtime;
                if (rt != null) {
                    String authority = extractProviderAuthority(method, args);
                    if (authority != null) {
                        LoadedPlugin.LocalProvider local = rt.findLocalProvider(authority);
                        if (local != null) {
                            try {
                                Object holder = createLocalProviderHolder(local);
                                if (holder != null) {
                                    if (!BuildConfig.DISABLE_DIAGNOSTICS && loggedAuthorities.add(authority)) {
                                        Log.i(TAG, "resolved in-process plugin provider authority="
                                                + authority + " -> " + local.info.name);
                                    }
                                    return holder;
                                }
                            } catch (Throwable t) {
                                Log.w(TAG, "cannot construct local ContentProviderHolder for " + authority, t);
                            }
                        }
                    }
                }
                int flagsIndex = findPendingIntentFlagsIndex(method);
                if (flagsIndex >= 0 && flagsIndex < args.length && args[flagsIndex] instanceof Integer) {
                    int flags = (Integer) args[flagsIndex];
                    int normalized = normalizePendingIntentFlags(flags);
                    if (normalized != flags) {
                        args[flagsIndex] = normalized;
                    }
                }
            }
            try {
                return method.invoke(real, args);
            } catch (InvocationTargetException e) {
                throw e.getCause();
            }
        }
    }

    static final class GuestDelegate implements InvocationHandler {
        private final Object previous;

        GuestDelegate(Object previous) {
            this.previous = previous;
        }

        @Override
        public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
            if (method.getDeclaringClass() == Object.class) {
                String name = method.getName();
                if ("equals".equals(name)) {
                    return args != null && args.length == 1 && proxy == args[0];
                }
                if ("hashCode".equals(name)) {
                    return System.identityHashCode(proxy);
                }
                if ("toString".equals(name)) {
                    return "GuestCompat.GuestDelegate(" + previous + ")";
                }
            }
            if ("isChangeEnabled".equals(method.getName()) && args != null && args.length == 1
                    && args[0] instanceof Long
                    && (Long) args[0] == PENDING_INTENT_EXPLICIT_MUTABILITY_REQUIRED) {
                return Boolean.FALSE;
            }
            if (previous == null) {
                // Compatibility.DEFAULT_CALLBACKS answers true for every change.
                return "isChangeEnabled".equals(method.getName()) ? Boolean.TRUE : null;
            }
            try {
                return method.invoke(previous, args);
            } catch (InvocationTargetException e) {
                throw e.getCause();
            }
        }
    }
}
