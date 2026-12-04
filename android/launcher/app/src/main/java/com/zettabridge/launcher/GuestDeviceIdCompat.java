package com.zettabridge.launcher;

import android.content.Context;
import android.os.IBinder;
import android.provider.Settings;
import android.telephony.TelephonyManager;
import android.util.Log;

import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.lang.reflect.Proxy;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Map;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Supplier;

/**
 * Compatibility fallback for legacy 32-bit guests querying restricted device identifiers.
 *
 * <p>Pre-Android-10 apps routinely call {@link TelephonyManager#getDeviceId()}, {@code getImei()},
 * {@code getSubscriberId()}, {@code getSimSerialNumber()}, or {@code Build.getSerial()} during
 * startup without catching {@link SecurityException}. On Android 10+ (API 29+), non-privileged apps
 * cannot read non-resettable hardware identifiers even with {@code READ_PHONE_STATE}, so those
 * binder calls fail with {@code SecurityException: ... does not meet the requirements to access
 * device identifiers}.
 *
 * <p>We wrap the {@code ITelephony}, {@code IPhoneSubInfo}, and {@code
 * IDeviceIdentifiersPolicyService} binders in {@code ServiceManager.sCache} (and any already-cached
 * static handles on {@link TelephonyManager}) inside the {@code :guest} process. Calls always run
 * against the real system service first; only if a restricted identifier getter throws
 * {@link SecurityException} do we return a deterministic, privacy-safe synthetic fallback derived
 * from {@link Settings.Secure#ANDROID_ID} and the active plugin package name.
 */
final class GuestDeviceIdCompat {
    private static final String TAG = "zb-launcher";
    private static final int MAX_LOGGED_FALLBACKS = 8;

    private static final String SERVICE_PHONE = Context.TELEPHONY_SERVICE; // "phone"
    private static final String SERVICE_SUB_INFO = "iphonesubinfo";
    private static final String SERVICE_DEVICE_IDENTIFIERS = "device_identifiers";

    private static final String IFACE_TELEPHONY = "com.android.internal.telephony.ITelephony";
    private static final String IFACE_PHONE_SUB_INFO = "com.android.internal.telephony.IPhoneSubInfo";
    private static final String IFACE_DEVICE_IDENTIFIERS = "android.os.IDeviceIdentifiersPolicyService";

    private static boolean installed;

    private GuestDeviceIdCompat() {}

    /**
     * Installs the device-identifier compatibility hooks once in the :guest process.
     * Failures are logged and never prevent guest startup.
     */
    static synchronized void install(
            Context context,
            Supplier<String> pluginPackageProvider,
            boolean diagnosticsEnabled) {
        if (installed || context == null) return;
        installed = true;

        final String baseSeed = readAndroidId(context);
        final String hostPkg = context.getPackageName();
        final Supplier<String> seedProvider = () -> {
            String pkg = pluginPackageProvider != null ? pluginPackageProvider.get() : null;
            if (pkg == null || pkg.isEmpty()) pkg = hostPkg != null ? hostPkg : "bridge32";
            return baseSeed + "|" + pkg;
        };

        int hooked = 0;
        if (hookBinderService(SERVICE_PHONE, IFACE_TELEPHONY, true, seedProvider, diagnosticsEnabled)) {
            hooked++;
        }
        if (hookBinderService(SERVICE_SUB_INFO, IFACE_PHONE_SUB_INFO, true, seedProvider, diagnosticsEnabled)) {
            hooked++;
        }
        if (hookBinderService(SERVICE_DEVICE_IDENTIFIERS, IFACE_DEVICE_IDENTIFIERS, false, seedProvider, diagnosticsEnabled)) {
            hooked++;
        }
        if (diagnosticsEnabled && hooked > 0) {
            Log.i(TAG, "device id compat: installed fallback hooks on " + hooked + " binder services");
        }
    }

    private static String readAndroidId(Context context) {
        try {
            String id = Settings.Secure.getString(context.getContentResolver(), Settings.Secure.ANDROID_ID);
            if (id != null && !id.isEmpty()) return id;
        } catch (Throwable ignored) {
            // Fall through to stable default.
        }
        return "bridge32-default";
    }

