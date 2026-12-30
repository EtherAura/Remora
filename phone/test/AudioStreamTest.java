package io.github.etheraura.remora.phone;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * A session without sound says why, once, and a normal stream reaches the player unchanged. The
 * records here stand in for the agent's: this simulates one that cannot capture sound, and is no
 * result from a real Windows PC.
 */
public final class AudioStreamTest {
    private static final byte[] HEAD = "OpusHead-config-body".getBytes(StandardCharsets.UTF_8);
    private static final byte[] START = Proto.record(Proto.START, new byte[] {(byte) Proto.CODEC_OPUS});
    private static final byte[] CONFIG = Proto.record(Proto.CONFIG, HEAD);
    private static final String CONFIGURED = "configure " + Arrays.toString(HEAD);

    private static byte[] frame(long pts, int... data) {
        ByteBuffer b = ByteBuffer.allocate(9 + data.length).putLong(pts).put((byte) 0);
        for (int d : data) b.put((byte) d);
        return Proto.record(Proto.FRAME, b.array());
    }

    private static byte[] end(int reason, String detail) {
        return Proto.record(Proto.END, Proto.concat(new byte[] {(byte) reason},
                detail.getBytes(StandardCharsets.UTF_8)));
    }

    /** What the player and the user got, in order; "broken" if the stream threw. */
    private static List<String> play(byte[]... records) {
        List<String> got = new ArrayList<>();
        AudioStream.Player player = new AudioStream.Player() {
            public void configure(byte[] opusHead) {
                got.add("configure " + Arrays.toString(opusHead));
            }

            public void frame(byte[] data, int off, int len, long pts) {
                got.add("frame " + pts + " " + Arrays.toString(Arrays.copyOfRange(data, off, off + len)));
            }
        };
        try {
            AudioStream.play(new DataInputStream(new ByteArrayInputStream(Proto.concat(records))),
                             player, why -> got.add("tell " + why));
        } catch (IOException | RuntimeException e) {
            got.add("broken");
        }
        return got;
    }

    private static void check(String what, List<String> got, String... expected) {
        if (!got.equals(Arrays.asList(expected))) throw new AssertionError(what + ": " + got);
    }

    public static void main(String[] args) {
        check("unavailable in place of START",
              play(end(0, "could not capture the app's sound (0x80004005)")),
              "tell This session has no sound: could not capture the app's sound (0x80004005)");
        check("failed after frames", play(START, CONFIG, frame(7, 1), end(1, "audio failed: é")),
              CONFIGURED, "frame 7 [1]", "tell This session has no sound: audio failed: é");
        check("only the reason", play(new byte[] {0, 0, 0, 2, 5, 0}), "tell This session has no sound.");
        check("empty END", play(new byte[] {0, 0, 0, 1, 5}), "tell This session has no sound.");
        check("blank detail", play(end(0, " \n")), "tell This session has no sound.");
        check("detail on several lines", play(end(0, "no audio capture: one\r\n  two\n")),
              "tell This session has no sound: no audio capture: one two");
        check("told once", play(end(0, "first"), end(1, "second"), START, CONFIG),
              "tell This session has no sound: first");
        check("another codec", play(Proto.record(Proto.START, new byte[] {(byte) 0x82}), CONFIG,
                                    frame(1, 1), end(0, "late")),
              "tell This session has no sound: it comes in a codec this app does not play");

        check("a normal stream", play(START, CONFIG, frame(20_000, 1, 2, 3), frame(1L << 40, -1)),
              CONFIGURED, "frame 20000 [1, 2, 3]", "frame 1099511627776 [-1]");
        check("a frame before CONFIG and an unknown record",
              play(START, frame(1, 1), Proto.record(99, new byte[0]), CONFIG, frame(2, 2)),
              CONFIGURED, "frame 2 [2]");
        check("closed at once", play());
        check("closed after START", play(START));
        check("cut off inside END", play(START, new byte[] {0, 0, 0, 9, 5, 0, 'x'}), "broken");
        check("a START without a codec", play(new byte[] {0, 0, 0, 1, 1}), "broken");
        System.out.println("PASS: audio records, and why a session has no sound");
    }
}
