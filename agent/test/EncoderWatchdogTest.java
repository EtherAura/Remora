package com.remora.agent;

import static com.remora.agent.EncoderWatchdog.Action.NUDGE;
import static com.remora.agent.EncoderWatchdog.Action.TIMEOUT;
import static com.remora.agent.EncoderWatchdog.Action.WAIT;
import static com.remora.agent.EncoderWatchdog.RetryAction.FAIL;
import static com.remora.agent.EncoderWatchdog.RetryAction.FALLBACK;
import static com.remora.agent.EncoderWatchdog.RetryAction.SAME_SIZE;
import static com.remora.agent.EncoderWatchdog.RetryAction.SMALLER_SIZE;
import static com.remora.agent.EncoderWatchdog.RetryAction.START_OVER;

public final class EncoderWatchdogTest {
    private static void expect(EncoderWatchdog.Action expected, EncoderWatchdog.Action actual) {
        if (expected != actual) throw new AssertionError("expected " + expected + ", got " + actual);
    }

    private static void expect(EncoderWatchdog.RetryAction expected, EncoderWatchdog.RetryAction actual) {
        if (expected != actual) throw new AssertionError("expected " + expected + ", got " + actual);
    }

    private static void coldStartAndSilentFallback() {
        EncoderWatchdog cold = new EncoderWatchdog(true);
        cold.start(0);
        if (!cold.needsInputProbe() || !cold.pending()) throw new AssertionError("cold start");
        expect(WAIT, cold.poll(2499));
        expect(NUDGE, cold.poll(2500));
        expect(WAIT, cold.poll(5000));
        expect(WAIT, cold.poll(9000));
        cold.onInput(9000);
        expect(WAIT, cold.poll(9000));
        expect(WAIT, cold.poll(13999));
        expect(TIMEOUT, cold.poll(14000));
        EncoderWatchdog.Retry startup = new EncoderWatchdog.Retry();
        expect(FALLBACK, startup.afterError(cold.pinnedSilent(), true, false, true));

        // The only composed buffer went to the pinned codec. Reattaching and requesting
        // composition need not deliver another buffer to the default encoder.
        if (cold.needsInputProbe()) throw new AssertionError("fallback waiting for second input");
        cold.start(15000);
        if (!cold.pending()) throw new AssertionError("fallback must poll for output");
        expect(WAIT, cold.poll(17499));
        expect(NUDGE, cold.poll(17500));
        expect(WAIT, cold.poll(19999));
        expect(TIMEOUT, cold.poll(20000));
        expect(FAIL, startup.afterError(cold.pinnedSilent(), true, true, true));
    }

    private static void startupErrors() {
        // A first start that fails gets one more at the same size, then the smaller sizes.
        EncoderWatchdog.Retry startup = new EncoderWatchdog.Retry();
        expect(START_OVER, startup.afterError(true, false, false, true));
        expect(SMALLER_SIZE, startup.afterError(true, false, false, true));
        expect(FALLBACK, startup.afterError(true, false, false, false));
        expect(FAIL, startup.afterError(false, true, false, false));
        expect(START_OVER, new EncoderWatchdog.Retry().afterError(false, false, false, false));

        // A stream that has shown a picture retries from its own budget, never from the start.
        EncoderWatchdog.Retry shown = new EncoderWatchdog.Retry();
        shown.onFrameSent();
        expect(SAME_SIZE, shown.afterError(true, false, false, true));

        // A configuration failure before any input can still leave a genuinely cold display.
        EncoderWatchdog replacement = new EncoderWatchdog(true);
        replacement.start(14000);
        expect(NUDGE, replacement.poll(20000));
        expect(WAIT, replacement.poll(20001));
        replacement.onInput(20001);
        expect(TIMEOUT, replacement.poll(25001));
    }

    private static void delayedAndWarmOutput() {
        EncoderWatchdog delayedOutput = new EncoderWatchdog(true);
        delayedOutput.start(0);
        expect(NUDGE, delayedOutput.poll(8000));
        delayedOutput.onInput(8500);
        expect(WAIT, delayedOutput.poll(9000));
        delayedOutput.onOutput();
        expect(WAIT, delayedOutput.poll(20000));

        EncoderWatchdog warm = new EncoderWatchdog(true);
        warm.start(10);
        warm.onInput(10);
        expect(WAIT, warm.poll(100));
        warm.onOutput();
        if (warm.pending()) throw new AssertionError("steady state should block for output");
        expect(WAIT, warm.poll(20000));
        warm.start(21000);
        if (warm.pending() || warm.needsInputProbe() || warm.pinnedSilent()) {
            throw new AssertionError("resize lost output history");
        }
        expect(WAIT, warm.poll(27000));

        EncoderWatchdog stall = new EncoderWatchdog(true);
        stall.start(0);
        stall.onInput(0);
        expect(NUDGE, stall.poll(2500));
        stall.onInput(4999);
        expect(TIMEOUT, stall.poll(5000));
        stall.start(5500);
        expect(NUDGE, stall.poll(8000));
        stall.onOutput();
        expect(WAIT, stall.poll(10500));
    }

