package io.github.etheraura.remora.phone;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.Base64;
import java.util.Comparator;
import java.util.function.Function;

/** PNGs in the phone's disposable, app-private cache. Only used off the UI thread. */
final class IconStore {
    static final long FRESH_MS = 24 * 60 * 60 * 1000L;
    static final int MAX_FILES = 256, MAX_BYTES = 256 * 1024;
    private final File dir;

    IconStore(File cacheDir) {
        dir = new File(cacheDir, "app-icons-v1");
    }

    // The app listing names no icon version. A rename invalidates an entry immediately.
    // Hash length-prefixed fields so even a desktop id containing a path stays a single file.
    static String key(String fingerprint, String source, String id, String name, int pixels) {
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            for (String part : new String[] {fingerprint, source, id, name, Integer.toString(pixels)}) {
                byte[] bytes = part.getBytes(StandardCharsets.UTF_8);
                digest.update(java.nio.ByteBuffer.allocate(4).putInt(bytes.length).array());
                digest.update(bytes);
            }
            return Base64.getUrlEncoder().withoutPadding().encodeToString(digest.digest());
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
    }

    static final class Entry<T> {
        final T image;
        final long saved;

        Entry(T image, long saved) {
            this.image = image;
            this.saved = saved;
        }

        boolean fresh(long now) {
            return now >= saved && now - saved < FRESH_MS;
        }
    }

    <T> Entry<T> read(String key, Function<byte[], T> decode) {
        File file = new File(dir, key + ".png");
        try {
            long saved = file.lastModified(), size = file.length();
            if (size <= 0 || size > MAX_BYTES) return null;
            T image = decode.apply(Files.readAllBytes(file.toPath()));
            if (image != null) return new Entry<>(image, saved);
        } catch (IOException | RuntimeException ignored) {
            // The system can reclaim files at any time. Treat a bad PNG as a miss too.
        }
        return null;
    }

    /** Save only a successfully decoded image. A failed refresh leaves the last good one. */
    void write(String key, byte[] png) {
        if (png.length == 0 || png.length > MAX_BYTES) return;
        File temp = null;
        try {
            if (!dir.isDirectory() && !dir.mkdirs() && !dir.isDirectory()) return;
            temp = File.createTempFile("icon-", ".tmp", dir);
            Files.write(temp.toPath(), png);
            commit(dir, temp, key);
        } catch (IOException | SecurityException ignored) {
            // The in-memory icon is still usable if the phone is out of space.
        } finally {
            if (temp != null) temp.delete();
        }
    }

    // Different grids can finish downloads concurrently. Keep the sort and eviction in
    // one critical section so a new icon cannot replace an eviction candidate mid-sort.
    private static synchronized void commit(File dir, File temp, String key) throws IOException {
        Files.move(temp.toPath(), new File(dir, key + ".png").toPath(),
                StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        File[] files = dir.listFiles((d, name) -> name.endsWith(".png"));
        if (files == null || files.length <= MAX_FILES) return;
        Arrays.sort(files, Comparator.comparingLong(File::lastModified));
        // Leave headroom for the next batch of downloads.
        for (int i = 0; i < files.length - MAX_FILES + 16; i++) files[i].delete();
    }
}
