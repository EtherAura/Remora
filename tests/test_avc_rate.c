// The software AVC encoder's rate control (vendor/source-build/features/remora_agent/
// avc_rate.h) against a model encoder: a frame of complexity c costs c / 2^(qp / 6) bits.
// The header is the one the image builds, compiled here as C like it is there.
#include <stdio.h>

#include "avc_rate.h"

static int failures;

#define CHECK(condition)                                                          \
    do {                                                                          \
        if (!(condition)) {                                                       \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);       \
            ++failures;                                                           \
        }                                                                         \
    } while (0)

enum { BITRATE = 8000000, FRAME_US = 1000000 / 60 };

typedef struct {
    AvcRate rate;
    int64_t now;
    double sent;   // bits since the last reset
    int largest;
    int qp;
} Run;

static Run start(void) {
    Run run = {.now = 1000000};
    avc_rate_init(&run.rate, BITRATE);
    return run;
}

static int encode(Run *run, double complexity, int key, int again) {
    run->qp = avc_rate_next(&run->rate, run->now, key, again);
    int bits = (int)(complexity / exp2(run->qp / 6.0));
    avc_rate_sent(&run->rate, bits);
    run->sent += bits;
    if (bits > run->largest) run->largest = bits;
    return bits;
}

static void frames(Run *run, int count, double complexity) {
    for (int i = 0; i < count; ++i) {
        run->now += FRAME_US;
        encode(run, complexity, 0, 0);
    }
}

static void reset(Run *run) {
    run->sent = 0;
    run->largest = 0;
}

// The complexity whose frames fit the bitrate at `qp` and 60 frames a second.
static double fits(int qp) { return BITRATE / 60.0 * exp2(qp / 6.0); }

static void holdsTheBitrate(void) {
    Run run = start();
    encode(&run, fits(30) * 8, 1, 0);
    CHECK(run.qp == AVC_RATE_QP_UNKNOWN);
    frames(&run, 120, fits(30));
    reset(&run);
    frames(&run, 120, fits(30));
    CHECK(fabs(run.sent / 2 - BITRATE) < BITRATE * 0.05);
    CHECK(run.qp >= 29 && run.qp <= 31);
    CHECK(run.largest < BITRATE / 60 * 1.3);
}

static void easyPicturesStopAtTheFloor(void) {
    Run run = start();
    encode(&run, fits(10), 1, 0);
    frames(&run, 120, fits(10));
    reset(&run);
    frames(&run, 60, fits(10));
    CHECK(run.qp == AVC_RATE_QP_MIN);
    CHECK(run.sent < BITRATE * 0.45);
}

static void hardPicturesStopAtTheCeiling(void) {
    Run run = start();
    encode(&run, fits(60), 1, 0);
    frames(&run, 120, fits(60));
    CHECK(run.qp == AVC_RATE_QP_MAX);
    // Debt is capped, so the picture recovers as soon as the content allows.
    frames(&run, 60, fits(30));
    CHECK(run.qp <= 33);
}

static void harderContentCoarsensTheNextFrame(void) {
    Run run = start();
    encode(&run, fits(26) * 8, 1, 0);
    frames(&run, 120, fits(26));
    int before = run.qp;
    reset(&run);
    frames(&run, 1, fits(26) * 8);   // one frame at eight times its allowance
    CHECK(run.qp == before);
    frames(&run, 1, fits(26) * 8);
    CHECK(run.qp >= before + 18);
    frames(&run, 58, fits(26) * 8);
    // The overshoot is one frame, and the second ends close to the bitrate.
    CHECK(run.largest < BITRATE / 60 * 9);
    CHECK(run.sent < BITRATE * 1.15);
}

static void oneCostlyFrameIsForgotten(void) {
    Run run = start();
    encode(&run, fits(24) * 8, 1, 0);
    frames(&run, 120, fits(24));
    int before = run.qp;
    frames(&run, 1, fits(24) * 16);
    frames(&run, 1, fits(24));
    CHECK(run.qp > before + 12);
    frames(&run, 12, fits(24));
    CHECK(run.qp <= before + 2);
}

static void alternatingFramesKeepTheirQuantizer(void) {
    // A 30 Hz game on a 60 Hz display: every other frame changes little.
    Run run = start();
    encode(&run, fits(30) * 8, 1, 0);
    for (int i = 0; i < 240; ++i) frames(&run, 1, i % 2 ? fits(30) : fits(30) / 4);
    reset(&run);
    int finest = AVC_RATE_QP_MAX, coarsest = 0;
    for (int i = 0; i < 120; ++i) {
        frames(&run, 1, i % 2 ? fits(30) : fits(30) / 4);
        if (run.qp < finest) finest = run.qp;
        if (run.qp > coarsest) coarsest = run.qp;
    }
    CHECK(coarsest - finest <= 1);
    CHECK(run.sent / 2 < BITRATE * 1.02);
    CHECK(run.largest < BITRATE / 60 * 1.6);
}