    @SuppressWarnings("unchecked")
    private static boolean hookBinderService(
            String serviceName,
            String interfaceName,
            boolean patchTelephonyStaticFields,
            Supplier<String> seedProvider,
            boolean diagnosticsEnabled) {
        try {
            Class<?> serviceManager = Class.forName("android.os.ServiceManager");
            Class<?> iface = Class.forName(interfaceName);
            Class<?> stub = Class.forName(interfaceName + "$Stub");

            IBinder realBinder = (IBinder) Reflect.method(serviceManager, "getService", String.class)
                    .invoke(null, serviceName);
            if (realBinder == null) return false;

            boolean cacheHooked = false;
            Object serviceProxy;
            if (Proxy.isProxyClass(realBinder.getClass())
                    && Proxy.getInvocationHandler(realBinder) instanceof BinderHook) {
                BinderHook existing = (BinderHook) Proxy.getInvocationHandler(realBinder);
                serviceProxy = existing.serviceProxy;
                cacheHooked = true;
            } else {
                Object realService = Reflect.method(stub, "asInterface", IBinder.class)
                        .invoke(null, realBinder);
                if (realService == null) return false;
                serviceProxy = wrapService(iface, realService, seedProvider, diagnosticsEnabled);
                IBinder binderProxy = wrapBinder(realBinder, interfaceName, serviceProxy);
                try {
                    Object rawCache = Reflect.field(serviceManager, "sCache").get(null);
                    if (rawCache instanceof Map) {
                        Map<String, IBinder> cache = (Map<String, IBinder>) rawCache;
                        synchronized (cache) {
                            cache.put(serviceName, binderProxy);
                        }
                        cacheHooked = true;
                    }
                } catch (Throwable t) {
                    if (diagnosticsEnabled) {
                        Log.w(TAG, "device id compat: cannot update ServiceManager.sCache for " + serviceName + ": " + t);
                    }
                }
            }

            boolean staticPatched = false;
            if (patchTelephonyStaticFields) {
                staticPatched = patchTelephonyStatics(iface, serviceProxy, !cacheHooked, seedProvider, diagnosticsEnabled);
            }
            return cacheHooked || staticPatched;
        } catch (Throwable t) {
            if (diagnosticsEnabled) {
                Log.w(TAG, "device id compat: skipping " + serviceName + ": " + t);
            }
            return false;
        }
    }

    /**
     * Wraps any already-cached static ITelephony/IPhoneSubInfo fields on TelephonyManager so
     * earlier lookups cannot bypass our ServiceManager.sCache hook. When sCache could not be
     * patched, populates null static caches directly as a fallback.
     */
    private static boolean patchTelephonyStatics(
            Class<?> iface,
            Object serviceProxy,
            boolean populateIfNull,
            Supplier<String> seedProvider,
            boolean diagnosticsEnabled) {
        boolean touched = false;
        try {
            for (Field field : TelephonyManager.class.getDeclaredFields()) {
                if (!Modifier.isStatic(field.getModifiers()) || field.getType() != iface) continue;
                field.setAccessible(true);
                Object current = field.get(null);
                if (current == null) {
                    if (populateIfNull) {
                        field.set(null, serviceProxy);
                        touched = true;
                    }
                } else if (!isServiceHook(current)) {
                    field.set(null, wrapService(iface, current, seedProvider, diagnosticsEnabled));
                    touched = true;
                } else {
                    touched = true;
                }
            }
        } catch (Throwable t) {
            if (diagnosticsEnabled) {
                Log.w(TAG, "device id compat: cannot inspect TelephonyManager static fields: " + t);
            }
        }
        return touched;
    }

    private static boolean isServiceHook(Object obj) {
        return obj != null
                && Proxy.isProxyClass(obj.getClass())
                && Proxy.getInvocationHandler(obj) instanceof ServiceHook;
    }

    static IBinder wrapBinder(IBinder realBinder, String descriptor, Object serviceProxy) {
        return (IBinder) Proxy.newProxyInstance(
                IBinder.class.getClassLoader(),
                new Class<?>[] {IBinder.class},
                new BinderHook(realBinder, descriptor, serviceProxy));
    }

    static Object wrapService(
            Class<?> iface,
            Object realService,
            Supplier<String> seedProvider,
            boolean diagnosticsEnabled) {
        return Proxy.newProxyInstance(
                iface.getClassLoader(),
                new Class<?>[] {iface},
                new ServiceHook(realService, seedProvider, diagnosticsEnabled));
    }

    static final class BinderHook implements InvocationHandler {
        private final IBinder realBinder;
        private final String descriptor;
        final Object serviceProxy;

        BinderHook(IBinder realBinder, String descriptor, Object serviceProxy) {
            this.realBinder = realBinder;
            this.descriptor = descriptor;
            this.serviceProxy = serviceProxy;
        }

