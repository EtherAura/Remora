package io.github.etheraura.remora.phone;

import java.io.DataInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.function.Consumer;

/** What an audio connection's records ask for, apart from the codec and speaker that do it. */
final class AudioStream {
    interface Player {
        void configure(byte[] opusHead) throws IOException;
        void frame(byte[] data, int off, int len, long pts);
    }

    static final String NO_SOUND = "This session has no sound";

    private AudioStream() {}

    /**
     * Hands the records to the player until the connection ends. `noSound` gets the sentence for
     * the user, once, when the computer says there is no sound (END) or sends a codec this app
     * does not play. A connection that only closes or breaks says nothing.
     */
    static void play(DataInputStream in, Player player, Consumer<String> noSound) throws IOException {
        boolean configured = false;
        for (Proto.Record r; (r = Proto.readRecord(in, Proto.STREAM_LIMIT)) != null; ) {
            switch (r.type) {
                case Proto.START:
                    if ((r.body[0] & 0xff) != Proto.CODEC_OPUS) {
                        noSound.accept(NO_SOUND + ": it comes in a codec this app does not play");
                        return;
                    }
                    break;
                case Proto.CONFIG:
                    player.configure(r.body);
                    configured = true;
                    break;
                case Proto.FRAME:
                    if (!configured) break;
                    player.frame(r.body, 9, r.body.length - 9, ByteBuffer.wrap(r.body).getLong());
                    break;
                case Proto.END:
                    noSound.accept(ended(r.body));
                    return;
                default:
                    break;  // a record from a newer agent: skipped
            }
        }
    }

    // u8 reason, UTF-8 detail. Unavailable or failed, the session goes on without its sound. The
    // detail is put on one line: Android may show only the first two of a message.
    private static String ended(byte[] body) {
        String detail = body.length > 1 ? Proto.utf8(body, 1).replaceAll("\\s+", " ").trim() : "";
        return detail.isEmpty() ? NO_SOUND + "." : NO_SOUND + ": " + detail;
    }
}
