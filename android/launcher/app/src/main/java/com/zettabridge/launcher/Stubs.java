package com.zettabridge.launcher;

import android.app.Activity;
import android.app.Service;
import android.content.ComponentName;
import android.content.Intent;
import android.os.Bundle;
import android.os.IBinder;
import android.widget.Toast;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Manifest-declared placeholder activities in :guest, one per launch mode plus fixed
 * orientations. GuestInstrumentation instantiates the plugin activity in their place, so these
 * classes only run when a stub intent arrives without a loadable plugin.
 */
public final class Stubs {
    private Stubs() {}

    public static class Base extends Activity {
        @Override
        protected void onCreate(Bundle state) {
            super.onCreate(state);
            Toast.makeText(this, "Bridge32: the app could not be loaded (logcat tag zb-launcher)",
                    Toast.LENGTH_LONG).show();
            finish();
        }
    }

    public static class Standard extends Base {}

    public static class Landscape extends Base {}

    public static class Portrait extends Base {}

    public static class SingleTop extends Base {}

    public static class SingleTask extends Base {}
    public static class SingleTask2 extends Base {}
    public static class SingleTask3 extends Base {}
    public static class SingleTask4 extends Base {}

    // Android reuses a singleTask activity by its manifest component, so guest singleTask
    // activities that shared one stub would receive each other's intents. Each distinct guest
    // component gets its own slot for the lifetime of the guest process.
    static final List<Class<? extends Activity>> SINGLE_TASK =
            Collections.unmodifiableList(Arrays.asList(
                    SingleTask.class, SingleTask2.class, SingleTask3.class, SingleTask4.class));

    public static class SingleInstance extends Base {}

    /**
     * Manifest stub for a plugin service, declared in :guest. {@link PluginContext#startService}
     * rewrites a guest service component to this one and carries the guest class in an extra;
     * this class instantiates the plugin service, gives it a {@link PluginContext} and runs the
     * lifecycle the guest expects. Guest services are not exported and are never bound here.
     */
    public static class GuestService extends Service {
        static final String ACTION_STOP_GUEST_SERVICE =
                "com.zettabridge.launcher.action.STOP_GUEST_SERVICE";

        private static final Set<String> RUNNING_SERVICES =
                Collections.newSetFromMap(new ConcurrentHashMap<>());

        private static final class GuestEntry {
            final LoadedPlugin plugin;
            final Service service;
            int lastStartId = -1;

            GuestEntry(LoadedPlugin plugin, Service service) {
                this.plugin = plugin;
                this.service = service;
            }
        }

        private final Map<String, GuestEntry> guests = new LinkedHashMap<>();
        private int lastHostStartId = -1;

        static boolean isRunning(String className) {
            return className != null && RUNNING_SERVICES.contains(className);
        }

        @Override
        public int onStartCommand(Intent intent, int flags, int startId) {
            lastHostStartId = startId;
            if (intent == null) {
                if (guests.isEmpty()) stopSelf(startId);
                return START_NOT_STICKY;
            }
            intent.setExtrasClassLoader(GuestRuntime.class.getClassLoader());
            String className = intent.getStringExtra(GuestRuntime.EXTRA_SERVICE);
            if (ACTION_STOP_GUEST_SERVICE.equals(intent.getAction())) {
                stopGuestService(className, -1);
                return START_NOT_STICKY;
            }
            if (className == null) {
                if (guests.isEmpty()) stopSelf(startId);
                return START_NOT_STICKY;
            }
            GuestEntry entry = guests.get(className);
            if (entry == null) {
                entry = create(intent, className);
                if (entry == null) {
                    if (guests.isEmpty()) stopSelf(startId);
                    return START_NOT_STICKY;
                }
            }
            entry.lastStartId = startId;
            Intent original = null;
            try {
                original = intent.getParcelableExtra(GuestRuntime.EXTRA_INTENT);
            } catch (RuntimeException ignored) {
                // keep null: the guest service still receives its start id
            }
            if (original != null) original.setExtrasClassLoader(entry.plugin.classLoader);
            try {
                return entry.service.onStartCommand(original, flags, startId);
            } catch (Throwable t) {
                Diagnostics.report(this, "guest service onStartCommand failed: " + className, t, true);
                return START_NOT_STICKY;
            }
        }

