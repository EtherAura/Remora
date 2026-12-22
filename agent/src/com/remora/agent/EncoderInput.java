package com.remora.agent;

import android.graphics.ImageFormat;
import android.graphics.PixelFormat;
import android.hardware.HardwareBuffer;
import android.hardware.camera2.utils.SurfaceUtils;
import android.media.Image;
import android.media.ImageReader;
import android.media.ImageWriter;
import android.os.Handler;
import android.os.HandlerThread;
import android.view.Surface;

/**
 * Transfer the display's buffers to the codec's surface. In LATEST mode the codec
 * holds one input. Its release callback picks up the newest available image, including
 * the final image of a gesture even if the display has stopped changing.
 * A successful queue is the input signal. Attaching the display or requesting composition
 * only changes display state and can precede the first buffer by many seconds.
 */
final class EncoderInput implements AutoCloseable {
    private final int maxInFlight;
    private final ImageReader reader;
    private final ImageWriter writer;
    private final HandlerThread thread = new HandlerThread("encoder-input");
    private Runnable onFirstFrame;
    private volatile RuntimeException failure;
    private volatile boolean stopping;
    private int inFlight;

    EncoderInput(Surface target, int width, int height, EncoderInputMode mode) {
        maxInFlight = mode.maxInFlight;
        // The reader replaces the codec as the display's consumer. Preserve the CPU read bits
        // requested by codecs that map the buffer to inspect its layout (including Intel VA-API).
        // Such images need an explicit format, and the writer must agree about opacity.
        long readUsage = SurfaceUtils.getSurfaceUsage(target) & HardwareBuffer.USAGE_CPU_READ_OFTEN;
        int format = readUsage == 0 ? ImageFormat.PRIVATE : PixelFormat.RGBA_8888;
        reader = ImageReader.newInstance(width, height, format, 2,
                HardwareBuffer.USAGE_VIDEO_ENCODE | HardwareBuffer.USAGE_GPU_COLOR_OUTPUT | readUsage);
        try {
            writer = ImageWriter.newInstance(target, maxInFlight, format);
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
        if (stopping || failure != null || inFlight >= maxInFlight) return;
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
