package com.remora.agent;

import android.graphics.ImageFormat;
import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.media.ImageWriter;
import android.os.Handler;
import android.os.HandlerThread;
import android.view.Surface;

/**
 * For a watched encoder, transfer the display's opaque buffers to the codec's surface.
 * A successful queue is the input signal. Attaching the display or requesting composition
 * only changes display state and can precede the first buffer by many seconds.
 */
final class EncoderInput implements AutoCloseable {
    private static final int MAX_IN_FLIGHT = 3;

    private final ImageReader reader;
    private final ImageWriter writer;
    private final HandlerThread thread = new HandlerThread("encoder-input");
    private Runnable onFirstFrame;
    private volatile RuntimeException failure;
    private volatile boolean stopping;
    private int inFlight;

    EncoderInput(Surface target, int width, int height) {
        reader = ImageReader.newInstance(width, height, ImageFormat.PRIVATE, 2,
                HardwareBuffer.USAGE_VIDEO_ENCODE | HardwareBuffer.USAGE_GPU_COLOR_OUTPUT);
        try {
            writer = ImageWriter.newInstance(target, MAX_IN_FLIGHT, ImageFormat.PRIVATE);
        } catch (RuntimeException e) {
            reader.close();
            throw e;
        }
    }

    Surface surface() {
        return reader.getSurface();
    }

    void start(Runnable onFirstFrame, Runnable onFailure) {
        this.onFirstFrame = onFirstFrame;
        thread.start();
        Handler handler = new Handler(thread.getLooper());
        writer.setOnImageReleasedListener(w -> {
            --inFlight;
            forward(onFailure);
        }, handler);
        reader.setOnImageAvailableListener(r -> forward(onFailure), handler);
        // The display can have queued a frame before the listener was installed.
        handler.post(() -> forward(onFailure));
    }

    private void forward(Runnable onFailure) {
        if (stopping || failure != null || inFlight >= MAX_IN_FLIGHT) return;
        try (Image image = reader.acquireLatestImage()) {
            if (image == null) return;
            writer.queueInputImage(image);
            ++inFlight;
            if (onFirstFrame != null) {
                onFirstFrame.run();
                onFirstFrame = null;
            }
        } catch (RuntimeException e) {
            if (!stopping) {
                failure = e;
                onFailure.run();
            }
        }
    }

    void checkFailure() {
        if (failure != null) throw failure;
    }

    void stop() {
        stopping = true;
        thread.quit();
    }

    // Close after the codec stops, so abandoning its queue can unblock an in-flight transfer.
    @Override
    public void close() {
        boolean interrupted = false;
        while (thread.isAlive()) {
            try {
                thread.join();
            } catch (InterruptedException e) {
                interrupted = true;
            }
        }
        try {
            writer.close();
        } finally {
            reader.close();
            if (interrupted) Thread.currentThread().interrupt();
        }
    }
}
