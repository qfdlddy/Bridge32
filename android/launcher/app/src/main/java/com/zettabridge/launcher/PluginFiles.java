package com.zettabridge.launcher;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/** Pure-Java filesystem contracts shared by APK import, runtime extraction and class loading. */
final class PluginFiles {
    interface LibraryFixer {
        void fix(File library) throws IOException;
    }

    private PluginFiles() {}

    /**
     * Key in a plugin's {@code meta.properties} listing the expansion files it owns, one per line.
     * {@code PluginRecord} writes it and {@link #obbOwner} reads it, so the format has one home.
     */
    static final String OBB_NAMES_KEY = "obbNames";

    /**
     * The other plugin that recorded {@code fileName} as its expansion file, or null when no other
     * plugin owns it. {@code pluginsDir} holds one directory per imported plugin. The framework
     * gives every plugin the same OBB directory (it is named after the host package), so an import
     * that would replace a file another plugin recorded must be refused instead.
     */
    static String obbOwner(File pluginsDir, String fileName, String selfPackage) {
        File[] dirs = pluginsDir == null ? null : pluginsDir.listFiles();
        if (dirs == null) return null;
        for (File dir : dirs) {
            if (dir == null || !dir.isDirectory() || dir.getName().startsWith(".")) continue;
            File meta = new File(dir, "meta.properties");
            if (!meta.isFile()) continue;
            java.util.Properties properties = new java.util.Properties();
            try (InputStream in = new FileInputStream(meta)) {
                properties.load(in);
            } catch (IOException unreadable) {
                continue;
            }
            String packageName = properties.getProperty("package");
            if (packageName == null || packageName.equals(selfPackage)) continue;
            String names = properties.getProperty(OBB_NAMES_KEY);
            if (names == null || names.isEmpty()) continue;
            for (String name : names.split("\n")) {
                if (name.equals(fileName)) return packageName;
            }
        }
        return null;
    }

    /**
     * Canonical expansion filename for the package name the running guest observes via
     * {@code Context.getPackageName()}.
     */
    static String obbFileName(String kind, long versionCode, String packageName) {
        return kind + "." + versionCode + "." + packageName + ".obb";
    }

    /**
     * Validates a user-chosen expansion filename and normalizes it to the host package name the
     * guest runtime exposes via {@code Context.getPackageName()}. Accepts files named for either
     * the original plugin package or the host package, refusing unrelated packages and path
     * separators.
     */
    static String normalizeObbName(String name, String pluginPackage, String hostPackage) throws IOException {
        if (name == null || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0) {
            throw new IOException("Choose an expansion file for " + pluginPackage);
        }
        java.util.regex.Matcher matcher = java.util.regex.Pattern.compile(
                "^(main|patch|extras)\\.([0-9]+)\\.(.+)\\.obb$").matcher(name);
        if (!matcher.matches()) {
            throw new IOException("Choose an expansion file for " + pluginPackage);
        }
        String pkg = matcher.group(3);
        boolean matchesPlugin = pkg.equals(pluginPackage);
        boolean matchesHost = hostPackage != null && !hostPackage.isEmpty() && pkg.equals(hostPackage);
        if (!matchesPlugin && !matchesHost) {
            throw new IOException("Choose an expansion file for " + pluginPackage);
        }
        String targetPackage = (hostPackage != null && !hostPackage.isEmpty()) ? hostPackage : pluginPackage;
        return matcher.group(1) + "." + matcher.group(2) + "." + targetPackage + ".obb";
    }

    /**
     * Copies an expansion file into the caller's OBB directory. Android only finds an OBB whose
     * name is the one the package declares, so anything else is refused instead of stored where
     * the guest would never look; the copy is atomic, so a failed import leaves the previous file.
     */
    static void importObb(InputStream in, File obbDir, String packageName, String name) throws IOException {
        importObb(in, obbDir, packageName, packageName, name);
    }

