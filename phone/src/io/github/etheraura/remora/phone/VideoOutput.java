package io.github.etheraura.remora.phone;

import java.io.Closeable;
import java.io.IOException;

/** Drain one decoder even while the reader is waiting for the next network packet. */
final class VideoOutput implements AutoCloseable {
    interface Decoder {
        int dequeue(long timeoutUs);
        void release(int index, boolean render);
    }

    // Wait only for the first picture. After a stall, displaying an entire backlog adds
    // another refresh of delay per picture. Keep decoding all the H.264/HEVC references,
    // but give the surface the newest picture already available. Bound each pass so a
    // continuous producer can neither starve presentation nor prevent close().
    static void present(Decoder decoder) {
        int out = decoder.dequeue(20_000);
        if (out < 0) return;
        for (int i = 0; i < 4; ++i) {
            int newer = decoder.dequeue(0);
            if (newer < 0) break;
            decoder.release(out, false);
            out = newer;
        }
        decoder.release(out, true);
    }

    private final Thread worker;
    private volatile boolean closing;
    private volatile RuntimeException failure;

    // Each poll has a finite timeout, so close can join an idle decoder.
    VideoOutput(Runnable poll, Closeable input) {
        worker = new Thread(() -> {
            try {
                while (!closing) poll.run();
            } catch (RuntimeException e) {
                if (closing) return;
                failure = e;
                try {
                    input.close();  // wake a blocked reader so it can report the decoder error
                } catch (IOException ignored) {
                }
            }
        }, "video-output");
        worker.start();
    }

    RuntimeException failure() {
        return failure;
    }

    /** No further access to the decoder or its surface after this returns, even on a reflow. */
    @Override
    public void close() {
        closing = true;
        boolean interrupted = false;
        while (worker.isAlive()) {
            try {
                worker.join();
            } catch (InterruptedException e) {
                interrupted = true;
            }
        }
        if (interrupted) Thread.currentThread().interrupt();
    }
}
