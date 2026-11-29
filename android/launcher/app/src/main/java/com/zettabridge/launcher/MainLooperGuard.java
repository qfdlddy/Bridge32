package com.zettabridge.launcher;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * Keeps the :guest main thread alive for two known classes of fatal framework callback.
 *
 * <p>Google Play Services: a plugin runs under the launcher's package and signature, so Google
 * Play services answers its old client libraries (sign-in, games, ads) with DEVELOPER_ERROR, and
 * some of them throw IllegalStateException on the main looper, which kills the game. Those
 * services cannot work for a plugin anyway (accounts are a non-goal), so such exceptions are
 * recorded and swallowed.
 *
 * <p>Guest lifecycle bugs: a 2009-era plugin can leave a framework callback half-initialised and
 * then die on it, which surfaces as an unrelated-looking NullPointerException on the main thread.
 * Each entry below is one exact thrower and method, proven from the guest binary or a device
 * report, never a class prefix or a message match. Everything else is rethrown unchanged.
 */
final class MainLooperGuard {
    private static final String TAG = "ZettaBridge";
    private static final String[] SWALLOWED_PREFIXES = {"com.google.android.gms.", "com.google.ads."};

    /**
     * Exact (class, method) pairs of guest code whose NullPointerException is a lifecycle bug, not
     * a bridge failure. {@code {class, method}}.
     */
    private static final String[][] SWALLOWED_GUEST_NPE = {
        // Talking Dictionary 2.0. CTDicBase.onPause calls DicTransView.StopPlay ->
        // Playback.stop() -> MediaPlayer.stop() on a player that was never prepared. The framework
        // logs "stop called in state 1, mPlayer(0x0)" / "error (-38, 0)" and, because the guest
        // registers no OnErrorListener, delivers it to OnCompletionListener -> Playback$2
        // .onCompletion, which reads Playback.m_oActivity. Only playTTS assigns that field, so on
        // a screen the user never spoke from it is still null. Swallowing this keeps the activity
        // transition alive; the guest's own state is unchanged (there is no handler to notify).
        {"com.cyberon.CTDic.Playback$2", "onCompletion"},
    };

    private static final long REPORT_INTERVAL_MS = 10_000L;
    private static final int MAX_TRACKED_KEYS = 64;

    private static final Map<String, Long> LAST_REPORTED =
            new LinkedHashMap<String, Long>(16, 0.75f, true) {
                @Override
                protected boolean removeEldestEntry(Map.Entry<String, Long> eldest) {
                    return size() > MAX_TRACKED_KEYS;
                }
            };

    private static final ExecutorService REPORT_EXECUTOR = new ThreadPoolExecutor(
            1, 1, 0L, TimeUnit.MILLISECONDS,
            new LinkedBlockingQueue<>(32),
            r -> {
                Thread t = new Thread(r, "zb-looper-guard");
                t.setDaemon(true);
                return t;
            },
            new ThreadPoolExecutor.DiscardPolicy());

    private MainLooperGuard() {}

    static void install(Context context) {
        final Context app = context.getApplicationContext() != null ? context.getApplicationContext() : context;
        new Handler(Looper.getMainLooper()).post(() -> {
            // Re-enter the loop from inside a message: an exception thrown by a later message now
            // unwinds to here instead of ActivityThread.main.
            while (true) {
                try {
                    Looper.loop();
                    return;  // the looper quit
                } catch (Exception e) {
                    String reason = swallowReason(e);
                    if (reason == null) throw e;
                    if (!BuildConfig.DISABLE_DIAGNOSTICS && shouldReport(e)) {
                        Log.w(TAG, "main looper guard: " + reason + ": " + e);
                        REPORT_EXECUTOR.execute(() -> Diagnostics.report(app, reason, e, false));
                    }
                }
            }
        });
    }

    private static boolean shouldReport(Throwable e) {
        StackTraceElement[] stack = e.getStackTrace();
        String topFrame = stack.length > 0 ? stack[0].toString() : "unknown";
        String key = e.getClass().getName() + "@" + topFrame;
        long now = SystemClock.elapsedRealtime();
        synchronized (LAST_REPORTED) {
            Long prev = LAST_REPORTED.get(key);
            if (prev != null && now - prev < REPORT_INTERVAL_MS) {
                return false;
            }
            LAST_REPORTED.put(key, now);
            return true;
        }
    }

    /** Why this exception may be swallowed, or null when it must propagate. */
    private static String swallowReason(Throwable t) {
        StackTraceElement[] stack = t.getStackTrace();
        if (stack.length == 0) return null;
        String thrower = stack[0].getClassName();
        for (String prefix : SWALLOWED_PREFIXES) {
            if (thrower.startsWith(prefix)) {
                return "swallowed a Google Play services exception on the main thread";
            }
        }
        if (t instanceof NullPointerException) {
            String method = stack[0].getMethodName();
            for (String[] entry : SWALLOWED_GUEST_NPE) {
                if (entry[0].equals(thrower) && entry[1].equals(method)) {
                    return "swallowed a known guest lifecycle exception on the main thread";
                }
            }
        }
        return null;
    }
}