static void aPauseStartsFromTheUnknownQuantizer(void) {
    Run run = start();
    encode(&run, fits(10), 1, 0);
    frames(&run, 60, fits(10));
    CHECK(run.qp == AVC_RATE_QP_MIN);
    run.now += 100000;   // a hitch, not a pause
    encode(&run, fits(10), 0, 0);
    CHECK(run.qp == AVC_RATE_QP_MIN);
    run.now += (int64_t)(AVC_RATE_PAUSE * 1e6);
    encode(&run, fits(10), 0, 0);
    CHECK(run.qp == AVC_RATE_QP_UNKNOWN);
    // What was learned before the pause still counts when it asks for a coarser frame.
    frames(&run, 60, fits(40));
    CHECK(run.qp > 36);
    run.now += 1000000;
    encode(&run, fits(40), 0, 0);
    CHECK(run.qp > 30);
}

static void aStoppedPictureIsSharpened(void) {
    Run run = start();
    encode(&run, fits(40) * 8, 1, 0);
    frames(&run, 120, fits(40));
    int coarse = run.qp;
    CHECK(coarse >= 38);
    // Spend more than the allowance: nothing may be added until it is paid back.
    run.now += FRAME_US;
    encode(&run, fits(coarse) * 30, 0, 0);
    coarse = run.qp;
    CHECK(!avc_rate_can_sharpen(&run.rate, run.now));
    run.now += 100000;
    CHECK(!avc_rate_can_sharpen(&run.rate, run.now));
    run.now += 1000000;
    int passes = 0;
    while (avc_rate_can_sharpen(&run.rate, run.now)) {
        int before = run.qp;
        encode(&run, 0, 0, 1);
        CHECK(run.qp == (before - 6 > AVC_RATE_QP_MIN ? before - 6 : AVC_RATE_QP_MIN));
        run.now += 30000;
        if (++passes > 10) break;
    }
    CHECK(run.qp == AVC_RATE_QP_MIN);
    CHECK(passes == (coarse - AVC_RATE_QP_MIN + 5) / 6);
    // Sharpening passes say nothing about motion: it resumes where it stopped.
    run.now += FRAME_US;
    encode(&run, fits(40), 0, 0);
    frames(&run, 1, fits(40));
    CHECK(run.qp >= 38);
}

static void keyFramesFitTheCredit(void) {
    // A key frame halves every ten steps in this model, as measured for game scenes.
    Run run = start();
    double picture = 2.4e6 * exp2(AVC_RATE_QP_UNKNOWN / 10.0);   // 300 kB at the first
    run.qp = avc_rate_next(&run.rate, run.now, 1, 0);
    CHECK(run.qp == AVC_RATE_QP_UNKNOWN);
    avc_rate_sent(&run.rate, (int)(picture / exp2(run.qp / 10.0)));
    frames(&run, 599, fits(20));
    run.now += FRAME_US;
    run.qp = avc_rate_next(&run.rate, run.now, 1, 0);
    int bits = (int)(picture / exp2(run.qp / 10.0));
    avc_rate_sent(&run.rate, bits);
    CHECK(run.qp > AVC_RATE_QP_UNKNOWN);
    CHECK(bits <= AVC_RATE_CREDIT * BITRATE);
    CHECK(bits > AVC_RATE_CREDIT * BITRATE / 2);
    // The frames after it go finer six steps at a time, and pay the key frame back
    // within a second.
    int key = run.qp;
    frames(&run, 1, fits(20));
    CHECK(run.qp == key - 6);
    frames(&run, 2, fits(20));
    CHECK(run.qp <= 24);
    frames(&run, 60, fits(20));
    CHECK(run.qp <= 21);
}

static void aRepeatBeforeAnyFrameIsAKeyFrame(void) {
    Run run = start();
    CHECK(!avc_rate_can_sharpen(&run.rate, run.now));
    CHECK(avc_rate_next(&run.rate, run.now, 0, 1) == AVC_RATE_QP_UNKNOWN);
    CHECK(run.rate.kind == AVC_RATE_KEY);
}

int main(void) {
    holdsTheBitrate();
    easyPicturesStopAtTheFloor();
    hardPicturesStopAtTheCeiling();
    harderContentCoarsensTheNextFrame();
    oneCostlyFrameIsForgotten();
    alternatingFramesKeepTheirQuantizer();
    aPauseStartsFromTheUnknownQuantizer();
    aStoppedPictureIsSharpened();
    keyFramesFitTheCredit();
    aRepeatBeforeAnyFrameIsAKeyFrame();
    if (failures) return 1;
    puts("avc_rate: ok");
    return 0;
}
