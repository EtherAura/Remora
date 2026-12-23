package com.remora.agent;

import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.os.Build;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Range;
import android.view.Surface;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Map;

/**
 * The video half of any session that encodes on the device: it drives a {@link Capture} into a
 * MediaCodec encoder and writes protocol v3's stream records to the video connection
 * (docs/MIRROR_PROTOCOL.md §2). Which display that is belongs to the capture — a mirror of an
 * existing one (kind=mirror, bd remora-28ix.3.2) or one this session created (kind=new-display,
 * bd remora-28ix.3.3) — and the encode loop cannot tell the difference.
 *
 * The encode essentials: encoder selection by name or type, codec-capability size constraints,
 * downsize-on-error before the first frame, the bounded first-output wait after an error
 * recovery, and a pinned encoder that produces nothing replaced once by the platform default
 * (bd remora-hsdz). Whatever stops the stream other than the client leaving or the session
 * closing is reported to the client as END with the reason, never as a bare close.
 */
public final class ScreenEncoder {
    private static final int DEFAULT_I_FRAME_INTERVAL = 10;      // seconds
    private static final int REPEAT_FRAME_DELAY_US = 100_000;    // repeat a static frame after 100ms
    private static final String KEY_MAX_FPS_TO_ENCODER = "max-fps-to-encoder";

    // Descending, and only applied before the first frame.
    private static final int[] MAX_SIZE_FALLBACK = {2560, 1920, 1600, 1280, 1024, 800};

    private final Session session;
    private final int sessionId;
    private final Capture capture;
    private final String codecName;      // "h264" | "h265" | "av1"
    private final String mimeType;
    private final int codecId;           // the u8 in START
    private final String encoderName;    // pinned component, or null for auto
    private final boolean cpuAvc;
    private final int videoBitRate;
    private final float maxFps;
    private final int requestedMaxSize;
    private final VideoStreamer streamer;

    private int maxSize;
    private final EncoderWatchdog watchdog;
    private final EncoderWatchdog.Retry retry = new EncoderWatchdog.Retry();
    private String activeEncoder;        // the component the current codec is
    private boolean fellBack;            // the pinned encoder was replaced by the default
    private volatile boolean clientResized;
    private volatile boolean stopped;
    private volatile MediaCodec runningCodec;  // signalled with an EOS to interrupt encode()

    public ScreenEncoder(Session session, VideoStreamer streamer) throws ConfigurationException {
        final Map<String, String> opts = session.opts;
        this.session = session;
        this.sessionId = session.id;
        this.capture = session.capture();
        this.streamer = streamer;
        this.codecName = opts.containsKey("video_codec") ? opts.get("video_codec") : "h264";
        switch (codecName) {
            case "h264":
                mimeType = MediaFormat.MIMETYPE_VIDEO_AVC;
                codecId = VideoStreamer.CODEC_H264;
                break;
            case "h265":
                mimeType = MediaFormat.MIMETYPE_VIDEO_HEVC;
                codecId = VideoStreamer.CODEC_H265;
                break;
            case "av1":
                mimeType = MediaFormat.MIMETYPE_VIDEO_AV1;
                codecId = VideoStreamer.CODEC_AV1;
                break;
            default:
                throw new ConfigurationException("unknown video codec: " + codecName);
        }
        final String enc = opts.get("video_encoder");
        cpuAvc = CpuAvc.NAME.equals(enc) && codecId == VideoStreamer.CODEC_H264
                && capture instanceof NewDisplayCapture && floatOpt(opts, "max_fps", 0) == 0;
        this.encoderName = cpuAvc ? "c2.android.avc.encoder" : enc != null && !enc.isEmpty() ? enc : null;
        this.watchdog = new EncoderWatchdog(encoderName != null);
        this.videoBitRate = intOpt(opts, "video_bit_rate", 8_000_000);
        this.requestedMaxSize = intOpt(opts, "max_size", 0);
        this.maxSize = requestedMaxSize;
        this.maxFps = floatOpt(opts, "max_fps", 0);
    }

