package io.github.etheraura.remora.phone;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;

public final class VideoOptionsTest {
    private static void check(int flags, boolean desktop, boolean hevc, String expected)
            throws Exception {
        byte[] hello = {'R', 'M', 'R', 'A', 0, 3, (byte) (flags >> 8), (byte) flags};
        int capabilities = Proto.hello(new ByteArrayInputStream(hello), new ByteArrayOutputStream());
        if (capabilities != flags) throw new AssertionError("capabilities " + capabilities);
        Map<String, String> opts = new LinkedHashMap<>();
        opts.put("new_display", "1080x2404/390");
        Proto.videoOptions(opts, capabilities, desktop, hevc);
        byte[] request = Proto.sessionRequest(Proto.KIND_NEW_DISPLAY, opts);
        String text = new String(request, 4, request.length - 4, StandardCharsets.UTF_8);
        if (!text.equals("new_display=1080x2404/390\n" + expected))
            throw new AssertionError(text);
    }

    public static void main(String[] args) throws Exception {
        String software = "low_latency=true\nvideo_codec=h264\nvideo_encoder=remora.x264\n";
        check(1, false, true, software);
        check(0x8001, false, false, software);
        check(0, false, true, "low_latency=true\nvideo_codec=h265\n");
        check(0x100, false, false, "low_latency=true\nvideo_codec=h264\n");
        check(1, true, true, "video_codec=h265\n");
        System.out.println("VideoOptionsTest passed");
    }
}
