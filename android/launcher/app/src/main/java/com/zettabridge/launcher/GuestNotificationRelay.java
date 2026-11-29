package com.zettabridge.launcher;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.graphics.drawable.Icon;
import android.util.Log;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/**
 * Makes a translated guest's notifications postable on API 26+.
 *
 * <p>A pre-26 guest builds a {@link Notification} by hand ({@code new Notification(...)} plus
 * {@code setLatestEventInfo}) and posts it with {@code NotificationManager.notify(int, ...)}. That
 * object carries no channel, so the platform - which sees the launcher's targetSdk - drops it with
 * {@code No Channel found}. Cyberon's copy-and-check service is exactly this shape: its
 * {@code NotifyingService} posts id 4102 as {@code ONGOING_EVENT|NO_CLEAR}, and its content intent
 * names the plugin's activity in the launcher's package, which does not resolve either.
 *
 * <p>Neither can be fixed from the guest's side: it constructs the object itself and uses the
 * platform's manager. What is reachable is the binder the platform posts through.
 * {@code NotificationManager.sService} is a plain static field, so this class wraps that one object
 * in a dynamic proxy, fills in the missing channel, a framework icon and a launcher content intent,
 * and forwards the call unchanged. Only notifications from this :guest process are affected.
 */
final class GuestNotificationRelay {
    private static final String TAG = "zb-launcher";
    private static final String SERVICE_CLASS = "android.app.INotificationManager";

    /** Separate from ZBridge's alert channel: an ongoing status notification must stay silent. */
    static final String CHANNEL_ID = "zb.plugin.legacy";
    private static final String CHANNEL_NAME = "App status";

    private static final class Target {
        final Context host;
        final String pluginPackage;

        Target(Context host, String pluginPackage) {
            this.host = host;
            this.pluginPackage = pluginPackage;
        }
    }

    private static boolean installed;
    private static volatile Target target;

    private GuestNotificationRelay() {}

    /**
     * Installs the relay once in this process. Safe to call on every system-service lookup; a
     * failure is reported and the guest keeps the platform behaviour.
     */
    static synchronized void install(Context context, String packageName) {
        if (context == null || packageName == null) return;
        Context appContext = context.getApplicationContext();
        Context safeHost = appContext != null ? appContext : context;
        target = new Target(safeHost, packageName);
        if (installed) return;
        try {
            Class<?> serviceType = Class.forName(SERVICE_CLASS);
            Object service = Reflect.field(NotificationManager.class, "sService").get(null);
            if (service == null) {
                // getService() is the platform's own lazy initializer; it fills sService.
                service = Reflect.invoke(Reflect.method(NotificationManager.class, "getService"), null);
            }
            if (service == null) {
                Log.w(TAG, "guest notifications: the notification service is not available");
                return;
            }
            if (Proxy.isProxyClass(service.getClass())
                    && Proxy.getInvocationHandler(service) instanceof Relay) {
                installed = true;
                return;
            }
            Object relay = Proxy.newProxyInstance(serviceType.getClassLoader(),
                    new Class<?>[] {serviceType}, new Relay(service));
            Reflect.field(NotificationManager.class, "sService").set(null, relay);
            installed = true;
            Log.i(TAG, "guest notifications: relaying to channel " + CHANNEL_ID);
        } catch (Throwable t) {
            Diagnostics.report(safeHost, "cannot install the guest notification relay", t, false);
        }
    }

    private static final class Relay implements InvocationHandler {
        private final Object target;

        Relay(Object target) {
            this.target = target;
        }

        @Override
        public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
            if ("enqueueNotificationWithTag".equals(method.getName()) && args != null
                    && args.length == 6 && args[3] instanceof Integer
                    && args[4] instanceof Notification) {
                rewrite((Notification) args[4], (Integer) args[3]);
            }
            try {
                return method.invoke(target, args);
            } catch (InvocationTargetException e) {
                throw e.getCause();
            }
        }
    }

    /** Completes a legacy notification; a modern one, which names its own channel, is left alone. */
    private static void rewrite(Notification notification, int id) {
        Target current = target;
        if (current == null) return;
        Context context = current.host;
        try {
            String channelId = (String) Reflect.field(Notification.class, "mChannelId").get(notification);
            if (channelId != null && !channelId.isEmpty()) return;
            NotificationManager manager =
                    (NotificationManager) context.getSystemService(Context.NOTIFICATION_SERVICE);
            if (manager != null && manager.getNotificationChannel(CHANNEL_ID) == null) {
                manager.createNotificationChannel(new NotificationChannel(CHANNEL_ID, CHANNEL_NAME,
                        NotificationManager.IMPORTANCE_LOW));
            }
            Reflect.field(Notification.class, "mChannelId").set(notification, CHANNEL_ID);
            // The guest's own icon is a drawable in its APK, which this package cannot resolve.
            notification.icon = android.R.drawable.ic_popup_reminder;
            Reflect.field(Notification.class, "mSmallIcon")
                    .set(notification, Icon.createWithResource(context, android.R.drawable.ic_popup_reminder));
            // Its content intent names the plugin's activity in the launcher's package.
            Intent open = PluginSwitchActivity.resumeIntent(context, current.pluginPackage);
            notification.contentIntent = PendingIntent.getActivity(context, id, open,
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
            Log.i(TAG, "guest notification relayed: id " + id + " channel " + CHANNEL_ID);
        } catch (Throwable t) {
            Diagnostics.report(context, "cannot complete a guest notification", t, false);
        }
    }
}
