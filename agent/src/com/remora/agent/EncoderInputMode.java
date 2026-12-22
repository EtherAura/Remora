package com.remora.agent;

/** How the display feeds the encoder on this codec start. */
enum EncoderInputMode {
    DIRECT(0), PROBE(3), LATEST(1);

    final int maxInFlight;

    EncoderInputMode(int maxInFlight) {
        this.maxInFlight = maxInFlight;
    }

    static EncoderInputMode select(EncoderWatchdog watchdog, String codec, boolean lowLatency,
                                   float maxFps) {
        // A rate limiter can discard the last change on a static screen. Keep repeats in
        // that case, and let recovery bypass the transfer that may itself have failed.
        if (lowLatency && maxFps == 0 && !watchdog.recovering()
                && "c2.android.avc.encoder".equals(codec)) return LATEST;
        return watchdog.needsInputProbe() ? PROBE : DIRECT;
    }
}
