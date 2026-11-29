package com.zettabridge.launcher;

import android.app.ActivityManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.os.Build;

import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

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

    private GuestCompat() {}

    /** Injects FLAG_IMMUTABLE when neither mutability flag is specified. */
    static int normalizePendingIntentFlags(int flags) {
        if ((flags & (FLAG_IMMUTABLE_BIT | FLAG_MUTABLE_BIT)) == 0) {
            return flags | FLAG_IMMUTABLE_BIT;
        }
        return flags;
    }

    /** Installs the guest compatibility hooks once on API 31+; failures are reported and not retried. */
    static synchronized void install(Context context) {
        if (installed) return;
        installed = true;
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return;
        try {
            if (!installActivityManagerHook()) {
                Diagnostics.report(context,
                        "cannot hook IActivityManager for immutable PendingIntent fallback",
                        new IllegalStateException("IActivityManagerSingleton unavailable"), false);
                return;
            }
            Class<?> compatibility = Class.forName("android.compat.Compatibility");
            Class<?> delegate = Class.forName("android.compat.Compatibility$BehaviorChangeDelegate");
            Object previous = Reflect.method(compatibility, "getBehaviorChangeDelegate").invoke(null);
            Object proxy = Proxy.newProxyInstance(GuestCompat.class.getClassLoader(),
                    new Class<?>[] {delegate}, new GuestDelegate(previous));
            Reflect.method(compatibility, "setBehaviorChangeDelegate", delegate).invoke(null, proxy);
            if (!BuildConfig.DISABLE_DIAGNOSTICS) {
                android.util.Log.i(TAG, "guest compatibility: legacy PendingIntents default to FLAG_IMMUTABLE");
            }
        } catch (Throwable t) {
            Diagnostics.report(context, "cannot install the guest compatibility delegate", t, false);
        }
    }

    private static boolean installActivityManagerHook() throws Exception {
        Object real = Reflect.invoke(Reflect.method(ActivityManager.class, "getService"), null);
        if (real == null) return false;
        if (Proxy.isProxyClass(real.getClass())
                && Proxy.getInvocationHandler(real) instanceof ActivityManagerHook) {
            return true;
        }
        Class<?> iamType = Class.forName("android.app.IActivityManager");
        Object singleton = Reflect.field(ActivityManager.class, "IActivityManagerSingleton").get(null);
        if (singleton == null) return false;
        Field instanceField = Reflect.field(singleton.getClass(), "mInstance");
        Object proxy = Proxy.newProxyInstance(iamType.getClassLoader(),
                new Class<?>[] {iamType}, new ActivityManagerHook(real));
        instanceField.set(singleton, proxy);
        return true;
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

        ActivityManagerHook(Object real) {
            this.real = real;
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
