package org.remora.appearance;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;

/** ADB command that shares one Android runtime across the wallpaper transfer and apply. */
public final class AppearanceShell {
    private static final String PROVIDER = "content://org.remora.appearance";

    public static void main(String[] args) throws ReflectiveOperationException {
        if (args.length != 2 || !args[0].matches("-|[a-f0-9]{64}")
                || !args[1].matches("-|[a-f0-9]{6}")) {
            System.exit(2);
        }

        Method content;
        try {
            content = Class.forName("com.android.commands.content.Content")
                    .getMethod("main", String[].class);
        } catch (ClassNotFoundException | NoSuchMethodException unavailable) {
            System.exit(127);
            return;
        }

        List<String> apply = new ArrayList<>(List.of("call", "--uri", PROVIDER, "--method", "apply"));
        if (!"-".equals(args[0])) {
            content.invoke(null, (Object) new String[]{"write", "--uri", PROVIDER + "/wallpaper"});
            apply.addAll(List.of("--extra", "wallpaper:s:" + args[0]));
        }
        if (!"-".equals(args[1])) apply.addAll(List.of("--extra", "accent:s:" + args[1]));
        content.invoke(null, (Object) apply.toArray(new String[0]));
    }
}