    private static void recovery() {
        for (boolean pinned : new boolean[]{false, true}) {
            EncoderWatchdog recovery = new EncoderWatchdog(pinned);
            recovery.onRetry();
            recovery.start(1000);
            expect(NUDGE, recovery.poll(3500));
            expect(WAIT, recovery.poll(5999));
            expect(TIMEOUT, recovery.poll(6000));
            recovery.start(7000);
            recovery.onInput(11999);
            expect(TIMEOUT, recovery.poll(12000));
            EncoderWatchdog resumed = new EncoderWatchdog(pinned);
            resumed.onRetry();
            resumed.start(1000);
            resumed.onInput(1500);
            expect(WAIT, resumed.poll(2000));
            resumed.onOutput();
            expect(WAIT, resumed.poll(12000));
        }
    }

    private static void retriesAfterFallback() {
        EncoderWatchdog.Retry stream = new EncoderWatchdog.Retry();
        EncoderWatchdog encoder = new EncoderWatchdog(true);
        encoder.start(0);
        encoder.onInput(100);
        expect(TIMEOUT, encoder.poll(5100));
        expect(FALLBACK, stream.afterError(encoder.pinnedSilent(), true, false, true));
        encoder.start(6000);
        if (!encoder.onOutput()) throw new AssertionError("first output from fallback");
        stream.onFrameSent();
        expect(SAME_SIZE, stream.afterError(encoder.pinnedSilent(), false, true, true));

        // A config packet restores blocking dequeue, but only sent video restores both retries.
        encoder.onRetry();
        encoder.start(7000);
        if (encoder.onOutput() || encoder.pending()) throw new AssertionError("config after retry");
        expect(SAME_SIZE, stream.afterError(encoder.pinnedSilent(), false, true, true));
        encoder.onRetry();
        encoder.start(8000);
        expect(NUDGE, encoder.poll(10500));
        expect(TIMEOUT, encoder.poll(13000));
        expect(FAIL, stream.afterError(encoder.pinnedSilent(), true, true, true));
    }

    private static void sameSizeRetries() {
        EncoderWatchdog.Retry stream = new EncoderWatchdog.Retry();
        EncoderWatchdog resumed = new EncoderWatchdog(true);
        resumed.start(0);
        resumed.onOutput();
        stream.onFrameSent();
        expect(SAME_SIZE, stream.afterError(resumed.pinnedSilent(), false, false, true));
        resumed.onRetry();
        resumed.start(1000);
        resumed.onOutput();
        expect(WAIT, resumed.poll(6000));
        stream.onFrameSent();
        expect(SAME_SIZE, stream.afterError(resumed.pinnedSilent(), false, false, true));
        EncoderWatchdog.RetryAction[] subsequent = {SAME_SIZE, FAIL};
        long now = 20000;
        for (EncoderWatchdog.RetryAction expected : subsequent) {
            resumed.onRetry();
            resumed.start(now);
            if (resumed.pinnedSilent()) throw new AssertionError("retry lost output history");
            expect(NUDGE, resumed.poll(now + 4999));
            EncoderWatchdog.Action action = resumed.poll(now + 5000);
            expect(TIMEOUT, action);
            // Even if this codec start looks silent, the stream has already sent video.
            expect(expected, stream.afterError(true, action == TIMEOUT, false, true));
            now += 6000;
        }
    }

