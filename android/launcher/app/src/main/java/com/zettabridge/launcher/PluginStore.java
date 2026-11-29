package com.zettabridge.launcher;

import android.content.Context;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.os.Build;
import android.os.Parcel;
import android.util.Log;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;

import com.zettabridge.core.ZBridge;

/** Imported plugins on disk. Import is staged and published only after every native fixup succeeds. */
final class PluginStore {
    static final int ARCHIVE_FLAGS = PackageManager.GET_ACTIVITIES | PackageManager.GET_PROVIDERS
            | PackageManager.GET_SERVICES | PackageManager.GET_RECEIVERS | PackageManager.GET_META_DATA
            | PackageManager.GET_PERMISSIONS;
    private static final int PACKAGE_CACHE_MAGIC = 0x5A425049;
    private static final int PACKAGE_CACHE_VERSION = 1;
    private static final String PACKAGE_CACHE_NAME = "package-info.parcel";
    private static final java.util.regex.Pattern PACKAGE_NAME_PATTERN =
            java.util.regex.Pattern.compile("^[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+$");
    private static final ConcurrentHashMap<String, Object> PACKAGE_LOCKS = new ConcurrentHashMap<>();

    private PluginStore() {}

    private static Object packageLock(String packageName) {
        return PACKAGE_LOCKS.computeIfAbsent(packageName, k -> new Object());
    }

    static boolean isValidPackageName(String packageName) {
        return packageName != null && packageName.length() <= 255
                && PACKAGE_NAME_PATTERN.matcher(packageName).matches();
    }

    static File root(Context c) {
        return new File(c.getFilesDir(), "plugins");
    }

    static List<PluginRecord> list(Context c) {
        List<PluginRecord> out = new ArrayList<>();
        File[] dirs = root(c).listFiles();
        if (dirs == null) return out;
        for (File dir : dirs) {
            if (dir.getName().startsWith(".")) continue;
            PluginRecord r = dir.isDirectory() ? PluginRecord.load(dir) : null;
            if (r != null) out.add(r);
        }
        out.sort((a, b) -> a.label.compareToIgnoreCase(b.label));
        return out;
    }

    static PluginRecord find(Context c, String packageName) {
        if (!isValidPackageName(packageName)) return null;
        return PluginRecord.load(new File(root(c), packageName));
    }

    /** Application info of an imported APK, with paths pointing at our copy. */
    static ApplicationInfo applicationInfo(PackageInfo info, PluginRecord r) {
        ApplicationInfo ai = info.applicationInfo;
        ai.sourceDir = r.apk().getPath();
        ai.publicSourceDir = ai.sourceDir;
        ai.nativeLibraryDir = r.libDir().getPath();
        ai.dataDir = r.dataDir().getPath();
        return ai;
    }

    /**
     * Imports an APK, or an XAPK container: a ZIP that holds one base APK plus the expansion files
     * that belong with it. The base APK takes the standalone path unchanged; the expansion files go
     * to the OBB root, where the guest derives their location itself.
     */
    static PluginRecord importArchive(Context c, Uri uri) throws IOException {
        File tmp = File.createTempFile("zb-import-", ".apk", c.getCacheDir());
        try {
            try (InputStream in = c.getContentResolver().openInputStream(uri)) {
                if (in == null) throw new IOException("cannot open " + uri);
                copy(in, tmp);
            }
            PackageManager pm = c.getPackageManager();
            PackageInfo info = pm.getPackageArchiveInfo(tmp.getPath(), ARCHIVE_FLAGS);
            if (info != null && info.applicationInfo != null) {
                return importApkFile(c, tmp, null);
            }
            return importContainer(c, tmp, pm);
        } finally {
            tmp.delete();
        }
    }

