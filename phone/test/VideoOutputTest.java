package io.github.etheraura.remora.phone;

import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/** A frame finishing after the last input packet must still reach the screen. */
public final class VideoOutputTest {
    private static void checkOutput(String expected, int... ready) {
        StringBuilder actions = new StringBuilder();
        VideoOutput.present(new VideoOutput.Decoder() {
            int next;

            public int dequeue(long timeoutUs) {
                if (timeoutUs != (next == 0 ? 20_000 : 0)) throw new AssertionError("extra wait");
                if (next >= ready.length) throw new AssertionError("unbounded drain");
                return ready[next++];
            }

            public void release(int index, boolean render) {
                actions.append(render ? "show" : "drop").append(index);
            }
        });
        if (!expected.contentEquals(actions)) throw new AssertionError(actions);
    }

    private static void await(CountDownLatch latch, String what) {
        try {
            if (!latch.await(5, TimeUnit.SECONDS)) throw new AssertionError(what);
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
    }

    public static void main(String[] args) {
        checkOutput("", -1);
        checkOutput("", -2);
        checkOutput("show0", 0, -1);
        checkOutput("show4", 4, -2);
        checkOutput("drop4drop6show8", 4, 6, 8, -1);
        checkOutput("drop1drop2drop3drop4show5", 1, 2, 3, 4, 5);
        CountDownLatch waiting = new CountDownLatch(1);
        ArrayBlockingQueue<Integer> frames = new ArrayBlockingQueue<>(1);
        CountDownLatch shown = new CountDownLatch(1);
        AtomicReference<Thread> decoder = new AtomicReference<>();
        CountDownLatch disconnected = new CountDownLatch(1);
        try (VideoOutput output = new VideoOutput(() -> {
            decoder.set(Thread.currentThread());
            waiting.countDown();
            try {
                if (frames.poll(20, TimeUnit.MILLISECONDS) != null) shown.countDown();
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
        }, disconnected::countDown)) {
            await(waiting, "decoder never waited for output");
            frames.add(1);
            await(shown, "last frame stuck on an idle connection");
            if (output.failure() != null) throw output.failure();
        }
        if (decoder.get().isAlive()) throw new AssertionError("old decoder survived a resize");
        if (disconnected.getCount() == 0) throw new AssertionError("resize closed the connection");

        RuntimeException failure = new IllegalStateException("decoder failed");
        try (VideoOutput output = new VideoOutput(() -> { throw failure; }, disconnected::countDown)) {
            await(disconnected, "decoder failure left the socket reader blocked");
            if (output.failure() != failure) throw new AssertionError("lost decoder failure");
        }
        System.out.println("PASS: video output on an idle connection, resize and failure");
    }
}