        @Override
        public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
            String name = method.getName();
            if (method.getDeclaringClass() == Object.class) {
                if ("equals".equals(name)) {
                    return args != null && args.length == 1 && (proxy == args[0] || realBinder.equals(args[0]));
                }
                if ("hashCode".equals(name)) {
                    return realBinder.hashCode();
                }
                if ("toString".equals(name)) {
                    return "GuestDeviceIdCompat.BinderHook(" + descriptor + ")";
                }
            }
            if ("queryLocalInterface".equals(name)
                    && args != null && args.length == 1
                    && descriptor.equals(args[0])) {
                return serviceProxy;
            }
            try {
                return method.invoke(realBinder, args);
            } catch (InvocationTargetException e) {
                throw e.getCause();
            }
        }
    }

    static final class ServiceHook implements InvocationHandler {
        private final Object realService;
        private final Supplier<String> seedProvider;
        private final boolean diagnosticsEnabled;
        private final AtomicInteger loggedFallbacks = new AtomicInteger();

        ServiceHook(Object realService, Supplier<String> seedProvider, boolean diagnosticsEnabled) {
            this.realService = realService;
            this.seedProvider = seedProvider;
            this.diagnosticsEnabled = diagnosticsEnabled;
        }

        @Override
        public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
            String name = method.getName();
            if (method.getDeclaringClass() == Object.class) {
                if ("equals".equals(name)) {
                    return args != null && args.length == 1 && (proxy == args[0] || realService.equals(args[0]));
                }
                if ("hashCode".equals(name)) {
                    return realService.hashCode();
                }
                if ("toString".equals(name)) {
                    return "GuestDeviceIdCompat.ServiceHook(" + realService + ")";
                }
            }
            try {
                return method.invoke(realService, args);
            } catch (InvocationTargetException e) {
                Throwable cause = e.getCause();
                if (cause instanceof SecurityException && method.getReturnType() == String.class) {
                    String seed = seedProvider != null ? seedProvider.get() : "bridge32-default";
                    String fallback = fallbackForMethod(name, seed);
                    if (fallback != null) {
                        if (diagnosticsEnabled && loggedFallbacks.incrementAndGet() <= MAX_LOGGED_FALLBACKS) {
                            Log.i(TAG, "device id compat: " + name
                                    + " denied by platform (" + cause.getMessage() + "); returning synthetic fallback");
                        }
                        return fallback;
                    }
                }
                throw cause;
            }
        }
    }

    /**
     * Returns a deterministic synthetic String fallback for known restricted device-identifier
     * binder getters, or {@code null} if {@code methodName} is not a handled identifier getter
     * (in which case the original {@link SecurityException} must propagate).
     */
    static String fallbackForMethod(String methodName, String seed) {
        if (methodName == null) return null;
        String safeSeed = (seed != null && !seed.isEmpty()) ? seed : "bridge32-default";
        if (methodName.startsWith("getDeviceId") || methodName.startsWith("getImei")) {
            return syntheticImei(safeSeed);
        }
        if (methodName.startsWith("getMeid")) {
            return "A0" + hexDigits(sha256("meid:" + safeSeed), 12);
        }
        if (methodName.startsWith("getSubscriberId")) {
            return "310260" + decimalDigits(sha256("imsi:" + safeSeed), 9);
        }
        if (methodName.startsWith("getIccSerialNumber")) {
            return "890141" + decimalDigits(sha256("iccid:" + safeSeed), 13);
        }
        if (methodName.startsWith("getSerial")) {
            return hexDigits(sha256("serial:" + safeSeed), 12);
        }
        if (methodName.startsWith("getLine1Number")
                || methodName.startsWith("getNai")
                || methodName.startsWith("getVoiceMailNumber")
                || methodName.startsWith("getGroupIdLevel1")) {
            return "";
        }
        return null;
    }

    /** Generates a deterministic 15-digit Luhn-valid synthetic IMEI starting with TAC prefix "35". */
    static String syntheticImei(String seed) {
        String body = "35" + decimalDigits(sha256("imei:" + seed), 12);
        return body + luhnCheckDigit(body);
    }

    static boolean isValidLuhn(String digits) {
        if (digits == null || digits.isEmpty()) return false;
        int sum = 0;
        boolean doubleIt = false;
        for (int i = digits.length() - 1; i >= 0; i--) {
            char c = digits.charAt(i);
            if (c < '0' || c > '9') return false;
            int d = c - '0';
            if (doubleIt) {
                d *= 2;
                if (d > 9) d -= 9;
            }
            sum += d;
            doubleIt = !doubleIt;
        }
        return (sum % 10) == 0;
    }

    private static char luhnCheckDigit(String prefix14) {
        int sum = 0;
        // For a 15-digit number (indices 0..14), check digit is at index 14 (not doubled);
        // working backwards from index 13, index 13 is doubled, 12 is not, etc.
        boolean doubleIt = true;
        for (int i = prefix14.length() - 1; i >= 0; i--) {
            int d = prefix14.charAt(i) - '0';
            if (doubleIt) {
                d *= 2;
                if (d > 9) d -= 9;
            }
            sum += d;
            doubleIt = !doubleIt;
        }
        int check = (10 - (sum % 10)) % 10;
        return (char) ('0' + check);
    }

    private static byte[] sha256(String input) {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            return md.digest(input.getBytes(StandardCharsets.UTF_8));
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException("SHA-256 unavailable", e);
        }
    }

    private static String decimalDigits(byte[] digest, int count) {
        StringBuilder sb = new StringBuilder(count);
        for (int i = 0; i < count; i++) {
            int unsigned = digest[i % digest.length] & 0xFF;
            sb.append((char) ('0' + (unsigned % 10)));
        }
        return sb.toString();
    }

    private static String hexDigits(byte[] digest, int count) {
        final char[] hex = "0123456789ABCDEF".toCharArray();
        StringBuilder sb = new StringBuilder(count);
        for (int i = 0; i < count; i++) {
            int b = digest[(i / 2) % digest.length] & 0xFF;
            int nibble = (i % 2 == 0) ? (b >>> 4) : (b & 0x0F);
            sb.append(hex[nibble]);
        }
        return sb.toString();
    }
}
