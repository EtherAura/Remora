package com.remora.agent;

import android.graphics.PixelFormat;
import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemProperties;
import android.view.Surface;

import java.io.IOException;
import java.nio.ByteBuffer;

/** Full-size phone displays on the software-rendered guest. Only the latest input waits. */
final class CpuAvc implements AutoCloseable {
    static final int CAPABILITY = 1;
    static final String NAME = "remora.x264";

    static boolean available() {
        if (!"guest".equals(SystemProperties.get("ro.boot.remora_gpu_mode"))) return false;
        try {
            System.loadLibrary("remoracpu");
            return true;
        } catch (UnsatisfiedLinkError e) {
            Ln.w("using platform software AVC: " + e.getMessage());
            return false;
        }
    }

    // A display that shows nothing new for this long has stopped, not skipped a frame.
    private static final long STOPPED_MS = 100;
    // The pause between the passes that sharpen a stopped picture. A new frame ends it.
    private static final long SHARPEN_MS = 30;

    private final HandlerThread callbacks = new HandlerThread("cpu-avc-input");
    private final CpuFrameInput input = new CpuFrameInput();
    private final ImageReader reader;
    private final long handle;
    private boolean sharpening;
    private long lastPtsUs = Long.MIN_VALUE;

    CpuAvc(int width, int height, int bitrate) {
        // Slice threads encode the same frame together. Leave room for SwiftShader and
        // SurfaceFlinger, which compete with the encoder for the guest's virtual CPUs.
        int threads = Math.max(1, Math.min(3, Runtime.getRuntime().availableProcessors() / 2));
        handle = openSlots(width, height, bitrate, threads);
        if (handle == 0) throw new IllegalStateException("could not open software AVC");
        try {
            reader = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 2,
                    HardwareBuffer.USAGE_CPU_READ_OFTEN | HardwareBuffer.USAGE_GPU_COLOR_OUTPUT);
        } catch (RuntimeException e) {
            release(handle);
            throw e;
        }
    }

    Surface surface() {
        callbacks.start();
        reader.setOnImageAvailableListener(r -> {
            try {
                long pts = copyLatest();
                if (pts != CpuFrameInput.NO_FRAME) input.publish(pts);
            } catch (RuntimeException e) {
                callbacks.quit();
                input.fail(e);  // let the video thread report the failure and fall back
            }
        }, new Handler(callbacks.getLooper()));
        return reader.getSurface();
    }

    void writeConfig(VideoStreamer streamer) throws IOException {
        ByteBuffer config = headers(handle);
        if (config == null) throw new IllegalStateException("missing AVC configuration");
        streamer.writeConfig(config);
    }

    private long copyLatest() {
        // Return the display buffer before publishing. The encoder can be compressing
        // the previous picture while libyuv converts this one on the callback thread.
        try (Image image = reader.acquireLatestImage()) {
            if (image == null || image.getWidth() != reader.getWidth()
                    || image.getHeight() != reader.getHeight()) return CpuFrameInput.NO_FRAME;
            Image.Plane plane = image.getPlanes()[0];
            if (plane.getPixelStride() != 4) throw new IllegalStateException("expected RGBA");
            if (!convertSlot(handle, plane.getBuffer(), plane.getRowStride(), input.writable()))
                throw new IllegalStateException("could not convert display pixels");
            return image.getTimestamp();
        }
    }

    /**
     * Sends the next display frame. Fast motion is sent coarser than a still picture
     * needs to be, so a display that stops gets its last picture again, finer each time,
     * until it is sharp or the bitrate is spent.
     */
    boolean writeNext(VideoStreamer streamer) throws IOException {
        long pts;
        try {
            pts = input.next(sharpening ? SHARPEN_MS : STOPPED_MS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("interrupted waiting for a display frame", e);
        }
        boolean again = pts == CpuFrameInput.NO_FRAME;
        sharpening = again && lastPtsUs != Long.MIN_VALUE && canSharpen(handle);
        if (again && !sharpening) return false;
        ByteBuffer data = encodePicture(handle, input.readable(), again);
        if (data == null) throw new IllegalStateException("software AVC returned no frame");
        // A repeated picture has no display time of its own, and a recording needs
        // every frame later than the one before.
        long ptsUs = again ? System.nanoTime() / 1000 : pts / 1000;
        lastPtsUs = Math.max(ptsUs, lastPtsUs + 1);
        streamer.writeFrame(data, lastPtsUs, keyFrame(handle));
        return true;
    }

    @Override
    public void close() {
        callbacks.quit();
        // An in-flight callback may still own an Image and be writing native memory.
        boolean interrupted = false;
        while (callbacks.isAlive()) {
            try {
                callbacks.join();
            } catch (InterruptedException e) {
                interrupted = true;
            }
        }
        if (interrupted) Thread.currentThread().interrupt();
        try {
            reader.close();
        } finally {
            release(handle);
        }
    }

    private static native long openSlots(int width, int height, int bitrate, int threads);
    private static native boolean convertSlot(long handle, ByteBuffer rgba, int stride, int slot);
    private static native ByteBuffer headers(long handle);
    private static native ByteBuffer encodePicture(long handle, int slot, boolean again);
    private static native boolean canSharpen(long handle);
    private static native boolean keyFrame(long handle);
    private static native void release(long handle);
}
