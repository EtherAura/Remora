// Frame-level rate control for the software AVC encoder (bd remora-k3va).
//
// x264's own bitrate modes first analyse a half-size copy of every frame. At phone sizes
// that pass took a third of the encode and ran outside the slice threads. The encoder
// therefore runs at a constant quantizer, and this picks the quantizer for each frame
// from the sizes of the frames already sent.
//
// No part of this file touches the encoder or the clock, so the offline suite drives it
// with sizes and times of its own.
#ifndef REMORA_AVC_RATE_H
#define REMORA_AVC_RATE_H

#include <math.h>
#include <stdint.h>

enum {
    AVC_RATE_QP_MIN = 18,   // finer than this costs bits nobody can see on a phone
    AVC_RATE_QP_MAX = 51,
    // The finest quantizer for a frame whose cost the frames before it cannot tell: the
    // first one, a key frame, and the first after a pause. A whole screen of dense text
    // is about 450 kB here and 900 kB at the floor.
    AVC_RATE_QP_UNKNOWN = 24,
    AVC_RATE_RECENT = 3,
};

// Unused allowance kept for a later large frame, in seconds of bitrate. A key frame
// is sized to cost no more.
#define AVC_RATE_CREDIT 0.2
// Seconds over which bits sent beyond the allowance are paid back. Debt past this is
// forgotten: the bits are gone, and a longer penalty only keeps the picture coarse.
#define AVC_RATE_PAYBACK 0.5
// Without a frame for this long, the next one may show anything.
#define AVC_RATE_PAUSE 0.25
// Quantizer steps that halve a frame: six when it is predicted from the last one. A
// frame coded whole shrinks more slowly. Dense text needed sixteen steps and game
// scenes eight, measured with this encoder's settings at 1080x2404.
#define AVC_RATE_STEPS 6.0
#define AVC_RATE_KEY_STEPS 10.0
// Predicted frames cost a fraction of the key frame they follow. Until one has been
// measured, assume this much of it: a low guess costs one large frame, a high one
// keeps the picture coarse.
#define AVC_RATE_FIRST_MOTION 0.125

enum { AVC_RATE_PREDICTED, AVC_RATE_KEY, AVC_RATE_SHARPEN };

typedef struct {
    double bitrate;    // bits per second
    double debt;       // bits sent beyond the allowance; negative is unused allowance
    double interval;   // smoothed seconds between frames
    // The last predicted frames, each as bits * 2^(qp / AVC_RATE_STEPS). The hardest
    // of them sizes the next: content that alternates between cheap and costly frames
    // then keeps its quantizer, and a single costly frame is forgotten in three.
    double recent[AVC_RATE_RECENT];
    double key;        // the last key frame: bits * 2^(qp / AVC_RATE_KEY_STEPS)
    int64_t last_us;
    int qp;            // quantizer of the frame being, or last, encoded
    int kind;
    int next;          // the entry of `recent` to replace
    int started;
} AvcRate;

static inline void avc_rate_init(AvcRate *r, int bitrate) {
    *r = (AvcRate){.bitrate = bitrate, .interval = 1 / 60.0, .qp = AVC_RATE_QP_UNKNOWN};
    r->debt = -AVC_RATE_CREDIT * bitrate;
}

static inline double avc_rate_elapsed(const AvcRate *r, int64_t now_us) {
    return r->started && now_us > r->last_us ? (now_us - r->last_us) / 1e6 : 0;
}

static inline double avc_rate_debt_at(const AvcRate *r, int64_t now_us) {
    return fmax(r->debt - r->bitrate * avc_rate_elapsed(r, now_us),
                -AVC_RATE_CREDIT * r->bitrate);
}

static inline double avc_rate_motion(const AvcRate *r) {
    double hardest = 0;
    for (int i = 0; i < AVC_RATE_RECENT; ++i) hardest = fmax(hardest, r->recent[i]);
    return hardest;
}

// The picture on screen is coarser than it could be and there is allowance to send it
// again. Nothing else improves a screen that stops changing after fast motion.
static inline int avc_rate_can_sharpen(const AvcRate *r, int64_t now_us) {
    return r->started && r->qp > AVC_RATE_QP_MIN && avc_rate_debt_at(r, now_us) <= 0;
}

// The quantizer for a frame encoded at `now_us`. `key` says the encoder will make it a
// key frame. `again` says it is the previous picture, sent again to sharpen it.
static inline int avc_rate_next(AvcRate *r, int64_t now_us, int key, int again) {
    double elapsed = r->started ? avc_rate_elapsed(r, now_us) : r->interval;
    if (r->started) r->debt = avc_rate_debt_at(r, now_us);
    r->last_us = now_us;
    key = key || !r->started;
    again = again && !key;
    if (!again) {
        // One long pause says nothing about how often the next frames will come.
        double step = fmin(fmax(elapsed, 1 / 240.0), 0.1);
        r->interval += (step - r->interval) * 0.25;
    }
    double budget = r->bitrate * r->interval;
    double target = budget - r->debt * r->interval / AVC_RATE_PAYBACK;
    target = fmin(fmax(target, budget / 4), budget * 4);

    double motion = avc_rate_motion(r);
    int qp = motion > 0 ? (int)lround(AVC_RATE_STEPS * log2(motion / target))
                        : AVC_RATE_QP_MIN;
    if (again) {
        qp = r->qp - 6;
    } else {
        // The size model holds over a few steps, so go finer gradually. A frame that
        // came out too large makes the next one coarser at once.
        if (r->started && qp < r->qp - 6) qp = r->qp - 6;
        if ((key || elapsed >= AVC_RATE_PAUSE) && qp < AVC_RATE_QP_UNKNOWN)
            qp = AVC_RATE_QP_UNKNOWN;
        if (key && r->key > 0) {
            double most = fmax(budget, AVC_RATE_CREDIT * r->bitrate - fmax(r->debt, 0));
            int fits = (int)ceil(AVC_RATE_KEY_STEPS * log2(r->key / most));
            if (fits > qp) qp = fits;
        }
    }
    if (qp < AVC_RATE_QP_MIN) qp = AVC_RATE_QP_MIN;
    if (qp > AVC_RATE_QP_MAX) qp = AVC_RATE_QP_MAX;
    r->kind = again ? AVC_RATE_SHARPEN : key ? AVC_RATE_KEY : AVC_RATE_PREDICTED;
    r->qp = qp;
    r->started = 1;
    return qp;
}

// The frame that avc_rate_next() sized came out at `bits`.
static inline void avc_rate_sent(AvcRate *r, int bits) {
    r->debt = fmin(r->debt + bits, AVC_RATE_PAYBACK * r->bitrate);
    if (r->kind == AVC_RATE_KEY) {
        r->key = bits * exp2(r->qp / AVC_RATE_KEY_STEPS);
        if (avc_rate_motion(r) == 0)
            r->recent[0] = AVC_RATE_FIRST_MOTION * bits * exp2(r->qp / AVC_RATE_STEPS);
    } else if (r->kind == AVC_RATE_PREDICTED) {
        r->recent[r->next] = bits * exp2(r->qp / AVC_RATE_STEPS);
        r->next = (r->next + 1) % AVC_RATE_RECENT;
    }
}

#endif