    private static void inputModes() {
        String avc = "c2.android.avc.encoder", hardware = "c2.remora.vaapi.avc.encoder";
        EncoderWatchdog w = new EncoderWatchdog(true);
        assert EncoderInputMode.select(w, avc, true, 0) == EncoderInputMode.LATEST;
        assert EncoderInputMode.LATEST.maxInFlight == 1;
        assert EncoderInputMode.select(w, avc, false, 0) == EncoderInputMode.PROBE;
        assert EncoderInputMode.select(w, avc, true, 30) == EncoderInputMode.PROBE;
        assert EncoderInputMode.select(w, hardware, true, 0) == EncoderInputMode.PROBE;
        w.start(0);
        w.onInput(500);
        w.onOutput();
        // Reflow after a successful start, then a failure requiring a direct retry.
        assert EncoderInputMode.select(w, avc, true, 0) == EncoderInputMode.LATEST;
        assert EncoderInputMode.select(w, hardware, true, 0) == EncoderInputMode.DIRECT;
        w.onRetry();
        assert EncoderInputMode.select(w, avc, true, 0) == EncoderInputMode.DIRECT;
        assert w.pending();

        // Only a hardware encoder's probe ends at its first picture. The start after it is
        // direct and owes its picture within the recovery deadline.
        assert EncoderInputMode.PROBE.endsAtFirstPicture(false);
        assert !EncoderInputMode.PROBE.endsAtFirstPicture(true);
        assert !EncoderInputMode.LATEST.endsAtFirstPicture(false);
        assert !EncoderInputMode.DIRECT.endsAtFirstPicture(false);
        EncoderWatchdog probed = new EncoderWatchdog(true);
        assert EncoderInputMode.select(probed, hardware, true, 0) == EncoderInputMode.PROBE;
        probed.start(0);
        probed.onInput(100);
        probed.onOutput();
        probed.onRetry();
        probed.start(200);
        assert EncoderInputMode.select(probed, hardware, true, 0) == EncoderInputMode.DIRECT;
        expect(NUDGE, probed.poll(200 + 2500));
        expect(TIMEOUT, probed.poll(200 + 5000));
        probed.onOutput();
        assert !probed.pending();
        assert EncoderInputMode.select(probed, hardware, true, 0) == EncoderInputMode.DIRECT;
    }

    private static void cpuFrames() throws InterruptedException {
        CpuFrameInput input = new CpuFrameInput();
        assert input.next(100) == CpuFrameInput.NO_FRAME;
        int first = input.writable();
        input.publish(1);
        assert input.next(100) == 1;
        assert input.readable() == first;

        // The consumer can be busy in x264 for many refreshes. Its picture stays
        // untouched and only the last complete conversion survives the stall.
        int latest = -1;
        for (int i = 2; i <= 100; ++i) {
            latest = input.writable();
            assert latest != first;
            input.publish(i);
        }
        int inProgress = input.writable();
        assert input.next(100) == 100;
        assert input.readable() == latest;
        assert inProgress == input.writable() && inProgress != latest;
        // An ImageReader notification with no image publishes nothing.
        assert input.next(100) == CpuFrameInput.NO_FRAME;
        input.publish(101);
        assert input.next(100) == 101;
        assert input.readable() == inProgress;
        // A stopped display is encoded again from the picture the consumer still holds.
        input.publish(102);
        assert input.next(1) == 102;
        int held = input.readable();
        assert input.next(1) == CpuFrameInput.NO_FRAME;
        assert input.readable() == held && input.writable() != held;

        // Race producer and consumer without a lock around the simulated pixel access.
        long[] pixels = new long[3];
        Thread producer = new Thread(() -> {
            for (int i = 1; i <= 20000; ++i) {
                pixels[input.writable()] = i;
                input.publish(i);
            }
        });
        producer.start();
        long last = 0;
        while (last != 20000) {
            long pts = input.next(100);
            if (pts == CpuFrameInput.NO_FRAME) {
                if (producer.isAlive()) continue;
                pts = input.next(100);
                if (pts == CpuFrameInput.NO_FRAME) throw new AssertionError("lost the last picture");
            }
            assert pts > last;
            assert pixels[input.readable()] == pts;
            last = pts;
        }
        producer.join();

        RuntimeException failure = new IllegalStateException("conversion failed");
        input.fail(failure);
        try {
            input.next(100);
            throw new AssertionError("lost producer failure");
        } catch (RuntimeException e) {
            assert e == failure;
        }
    }

    public static void main(String[] args) throws InterruptedException {
        cpuFrames();
        inputModes();
        coldStartAndSilentFallback();
        startupErrors();
        delayedAndWarmOutput();
        recovery();
        sameSizeRetries();
        retriesAfterFallback();
        EncoderWatchdog automatic = new EncoderWatchdog(false);
        automatic.start(0);
        if (automatic.pending()) throw new AssertionError("automatic startup should block");
        expect(WAIT, automatic.poll(20000));
        System.out.println("Encoder watchdog assertions passed");
    }
}