    /**
     * A file the package manager cannot read as an APK may still be an XAPK. The base APK is
     * extracted and then imported exactly like a standalone APK; a container that needs split
     * merging is refused by name, because this launcher cannot assemble a split application.
     */
    private static PluginRecord importContainer(Context c, File container, PackageManager pm) throws IOException {
        final java.util.zip.ZipFile zip;
        try {
            zip = new java.util.zip.ZipFile(container);
        } catch (java.util.zip.ZipException notAZip) {
            throw new IOException("not an installable APK: " + notAZip.getMessage());
        }
        try {
            XapkArchive archive = XapkArchive.read(zip);
            if (archive.hasSplitApks()) {
                throw new IOException("this archive carries additional APKs (" + archive.describeSplits(3)
                        + ") that this launcher cannot merge into one app; import a single-APK build");
            }
            if (archive.apkEntries().isEmpty()) {
                throw new IOException("not an installable APK: no APK inside this archive");
            }
            IOException rejected = null;
            for (XapkArchive.Apk candidate : archive.candidatesByPreference()) {
                File apk = File.createTempFile("zb-import-", ".apk", c.getCacheDir());
                try {
                    try (InputStream in = zip.getInputStream(zip.getEntry(candidate.name))) {
                        if (in == null) throw new IOException("cannot read " + candidate.name);
                        copy(in, apk);
                    }
                    if (pm.getPackageArchiveInfo(apk.getPath(), ARCHIVE_FLAGS) == null) {
                        rejected = new IOException(candidate.name + " is not an installable APK");
                        continue;
                    }
                    return importApkFile(c, apk, zip);
                } finally {
                    apk.delete();
                }
            }
            throw rejected != null ? rejected : new IOException("no installable APK inside this archive");
        } finally {
            zip.close();
        }
    }

    /**
     * Publishes one APK as a plugin. {@code container} is the archive that APK came from, or null
     * for a standalone APK; when present, its expansion files are copied into the OBB root and
     * recorded against the plugin, so a delete takes them away again.
     */
    private static PluginRecord importApkFile(Context c, File tmp, java.util.zip.ZipFile container)
            throws IOException {
        {
            PackageManager pm = c.getPackageManager();
            PackageInfo info = pm.getPackageArchiveInfo(tmp.getPath(), ARCHIVE_FLAGS);
            if (info == null || info.applicationInfo == null) {
                throw new IOException("not an installable APK");
            }
            if (!isValidPackageName(info.packageName) || info.packageName.equals(c.getPackageName())) {
                throw new IOException("refusing to import " + info.packageName);
            }

            File plugins = root(c);
            if (!plugins.isDirectory() && !plugins.mkdirs()) throw new IOException("cannot create " + plugins);
            synchronized (packageLock(info.packageName)) {
                File target = new File(plugins, info.packageName);
                File staging = Files.createTempDirectory(
                        plugins.toPath(), "." + info.packageName + ".importing-").toFile();
                final List<File> copiedObbs = new ArrayList<>();
                boolean committed = false;
                try {
                    PluginRecord r = new PluginRecord(staging);
                    File apk = r.apk();
                    PluginFiles.moveOrCopy(tmp, apk);
                    // Android 14+ refuses to load dex code from writable files.
                    if (!apk.setReadOnly()) throw new IOException("cannot make APK read-only: " + apk);

                    r.packageName = info.packageName;
                    r.apkVersionCode = longVersionCode(info);
                    r.versionName = info.versionName;
                    ApplicationInfo ai = applicationInfo(info, r);
                    r.targetSdk = ai.targetSdkVersion;
                    r.abis.addAll(PluginFiles.scanAbis(apk));
                    r.selectedAbi = PluginFiles.selectAbi(r.abis);
                    if (r.selectedAbi != null) {
                        final boolean translated = r.isTranslated();
                        if (translated) {
                            RuntimeBundle.install(c);
                            r.unsafeFp = true;
                        }
                        PluginFiles.extractLibraries(apk, r.libDir(), r.selectedAbi, library -> {
                            if (!translated) return;
                            String result = ZBridge.fixGuestLibrary(library.getPath());
                            if (result == null || result.startsWith("skipped:")) {
                                throw new IOException("cannot prepare " + library.getName() + ": " + result);
                            }
                        });
                        if (translated) {
                            // BIND_NOW makes one unresolved strong name fatal, and the device would only
                            // report "JNI_ERR returned from JNI_OnLoad". Record the names now so the
                            // library list says which library cannot load and why.
                            try {
                                File guestLib = new File(c.getFilesDir(), "zb/guest/lib");
                                File sysrootLib = new File(c.getFilesDir(), "zb/sysroot/system/lib");
                                String[] missing = ZBridge.missingGuestSymbols(
                                        r.libDir().getPath(), guestLib.getPath(), sysrootLib.getPath());
                                if (missing != null) r.symbolProblems.addAll(java.util.Arrays.asList(missing));
                            } catch (Throwable t) {
                                // Diagnostic only: a precheck failure must not fail a good import.
                                Log.w("zb-launcher", "symbol precheck failed for " + info.packageName, t);
                            }
                        }
                    } else if (!r.libDir().mkdirs()) {
                        throw new IOException("cannot create " + r.libDir());
                    }
                    CharSequence label = ai.loadLabel(pm);
                    r.label = label != null && label.length() > 0 ? label.toString() : r.packageName;
                    saveIcon(ai.loadIcon(pm), r.iconFile());
                    try {
                        r.launcherActivity = ManifestReader.findLauncherActivity(pm.getResourcesForApplication(ai), r.packageName);
                    } catch (PackageManager.NameNotFoundException e) {
                        r.launcherActivity = null;
                    }
                    if ("cc.binmt.signature.PmsHookApplication".equals(ai.className)) {
                        r.application = android.app.Application.class.getName();
                    }
                    if ("com.fiveplay.mod.RMS.Recovery".equals(r.launcherActivity) && hasActivity(info, "com.unity3d.player.UnityPlayerActivity")) {
                        r.launcherActivity = "com.unity3d.player.UnityPlayerActivity";
                    }
                    PluginRecord previous = PluginRecord.load(target);
                    if (previous != null && !previous.obbNames.isEmpty()) {
                        File obbDir = obbRoot(c);
                        if (obbDir != null) {
                            for (String existingObb : previous.obbNames) {
                                if (existingObb == null || existingObb.isEmpty()
                                        || !PluginFiles.safeRelativePath(existingObb)
                                        || existingObb.indexOf('/') >= 0) {
                                    continue;
                                }
                                if (new File(obbDir, existingObb).isFile() && !r.obbNames.contains(existingObb)) {
                                    r.obbNames.add(existingObb);
                                }
                            }
                        }
                    }
                    if (container != null) {
                        importExpansionFiles(c, r, container, copiedObbs);
                    }
                    // Completion marker: never write this until extraction and all in-place fixups pass.
                    r.save();
                    savePackageInfoCache(r, info);
                    PluginFiles.replaceDirectoryKeeping(staging, target, "data");
                    PluginRecord published = PluginRecord.load(target);
                    if (published == null) throw new IOException("cannot read published metadata for " + info.packageName);
                    published.importNotes.addAll(r.importNotes);
                    committed = true;
                    return published;
                } finally {
                    if (!committed) {
                        // The plugin was never published, so its expansion files would belong to nobody.
                        for (File copied : copiedObbs) copied.delete();
                    }
                    PluginFiles.deleteRecursive(staging);
                }
            }
        }
    }

