// Only convertSlot runs off the video thread. CpuFrameInput gives it exclusive
// use of one picture and the callback thread is joined before release.
#include <jni.h>
#include <libyuv/convert.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <x264.h>

#include "avc_rate.h"

// A client that fell behind resumes at the next key frame.
enum { PICTURES = 3, KEY_INTERVAL = 600 };

typedef struct {
    x264_t *encoder;
    x264_picture_t input[PICTURES];
    AvcRate rate;
    int64_t sequence;
    int width, height;
    jboolean key;
} Stream;

#define JNI(name) Java_com_remora_agent_CpuAvc_##name

static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * INT64_C(1000000) + t.tv_nsec / 1000;
}

JNIEXPORT jlong JNICALL JNI(openSlots)(JNIEnv *env, jclass cls, jint width, jint height,
                                       jint bitrate, jint threads) {
    (void)env;
    (void)cls;
    if (width < 16 || height < 16 || width > 4096 || height > 4096 ||
        (width | height) & 1 || bitrate < 1000 || threads < 1 || threads > 8)
        return 0;
    x264_param_t p;
    if (x264_param_default_preset(&p, "ultrafast", "zerolatency") < 0) return 0;
    p.i_width = width;
    p.i_height = height;
    p.i_threads = threads;
    p.i_fps_num = p.i_timebase_den = 60;
    p.i_fps_den = p.i_timebase_num = 1;
    p.i_keyint_max = KEY_INTERVAL;
    p.b_repeat_headers = 0; // CONFIG is a separate record
    p.b_annexb = 1;
    p.i_log_level = X264_LOG_ERROR;
    // avc_rate.h sets the quantizer of every frame. x264 holds a forced quantizer
    // between the constants it derives for I and B frames, so spread those two over
    // the whole range.
    p.rc.i_rc_method = X264_RC_CQP;
    p.rc.i_qp_constant = (AVC_RATE_QP_MIN + AVC_RATE_QP_MAX) / 2;
    p.rc.f_ip_factor = p.rc.f_pb_factor =
        exp2f((AVC_RATE_QP_MAX - AVC_RATE_QP_MIN) / 12.0f);
    if (x264_param_apply_profile(&p, "baseline") < 0) return 0;
    Stream *s = calloc(1, sizeof(*s));
    if (!s) return 0;
    s->width = width;
    s->height = height;
    avc_rate_init(&s->rate, bitrate);
    s->encoder = x264_encoder_open(&p);
    if (s->encoder) {
        // A range that x264 narrowed would ignore the bitrate without saying so.
        x264_encoder_parameters(s->encoder, &p);
        if (p.rc.i_qp_min > AVC_RATE_QP_MIN || p.rc.i_qp_max < AVC_RATE_QP_MAX) {
            x264_encoder_close(s->encoder);
            s->encoder = NULL;
        }
    }
    if (!s->encoder) {
        free(s);
        return 0;
    }
    for (int i = 0; i < PICTURES; ++i) {
        if (x264_picture_alloc(&s->input[i], X264_CSP_I420, width, height) < 0) {
            while (i > 0) x264_picture_clean(&s->input[--i]);
            x264_encoder_close(s->encoder);
            free(s);
            return 0;
        }
    }
    return (jlong)(intptr_t)s;
}

// No pointer into the display buffer survives conversion.
JNIEXPORT jboolean JNICALL JNI(convertSlot)(JNIEnv *env, jclass cls, jlong handle,
                                            jobject rgba, jint stride, jint slot) {
    (void)cls;
    Stream *s = (Stream *)(intptr_t)handle;
    uint8_t *src = (*env)->GetDirectBufferAddress(env, rgba);
    if (slot < 0 || slot >= PICTURES || !src || stride < s->width * 4 ||
        (*env)->GetDirectBufferCapacity(env, rgba) <
            (jlong)stride * (s->height - 1) + s->width * 4)
        return JNI_FALSE;
    x264_image_t *im = &s->input[slot].img;
    // Android RGBA_8888 is little-endian ABGR in libyuv's naming.
    return ABGRToI420(src, stride, im->plane[0], im->i_stride[0],
                      im->plane[1], im->i_stride[1], im->plane[2], im->i_stride[2],
                      s->width, s->height) == 0;
}

// x264's contiguous NAL storage lasts until the next call. VideoStreamer copies it
// synchronously. A native method whose arguments change gets a new name, so that a
// library from another build fails to link instead of misreading them.
static jobject payload(JNIEnv *env, x264_nal_t *nals, int count, int size) {
    if (size <= 0 || count <= 0) return NULL;
    return (*env)->NewDirectByteBuffer(env, nals[0].p_payload, size);
}

JNIEXPORT jobject JNICALL JNI(headers)(JNIEnv *env, jclass cls, jlong handle) {
    (void)cls;
    Stream *s = (Stream *)(intptr_t)handle;
    x264_nal_t *nals;
    int count;
    int size = x264_encoder_headers(s->encoder, &nals, &count);
    return payload(env, nals, count, size);
}

// `again` encodes the picture of the previous call once more, at a finer quantizer.
JNIEXPORT jobject JNICALL JNI(encodePicture)(JNIEnv *env, jclass cls, jlong handle,
                                             jint slot, jboolean again) {
    (void)cls;
    Stream *s = (Stream *)(intptr_t)handle;
    if (slot < 0 || slot >= PICTURES) return NULL;
    x264_nal_t *nals;
    int count;
    x264_picture_t output;
    x264_picture_t *input = &s->input[slot];
    int key = s->sequence % KEY_INTERVAL == 0;
    input->i_pts = ++s->sequence;
    input->i_type = key ? X264_TYPE_IDR : X264_TYPE_AUTO;
    input->i_qpplus1 = avc_rate_next(&s->rate, now_us(), key, again) + 1;
    int size = x264_encoder_encode(s->encoder, &nals, &count, input, &output);
    if (size <= 0) return NULL;
    avc_rate_sent(&s->rate, size * 8);
    s->key = output.b_keyframe;
    return payload(env, nals, count, size);
}

JNIEXPORT jboolean JNICALL JNI(canSharpen)(JNIEnv *env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    return avc_rate_can_sharpen(&((Stream *)(intptr_t)handle)->rate, now_us());
}

JNIEXPORT jboolean JNICALL JNI(keyFrame)(JNIEnv *env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    return ((Stream *)(intptr_t)handle)->key;
}

JNIEXPORT void JNICALL JNI(release)(JNIEnv *env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    Stream *s = (Stream *)(intptr_t)handle;
    x264_encoder_close(s->encoder);
    for (int i = 0; i < PICTURES; ++i) x264_picture_clean(&s->input[i]);
    free(s);
}