    /**
     * Copies an expansion file into {@code obbDir}, accepting names targeting either
     * {@code pluginPackage} or {@code hostPackage} and storing under {@code hostPackage} so it
     * matches {@code Context.getPackageName()} inside the guest. Returns the stored filename.
     */
    static String importObb(InputStream in, File obbDir, String pluginPackage, String hostPackage, String name)
            throws IOException {
        String normalized = normalizeObbName(name, pluginPackage, hostPackage);
        copyAtomic(in, new File(obbDir, normalized));
        return normalized;
    }

    /**
     * Alignment required for a ZIP {@code STORED} entry in an APK: 16 KiB for native libraries
     * under {@code lib/} (Android 15+ 16 KB page-size support) and 4 bytes for everything else
     * (including {@code resources.arsc} and bundled guest assets under {@code assets/}).
     */
    static int zipStoredEntryAlignment(String entryName) {
        return (entryName != null && entryName.startsWith("lib/") && entryName.endsWith(".so"))
                ? 16384 : 4;
    }

    /**
     * Returns the extra-field byte count needed before a ZIP {@code STORED} entry at
     * {@code headerOffset} with UTF-8 filename length {@code nameByteLength} so its data payload
     * starts on an exact {@code alignment}-byte boundary (local header is 30 + name + extra).
     */
    static int zipAlignmentPadding(long headerOffset, int nameByteLength, int alignment) {
        if (alignment <= 1) return 0;
        long dataOffset = headerOffset + 30L + nameByteLength;
        int remainder = (int) (dataOffset % alignment);
        return remainder == 0 ? 0 : (alignment - remainder);
    }

    static String selectAbi(Set<String> abis) {
        if (abis.contains(PluginRecord.ABI_ARM64)) return PluginRecord.ABI_ARM64;
        if (abis.contains(PluginRecord.ABI_ARM32_V7A)) return PluginRecord.ABI_ARM32_V7A;
        if (abis.contains(PluginRecord.ABI_ARM32)) return PluginRecord.ABI_ARM32;
        return null;
    }

    static String libraryFileName(String name) {
        if (name == null || name.isEmpty() || name.equals(".") || name.equals("..")
                || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0) {
            return null;
        }
        String mapped = System.mapLibraryName(name);
        if (safeLibraryFileName(mapped)) return mapped;
        // A non-Android JVM maps to its own platform's suffix (.dll, .dylib). Every library this
        // method names is a guest's Android library, so fall back to Android's spelling and let
        // the same contracts run off-device. On Android the branch above always wins, so the
        // launcher's behaviour is unchanged.
        mapped = name.endsWith(".so") ? name : name + ".so";
        if (!mapped.startsWith("lib")) mapped = "lib" + mapped;
        return safeLibraryFileName(mapped) ? mapped : null;
    }

    private static boolean safeLibraryFileName(String name) {
        return name != null && name.length() > 6 && name.startsWith("lib") && name.endsWith(".so")
                && name.indexOf('/') < 0 && name.indexOf('\\') < 0 && !name.equals(".") && !name.equals("..");
    }

    static boolean safeRelativePath(String path) {
        if (path == null || path.isEmpty() || path.startsWith("/") || path.indexOf('\\') >= 0) return false;
        String[] parts = path.split("/", -1);
        for (String part : parts) {
            if (part.isEmpty() || part.equals(".") || part.equals("..")) return false;
        }
        return true;
    }