    /**
     * Copies the container's expansion files into the OBB root and records them against the plugin
     * being imported. The root carries the host package name, so a file named for the plugin is
     * normalized; a file another plugin already recorded is refused instead of replaced. The names
     * are added to {@code r} before {@code r.save()}, so a delete later removes exactly these.
     */
    private static void importExpansionFiles(Context c, PluginRecord r, java.util.zip.ZipFile container,
                                             List<File> copied) throws IOException {
        XapkArchive archive = XapkArchive.read(container);
        if (archive.expansionFiles().isEmpty()) return;
        File root = obbRoot(c);
        if (root == null) throw new IOException("OBB storage is unavailable");
        if (!root.isDirectory() && !root.mkdirs()) throw new IOException("cannot create " + root);
        final String hostPackage = c.getPackageName();
        for (String entry : archive.expansionFiles()) {
            final String base = XapkArchive.fileName(entry);
            final String stored = PluginFiles.normalizeObbName(base, r.packageName, hostPackage);
            String owner = PluginFiles.obbOwner(root(c), stored, r.packageName);
            if (owner != null) {
                throw new IOException(stored + " already belongs to " + owner
                        + "; delete that plugin before importing this file");
            }
            // A file this plugin already owned is not removed when a later entry fails: it is
            // still a valid expansion file for the published plugin. Only new files are cleaned up.
            final File destination = new File(root, stored);
            final boolean existed = destination.isFile();
            try (InputStream in = container.getInputStream(container.getEntry(entry))) {
                if (in == null) throw new IOException("cannot read " + entry);
                PluginFiles.importObb(in, root, r.packageName, hostPackage, base);
            }
            if (!existed) copied.add(destination);
            if (!r.obbNames.contains(stored)) r.obbNames.add(stored);
            noteObbVersion(r, base);
        }
    }

