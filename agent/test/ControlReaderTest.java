package com.remora.agent;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.HashMap;
import java.util.Map;

// The host JVM has no android.util.Log. Unknown records are skipped by the real reader.
final class Ln {
    static void w(String message) {}
}

public final class ControlReaderTest {
    private static byte[] pointer(int action, int tool, int id, float x) {
        return ByteBuffer.allocate(26).put((byte) action).put((byte) tool).putInt(id)
                .putFloat(x).putFloat(.6f).putFloat(.8f).putInt(0).putInt(0).array();
    }

    private static byte[] moves(byte[]... bodies) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        Records.Writer writer = new Records.Writer(out, Records.CONTROL_LIMIT);
        for (byte[] body : bodies) writer.write(ControlMessage.TYPE_POINTER, body);
        return out.toByteArray();
    }

    private static void burst() throws IOException {
        byte[] bytes = moves(pointer(2, 0, 8, .1f), pointer(2, 0, -1, .9f),
                pointer(2, 0, 8, .2f), pointer(2, 0, -1, .7f), pointer(1, 0, 8, .2f),
                pointer(2, 0, -1, .5f));
        ControlReader reader = new ControlReader(new ByteArrayInputStream(bytes));
        Map<Long, ControlMessage> positions = new HashMap<>();
        ControlMessage first = reader.next();
        positions.put(first.pointerId, first);
        reader.drainFingerMoves(move -> {
            assert move.type == ControlMessage.TYPE_POINTER && move.action == 2 && move.tool == 0;
            assert move.y == .6f && move.pressure == .8f;
            positions.put(move.pointerId, move);
            return true;
        });
        assert positions.size() == 2;
        assert positions.get(8L).x == .2f;
        assert positions.get(0xffffffffL).x == .7f;
        assert reader.next().action == 1;
        assert reader.next().x == .5f;
    }

    private static void boundaries() throws IOException {
        byte[] move = pointer(2, 0, 8, .4f);
        for (byte[] barrier : new byte[][] {
                pointer(0, 0, 2, 0), pointer(1, 0, 8, 0), pointer(3, 0, 8, 0),
                pointer(5, 0, 2, 0), pointer(6, 0, 8, 0), pointer(2, 1, 0, .5f),
                pointer(2, 0, 8, Float.NaN), java.util.Arrays.copyOf(move, 27)}) {
            ControlReader reader = new ControlReader(new ByteArrayInputStream(moves(move, barrier, move)));
            reader.next();
            reader.drainFingerMoves(m -> { throw new AssertionError("crossed control boundary"); });
            ControlMessage next = reader.next();
            assert next.action == barrier[0] && next.tool == barrier[1];
            assert reader.next().x == .4f;
        }
        ControlReader reader = new ControlReader(new ByteArrayInputStream(
                moves(move, pointer(2, 0, 77, .9f), move)));
        reader.next();
        reader.drainFingerMoves(m -> m.pointerId == 8);
        assert reader.next().pointerId == 77;
        assert reader.next().pointerId == 8;

        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write(moves(move));
        new Records.Writer(out, Records.CONTROL_LIMIT).write(ControlMessage.TYPE_KEY, new byte[13]);
        out.write(moves(move));
        reader = new ControlReader(new ByteArrayInputStream(out.toByteArray()));
        reader.next();
        reader.drainFingerMoves(m -> { throw new AssertionError("crossed key"); });
        assert reader.next().type == ControlMessage.TYPE_KEY;
        assert reader.next().pointerId == 8;
    }

    private static void fragmented() throws IOException {
        byte[] stream = moves(pointer(2, 0, 8, .2f), pointer(2, 0, 2, .8f));
        for (int split = stream.length / 2; split < stream.length; ++split) {
            final int limit = split;
            class Fragments extends ByteArrayInputStream {
                boolean waiting = true;
                Fragments() { super(stream); }
                @Override public int read(byte[] data, int off, int len) {
                    if (waiting && pos == limit) throw new AssertionError("waited for more input");
                    return super.read(data, off, waiting ? Math.min(len, limit - pos) : len);
                }
            }
            Fragments source = new Fragments();
            ControlReader reader = new ControlReader(source);
            assert reader.next().pointerId == 8;
            reader.drainFingerMoves(m -> { throw new AssertionError("partial record"); });
            source.waiting = false;
            assert reader.next().pointerId == 2;
        }
    }

    public static void main(String[] args) throws IOException {
        burst();
        boundaries();
        fragmented();
    }
}
