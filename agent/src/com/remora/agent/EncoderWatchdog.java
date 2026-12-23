package com.remora.agent;

/** One per stream. All times come from the same monotonic clock. */
final class EncoderWatchdog {
    static final int TIMEOUT_MS = 5000;
    private static final int NUDGE_MS = TIMEOUT_MS / 2;

    enum Action { WAIT, NUDGE, TIMEOUT }

    enum RetryAction { START_OVER, SAME_SIZE, SMALLER_SIZE, FALLBACK, FAIL }

    /** Stream history survives codec restarts. Only another video frame replenishes the budget. */
    static final class Retry {
        private static final int MAX_CONSECUTIVE_ERRORS = 3;
        private boolean frameSent;
        private boolean startedOver;
        private int consecutiveErrors;

        void onFrameSent() {
            frameSent = true;
            consecutiveErrors = 0;
        }

        RetryAction afterError(boolean pinnedSilent, boolean timedOut, boolean fellBack,
                              boolean smallerSizeAvailable) {
            if (frameSent) {
                return ++consecutiveErrors < MAX_CONSECUTIVE_ERRORS
                        ? RetryAction.SAME_SIZE : RetryAction.FAIL;
            }
            if (pinnedSilent && timedOut) return fellBack ? RetryAction.FAIL : RetryAction.FALLBACK;
            // On a busy host a codec call can outlive its deadline and work a moment later.
            // The stream gets one more first start before it settles for a smaller size.
            if (!startedOver) {
                startedOver = true;
                return RetryAction.START_OVER;
            }
            if (smallerSizeAvailable) return RetryAction.SMALLER_SIZE;
            return pinnedSilent && !fellBack ? RetryAction.FALLBACK : RetryAction.FAIL;
        }
    }

    private final boolean pinned;
    private volatile long firstInputAt = -1;
    private boolean output;
    private boolean recovering;
    private long startedAt;
    private boolean nudged;

    EncoderWatchdog(boolean pinned) {
        this.pinned = pinned;
    }

    boolean pinnedSilent() {
        return pinned && !output;
    }

    boolean needsInputProbe() {
        return pinnedSilent() && !recovering && firstInputAt < 0;
    }

    void start(long now) {
        startedAt = now;
        nudged = false;
    }

    // The input thread is joined before the next start. Only a successful queue counts.
    void onInput(long now) {
        if (firstInputAt < 0) firstInputAt = now;
    }

    void onRetry() {
        recovering = true;
    }

    boolean recovering() {
        return recovering;
    }

    boolean pending() {
        return recovering || pinnedSilent();
    }

    /** True only for the first output, even across resizes and recovery. */
    boolean onOutput() {
        boolean first = !output;
        output = true;
        recovering = false;
        return first;
    }

    Action poll(long now) {
        if (!pending()) return Action.WAIT;
        // A pinned codec can consume the only frame. Its replacement gets a fresh deadline
        // from restart even if the display stays static after the composition request.
        long since = recovering ? startedAt : firstInputAt;
        if (since >= 0 && now - Math.max(startedAt, since) >= TIMEOUT_MS) return Action.TIMEOUT;
        if (!nudged && now - startedAt >= NUDGE_MS) {
            nudged = true;
            return Action.NUDGE;
        }
        return Action.WAIT;
    }
}