    /**
     * A container built for a different APK release would put its expansion file where the guest
     * never looks, because the guest derives the file name from its own versionCode. Nothing is
     * renamed - the name is the game's own choice - but the mismatch is reported.
     */
    private static void noteObbVersion(PluginRecord r, String name) {
        java.util.regex.Matcher matcher = java.util.regex.Pattern
                .compile("^(main|patch|extras)\\.([0-9]+)\\.").matcher(name);
        if (!matcher.find()) return;
        long named = Long.parseLong(matcher.group(2));
        if (r.apkVersionCode > 0 && named != r.apkVersionCode) {
            r.importNotes.add(name + " is named for versionCode " + named
                    + " but the app is " + r.apkVersionCode);
        }
    }

    static PackageInfo loadPackageInfo(Context c, PluginRecord r) {
        File apk = r.apk();
        File cache = new File(r.dir, PACKAGE_CACHE_NAME);
        if (cache.isFile() && apk.isFile()) {
            try (DataInputStream in = new DataInputStream(new FileInputStream(cache))) {
                if (in.readInt() == PACKAGE_CACHE_MAGIC
                        && in.readInt() == PACKAGE_CACHE_VERSION
                        && in.readInt() == ARCHIVE_FLAGS
                        && in.readLong() == apk.length()
                        && in.readLong() == apk.lastModified()
                        && Build.FINGERPRINT.equals(in.readUTF())) {
                    int len = in.readInt();
                    if (len > 0 && len <= (16 << 20)) {
                        byte[] bytes = new byte[len];
                        in.readFully(bytes);
                        Parcel parcel = Parcel.obtain();
                        try {
                            parcel.unmarshall(bytes, 0, bytes.length);
                            parcel.setDataPosition(0);
                            PackageInfo cached = PackageInfo.CREATOR.createFromParcel(parcel);
                            if (cached != null && cached.applicationInfo != null) {
                                return cached;
                            }
                        } finally {
                            parcel.recycle();
                        }
                    }
                }
            } catch (Throwable ignored) {
                // Fall back to parsing the archive if the parcel format changed or is corrupt.
            }
        }
        PackageInfo parsed = c.getPackageManager().getPackageArchiveInfo(apk.getPath(), ARCHIVE_FLAGS);
        if (parsed != null && parsed.applicationInfo != null) {
            savePackageInfoCache(r, parsed);
        }
        return parsed;
    }