        private boolean stopGuestService(String className, int stopId) {
            if (className == null) {
                if (guests.isEmpty()) {
                    return stopId >= 0 ? stopSelfResult(lastHostStartId >= 0 ? lastHostStartId : stopId)
                            : stopSelfAndReturn();
                }
                return false;
            }
            GuestEntry entry = guests.get(className);
            if (entry == null) {
                if (guests.isEmpty()) {
                    return stopId >= 0 ? stopSelfResult(lastHostStartId >= 0 ? lastHostStartId : stopId)
                            : stopSelfAndReturn();
                }
                return false;
            }
            if (stopId >= 0 && stopId != entry.lastStartId) {
                return false;
            }
            guests.remove(className);
            RUNNING_SERVICES.remove(className);
            try {
                entry.service.onDestroy();
            } catch (Throwable t) {
                Diagnostics.report(this, "guest service onDestroy failed: " + className, t, true);
            }
            if (guests.isEmpty()) {
                return stopId >= 0 ? stopSelfResult(lastHostStartId >= 0 ? lastHostStartId : stopId)
                        : stopSelfAndReturn();
            }
            return true;
        }

        private boolean stopSelfAndReturn() {
            stopSelf();
            return true;
        }

        private GuestEntry create(Intent intent, String className) {
            String packageName = intent.getStringExtra(GuestRuntime.EXTRA_PLUGIN);
            if (packageName == null || className == null) return null;
            // Ensure API-31+ PendingIntent mutability compat is active before guest service creation.
            GuestCompat.install(this);
            try {
                GuestRuntime runtime = GuestRuntime.get();
                LoadedPlugin plugin = runtime.load(packageName);
                Service instance = (Service) plugin.classLoader.loadClass(className)
                        .getDeclaredConstructor().newInstance();
                // attachBaseContext is protected, so the stub cannot call it on another object.
                Reflect.method(android.content.ContextWrapper.class, "attachBaseContext", android.content.Context.class)
                        .invoke(instance, new PluginContext(this, plugin));
                Reflect.trySet(Service.class, instance, "mApplication", plugin.application);
                Reflect.trySet(Service.class, instance, "mClassName", className);
                Object thread = Reflect.tryGet(Service.class, this, "mThread");
                Object token = Reflect.tryGet(Service.class, this, "mToken");
                Object activityManager = Reflect.tryGet(Service.class, this, "mActivityManager");
                if (thread != null) Reflect.trySet(Service.class, instance, "mThread", thread);
                if (token != null) Reflect.trySet(Service.class, instance, "mToken", token);
                if (activityManager != null) {
                    Reflect.trySet(Service.class, instance, "mActivityManager",
                            wrapActivityManager(activityManager, className));
                }
                GuestEntry entry = new GuestEntry(plugin, instance);
                guests.put(className, entry);
                RUNNING_SERVICES.add(className);
                try {
                    instance.onCreate();
                } catch (Throwable t) {
                    guests.remove(className);
                    RUNNING_SERVICES.remove(className);
                    throw t;
                }
                return entry;
            } catch (Throwable t) {
                Diagnostics.report(this, "cannot start service " + packageName + "/" + className, t, true);
                return null;
            }
        }

        private Object wrapActivityManager(Object real, String guestClassName) {
            try {
                Class<?> iamType = Class.forName("android.app.IActivityManager");
                if (!iamType.isInstance(real)) return real;
                ComponentName stubComponent = new ComponentName(this, GuestService.class);
                return Proxy.newProxyInstance(iamType.getClassLoader(), new Class<?>[] {iamType},
                        new GuestServiceActivityManager(real, stubComponent, guestClassName));
            } catch (Throwable ignored) {
                return real;
            }
        }

        private final class GuestServiceActivityManager implements InvocationHandler {
            private final Object real;
            private final ComponentName stubComponent;
            private final String guestClassName;

            GuestServiceActivityManager(Object real, ComponentName stubComponent, String guestClassName) {
                this.real = real;
                this.stubComponent = stubComponent;
                this.guestClassName = guestClassName;
            }

            @Override
            public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
                String name = method.getName();
                if ("stopServiceToken".equals(name) && args != null && args.length >= 3
                        && args[2] instanceof Integer) {
                    return stopGuestService(guestClassName, (Integer) args[2]);
                }
                if ("setServiceForeground".equals(name) && args != null && args.length >= 1
                        && args[0] instanceof ComponentName) {
                    args[0] = stubComponent;
                }
                try {
                    return method.invoke(real, args);
                } catch (InvocationTargetException e) {
                    throw e.getCause();
                }
            }
        }

        @Override
        public void onDestroy() {
            List<Map.Entry<String, GuestEntry>> active = new ArrayList<>(guests.entrySet());
            guests.clear();
            for (Map.Entry<String, GuestEntry> e : active) {
                RUNNING_SERVICES.remove(e.getKey());
                try {
                    e.getValue().service.onDestroy();
                } catch (Throwable t) {
                    Diagnostics.report(this, "guest service onDestroy failed: " + e.getKey(), t, true);
                }
            }
            super.onDestroy();
        }

        @Override
        public IBinder onBind(Intent intent) {
            // Binding a guest service would need a stub IBinder; nothing does yet.
            return null;
        }
    }
}
