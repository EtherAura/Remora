package io.github.etheraura.remora.phone;

import java.nio.ByteBuffer;

/** A contact ID survives lifting the first finger, even though the remaining index changes. */
public final class PointerTest {
    private static void check(int action, int tool, int id, int expected) {
        ByteBuffer data = ByteBuffer.wrap(Proto.pointer(action, tool, id, .25f, .75f, .5f, 0, 0));
        if (data.getInt() != 27 || data.get() != Proto.POINTER || data.get() != expected
                || data.get() != tool || data.getInt() != id || data.getFloat() != .25f
                || data.getFloat() != .75f || data.getFloat() != .5f) {
            throw new AssertionError("bad pointer record for action " + action + " id " + id);
        }
    }

    public static void main(String[] args) {
        for (int lifted : new int[]{8, 2}) {
            int other = lifted == 8 ? 2 : 8;
            check(0, Proto.TOOL_FINGER, 8, 0);
            check(5, Proto.TOOL_FINGER, 2, 0);
            check(6, Proto.TOOL_FINGER, lifted, 1);
            check(2, Proto.TOOL_FINGER, other, 2);
            check(1, Proto.TOOL_FINGER, other, 1);
        }
        check(3, Proto.TOOL_FINGER, 8, 3);
        check(7, Proto.TOOL_MOUSE, 0, 7);
        System.out.println("PointerTest passed");
    }
}