    private static void savePackageInfoCache(PluginRecord r, PackageInfo info) {
        File apk = r.apk();
        if (!apk.isFile() || info == null) return;
        Parcel parcel = Parcel.obtain();
        byte[] parcelBytes;
        try {
            info.writeToParcel(parcel, 0);
            parcelBytes = parcel.marshall();
        } catch (Throwable ignored) {
            return;
        } finally {
            parcel.recycle();
        }
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(parcelBytes.length + 128);
            DataOutputStream out = new DataOutputStream(baos);
            out.writeInt(PACKAGE_CACHE_MAGIC);
            out.writeInt(PACKAGE_CACHE_VERSION);
            out.writeInt(ARCHIVE_FLAGS);
            out.writeLong(apk.length());
            out.writeLong(apk.lastModified());
            out.writeUTF(Build.FINGERPRINT);
            out.writeInt(parcelBytes.length);
            out.write(parcelBytes);
            out.flush();
            PluginFiles.copyAtomic(new ByteArrayInputStream(baos.toByteArray()), new File(r.dir, PACKAGE_CACHE_NAME));
        } catch (IOException ignored) {
            // Cache write is best-effort.
        }
    }

    static void delete(Context c, PluginRecord r) {
        if (r == null) return;
        if (isValidPackageName(r.packageName)) {
            synchronized (packageLock(r.packageName)) {
                deleteUnlocked(c, r);
            }
        } else {
            deleteUnlocked(c, r);
        }
    }

    private static void deleteUnlocked(Context c, PluginRecord r) {
        PluginFiles.deleteRecursive(r.dir);
        if (c == null || !isValidPackageName(r.packageName)) return;
        deleteOwnedObbs(c, r);
        File extFiles = c.getExternalFilesDir(null);
        if (extFiles != null) PluginFiles.deleteRecursive(new File(extFiles, "plugins/" + r.packageName));
        File extCache = c.getExternalCacheDir();
        if (extCache != null) PluginFiles.deleteRecursive(new File(extCache, "plugins/" + r.packageName));
        File codeCache = c.getCodeCacheDir();
        if (codeCache != null) PluginFiles.deleteRecursive(new File(codeCache, "plugins/" + r.packageName));
        File sharedPrefsDir = new File(c.getDataDir(), "shared_prefs");
        String prefPrefix = r.packageName + "__";
        File[] prefFiles = sharedPrefsDir.listFiles();
        if (prefFiles != null) {
            for (File prefFile : prefFiles) {
                String name = prefFile.getName();
                if (!name.startsWith(prefPrefix)) continue;
                if (name.endsWith(".xml")) {
                    String prefName = name.substring(0, name.length() - 4);
                    if (!c.deleteSharedPreferences(prefName)) {
                        prefFile.delete();
                    }
                } else if (name.endsWith(".xml.bak")) {
                    prefFile.delete();
                }
            }
        }
    }

    /**
     * The directory the framework hands a guest for expansion files, which is the launcher's own
     * OBB root: Android names it after the package, and a guest derives the same path itself from
     * {@code Environment.getExternalStorageDirectory() + "/Android/obb/" + getPackageName()}
     * (Unity 5 does exactly that in its Java code). A plugin's OBB therefore has to be a file in
     * this directory under a name that ends with the host package, and
     * {@code PluginContext.getObbDir} answers this same path.
     */
    static File obbRoot(Context host) {
        return host != null ? host.getObbDir() : null;
    }

    /**
     * Copies a user-chosen expansion file into the OBB root. The file name decides where Android
     * will look for it, so it is validated against the plugin's own package (or host package) and
     * normalized to the host package name that {@code Context.getPackageName()} exposes. The
     * stored name is recorded in the plugin's metadata, because the root is shared by every
     * plugin and deleting this one must not remove another plugin's file.
     */
    static String importObb(Context host, PluginRecord record, Uri uri) throws IOException {
        if (record == null || !isValidPackageName(record.packageName)) {
            throw new IOException("invalid plugin record");
        }
        String name = null;
        String column = android.provider.OpenableColumns.DISPLAY_NAME;
        try (android.database.Cursor cursor = host.getContentResolver().query(
                uri, new String[] {column}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) name = cursor.getString(0);
        }
        File root = obbRoot(host);
        if (root == null) throw new IOException("OBB storage is unavailable");
        final String stored = PluginFiles.normalizeObbName(name, record.packageName, host.getPackageName());
        synchronized (packageLock(record.packageName)) {
            PluginRecord current = PluginRecord.load(record.dir);
            if (current == null) {
                throw new IOException("plugin " + record.packageName + " is no longer installed");
            }
            final String owner = PluginFiles.obbOwner(root(host), stored, current.packageName);
            if (owner != null) {
                throw new IOException(stored + " already belongs to " + owner +
                        "; delete that plugin before importing this file");
            }
            try (InputStream in = host.getContentResolver().openInputStream(uri)) {
                if (in == null) throw new IOException("cannot open expansion file");
                PluginFiles.importObb(in, root, current.packageName, host.getPackageName(), name);
            }
            rememberObb(current, stored);
            if (!record.obbNames.contains(stored)) {
                record.obbNames.add(stored);
            }
        }
        return stored;
    }

    /** Records a stored expansion file against the plugin that imported it. */
    private static void rememberObb(PluginRecord record, String fileName) throws IOException {
        if (record.obbNames.contains(fileName)) return;
        record.obbNames.add(fileName);
        record.save();
    }

    /**
     * Removes exactly the expansion files this plugin recorded, plus the per-plugin directory an
     * earlier launcher used. Files another plugin owns stay untouched.
     */
    private static void deleteOwnedObbs(Context c, PluginRecord r) {
        File root = obbRoot(c);
        if (root != null) {
            for (String name : new ArrayList<>(r.obbNames)) {
                if (name == null || name.isEmpty() || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0) {
                    continue;
                }
                new File(root, name).delete();
            }
            PluginFiles.deleteRecursive(new File(root, r.packageName));
        }
        r.obbNames.clear();
    }

    private static boolean hasActivity(PackageInfo info, String name) {
        if (info == null || info.activities == null) return false;
        for (ActivityInfo a : info.activities) {
            if (name.equals(a.name)) return true;
        }
        return false;
    }

    /** Extracts a 5play/mod bundled assets/obb payload once, when the plugin has no OBB of its own. */
    static void ensureBundledObb(Context c, PluginRecord r, PackageInfo info) {
        if (r == null || info == null) return;
        File root = obbRoot(c);
        if (root == null) return;
        adoptLegacyObbs(root, r);
        for (String name : r.obbNames) {
            File owned = new File(root, name);
            if (owned.isFile() && owned.length() > 0) return;
        }
        File apk = r.apk();
        if (!apk.isFile()) return;
        try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(apk)) {
            java.util.zip.ZipEntry entry = zip.getEntry("assets/obb");
            if (entry == null || entry.isDirectory() || entry.getSize() <= 0) return;
            String obbName = PluginFiles.obbFileName("patch", longVersionCode(info), c.getPackageName());
            String owner = PluginFiles.obbOwner(root(c), obbName, r.packageName);
            if (owner != null) {
                Log.w("zb-launcher", "skipping bundled OBB " + obbName + ": already owned by " + owner);
                return;
            }
            File out = new File(root, obbName);
            if (out.isFile() && out.length() == entry.getSize()) {
                rememberObb(r, obbName);
                return;
            }
            try (InputStream in = zip.getInputStream(entry)) {
                PluginFiles.copyAtomic(in, out);
            }
            rememberObb(r, obbName);
        } catch (IOException ignored) {
            // Best-effort extraction; missing OBB will be visible in the runtime report.
        }
    }

    @SuppressWarnings("deprecation")
    private static long longVersionCode(PackageInfo info) {
        // PackageInfo.getLongVersionCode is API 28; the launcher also runs on 26.
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.P
                ? info.getLongVersionCode()
                : info.versionCode;
    }

    /**
     * Moves expansion files an earlier launcher stored in {@code <obb root>/<package>} into the OBB
     * root, where the guest looks for them. A rename inside one filesystem, so an already imported
     * multi-hundred-megabyte file is not copied. The old directory is removed once it is empty.
     */
    private static void adoptLegacyObbs(File root, PluginRecord r) {
        File legacy = new File(root, r.packageName);
        File[] files = legacy.listFiles();
        if (files == null) return;
        boolean changed = false;
        for (File file : files) {
            if (file == null || !file.isFile() || !file.getName().endsWith(".obb")) continue;
            File target = new File(root, file.getName());
            if (target.isFile()) {
                file.delete();
            } else if (!file.renameTo(target)) {
                continue;
            }
            if (!r.obbNames.contains(file.getName())) r.obbNames.add(file.getName());
            changed = true;
        }
        legacy.delete();
        if (!changed) return;
        try {
            r.save();
        } catch (IOException ignored) {
            // The next load adopts again; nothing is lost.
        }
    }

    private static void saveIcon(Drawable d, File out) {
        if (d == null) return;
        int size = 192;
        Bitmap bmp = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bmp);
        d.setBounds(0, 0, size, size);
        d.draw(canvas);
        try (OutputStream o = new FileOutputStream(out)) {
            bmp.compress(Bitmap.CompressFormat.PNG, 100, o);
        } catch (IOException ignored) {
            // no icon is fine
        }
    }

    private static void copy(InputStream in, File out) throws IOException {
        try (OutputStream o = new FileOutputStream(out)) {
            byte[] buf = new byte[1 << 16];
            int n;
            while ((n = in.read(buf)) != -1) {
                if (n > 0) o.write(buf, 0, n);
            }
        }
    }

}
