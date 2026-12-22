package io.github.etheraura.remora.phone;

import java.io.File;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.Set;

/** The phone's private icon store, with a stand-in for BitmapFactory. */
public final class IconStoreTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) throws Exception {
        File root = Files.createTempDirectory(new File(args[0]).toPath(), "icons-").toFile();
        String key = IconStore.key("host", "profile", "../app", "Calculator", 117);
        check(key.matches("[A-Za-z0-9_-]+"), "unsafe file name");
        Set.of(key,
                IconStore.key("another", "profile", "../app", "Calculator", 117),
                IconStore.key("host", "computer", "../app", "Calculator", 117),
                IconStore.key("host", "profile", "app", "Calculator", 117),
                IconStore.key("host", "profile", "../app", "Renamed", 117),
                IconStore.key("host", "profile", "../app", "Calculator", 192),
                IconStore.key("hostp", "rofile", "../app", "Calculator", 117));

        IconStore store = new IconStore(root);
        check(store.read(key, b -> b) == null, "unexpected initial hit");
        byte[] first = {1, 2, 3};
        store.write(key, first);
        IconStore reopened = new IconStore(root);
        IconStore.Entry<byte[]> saved = reopened.read(key, b -> b);
        check(saved != null && Arrays.equals(saved.image, first), "miss after process restart");
        check(saved.fresh(saved.saved + IconStore.FRESH_MS - 1), "expired early");
        check(!saved.fresh(saved.saved + IconStore.FRESH_MS), "never expires");
        check(!saved.fresh(saved.saved - 1), "clock moved backwards");
        check(reopened.read(key, b -> null) == null, "accepted a corrupt icon");
        reopened.write(key, new byte[0]);
        reopened.write(key, new byte[IconStore.MAX_BYTES + 1]);
        check(Arrays.equals(reopened.read(key, b -> b).image, first), "lost last good icon");
        reopened.write(key, new byte[] {4});
        check(reopened.read(key, b -> b[0]).image == 4, "refresh did not replace icon");

        File directory = new File(root, "app-icons-v1");
        File old = new File(directory, key + ".png");
        check(old.setLastModified(1000), "failed to age icon");
        for (int i = 0; i < IconStore.MAX_FILES; i++) store.write("test" + i, first);
        check(directory.list().length <= IconStore.MAX_FILES, "unbounded disk cache");
        check(!old.exists(), "oldest icon survived eviction");
        File blocked = File.createTempFile("blocked", ".file", root);
        new IconStore(blocked).write(key, first);  // a cache write failure must not break the grid
        System.out.println("PASS: icon isolation, persistence, freshness, recovery and eviction");
    }
}