    private static int intOpt(Map<String, String> opts, String key, int fallback) {
        try {
            String v = opts.get(key);
            return v != null && !v.isEmpty() ? Integer.parseInt(v) : fallback;
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    private static float floatOpt(Map<String, String> opts, String key, float fallback) {
        try {
            String v = opts.get(key);
            return v != null && !v.isEmpty() ? Float.parseFloat(v) : fallback;
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    /** Thrown for a setup problem the client must be told about rather than retried. */
    public static final class ConfigurationException extends Exception {
        public ConfigurationException(String message) {
            super(message);
        }
    }

    /** The codec produced nothing before its startup or recovery deadline. */
    private static final class NoOutputException extends IOException {
        NoOutputException(String message) {
            super(message);
        }
    }

    public void stop() {
        stopped = true;
        signalEndOfInput(runningCodec);
    }

    /**
     * Blocks until the stream ends (client disconnect, stop(), or a definitive encode failure).
     * Never throws: a runtime exception escaping here would reach the connection thread, and an
     * uncaught one there kills the agent and every other session with it (bd remora-hsdz).
     */
    public void run() {
        // Some devices deadlock if the encoding thread has no Looper.
        if (Looper.myLooper() == null) Looper.prepare();
        try {
            streamCapture();
        } catch (ConfigurationException e) {
            Ln.w("session " + sessionId + " video: " + e.getMessage());
            end(e.getMessage());
        } catch (IOException | RuntimeException e) {
            if (stopped || VideoStreamer.isBrokenPipe(e)) {
                // The normal ends: the client closed the socket, or the session closed under a
                // running codec — stop() can cancel a pending dequeue, which surfaces as an
                // IllegalStateException ("Pending dequeue output buffer request cancelled").
                Ln.i("session " + sessionId + " video stream ended: " + e);
            } else {
                Ln.e("session " + sessionId + " video failed", e);
                final String what = e.getMessage() != null ? e.getMessage()
                                                           : e.getClass().getSimpleName();
                end(activeEncoder != null ? "video encoder " + activeEncoder + ": " + what : what);
            }
        } finally {
            Ln.i("session " + sessionId + " video stopped");
        }
    }

    /** END reason 1: tell the client why, rather than leave it to guess from a closed socket. */
    private void end(String detail) {
        try {
            streamer.writeEnd(VideoStreamer.END_FAILED, detail);
        } catch (IOException io) {
            // the client already left
        }
    }

    private void streamCpuAvc() throws IOException {
        while (!stopped) {
            boolean resized = clientResized;
            clientResized = false;
            int[] size = capture.prepare(2, maxSize > 0 ? Math.min(maxSize, 4096) : 4096);
            try (CpuAvc encoder = new CpuAvc(size[0], size[1], videoBitRate)) {
                capture.start(encoder.surface());
                session.notifyDisplayReady();
                streamer.writeFormat(size[0], size[1], resized);
                encoder.writeConfig(streamer);
                // A silent display needs a fresh deadline after each resize, even
                // when the previous session already delivered pictures.
                EncoderWatchdog startup = new EncoderWatchdog(true);
                startup.onRetry();
                startup.start(SystemClock.elapsedRealtime());
                while (!stopped && !clientResized) {
                    if (encoder.writeNext(streamer)) {
                        if (startup.onOutput())
                            Ln.i("session " + sessionId + " video encoder in use: " + CpuAvc.NAME);
                    } else {
                        EncoderWatchdog.Action action = startup.poll(SystemClock.elapsedRealtime());
                        if (action == EncoderWatchdog.Action.NUDGE) capture.requestRecompose(true);
                        if (action == EncoderWatchdog.Action.TIMEOUT)
                            throw new IllegalStateException("no frame on the software display");
                    }
                }
            } finally {
                if (stopped) capture.stop();
            }
        }
    }

    private void streamCapture() throws IOException, ConfigurationException {
        if (cpuAvc) {
            streamer.writeStart(codecId);
            if ((Main.CAPABILITIES & CpuAvc.CAPABILITY) != 0) {
                try {
                    streamCpuAvc();
                    return;
                } catch (RuntimeException | UnsatisfiedLinkError e) {
                    if (stopped) return;
                    Ln.w("session " + sessionId + " falling back to " + encoderName + ": " + e);
                }
            }
            // An explicitly selected encoder bypasses the link's normal software size cap.
            // Reapply it on this display if the native encoder could not run.
            maxSize = maxSize > 0 ? Math.min(maxSize, 2048) : 2048;
        }
        MediaCodec codec = createMediaCodec();
        if (!cpuAvc) streamer.writeStart(codecId);

        try {
            boolean alive;
            // FORMAT's resize bit tells the client "you asked for this size" apart from "the
            // device changed size under you" — it resizes its window only for the latter.
            boolean resizeOwed = false;
            do {
                // Read before the size: a resize that lands later sets the flag again.
                resizeOwed |= clientResized;
                clientResized = false;
                final MediaCodecInfo.VideoCapabilities caps =
                        codec.getCodecInfo().getCapabilitiesForType(mimeType).getVideoCapabilities();
                final int[] size = capture.prepare(alignment(caps), maxSize);
                clampToCodec(size, caps);
                // The CPU AVC encoder can fall behind a virtual display. Keep the next frame
                // replaceable until the codec is ready, including after a rotation or reattach.
                boolean lowLatency = capture instanceof NewDisplayCapture
                        && "true".equals(session.opts.get("low_latency"));
                EncoderInputMode mode = EncoderInputMode.select(watchdog, codec.getName(),
                                                               lowLatency, maxFps);
                MediaFormat format = createFormat(codec, mode);
                format.setInteger(MediaFormat.KEY_WIDTH, size[0]);
                format.setInteger(MediaFormat.KEY_HEIGHT, size[1]);

                Surface surface = null;
                EncoderInput input = null;
                boolean codecStarted = false;
                boolean captureStarted = false;
                boolean directNext = false;
                boolean retrying = false;
                boolean codecDead = false;
                String fallBackBecause = null;
                try {
                    codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
                    surface = codec.createInputSurface();
                    if (mode != EncoderInputMode.DIRECT) {
                        input = new EncoderInput(surface, size[0], size[1], mode);
                    }
                    capture.start(input != null ? input.surface() : surface);
                    captureStarted = true;
                    // A new display exists only now, and input has been waiting for it (Controller).
                    session.notifyDisplayReady();
                    codec.start();
                    codecStarted = true;
                    runningCodec = codec;

                    if (stopped) {
                        alive = false;
                    } else if (clientResized) {
                        // The resize found no running codec to interrupt, and this one has
                        // the size from before it. Start over at the new size.
                        alive = true;
                    } else {
                        watchdog.start(SystemClock.elapsedRealtime());
                        if (input != null) {
                            final MediaCodec currentCodec = codec;
                            input.start(() -> watchdog.onInput(SystemClock.elapsedRealtime()),
                                        () -> signalEndOfInput(currentCodec));
                        }
                        streamer.writeFormat(size[0], size[1], resizeOwed);
                        resizeOwed = false;
                        directNext = encode(codec, input, mode.endsAtFirstPicture(
                                codec.getCodecInfo().isSoftwareOnly()));
                        if (directNext) {
                            // The client is showing the probe's picture. Like a recovery, the
                            // direct start owes the next one within the deadline.
                            watchdog.onRetry();
                            Ln.i("session " + sessionId + " video input: direct after the first"
                                 + " picture");
                        }
                        alive = !stopped;
                    }
                } catch (IllegalStateException | IllegalArgumentException | IOException e) {
                    if (stopped) {
                        // stop() landed mid-call and cancelled it. The session is over; there is
                        // nothing to recover and nobody to tell.
                        alive = false;
                    } else {
                        // The client left; retrying would encode into a void.
                        if (VideoStreamer.isBrokenPipe(e)) throw e;
                        Ln.w("session " + sessionId + " capture/encoding error: " + e);
                        // A pinned encoder that has produced nothing at all cannot run here if
                        // it took input and stayed silent, and never could if it errored at
                        // every size the ladder tries. Either way the platform's default for the
                        // type gets one attempt before the stream is failed.
                        final boolean pinnedSilent = watchdog.pinnedSilent();
                        final boolean timedOut = e instanceof NoOutputException;
                        final int smallerSize = smallerMaxSize(size[0], size[1]);
                        switch (retry.afterError(pinnedSilent, timedOut, fellBack, smallerSize > 0)) {
                            case START_OVER:
                                // Nothing has been shown yet: this is the first start again, and
                                // it waits for the display's first frame as that one did.
                                SystemClock.sleep(50);
                                break;
                            case SAME_SIZE:
                                SystemClock.sleep(50);
                                watchdog.onRetry();
                                break;
                            case SMALLER_SIZE:
                                maxSize = smallerSize;
                                Ln.i("session " + sessionId + " retrying video at max_size=" + smallerSize);
                                watchdog.onRetry();
                                break;
                            case FALLBACK:
                                fallBackBecause = timedOut
                                        ? "produced no output within " + EncoderWatchdog.TIMEOUT_MS + " ms"
                                        : "failed at every size (" + e + ")";
                                break;
                            case FAIL:
                                if (!pinnedSilent || !timedOut || !fellBack) throw e;
                                throw new ConfigurationException(
                                        "video encoder " + encoderName + " produced no output, nor"
                                        + " did the default " + activeEncoder + " (" + e.getMessage()
                                        + ")");
                        }
                        retrying = true;
                        alive = true;
                    }
                } finally {
                    runningCodec = null;
                    if (input != null) input.stop();
                    try {
                        // On a resize, when a probe hands the display to the codec and on a
                        // retry, start() replaces the surface on this same display. Setting it
                        // to null in between powers the display off: Android can deliver that
                        // sleep request after the new surface is already showing the app, and
                        // a retry that takes seconds would look like the app having left.
                        if (captureStarted && (stopped || !(clientResized || directNext || retrying)
                                || !(capture instanceof NewDisplayCapture))) capture.stop();
                    } finally {
                        try {
                            if (codecStarted) {
                                try {
                                    codec.stop();
                                } catch (IllegalStateException e) {
                                    // already dead — reset() below is what matters
                                }
                            }
                            codec.reset();
                        } catch (IllegalStateException e) {
                            // A call that outlived its deadline leaves an error that reset()
                            // reports instead of clearing. Only a new instance can go on.
                            codecDead = true;
                        } finally {
                            try {
                                if (input != null) input.close();
                            } finally {
                                if (surface != null) surface.release();
                            }
                        }
                    }
                }
                if (stopped) break;
                if (fallBackBecause != null) {
                    final MediaCodec failed = codec;
                    codec = null;
                    failed.release();
                    codec = createFallbackCodec(fallBackBecause);
                } else if (codecDead && alive) {
                    Ln.w("session " + sessionId + " video encoder " + activeEncoder
                         + " could not be reset; using a new instance");
                    final MediaCodec dead = codec;
                    codec = null;
                    dead.release();
                    codec = MediaCodec.createByCodecName(activeEncoder);
                }
            } while (alive);
        } finally {
            if (codec != null) codec.release();
        }
    }

    private static int alignment(MediaCodecInfo.VideoCapabilities caps) {
        final int a = Math.max(caps.getWidthAlignment(), caps.getHeightAlignment());
        return a > 0 ? a : 2;
    }

    /**
     * The capture sized itself to its display and to max_size; this cuts the result to what the
     * CODEC can actually take. An encoder configured past its capabilities fails at start() with
     * nothing useful in the message, so this is what turns "3760x1992 into a 1920-wide encoder"
     * into a working stream rather than a mystery.
     */
    private void clampToCodec(int[] size, MediaCodecInfo.VideoCapabilities caps) {
        final Range<Integer> widths = caps.getSupportedWidths();
        final Range<Integer> heights = caps.getSupportedHeights();
        final int maxW, maxH;
        if (size[0] < size[1]) {
            maxH = heights.getUpper();
            maxW = caps.getSupportedWidthsFor(maxH).getUpper();
        } else {
            maxW = widths.getUpper();
            maxH = caps.getSupportedHeightsFor(maxW).getUpper();
        }
        final int[] clamped = Sizes.constrain(size[0], size[1], alignment(caps), 0, maxW, maxH,
                                              Math.max(widths.getLower(), heights.getLower()));
        size[0] = clamped[0];
        size[1] = clamped[1];
    }

    /**
     * The client resized its window, so the display was reflowed: interrupt the encode loop with
     * an EOS and let the do/while rebuild the codec around the new size.
     */
    public void onClientResize() {
        clientResized = true;
        signalEndOfInput(runningCodec);
    }

    private static void signalEndOfInput(MediaCodec codec) {
        if (codec != null) {
            try {
                codec.signalEndOfInputStream();
            } catch (Exception e) {
                // racing teardown — the loop is exiting anyway
            }
        }
    }

    /**
     * A static screen can leave the steady-state dequeue waiting indefinitely.
     * Recovery needs a deadline from restart because the client is already displaying the last
     * frame and otherwise cannot tell if recovery has stalled. Only the first cold start waits
     * for a real frame transfer. A fallback after that transfer is bounded from restart.
     *
     * With endAtFirstPicture the run ends once a picture is sent, and returns true so that
     * the next start takes the display directly.
     */
    private boolean encode(MediaCodec codec, EncoderInput input, boolean endAtFirstPicture)
            throws IOException {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        boolean ended = false;
        while (!stopped) {
            int id = codec.dequeueOutputBuffer(info, watchdog.pending() ? 100_000 : -1);
            try {
                if (stopped) return false;
                if (input != null) input.checkFailure();
                boolean eos = id >= 0 && (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                if (id < 0) {
                    switch (watchdog.poll(SystemClock.elapsedRealtime())) {
                        case TIMEOUT:
                            throw new NoOutputException("no output within "
                                    + EncoderWatchdog.TIMEOUT_MS + " ms"
                                    + (watchdog.recovering() ? " after recovery" : ""));
                        case NUDGE:
                            capture.requestRecompose(true);
                            break;
                        default:
                            break;
                    }
                } else if (!eos || info.size > 0) {
                    if (watchdog.onOutput()) {
                        Ln.i("session " + sessionId + " video encoder in use: " + activeEncoder);
                    }
                }
                if (id >= 0 && info.size > 0) {
                    ByteBuffer buffer = codec.getOutputBuffer(id);
                    streamer.writePacket(buffer, info);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                        retry.onFrameSent();
                        if (endAtFirstPicture && !ended) {
                            ended = true;
                            signalEndOfInput(codec);
                        }
                    }
                }
                if (eos) return ended;
            } finally {
                if (id >= 0) codec.releaseOutputBuffer(id, false);
            }
        }
        return false;
    }

    private static int smallerMaxSize(int width, int height) {
        final int current = Math.max(width, height);
        for (int candidate : MAX_SIZE_FALLBACK) {
            if (candidate < current) return candidate;
        }
        return 0;
    }

    private MediaCodec createMediaCodec() throws IOException, ConfigurationException {
        if (encoderName != null) {
            try {
                MediaCodec codec = MediaCodec.createByCodecName(encoderName);
                // A name pin that silently selects the wrong type would produce a stream the
                // client cannot decode, so check rather than trust.
                if (!codec.getCodecInfo().getSupportedTypes()[0].equalsIgnoreCase(mimeType)) {
                    codec.release();
                    throw new ConfigurationException("encoder " + encoderName + " is not a "
                                                     + codecName + " encoder");
                }
                Ln.i("session " + sessionId + " video encoder (pinned): " + encoderName);
                activeEncoder = encoderName;
                return codec;
            } catch (IllegalArgumentException e) {
                throw new ConfigurationException("unknown encoder: " + encoderName);
            }
        }
        MediaCodec codec = MediaCodec.createEncoderByType(mimeType);
        activeEncoder = codec.getName();
        Ln.i("session " + sessionId + " video encoder (auto): " + activeEncoder);
        return codec;
    }

    /**
     * The pinned encoder cannot run here: try the platform's default for the same type, once.
     * Restore the requested size, but keep the stream's input history and retry budget.
     */
    private MediaCodec createFallbackCodec(String why) throws IOException, ConfigurationException {
        MediaCodec codec = MediaCodec.createEncoderByType(mimeType);
        final String name = codec.getName();
        if (name.equals(encoderName)) {
            codec.release();
            throw new ConfigurationException("video encoder " + encoderName + " " + why
                                             + ", and it is the default " + codecName
                                             + " encoder too");
        }
        Ln.w("session " + sessionId + " video encoder " + encoderName + " " + why
             + " — retrying once with the default " + codecName + " encoder, " + name);
        fellBack = true;
        activeEncoder = name;
        maxSize = requestedMaxSize;
        return codec;
    }

    private MediaFormat createFormat(MediaCodec codec, EncoderInputMode mode) {
        MediaFormat format = new MediaFormat();
        format.setString(MediaFormat.KEY_MIME, mimeType);
        format.setInteger(MediaFormat.KEY_BIT_RATE, videoBitRate);
        // Required to configure, but the real rate is variable — this is not a cap.
        format.setInteger(MediaFormat.KEY_FRAME_RATE, 60);
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                          MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        format.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, DEFAULT_I_FRAME_INTERVAL);
        // GraphicBufferSource retains the last input until its replacement when repeating.
        // The single-input path needs that buffer released even if the display goes still.
        if (mode != EncoderInputMode.LATEST)
            format.setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, REPEAT_FRAME_DELAY_US);
        format.setInteger(MediaFormat.KEY_PRIORITY, 0);   // real-time
        format.setInteger(MediaFormat.KEY_LATENCY, 1);    // emit a frame as soon as one is queued
        if (capture instanceof MirrorCapture
                && ("c2.remora.vaapi.avc.encoder".equals(codec.getName())
                    || "c2.remora.vaapi.hevc.encoder".equals(codec.getName()))) {
            format.setInteger("remora-rgb-mirror", 1);
        }
        if (maxFps > 0) {
            final String vendorCap = "vendor.remora-max-fps.value";
            int rounded = Math.round(maxFps);
            boolean componentOwnsCap = maxFps == rounded && Build.VERSION.SDK_INT >= 31
                    && codec.getSupportedVendorParameters().contains(vendorCap);
            if (!componentOwnsCap) {
                format.setFloat(KEY_MAX_FPS_TO_ENCODER, maxFps);
            }
            format.setInteger(vendorCap, rounded);
            Ln.i("video rate limit " + maxFps + " fps on " + codec.getName()
                    + (componentOwnsCap ? " at component input" : " with framework input limit"));
        }
        return format;
    }
}
