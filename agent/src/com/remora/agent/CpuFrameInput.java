package com.remora.agent;

/**
 * Single producer, single consumer. Of the three native pictures, one is being written,
 * one may be waiting to be encoded, and one belongs to the encoder. Only swap indices
 * under the lock. Neither conversion nor compression should wait for the other.
 */
final class CpuFrameInput {
    static final long NO_FRAME = Long.MIN_VALUE;
    private int writing = 0, pending = 1, reading = 2;
    private long timestamp = NO_FRAME;
    private RuntimeException failure;

    // Producer only. An empty ImageReader callback leaves the pending picture alone.
    int writable() {
        return writing;
    }

    synchronized void publish(long pts) {
        int spare = pending;
        pending = writing;
        writing = spare;
        timestamp = pts;
        notify();
    }

    synchronized void fail(RuntimeException error) {
        failure = error;
        notify();
    }

    // Consumer only. Recycle the previous encoder picture only after encode returns.
    // Until the next picture is taken, the previous one stays readable.
    synchronized long next(long waitMs) throws InterruptedException {
        if (timestamp == NO_FRAME && failure == null) wait(waitMs);
        if (failure != null) throw failure;
        long pts = timestamp;
        if (pts != NO_FRAME) {
            int spare = reading;
            reading = pending;
            pending = spare;
            timestamp = NO_FRAME;
        }
        return pts;
    }

    int readable() {
        return reading;
    }
}