    static Set<String> scanAbis(File apk) throws IOException {
        Set<String> abis = new HashSet<>();
        try (ZipFile zip = new ZipFile(apk)) {
            Enumeration<? extends ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                ZipEntry entry = entries.nextElement();
                String[] parts = entry.getName().split("/", -1);
                if (!entry.isDirectory() && parts.length == 3 && parts[0].equals("lib")
                        && safeLibraryFileName(parts[2]) && safeRelativePath(entry.getName())) {
                    abis.add(parts[1]);
                }
            }
        }
        return abis;
    }

    /** Replaces libDir with only selectedAbi libraries. Every file is fixed before this returns. */
    static void extractLibraries(File apk, File libDir, String selectedAbi, LibraryFixer fixer) throws IOException {
        deleteRecursive(libDir);
        if (!libDir.mkdirs()) throw new IOException("cannot create " + libDir);
        Set<String> names = new HashSet<>();
        boolean ok = false;
        try (ZipFile zip = new ZipFile(apk)) {
            Enumeration<? extends ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                ZipEntry entry = entries.nextElement();
                String[] parts = entry.getName().split("/", -1);
                if (entry.isDirectory() || parts.length != 3 || !parts[0].equals("lib")
                        || !parts[1].equals(selectedAbi)) {
                    continue;
                }
                if (!safeRelativePath(entry.getName()) || !safeLibraryFileName(parts[2])) {
                    throw new IOException("unsafe native library path in APK: " + entry.getName());
                }
                if (!names.add(parts[2])) throw new IOException("duplicate native library in APK: " + parts[2]);
                File out = new File(libDir, parts[2]);
                try (InputStream in = zip.getInputStream(entry)) {
                    copyAtomic(in, out);
                }
                fixer.fix(out);
                if (!out.setReadOnly()) throw new IOException("cannot make native library read-only: " + out);
            }
            ok = true;
        } finally {
            if (!ok) deleteRecursive(libDir);
        }
    }

    static File resolveLibrary(File libDir, File proxyDir, File proxyTemplate, boolean translated, String name)
            throws IOException {
        String fileName = libraryFileName(name);
        if (fileName == null) return null;
        File library = new File(libDir, fileName);
        if (!library.isFile()) return null;
        if (!translated) return library;
        if (!proxyTemplate.isFile()) throw new IOException("missing proxy template " + proxyTemplate);
        if (!proxyDir.isDirectory() && !proxyDir.mkdirs()) throw new IOException("cannot create " + proxyDir);
        File proxy = new File(proxyDir, fileName);
        // A copy older than the template is from a previous version of the launcher, and it is
        // missing whatever that version's proxy could not do: an app updated after the proxy grew
        // ANativeActivity_onCreate would keep failing with "undefined symbol" forever.
        if (proxy.isFile() && proxy.lastModified() >= proxyTemplate.lastModified()) return proxy;
        if (proxy.exists() && !proxy.isFile()) throw new IOException("proxy path is not a file: " + proxy);

        File temporary = Files.createTempFile(proxyDir.toPath(), "." + fileName + ".", ".tmp").toFile();
        try {
            try (InputStream in = new FileInputStream(proxyTemplate)) {
                copy(in, temporary);
            }
            if (!temporary.setReadOnly() || !temporary.setExecutable(true, true)) {
                throw new IOException("cannot set proxy permissions: " + temporary);
            }
            move(temporary, proxy, true);
        } finally {
            temporary.delete();
        }
        return proxy.isFile() ? proxy : null;
    }

    static void copyAtomic(InputStream in, File out) throws IOException {
        File parent = out.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) throw new IOException("cannot create " + parent);
        File temporary = Files.createTempFile(parent.toPath(), "." + out.getName() + ".", ".tmp").toFile();
        boolean published = false;
        try {
            copy(in, temporary);
            move(temporary, out, true);
            published = true;
        } finally {
            if (!published) temporary.delete();
        }
    }

    static void moveOrCopy(File from, File to) throws IOException {
        File parent = to.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) throw new IOException("cannot create " + parent);
        try {
            move(from, to, true);
            return;
        } catch (IOException ignored) {
            // Fall back to copy + delete when staging and target span filesystems.
        }
        try (InputStream in = Files.newInputStream(from.toPath())) {
            copyAtomic(in, to);
        }
        from.delete();
    }

    /** Publishes a complete staging directory, restoring the old target if publication fails. */
    static void replaceDirectory(File staging, File target) throws IOException {
        File parent = target.getParentFile();
        File backup = new File(parent, "." + target.getName() + ".backup");
        deleteRecursive(backup);
        boolean movedOld = false;
        try {
            if (target.exists()) {
                move(target, backup, false);
                movedOld = true;
            }
            move(staging, target, false);
            deleteRecursive(backup);
        } catch (IOException failure) {
            if (!target.exists() && movedOld && backup.exists()) {
                try {
                    move(backup, target, false);
                } catch (IOException restore) {
                    failure.addSuppressed(restore);
                }
            }
            throw failure;
        }
    }

    /** Like replaceDirectory, but keeps one process-data child from the previous target. */
    static void replaceDirectoryKeeping(File staging, File target, String childName) throws IOException {
        if (!safeRelativePath(childName) || childName.indexOf('/') >= 0) {
            throw new IOException("unsafe preserved directory name: " + childName);
        }
        File parent = target.getParentFile();
        File backup = new File(parent, "." + target.getName() + ".backup");
        File stagedChild = new File(staging, childName);
        deleteRecursive(stagedChild);
        deleteRecursive(backup);
        boolean movedOld = false;
        boolean movedStaging = false;
        boolean movedChild = false;
        try {
            if (target.exists()) {
                move(target, backup, false);
                movedOld = true;
            }
            move(staging, target, false);
            movedStaging = true;
            File oldChild = new File(backup, childName);
            File newChild = new File(target, childName);
            if (oldChild.exists()) {
                move(oldChild, newChild, false);
                movedChild = true;
            } else if (!newChild.mkdirs()) {
                throw new IOException("cannot create " + newChild);
            }
            deleteRecursive(backup);
        } catch (IOException failure) {
            File newChild = new File(target, childName);
            File oldChild = new File(backup, childName);
            boolean childSafe = !movedChild;
            if (movedChild && newChild.exists() && !oldChild.exists()) {
                try {
                    move(newChild, oldChild, false);
                    childSafe = true;
                } catch (IOException restoreChild) {
                    failure.addSuppressed(restoreChild);
                }
            }
            if (movedStaging && childSafe) {
                deleteRecursive(target);
            }
            if (movedOld && !target.exists() && backup.exists()) {
                try {
                    move(backup, target, false);
                } catch (IOException restore) {
                    failure.addSuppressed(restore);
                }
            }
            throw failure;
        }
    }

    private static void move(File from, File to, boolean replace) throws IOException {
        try {
            moveOnce(from, to, replace);
        } catch (java.nio.file.AccessDeniedException e) {
            // Every library this class publishes is read-only, and a read-only target cannot be
            // replaced on every filesystem: a Windows JVM refuses it outright. Dropping the flag
            // first keeps a re-published proxy or OBB working there. The moved file brings its
            // own mode, so nothing else changes.
            if (!to.isFile() || !to.setWritable(true)) throw e;
            moveOnce(from, to, replace);
        }
    }

    private static void moveOnce(File from, File to, boolean replace) throws IOException {
        StandardCopyOption[] atomic = replace
                ? new StandardCopyOption[] {StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING}
                : new StandardCopyOption[] {StandardCopyOption.ATOMIC_MOVE};
        StandardCopyOption[] fallback = replace
                ? new StandardCopyOption[] {StandardCopyOption.REPLACE_EXISTING}
                : new StandardCopyOption[0];
        try {
            Files.move(from.toPath(), to.toPath(), atomic);
        } catch (AtomicMoveNotSupportedException e) {
            Files.move(from.toPath(), to.toPath(), fallback);
        }
    }

    private static void copy(InputStream in, File out) throws IOException {
        try (OutputStream stream = new FileOutputStream(out)) {
            byte[] buffer = new byte[1 << 16];
            int count;
            while ((count = in.read(buffer)) != -1) {
                if (count != 0) stream.write(buffer, 0, count);
            }
            stream.flush();
        }
    }

    static void deleteRecursive(File file) {
        if (file == null) return;
        java.nio.file.Path path = file.toPath();
        if (Files.isSymbolicLink(path)) {
            try {
                Files.deleteIfExists(path);
            } catch (IOException ignored) {
                file.delete();
            }
            return;
        }
        if (!file.exists()) return;
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) deleteRecursive(child);
        }
        file.delete();
    }
}
