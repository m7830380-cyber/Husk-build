/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * libmediandk.so (AMediaFormat, AMediaExtractor, AMediaCodec) backed by AVFoundation, VideoToolbox, and AudioToolbox.
 *
 * Designed for Unity / native Android media players on iOS:
 *   - AMediaFormat: full key/value store (int32, int64, float, double, size, string, buffer).
 *   - AMediaExtractor: reads local files, file:// URLs, http(s):// URLs, and fd+offset+length ranges (copying
 *     sub-file slices such as APK/OBB entries to a temporary file that is removed on delete). Extracts track
 *     formats (mime, width, height, durationUs, frame-rate, rotation-degrees, sample-rate, channel-count, csd-0/1)
 *     and hands out compressed access units (video NALUs converted to Annex-B so standard NDK callers work).
 *   - AMediaCodec: decodes H.264 / HEVC via VideoToolbox to NV12 (COLOR_FormatYUV420SemiPlanar = 21), and
 *     AAC / MP3 via AudioToolbox to interleaved 16-bit PCM.
 */
#define _DARWIN_C_SOURCE
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

void tl_log_line(const char *fmt, ...);
const char *tl_path_resolve(const char *path, char *buf, size_t n);
const char *tl_data_dir(void);

/* ------------------------------------------------------------ NDK constants */

enum {
    AMEDIA_OK = 0,
    AMEDIA_ERROR_UNKNOWN = -10000,
    AMEDIA_ERROR_MALFORMED = -10001,
    AMEDIA_ERROR_UNSUPPORTED = -10002,
    AMEDIA_ERROR_INVALID_OBJECT = -10003,
    AMEDIA_ERROR_INVALID_PARAMETER = -10004,
    AMEDIA_ERROR_INVALID_OPERATION = -10005,

    AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED = -3,
    AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED = -2,
    AMEDIACODEC_INFO_TRY_AGAIN_LATER = -1,

    AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM = 4,
    AMEDIAEXTRACTOR_SAMPLE_FLAG_SYNC = 1,
};

typedef struct {
    int32_t offset;
    int32_t size;
    int64_t presentationTimeUs;
    uint32_t flags;
} husk_media_bufinfo;

/* ------------------------------------------------------------ AMediaFormat */

enum { FMT_I32 = 1, FMT_I64, FMT_F32, FMT_F64, FMT_SIZE, FMT_STR, FMT_BUF };

typedef struct fmt_entry {
    char *key;
    int kind;
    union {
        int32_t i32;
        int64_t i64;
        float f32;
        double f64;
        size_t sz;
        char *str;
        struct { uint8_t *data; size_t size; } buf;
    } v;
    struct fmt_entry *next;
} fmt_entry;

typedef struct husk_media_format {
    fmt_entry *head;
} husk_media_format;

static void fmt_free_val(fmt_entry *e)
{
    if (e->kind == FMT_STR) free(e->v.str);
    else if (e->kind == FMT_BUF) free(e->v.buf.data);
    e->v.buf.data = NULL;
    e->v.buf.size = 0;
}

static fmt_entry *fmt_find(husk_media_format *f, const char *key, bool create)
{
    if (!f || !key) return NULL;
    for (fmt_entry *e = f->head; e; e = e->next) {
        if (strcmp(e->key, key) == 0) return e;
    }
    if (!create) return NULL;
    fmt_entry *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->key = strdup(key);
    e->next = f->head;
    f->head = e;
    return e;
}

void *tl_AMediaFormat_new(void) { return calloc(1, sizeof(husk_media_format)); }

void tl_AMediaFormat_clear(void *vf)
{
    husk_media_format *f = vf;
    if (!f) return;
    fmt_entry *e = f->head;
    while (e) {
        fmt_entry *n = e->next;
        fmt_free_val(e);
        free(e->key);
        free(e);
        e = n;
    }
    f->head = NULL;
}

int tl_AMediaFormat_delete(void *vf)
{
    if (!vf) return AMEDIA_OK;
    tl_AMediaFormat_clear(vf);
    free(vf);
    return AMEDIA_OK;
}

static void fmt_copy(husk_media_format *dst, husk_media_format *src)
{
    if (!dst || !src) return;
    tl_AMediaFormat_clear(dst);
    for (fmt_entry *s = src->head; s; s = s->next) {
        fmt_entry *d = fmt_find(dst, s->key, true);
        if (!d) continue;
        d->kind = s->kind;
        switch (s->kind) {
            case FMT_I32: d->v.i32 = s->v.i32; break;
            case FMT_I64: d->v.i64 = s->v.i64; break;
            case FMT_F32: d->v.f32 = s->v.f32; break;
            case FMT_F64: d->v.f64 = s->v.f64; break;
            case FMT_SIZE: d->v.sz = s->v.sz; break;
            case FMT_STR: d->v.str = s->v.str ? strdup(s->v.str) : NULL; break;
            case FMT_BUF:
                if (s->v.buf.data && s->v.buf.size) {
                    d->v.buf.data = malloc(s->v.buf.size);
                    if (d->v.buf.data) {
                        memcpy(d->v.buf.data, s->v.buf.data, s->v.buf.size);
                        d->v.buf.size = s->v.buf.size;
                    }
                }
                break;
        }
    }
}

void tl_AMediaFormat_setInt32(void *vf, const char *key, int32_t v)
{
    fmt_entry *e = fmt_find(vf, key, true);
    if (!e) return;
    fmt_free_val(e); e->kind = FMT_I32; e->v.i32 = v;
}
void tl_AMediaFormat_setInt64(void *vf, const char *key, int64_t v)
{
    fmt_entry *e = fmt_find(vf, key, true);
    if (!e) return;
    fmt_free_val(e); e->kind = FMT_I64; e->v.i64 = v;
}
void tl_AMediaFormat_setFloat(void *vf, const char *key, float v)
{
    fmt_entry *e = fmt_find(vf, key, true);
    if (!e) return;
    fmt_free_val(e); e->kind = FMT_F32; e->v.f32 = v;
}
void tl_AMediaFormat_setDouble(void *vf, const char *key, double v)
{
    fmt_entry *e = fmt_find(vf, key, true);
    if (!e) return;
    fmt_free_val(e); e->kind = FMT_F64; e->v.f64 = v;
}
void tl_AMediaFormat_setSize(void *vf, const char *key, size_t v)
{
    fmt_entry *e = fmt_find(vf, key, true);
    if (!e) return;
    fmt_free_val(e); e->kind = FMT_SIZE; e->v.sz = v;
}
void tl_AMediaFormat_setString(void *vf, const char *key, const char *v)
{
    fmt_entry *e = fmt_find(vf, key, true);
    if (!e) return;
    fmt_free_val(e); e->kind = FMT_STR; e->v.str = v ? strdup(v) : NULL;
}
void tl_AMediaFormat_setBuffer(void *vf, const char *key, const void *data, size_t size)
{
    fmt_entry *e = fmt_find(vf, key, true);
    if (!e) return;
    fmt_free_val(e); e->kind = FMT_BUF;
    if (data && size) {
        e->v.buf.data = malloc(size);
        if (e->v.buf.data) { memcpy(e->v.buf.data, data, size); e->v.buf.size = size; }
    }
}

bool tl_AMediaFormat_getInt32(void *vf, const char *key, int32_t *out)
{
    fmt_entry *e = fmt_find(vf, key, false);
    if (!e || !out) return false;
    if (e->kind == FMT_I32) { *out = e->v.i32; return true; }
    if (e->kind == FMT_I64) { *out = (int32_t)e->v.i64; return true; }
    return false;
}
bool tl_AMediaFormat_getInt64(void *vf, const char *key, int64_t *out)
{
    fmt_entry *e = fmt_find(vf, key, false);
    if (!e || !out) return false;
    if (e->kind == FMT_I64) { *out = e->v.i64; return true; }
    if (e->kind == FMT_I32) { *out = e->v.i32; return true; }
    return false;
}
bool tl_AMediaFormat_getFloat(void *vf, const char *key, float *out)
{
    fmt_entry *e = fmt_find(vf, key, false);
    if (!e || !out) return false;
    if (e->kind == FMT_F32) { *out = e->v.f32; return true; }
    if (e->kind == FMT_F64) { *out = (float)e->v.f64; return true; }
    return false;
}
bool tl_AMediaFormat_getDouble(void *vf, const char *key, double *out)
{
    fmt_entry *e = fmt_find(vf, key, false);
    if (!e || !out) return false;
    if (e->kind == FMT_F64) { *out = e->v.f64; return true; }
    if (e->kind == FMT_F32) { *out = e->v.f32; return true; }
    return false;
}
bool tl_AMediaFormat_getSize(void *vf, const char *key, size_t *out)
{
    fmt_entry *e = fmt_find(vf, key, false);
    if (!e || !out) return false;
    if (e->kind == FMT_SIZE) { *out = e->v.sz; return true; }
    return false;
}
bool tl_AMediaFormat_getString(void *vf, const char *key, const char **out)
{
    fmt_entry *e = fmt_find(vf, key, false);
    if (!e || !out || e->kind != FMT_STR || !e->v.str) return false;
    *out = e->v.str;
    return true;
}
bool tl_AMediaFormat_getBuffer(void *vf, const char *key, void **data, size_t *size)
{
    fmt_entry *e = fmt_find(vf, key, false);
    if (!e || !data || !size || e->kind != FMT_BUF || !e->v.buf.data) return false;
    *data = e->v.buf.data;
    *size = e->v.buf.size;
    return true;
}
const char *tl_AMediaFormat_toString(void *vf)
{
    husk_media_format *f = vf;
    static _Thread_local char buf[1024];
    size_t pos = 0;
    buf[0] = '{'; pos = 1;
    for (fmt_entry *e = f ? f->head : NULL; e && pos + 64 < sizeof(buf); e = e->next) {
        if (pos > 1) { buf[pos++] = ','; buf[pos++] = ' '; }
        if (e->kind == FMT_I32) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s=%d", e->key, e->v.i32);
        else if (e->kind == FMT_I64) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s=%lld", e->key, (long long)e->v.i64);
        else if (e->kind == FMT_F32) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s=%.3f", e->key, e->v.f32);
        else if (e->kind == FMT_STR) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s=%s", e->key, e->v.str ? e->v.str : "");
        else if (e->kind == FMT_BUF) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s=buf(%zu)", e->key, e->v.buf.size);
    }
    if (pos + 2 < sizeof(buf)) { buf[pos++] = '}'; buf[pos] = 0; }
    return buf;
}

int tl_AMediaFormat_copy(void *dst, void *src)
{
    if (!dst || !src) return AMEDIA_ERROR_INVALID_PARAMETER;
    fmt_copy(dst, src);
    return AMEDIA_OK;
}

void tl_AMediaFormat_setRect(void *vf, const char *key, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    if (!vf || !key) return;
    int32_t r[4] = { left, top, right, bottom };
    tl_AMediaFormat_setBuffer(vf, key, r, sizeof(r));
}

bool tl_AMediaFormat_getRect(void *vf, const char *key, int32_t *left, int32_t *top, int32_t *right, int32_t *bottom)
{
    void *data = NULL;
    size_t sz = 0;
    if (!tl_AMediaFormat_getBuffer(vf, key, &data, &sz) || sz < 4 * sizeof(int32_t)) return false;
    const int32_t *r = (const int32_t *)data;
    if (left) *left = r[0];
    if (top) *top = r[1];
    if (right) *right = r[2];
    if (bottom) *bottom = r[3];
    return true;
}

/* ------------------------------------------------------------ helpers */

static void append_annexb(NSMutableData *out, const uint8_t *nal, size_t len)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    [out appendBytes:sc length:4];
    [out appendBytes:nal length:len];
}

static void convert_avcc_to_annexb(const uint8_t *src, size_t len, int nalu_len_size, NSMutableData *out)
{
    if (nalu_len_size != 1 && nalu_len_size != 2 && nalu_len_size != 4) nalu_len_size = 4;
    size_t pos = 0;
    while (pos + (size_t)nalu_len_size <= len) {
        size_t nl = 0;
        for (int i = 0; i < nalu_len_size; i++) nl = (nl << 8) | src[pos + (size_t)i];
        pos += (size_t)nalu_len_size;
        if (nl == 0 || pos + nl > len) break;
        append_annexb(out, src + pos, nl);
        pos += nl;
    }
}

static void extract_h264_csd(CMFormatDescriptionRef desc, husk_media_format *fmt, int *nalu_len_out)
{
    size_t count = 0;
    int nal_len = 4;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, 0, NULL, NULL, &count, &nal_len) != noErr || count == 0)
        return;
    if (nalu_len_out) *nalu_len_out = nal_len;
    NSMutableData *sps = [NSMutableData data];
    NSMutableData *pps = [NSMutableData data];
    for (size_t i = 0; i < count; i++) {
        const uint8_t *ptr = NULL;
        size_t sz = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, i, &ptr, &sz, NULL, NULL) == noErr && ptr && sz) {
            uint8_t ntype = ptr[0] & 0x1F;
            if (ntype == 8) append_annexb(pps, ptr, sz);
            else append_annexb(sps, ptr, sz);
        }
    }
    if (sps.length) tl_AMediaFormat_setBuffer(fmt, "csd-0", sps.bytes, sps.length);
    if (pps.length) tl_AMediaFormat_setBuffer(fmt, "csd-1", pps.bytes, pps.length);
}

static void extract_hevc_csd(CMFormatDescriptionRef desc, husk_media_format *fmt, int *nalu_len_out)
{
    size_t count = 0;
    int nal_len = 4;
    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(desc, 0, NULL, NULL, &count, &nal_len) != noErr || count == 0)
        return;
    if (nalu_len_out) *nalu_len_out = nal_len;
    NSMutableData *csd = [NSMutableData data];
    for (size_t i = 0; i < count; i++) {
        const uint8_t *ptr = NULL;
        size_t sz = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(desc, i, &ptr, &sz, NULL, NULL) == noErr && ptr && sz) {
            append_annexb(csd, ptr, sz);
        }
    }
    if (csd.length) tl_AMediaFormat_setBuffer(fmt, "csd-0", csd.bytes, csd.length);
}

/* ------------------------------------------------------------ AMediaExtractor */

@interface HuskExtTrack : NSObject
@property (nonatomic, strong) AVAssetTrack *track;
@property (nonatomic, assign) husk_media_format *fmt;
@property (nonatomic, assign) bool is_video;
@property (nonatomic, assign) bool is_audio;
@property (nonatomic, assign) bool selected;
@property (nonatomic, assign) int nalu_len_size;
@property (nonatomic, strong) AVAssetReaderTrackOutput *output;
@property (nonatomic, assign) CMSampleBufferRef cur_sb;
@property (nonatomic, strong) NSData *cur_data;
@property (nonatomic, assign) int64_t cur_pts_us;
@property (nonatomic, assign) uint32_t cur_flags;
@property (nonatomic, assign) bool eof;
@end
@implementation HuskExtTrack
- (void)dealloc
{
    if (_cur_sb) { CFRelease(_cur_sb); _cur_sb = NULL; }
    if (_fmt) { tl_AMediaFormat_delete(_fmt); _fmt = NULL; }
}
@end

@interface HuskMediaExtractor : NSObject {
@public
    pthread_mutex_t lock;
}
@property (nonatomic, strong) AVURLAsset *asset;
@property (nonatomic, strong) AVAssetReader *reader;
@property (nonatomic, copy) NSString *temp_path;
@property (nonatomic, strong) NSMutableArray<HuskExtTrack *> *tracks;
@property (nonatomic, assign) int cur_track;
@property (nonatomic, assign) bool reader_started;
@property (nonatomic, assign) int64_t seek_us;
@property (nonatomic, assign) long samples_read;
@end
@implementation HuskMediaExtractor
- (instancetype)init
{
    if ((self = [super init])) {
        pthread_mutex_init(&lock, NULL);
        _tracks = [NSMutableArray array];
        _cur_track = -1;
    }
    return self;
}
- (void)dealloc
{
    pthread_mutex_destroy(&lock);
}
@end

static void ext_clear_reader(HuskMediaExtractor *ex)
{
    if (ex.reader) {
        [ex.reader cancelReading];
        ex.reader = nil;
    }
    for (HuskExtTrack *t in ex.tracks) {
        t.output = nil;
        if (t.cur_sb) { CFRelease(t.cur_sb); t.cur_sb = NULL; }
        t.cur_data = nil;
        t.cur_pts_us = -1;
        t.cur_flags = 0;
        t.eof = false;
    }
    ex.reader_started = false;
    ex.cur_track = -1;
}

static void ext_clear_all(HuskMediaExtractor *ex)
{
    ext_clear_reader(ex);
    [ex.tracks removeAllObjects];
    ex.asset = nil;
    if (ex.temp_path) {
        [[NSFileManager defaultManager] removeItemAtPath:ex.temp_path error:nil];
        ex.temp_path = nil;
    }
    ex.seek_us = 0;
    ex.samples_read = 0;
}

static bool ext_pull_track(HuskExtTrack *t)
{
    if (t.cur_sb) { CFRelease(t.cur_sb); t.cur_sb = NULL; }
    t.cur_data = nil;
    t.cur_pts_us = -1;
    t.cur_flags = 0;
    if (!t.output || t.eof) return false;

    CMSampleBufferRef sb = [t.output copyNextSampleBuffer];
    if (!sb) { t.eof = true; return false; }

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
    t.cur_pts_us = CMTIME_IS_VALID(pts) ? CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_Default).value : 0;

    bool sync = true;
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (atts && CFArrayGetCount(atts) > 0) {
        CFDictionaryRef d = CFArrayGetValueAtIndex(atts, 0);
        CFBooleanRef not_sync = d ? CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync) : NULL;
        if (not_sync && CFBooleanGetValue(not_sync)) sync = false;
    }
    t.cur_flags = sync ? AMEDIAEXTRACTOR_SAMPLE_FLAG_SYNC : 0;

    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    if (!bb) { CFRelease(sb); t.eof = true; return false; }
    size_t total = 0;
    char *ptr = NULL;
    if (CMBlockBufferGetDataPointer(bb, 0, NULL, &total, &ptr) != kCMBlockBufferNoErr || total == 0) {
        CFRelease(sb);
        return false;
    }
    NSData *raw = nil;
    if (CMBlockBufferIsRangeContiguous(bb, 0, total) && ptr) {
        raw = [NSData dataWithBytes:ptr length:total];
    } else {
        NSMutableData *tmp = [NSMutableData dataWithLength:total];
        CMBlockBufferCopyDataBytes(bb, 0, total, tmp.mutableBytes);
        raw = tmp;
    }

    if (t.is_video && t.nalu_len_size > 0) {
        NSMutableData *annex = [NSMutableData dataWithCapacity:raw.length + 32];
        convert_avcc_to_annexb(raw.bytes, raw.length, t.nalu_len_size, annex);
        t.cur_data = annex;
    } else {
        t.cur_data = raw;
    }
    t.cur_sb = sb;
    return true;
}

static void ext_pick_current(HuskMediaExtractor *ex)
{
    int best = -1;
    int64_t best_pts = INT64_MAX;
    int n = (int)ex.tracks.count;
    for (int i = 0; i < n; i++) {
        HuskExtTrack *t = ex.tracks[(NSUInteger)i];
        if (!t.selected || t.eof || !t.cur_data) continue;
        if (t.cur_pts_us < best_pts) { best_pts = t.cur_pts_us; best = i; }
    }
    ex.cur_track = best;
}

static void ext_ensure_reader(HuskMediaExtractor *ex)
{
    if (ex.reader_started || !ex.asset) return;
    bool any = false;
    for (HuskExtTrack *t in ex.tracks) if (t.selected) any = true;
    if (!any) return;

    NSError *err = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:ex.asset error:&err];
    if (!reader || err) {
        tl_log_line("libmediandk: AVAssetReader init failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
        return;
    }
    if (ex.seek_us > 0) {
        reader.timeRange = CMTimeRangeMake(CMTimeMake(ex.seek_us, 1000000), kCMTimePositiveInfinity);
    }
    for (HuskExtTrack *t in ex.tracks) {
        if (!t.selected) continue;
        AVAssetReaderTrackOutput *out = [[AVAssetReaderTrackOutput alloc] initWithTrack:t.track outputSettings:nil];
        out.alwaysCopiesSampleData = NO;
        if ([reader canAddOutput:out]) {
            [reader addOutput:out];
            t.output = out;
        }
    }
    if (![reader startReading]) {
        tl_log_line("libmediandk: AVAssetReader startReading failed: %s",
                    reader.error ? reader.error.localizedDescription.UTF8String : "unknown");
        return;
    }
    ex.reader = reader;
    ex.reader_started = true;
    for (HuskExtTrack *t in ex.tracks) {
        if (t.selected && t.output) ext_pull_track(t);
    }
    ext_pick_current(ex);
}

static int ext_load_url(HuskMediaExtractor *ex, NSURL *url)
{
    @autoreleasepool {
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        NSArray<NSString *> *keys = @[ @"tracks", @"duration" ];
        [asset loadValuesAsynchronouslyForKeys:keys completionHandler:^{ dispatch_semaphore_signal(sem); }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC));

        NSError *err = nil;
        AVKeyValueStatus st = [asset statusOfValueForKey:@"tracks" error:&err];
        if (st != AVKeyValueStatusLoaded) {
            tl_log_line("libmediandk: failed to load tracks from %s: %s",
                        url.absoluteString.UTF8String,
                        err ? err.localizedDescription.UTF8String : "timeout/unknown");
            return AMEDIA_ERROR_MALFORMED;
        }

        NSArray<AVAssetTrack *> *tracks = asset.tracks;
        int n = (int)tracks.count;
        ex.asset = asset;
        [ex.tracks removeAllObjects];
        int64_t dur_us = CMTIME_IS_VALID(asset.duration)
            ? CMTimeConvertScale(asset.duration, 1000000, kCMTimeRoundingMethod_Default).value
            : 0;

        for (int i = 0; i < n; i++) {
            AVAssetTrack *tr = tracks[(NSUInteger)i];
            HuskExtTrack *t = [[HuskExtTrack alloc] init];
            t.track = tr;
            t.fmt = tl_AMediaFormat_new();
            t.cur_pts_us = -1;
            t.nalu_len_size = 0;
            tl_AMediaFormat_setInt64(t.fmt, "durationUs", dur_us);

            CMFormatDescriptionRef fd = NULL;
            if (tr.formatDescriptions.count > 0) fd = (__bridge CMFormatDescriptionRef)tr.formatDescriptions[0];
            FourCharCode sub = fd ? CMFormatDescriptionGetMediaSubType(fd) : 0;

            if ([tr.mediaType isEqualToString:AVMediaTypeVideo]) {
                t.is_video = true;
                CGSize sz = tr.naturalSize;
                tl_AMediaFormat_setInt32(t.fmt, "width", (int32_t)sz.width);
                tl_AMediaFormat_setInt32(t.fmt, "height", (int32_t)sz.height);
                if (tr.nominalFrameRate > 0) tl_AMediaFormat_setFloat(t.fmt, "frame-rate", tr.nominalFrameRate);
                CGAffineTransform tx = tr.preferredTransform;
                int rot = (int)lrint(atan2(tx.b, tx.a) * 180.0 / M_PI);
                if (rot < 0) rot += 360;
                if (rot) tl_AMediaFormat_setInt32(t.fmt, "rotation-degrees", rot);

                if (sub == kCMVideoCodecType_H264) {
                    tl_AMediaFormat_setString(t.fmt, "mime", "video/avc");
                    int nl = 0;
                    if (fd) extract_h264_csd(fd, t.fmt, &nl);
                    t.nalu_len_size = nl;
                } else if (sub == kCMVideoCodecType_HEVC) {
                    tl_AMediaFormat_setString(t.fmt, "mime", "video/hevc");
                    int nl = 0;
                    if (fd) extract_hevc_csd(fd, t.fmt, &nl);
                    t.nalu_len_size = nl;
                } else {
                    tl_AMediaFormat_setString(t.fmt, "mime", "video/mp4v-es");
                }
            } else if ([tr.mediaType isEqualToString:AVMediaTypeAudio]) {
                t.is_audio = true;
                if (fd) {
                    const AudioStreamBasicDescription *asbd = CMAudioFormatDescriptionGetStreamBasicDescription(fd);
                    if (asbd) {
                        tl_AMediaFormat_setInt32(t.fmt, "sample-rate", (int32_t)asbd->mSampleRate);
                        tl_AMediaFormat_setInt32(t.fmt, "channel-count", (int32_t)asbd->mChannelsPerFrame);
                    }
                    size_t msz = 0;
                    const void *magic = CMAudioFormatDescriptionGetMagicCookie(fd, &msz);
                    if (magic && msz) tl_AMediaFormat_setBuffer(t.fmt, "csd-0", magic, msz);
                }
                if (sub == kAudioFormatMPEG4AAC || sub == kAudioFormatMPEG4AAC_HE || sub == kAudioFormatMPEG4AAC_HE_V2) {
                    tl_AMediaFormat_setString(t.fmt, "mime", "audio/mp4a-latm");
                } else if (sub == kAudioFormatMPEGLayer3) {
                    tl_AMediaFormat_setString(t.fmt, "mime", "audio/mpeg");
                } else if (sub == kAudioFormatLinearPCM) {
                    tl_AMediaFormat_setString(t.fmt, "mime", "audio/raw");
                } else {
                    tl_AMediaFormat_setString(t.fmt, "mime", "audio/unknown");
                }
            }
            [ex.tracks addObject:t];
            tl_log_line("libmediandk: extractor track %d: %s", i, tl_AMediaFormat_toString(t.fmt));
        }
        return AMEDIA_OK;
    }
}

void *tl_AMediaExtractor_new(void)
{
    @autoreleasepool {
        HuskMediaExtractor *ex = [[HuskMediaExtractor alloc] init];
        if (!ex) return NULL;
        void *p = (__bridge_retained void *)ex;
        tl_log_line("libmediandk: AMediaExtractor_new() -> %p", p);
        return p;
    }
}

int tl_AMediaExtractor_delete(void *vex)
{
    if (!vex) return AMEDIA_OK;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge_transfer HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_clear_all(ex);
        pthread_mutex_unlock(&ex->lock);
        (void)ex;
    }
    return AMEDIA_OK;
}

int tl_AMediaExtractor_setDataSource(void *vex, const char *location)
{
    if (!vex || !location) return AMEDIA_ERROR_INVALID_PARAMETER;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_clear_all(ex);
        tl_log_line("libmediandk: AMediaExtractor_setDataSource(%s)", location);
        NSURL *url = nil;
        if (strncasecmp(location, "http://", 7) == 0 || strncasecmp(location, "https://", 8) == 0 ||
            strncasecmp(location, "file://", 7) == 0) {
            url = [NSURL URLWithString:[NSString stringWithUTF8String:location]];
        } else {
            char resolved[PATH_MAX];
            const char *p = tl_path_resolve(location, resolved, sizeof(resolved));
            url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:p ? p : location]];
        }
        int r = url ? ext_load_url(ex, url) : AMEDIA_ERROR_MALFORMED;
        pthread_mutex_unlock(&ex->lock);
        return r;
    }
}

int tl_AMediaExtractor_setDataSourceFd(void *vex, int fd, int64_t offset, int64_t length)
{
    if (!vex || fd < 0) return AMEDIA_ERROR_INVALID_PARAMETER;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_clear_all(ex);
        struct stat st;
        int64_t fsize = (fstat(fd, &st) == 0) ? (int64_t)st.st_size : -1;
        char fpath[MAXPATHLEN]; fpath[0] = 0;
        fcntl(fd, F_GETPATH, fpath);
        tl_log_line("libmediandk: AMediaExtractor_setDataSourceFd(fd=%d %s, offset=%lld, len=%lld, fsize=%lld)",
                    fd, fpath[0] ? fpath : "?", (long long)offset, (long long)length, (long long)fsize);

        NSURL *url = nil;
        bool whole = (offset == 0) && (length <= 0 || (fsize > 0 && length >= fsize));
        if (whole && fpath[0]) {
            url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:fpath]];
        } else {
            int64_t to_copy = (length > 0) ? length : (fsize > offset ? fsize - offset : 0);
            if (to_copy <= 0) {
                pthread_mutex_unlock(&ex->lock);
                return AMEDIA_ERROR_MALFORMED;
            }
            NSString *ext = @"mp4";
            static uint64_t seq;
            NSString *dir = tl_data_dir() ? [NSString stringWithUTF8String:tl_data_dir()] : NSTemporaryDirectory();
            NSString *tmp = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"husk-ndk-media-%d-%llu.%@",
                             getpid(), (unsigned long long)__sync_add_and_fetch(&seq, 1), ext]];
            int out_fd = open(tmp.UTF8String, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (out_fd < 0) {
                tl_log_line("libmediandk: failed to create temp file %s: %s", tmp.UTF8String, strerror(errno));
                pthread_mutex_unlock(&ex->lock);
                return AMEDIA_ERROR_UNKNOWN;
            }
            uint8_t buf[65536];
            int64_t off = offset, rem = to_copy;
            bool ok = true;
            while (rem > 0) {
                size_t want = (size_t)(rem > (int64_t)sizeof(buf) ? (int64_t)sizeof(buf) : rem);
                ssize_t got = pread(fd, buf, want, off);
                if (got <= 0) { ok = false; break; }
                ssize_t wr = write(out_fd, buf, (size_t)got);
                if (wr != got) { ok = false; break; }
                off += got;
                rem -= got;
            }
            close(out_fd);
            if (!ok) {
                unlink(tmp.UTF8String);
                tl_log_line("libmediandk: failed to copy fd slice (%lld bytes)", (long long)to_copy);
                pthread_mutex_unlock(&ex->lock);
                return AMEDIA_ERROR_MALFORMED;
            }
            ex.temp_path = tmp;
            url = [NSURL fileURLWithPath:tmp];
        }
        int r = ext_load_url(ex, url);
        pthread_mutex_unlock(&ex->lock);
        return r;
    }
}

size_t tl_AMediaExtractor_getTrackCount(void *vex)
{
    if (!vex) return 0;
    HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
    return (size_t)ex.tracks.count;
}

void *tl_AMediaExtractor_getTrackFormat(void *vex, size_t idx)
{
    if (!vex) return NULL;
    HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
    if (idx >= ex.tracks.count) return NULL;
    husk_media_format *out = tl_AMediaFormat_new();
    fmt_copy(out, ex.tracks[idx].fmt);
    return out;
}

int tl_AMediaExtractor_selectTrack(void *vex, size_t idx)
{
    if (!vex) return AMEDIA_ERROR_INVALID_PARAMETER;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        if (idx >= ex.tracks.count) return AMEDIA_ERROR_INVALID_PARAMETER;
        pthread_mutex_lock(&ex->lock);
        ex.tracks[idx].selected = true;
        if (ex.reader_started) ext_clear_reader(ex);
        pthread_mutex_unlock(&ex->lock);
    }
    return AMEDIA_OK;
}

int tl_AMediaExtractor_unselectTrack(void *vex, size_t idx)
{
    if (!vex) return AMEDIA_ERROR_INVALID_PARAMETER;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        if (idx >= ex.tracks.count) return AMEDIA_ERROR_INVALID_PARAMETER;
        pthread_mutex_lock(&ex->lock);
        ex.tracks[idx].selected = false;
        if (ex.reader_started) ext_clear_reader(ex);
        pthread_mutex_unlock(&ex->lock);
    }
    return AMEDIA_OK;
}

ssize_t tl_AMediaExtractor_readSampleData(void *vex, uint8_t *buffer, size_t capacity)
{
    if (!vex || !buffer) return -1;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_ensure_reader(ex);
        if (ex.cur_track < 0 || !ex.tracks[(NSUInteger)ex.cur_track].cur_data) {
            pthread_mutex_unlock(&ex->lock);
            return -1;
        }
        HuskExtTrack *t = ex.tracks[(NSUInteger)ex.cur_track];
        NSData *d = t.cur_data;
        size_t n = d.length;
        if (n > capacity) n = capacity;
        memcpy(buffer, d.bytes, n);
        ex.samples_read++;
        if (ex.samples_read == 1) {
            tl_log_line("libmediandk: extractor first sample: track %d, %zu bytes, pts %lld us",
                        ex.cur_track, n, (long long)t.cur_pts_us);
        }
        pthread_mutex_unlock(&ex->lock);
        return (ssize_t)n;
    }
}

int64_t tl_AMediaExtractor_getSampleTime(void *vex)
{
    if (!vex) return -1;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_ensure_reader(ex);
        int64_t t = (ex.cur_track >= 0) ? ex.tracks[(NSUInteger)ex.cur_track].cur_pts_us : -1;
        pthread_mutex_unlock(&ex->lock);
        return t;
    }
}

int tl_AMediaExtractor_getSampleTrackIndex(void *vex)
{
    if (!vex) return -1;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_ensure_reader(ex);
        int idx = ex.cur_track;
        pthread_mutex_unlock(&ex->lock);
        return idx;
    }
}

uint32_t tl_AMediaExtractor_getSampleFlags(void *vex)
{
    if (!vex) return 0;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_ensure_reader(ex);
        uint32_t fl = (ex.cur_track >= 0) ? ex.tracks[(NSUInteger)ex.cur_track].cur_flags : 0;
        pthread_mutex_unlock(&ex->lock);
        return fl;
    }
}

bool tl_AMediaExtractor_advance(void *vex)
{
    if (!vex) return false;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_ensure_reader(ex);
        if (ex.cur_track < 0) {
            pthread_mutex_unlock(&ex->lock);
            return false;
        }
        ext_pull_track(ex.tracks[(NSUInteger)ex.cur_track]);
        ext_pick_current(ex);
        bool more = (ex.cur_track >= 0);
        pthread_mutex_unlock(&ex->lock);
        return more;
    }
}

int tl_AMediaExtractor_seekTo(void *vex, int64_t seekPosUs, int mode)
{
    (void)mode;
    if (!vex) return AMEDIA_ERROR_INVALID_PARAMETER;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ex.seek_us = seekPosUs > 0 ? seekPosUs : 0;
        ext_clear_reader(ex);
        pthread_mutex_unlock(&ex->lock);
    }
    return AMEDIA_OK;
}

ssize_t tl_AMediaExtractor_getSampleSize(void *vex)
{
    if (!vex) return -1;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_ensure_reader(ex);
        ssize_t n = (ex.cur_track >= 0 && ex.tracks[(NSUInteger)ex.cur_track].cur_data)
            ? (ssize_t)ex.tracks[(NSUInteger)ex.cur_track].cur_data.length : -1;
        pthread_mutex_unlock(&ex->lock);
        return n;
    }
}

int64_t tl_AMediaExtractor_getCachedDuration(void *vex, bool *isEndOfStream)
{
    if (isEndOfStream) *isEndOfStream = true;
    (void)vex;
    return -1;
}

void *tl_AMediaExtractor_getFileFormat(void *vex)
{
    if (!vex) return NULL;
    HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
    husk_media_format *out = tl_AMediaFormat_new();
    pthread_mutex_lock(&ex->lock);
    if (ex.asset) {
        int64_t dur_us = CMTIME_IS_VALID(ex.asset.duration)
            ? CMTimeConvertScale(ex.asset.duration, 1000000, kCMTimeRoundingMethod_Default).value
            : 0;
        if (dur_us > 0) tl_AMediaFormat_setInt64(out, "durationUs", dur_us);
        tl_AMediaFormat_setString(out, "mime", "video/mp4");
    }
    pthread_mutex_unlock(&ex->lock);
    return out;
}

void *tl_AMediaExtractor_getPsshInfo(void *vex)
{
    (void)vex;
    return NULL;
}

int tl_AMediaExtractor_getSampleCryptoInfo(void *vex, void *info)
{
    (void)vex; (void)info;
    return AMEDIA_ERROR_UNKNOWN;
}

/* ------------------------------------------------------------ AMediaDataSource */

typedef ssize_t (*husk_mds_read_at_fn)(void *userdata, int64_t offset, void *buffer, size_t size);
typedef ssize_t (*husk_mds_get_size_fn)(void *userdata);
typedef void (*husk_mds_close_fn)(void *userdata);
typedef ssize_t (*husk_mds_get_avail_fn)(void *userdata, int64_t offset);

typedef struct husk_media_datasource {
    void *userdata;
    husk_mds_read_at_fn read_at;
    husk_mds_get_size_fn get_size;
    husk_mds_close_fn close_fn;
    husk_mds_get_avail_fn get_avail;
} husk_media_datasource;

void *tl_AMediaDataSource_new(void)
{
    return calloc(1, sizeof(husk_media_datasource));
}

void tl_AMediaDataSource_delete(void *vds)
{
    husk_media_datasource *ds = vds;
    if (!ds) return;
    if (ds->close_fn) ds->close_fn(ds->userdata);
    free(ds);
}

void tl_AMediaDataSource_setUserdata(void *vds, void *userdata)
{
    husk_media_datasource *ds = vds;
    if (ds) ds->userdata = userdata;
}

void tl_AMediaDataSource_setReadAt(void *vds, husk_mds_read_at_fn read_at)
{
    husk_media_datasource *ds = vds;
    if (ds) ds->read_at = read_at;
}

void tl_AMediaDataSource_setGetSize(void *vds, husk_mds_get_size_fn get_size)
{
    husk_media_datasource *ds = vds;
    if (ds) ds->get_size = get_size;
}

void tl_AMediaDataSource_setClose(void *vds, husk_mds_close_fn close_fn)
{
    husk_media_datasource *ds = vds;
    if (ds) ds->close_fn = close_fn;
}

void tl_AMediaDataSource_setGetAvailableSize(void *vds, husk_mds_get_avail_fn get_avail)
{
    husk_media_datasource *ds = vds;
    if (ds) ds->get_avail = get_avail;
}

int tl_AMediaExtractor_setDataSourceCustom(void *vex, void *vds)
{
    husk_media_datasource *ds = vds;
    if (!vex || !ds || !ds->read_at) return AMEDIA_ERROR_INVALID_PARAMETER;
    @autoreleasepool {
        HuskMediaExtractor *ex = (__bridge HuskMediaExtractor *)vex;
        pthread_mutex_lock(&ex->lock);
        ext_clear_all(ex);

        ssize_t total = ds->get_size ? ds->get_size(ds->userdata) : -1;
        tl_log_line("libmediandk: AMediaExtractor_setDataSourceCustom(ds=%p, size=%zd)", vds, total);

        static uint64_t seq;
        NSString *dir = tl_data_dir() ? [NSString stringWithUTF8String:tl_data_dir()] : NSTemporaryDirectory();
        NSString *tmp = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"husk-ndk-custom-%d-%llu.mp4",
                         getpid(), (unsigned long long)__sync_add_and_fetch(&seq, 1)]];
        int out_fd = open(tmp.UTF8String, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (out_fd < 0) {
            tl_log_line("libmediandk: setDataSourceCustom failed to create temp file: %s", strerror(errno));
            pthread_mutex_unlock(&ex->lock);
            return AMEDIA_ERROR_UNKNOWN;
        }

        uint8_t buf[65536];
        int64_t off = 0;
        bool ok = true;
        for (;;) {
            size_t want = sizeof(buf);
            if (total > 0) {
                int64_t rem = (int64_t)total - off;
                if (rem <= 0) break;
                if (rem < (int64_t)want) want = (size_t)rem;
            }
            ssize_t got = ds->read_at(ds->userdata, off, buf, want);
            if (got <= 0) {
                if (got < 0 && off == 0) ok = false;
                break;
            }
            ssize_t wr = write(out_fd, buf, (size_t)got);
            if (wr != got) { ok = false; break; }
            off += got;
        }
        close(out_fd);
        if (!ok || off <= 0) {
            unlink(tmp.UTF8String);
            tl_log_line("libmediandk: setDataSourceCustom failed after %lld bytes", (long long)off);
            pthread_mutex_unlock(&ex->lock);
            return AMEDIA_ERROR_MALFORMED;
        }
        ex.temp_path = tmp;
        NSURL *url = [NSURL fileURLWithPath:tmp];
        int r = ext_load_url(ex, url);
        pthread_mutex_unlock(&ex->lock);
        return r;
    }
}

/* ------------------------------------------------------------ AMediaCodec */

enum { CODEC_AVC = 1, CODEC_HEVC, CODEC_AAC, CODEC_MP3 };
#define MAX_IN_BUFS  8
#define IN_BUF_SIZE  (512 * 1024)
#define MAX_OUT_BUFS 8
#define VT_REORDER   4

typedef struct blob { uint8_t *d; size_t n; } blob;

typedef struct out_item {
    uint8_t *data;
    size_t cap;
    size_t size;
    int64_t pts;
    uint32_t flags;
    bool in_use;
    bool ready;
} out_item;

typedef struct vt_frame {
    CVPixelBufferRef pb;
    int64_t pts;
    struct vt_frame *next;
} vt_frame;

typedef struct husk_media_codec {
    pthread_mutex_t lock;
    int kind;
    char mime[64];
    husk_media_format *out_fmt;
    bool started;
    bool format_changed_pending;
    bool eos_sent;
    int width, height, rate, channels;
    long decoded, failed;

    /* input pool */
    uint8_t *in_buf[MAX_IN_BUFS];
    size_t in_cap[MAX_IN_BUFS];
    bool in_held[MAX_IN_BUFS];

    /* output pool */
    out_item out[MAX_OUT_BUFS];
    int out_queue[MAX_OUT_BUFS];
    int out_qhead, out_qtail, out_qcount;

    /* video (VideoToolbox) */
    blob vps, sps, pps;
    bool params_changed;
    CMVideoFormatDescriptionRef vt_fmt;
    VTDecompressionSessionRef vt;
    vt_frame *sorted;
    int nsorted;

    /* audio (AudioToolbox) */
    AudioConverterRef conv;
    AudioStreamBasicDescription ain, aout;
    const uint8_t *pkt_data;
    UInt32 pkt_len;
    AudioStreamPacketDescription pkt_desc;
} husk_media_codec;

static void blob_set(blob *b, const uint8_t *d, size_t n, bool *changed)
{
    if (b->n == n && b->d && memcmp(b->d, d, n) == 0) return;
    free(b->d);
    b->d = malloc(n);
    if (b->d) { memcpy(b->d, d, n); b->n = n; }
    *changed = true;
}

static void outq_push_data(husk_media_codec *c, const uint8_t *data, size_t size, int64_t pts, uint32_t flags)
{
    int slot = -1;
    for (int i = 0; i < MAX_OUT_BUFS; i++) {
        if (!c->out[i].in_use && !c->out[i].ready) { slot = i; break; }
    }
    if (slot < 0) return;
    out_item *o = &c->out[slot];
    if (o->cap < size) {
        uint8_t *np = realloc(o->data, size ? size : 1);
        if (!np) return;
        o->data = np;
        o->cap = size ? size : 1;
    }
    if (data && size) memcpy(o->data, data, size);
    o->size = size;
    o->pts = pts;
    o->flags = flags;
    o->ready = true;
    c->out_queue[c->out_qtail] = slot;
    c->out_qtail = (c->out_qtail + 1) % MAX_OUT_BUFS;
    c->out_qcount++;
}

static void nv12_push_pb(husk_media_codec *c, CVPixelBufferRef pb, int64_t pts)
{
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    size_t y_size = w * h;
    size_t uv_size = w * ((h + 1) / 2);
    size_t total = y_size + uv_size;

    if ((int)w != c->width || (int)h != c->height) {
        c->width = (int)w;
        c->height = (int)h;
        tl_AMediaFormat_setInt32(c->out_fmt, "width", c->width);
        tl_AMediaFormat_setInt32(c->out_fmt, "height", c->height);
        tl_AMediaFormat_setInt32(c->out_fmt, "stride", c->width);
        tl_AMediaFormat_setInt32(c->out_fmt, "slice-height", c->height);
        tl_AMediaFormat_setInt32(c->out_fmt, "color-format", 21 /* COLOR_FormatYUV420SemiPlanar */);
        c->format_changed_pending = true;
    }

    int slot = -1;
    for (int i = 0; i < MAX_OUT_BUFS; i++) {
        if (!c->out[i].in_use && !c->out[i].ready) { slot = i; break; }
    }
    if (slot >= 0) {
        out_item *o = &c->out[slot];
        if (o->cap < total) {
            uint8_t *np = realloc(o->data, total);
            if (np) { o->data = np; o->cap = total; }
        }
        if (o->cap >= total) {
            const uint8_t *y_src = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            uint8_t *dst = o->data;
            for (size_t r = 0; r < h; r++) memcpy(dst + r * w, y_src + r * y_stride, w);

            const uint8_t *uv_src = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            uint8_t *uv_dst = dst + y_size;
            size_t uvh = (h + 1) / 2;
            for (size_t r = 0; r < uvh; r++) memcpy(uv_dst + r * w, uv_src + r * uv_stride, w);

            o->size = total;
            o->pts = pts;
            o->flags = 0;
            o->ready = true;
            c->out_queue[c->out_qtail] = slot;
            c->out_qtail = (c->out_qtail + 1) % MAX_OUT_BUFS;
            c->out_qcount++;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}

static void drain_sorted(husk_media_codec *c, int keep)
{
    while (c->nsorted > keep && c->out_qcount < MAX_OUT_BUFS) {
        vt_frame *f = c->sorted;
        c->sorted = f->next;
        c->nsorted--;
        nv12_push_pb(c, f->pb, f->pts);
        CVPixelBufferRelease(f->pb);
        free(f);
    }
}

static void vt_callback(void *ref, void *src, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur)
{
    (void)src; (void)fl; (void)dur;
    husk_media_codec *c = ref;
    if (st != noErr || !img) {
        c->failed++;
        if (c->failed <= 4) tl_log_line("libmediandk: VT decode failed (%d)", (int)st);
        return;
    }
    vt_frame *f = calloc(1, sizeof(*f));
    if (!f) return;
    f->pb = CVPixelBufferRetain(img);
    f->pts = CMTIME_IS_VALID(pts) ? CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_Default).value : 0;

    pthread_mutex_lock(&c->lock);
    vt_frame **p = &c->sorted;
    while (*p && (*p)->pts <= f->pts) p = &(*p)->next;
    f->next = *p;
    *p = f;
    c->nsorted++;
    c->decoded++;
    if (c->decoded == 1) {
        tl_log_line("libmediandk: first decoded video frame (%dx%d, pts=%lld us)",
                    (int)CVPixelBufferGetWidth(img), (int)CVPixelBufferGetHeight(img), (long long)f->pts);
    }
    drain_sorted(c, VT_REORDER);
    pthread_mutex_unlock(&c->lock);
}

static void vt_drop(husk_media_codec *c)
{
    if (c->vt) {
        VTDecompressionSessionWaitForAsynchronousFrames(c->vt);
        VTDecompressionSessionInvalidate(c->vt);
        CFRelease(c->vt);
        c->vt = NULL;
    }
}

static bool vt_ensure(husk_media_codec *c)
{
    if (c->vt && !c->params_changed) return true;
    vt_drop(c);
    if (c->vt_fmt) { CFRelease(c->vt_fmt); c->vt_fmt = NULL; }
    OSStatus st = noErr;
    if (c->kind == CODEC_AVC) {
        if (!c->sps.n || !c->pps.n) return false;
        const uint8_t *ps[2] = { c->sps.d, c->pps.d };
        size_t sz[2] = { c->sps.n, c->pps.n };
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, ps, sz, 4, &c->vt_fmt);
    } else {
        if (!c->vps.n || !c->sps.n || !c->pps.n) return false;
        const uint8_t *ps[3] = { c->vps.d, c->sps.d, c->pps.d };
        size_t sz[3] = { c->vps.n, c->sps.n, c->pps.n };
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, ps, sz, 4, NULL, &c->vt_fmt);
    }
    if (st != noErr || !c->vt_fmt) {
        tl_log_line("libmediandk: CMVideoFormatDescription failed (%d)", (int)st);
        return false;
    }
    int32_t pf = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt32Type, &pf);
    const void *dk[1] = { kCVPixelBufferPixelFormatTypeKey };
    const void *dv[1] = { num };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, dk, dv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(num);
    VTDecompressionOutputCallbackRecord cb = { vt_callback, c };
    st = VTDecompressionSessionCreate(NULL, c->vt_fmt, NULL, attrs, &cb, &c->vt);
    CFRelease(attrs);
    c->params_changed = false;
    if (st != noErr || !c->vt) {
        tl_log_line("libmediandk: VTDecompressionSessionCreate failed (%d)", (int)st);
        return false;
    }
    return true;
}

static size_t find_start_code(const uint8_t *d, size_t n, size_t from, size_t *sc_len)
{
    for (size_t i = from; i + 3 <= n; i++) {
        if (d[i] == 0 && d[i + 1] == 0) {
            if (d[i + 2] == 1) { if (sc_len) *sc_len = 3; return i; }
            if (i + 4 <= n && d[i + 2] == 0 && d[i + 3] == 1) { if (sc_len) *sc_len = 4; return i; }
        }
    }
    return n;
}

static void feed_video_annexb(husk_media_codec *c, const uint8_t *d, size_t n, int64_t pts, bool params_only)
{
    NSMutableData *au = params_only ? nil : [NSMutableData dataWithCapacity:n + 16];
    size_t sc_len = 0;
    size_t pos = find_start_code(d, n, 0, &sc_len);
    while (pos < n) {
        size_t ns = pos + sc_len;
        size_t nsc_len = 0;
        size_t next = find_start_code(d, n, ns, &nsc_len);
        size_t nl = next - ns;
        if (nl > 0) {
            const uint8_t *nal = d + ns;
            bool is_ps = false;
            if (c->kind == CODEC_AVC) {
                uint8_t t = nal[0] & 0x1F;
                if (t == 7) { blob_set(&c->sps, nal, nl, &c->params_changed); is_ps = true; }
                else if (t == 8) { blob_set(&c->pps, nal, nl, &c->params_changed); is_ps = true; }
            } else {
                uint8_t t = (nal[0] >> 1) & 0x3F;
                if (t == 32) { blob_set(&c->vps, nal, nl, &c->params_changed); is_ps = true; }
                else if (t == 33) { blob_set(&c->sps, nal, nl, &c->params_changed); is_ps = true; }
                else if (t == 34) { blob_set(&c->pps, nal, nl, &c->params_changed); is_ps = true; }
            }
            if (!is_ps && !params_only) {
                uint8_t be[4] = { (uint8_t)(nl >> 24), (uint8_t)(nl >> 16), (uint8_t)(nl >> 8), (uint8_t)nl };
                [au appendBytes:be length:4];
                [au appendBytes:nal length:nl];
            }
        }
        pos = next;
        sc_len = nsc_len;
    }
    if (params_only || !au.length) return;
    if (!vt_ensure(c)) return;

    CMBlockBufferRef bb = NULL;
    if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, au.length, NULL, NULL, 0, au.length, 0, &bb) != noErr) return;
    CMBlockBufferReplaceDataBytes(au.bytes, bb, 0, au.length);
    CMSampleBufferRef sb = NULL;
    CMSampleTimingInfo ti = { kCMTimeInvalid, CMTimeMake(pts, 1000000), kCMTimeInvalid };
    size_t ssz = au.length;
    OSStatus st = CMSampleBufferCreateReady(NULL, bb, c->vt_fmt, 1, 1, &ti, 1, &ssz, &sb);
    CFRelease(bb);
    if (st != noErr || !sb) return;
    VTDecodeInfoFlags out_fl = 0;
    VTDecompressionSessionDecodeFrame(c->vt, sb, 0, NULL, &out_fl);
    VTDecompressionSessionWaitForAsynchronousFrames(c->vt);
    CFRelease(sb);
}

static OSStatus audio_feed_cb(AudioConverterRef conv, UInt32 *num_pkts, AudioBufferList *io,
                              AudioStreamPacketDescription **out_desc, void *ref)
{
    (void)conv;
    husk_media_codec *c = ref;
    if (!c->pkt_data || c->pkt_len == 0) { *num_pkts = 0; return 1; }
    io->mBuffers[0].mData = (void *)c->pkt_data;
    io->mBuffers[0].mDataByteSize = c->pkt_len;
    io->mBuffers[0].mNumberChannels = c->ain.mChannelsPerFrame;
    c->pkt_desc.mStartOffset = 0;
    c->pkt_desc.mVariableFramesInPacket = 0;
    c->pkt_desc.mDataByteSize = c->pkt_len;
    if (out_desc) *out_desc = &c->pkt_desc;
    *num_pkts = 1;
    c->pkt_data = NULL;
    c->pkt_len = 0;
    return noErr;
}

static void feed_audio_packet(husk_media_codec *c, const uint8_t *d, size_t n, int64_t pts)
{
    if (!c->conv) {
        memset(&c->ain, 0, sizeof(c->ain));
        c->ain.mSampleRate = c->rate > 0 ? c->rate : 44100;
        c->ain.mChannelsPerFrame = (UInt32)(c->channels > 0 ? c->channels : 2);
        c->ain.mFormatID = (c->kind == CODEC_AAC) ? kAudioFormatMPEG4AAC : kAudioFormatMPEGLayer3;
        memset(&c->aout, 0, sizeof(c->aout));
        c->aout.mSampleRate = c->ain.mSampleRate;
        c->aout.mFormatID = kAudioFormatLinearPCM;
        c->aout.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
        c->aout.mBitsPerChannel = 16;
        c->aout.mChannelsPerFrame = c->ain.mChannelsPerFrame;
        c->aout.mBytesPerFrame = 2 * c->aout.mChannelsPerFrame;
        c->aout.mFramesPerPacket = 1;
        c->aout.mBytesPerPacket = c->aout.mBytesPerFrame;
        if (AudioConverterNew(&c->ain, &c->aout, &c->conv) != noErr) {
            tl_log_line("libmediandk: AudioConverterNew failed for %s", c->mime);
            return;
        }
    }
    uint8_t pcm[16384];
    UInt32 frames = sizeof(pcm) / c->aout.mBytesPerFrame;
    AudioBufferList abl = { 1, { { c->aout.mChannelsPerFrame, sizeof(pcm), pcm } } };
    c->pkt_data = d;
    c->pkt_len = (UInt32)n;
    OSStatus st = AudioConverterFillComplexBuffer(c->conv, audio_feed_cb, c, &frames, &abl, NULL);
    c->pkt_data = NULL;
    c->pkt_len = 0;
    if ((st == noErr || st == 1) && frames > 0) {
        size_t bytes = (size_t)frames * c->aout.mBytesPerFrame;
        outq_push_data(c, pcm, bytes, pts, 0);
        c->decoded++;
    }
}

void *tl_AMediaCodec_createDecoderByType(const char *mime)
{
    int kind = 0;
    if (mime) {
        if (strcasecmp(mime, "video/avc") == 0) kind = CODEC_AVC;
        else if (strcasecmp(mime, "video/hevc") == 0) kind = CODEC_HEVC;
        else if (strcasecmp(mime, "audio/mp4a-latm") == 0) kind = CODEC_AAC;
        else if (strcasecmp(mime, "audio/mpeg") == 0) kind = CODEC_MP3;
    }
    if (!kind) {
        tl_log_line("libmediandk: AMediaCodec_createDecoderByType(%s) -> unsupported (NULL)", mime ? mime : "(null)");
        return NULL;
    }
    husk_media_codec *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&c->lock, &mattr);
    pthread_mutexattr_destroy(&mattr);
    c->kind = kind;
    strlcpy(c->mime, mime, sizeof(c->mime));
    c->out_fmt = tl_AMediaFormat_new();
    tl_AMediaFormat_setString(c->out_fmt, "mime", (kind == CODEC_AVC || kind == CODEC_HEVC) ? "video/raw" : "audio/raw");
    for (int i = 0; i < MAX_IN_BUFS; i++) {
        c->in_buf[i] = malloc(IN_BUF_SIZE);
        c->in_cap[i] = IN_BUF_SIZE;
    }
    tl_log_line("libmediandk: AMediaCodec_createDecoderByType(%s) -> %p", mime, c);
    return c;
}

int tl_AMediaCodec_delete(void *vc)
{
    husk_media_codec *c = vc;
    if (!c) return AMEDIA_OK;
    pthread_mutex_lock(&c->lock);
    vt_drop(c);
    if (c->vt_fmt) { CFRelease(c->vt_fmt); c->vt_fmt = NULL; }
    if (c->conv) { AudioConverterDispose(c->conv); c->conv = NULL; }
    while (c->sorted) {
        vt_frame *f = c->sorted; c->sorted = f->next;
        CVPixelBufferRelease(f->pb); free(f);
    }
    free(c->vps.d); free(c->sps.d); free(c->pps.d);
    for (int i = 0; i < MAX_IN_BUFS; i++) free(c->in_buf[i]);
    for (int i = 0; i < MAX_OUT_BUFS; i++) free(c->out[i].data);
    if (c->out_fmt) tl_AMediaFormat_delete(c->out_fmt);
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_destroy(&c->lock);
    free(c);
    return AMEDIA_OK;
}

int tl_AMediaCodec_configure(void *vc, void *vfmt, void *surface, void *crypto, uint32_t flags)
{
    (void)crypto; (void)flags;
    husk_media_codec *c = vc;
    if (!c || !vfmt) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&c->lock);
    if (surface) tl_log_line("libmediandk: AMediaCodec_configure(%s): surface=%p (buffer mode only)", c->mime, surface);
    tl_AMediaFormat_getInt32(vfmt, "width", &c->width);
    tl_AMediaFormat_getInt32(vfmt, "height", &c->height);
    tl_AMediaFormat_getInt32(vfmt, "sample-rate", &c->rate);
    tl_AMediaFormat_getInt32(vfmt, "channel-count", &c->channels);
    if (c->width > 0) tl_AMediaFormat_setInt32(c->out_fmt, "width", c->width);
    if (c->height > 0) tl_AMediaFormat_setInt32(c->out_fmt, "height", c->height);
    if (c->rate > 0) tl_AMediaFormat_setInt32(c->out_fmt, "sample-rate", c->rate);
    if (c->channels > 0) tl_AMediaFormat_setInt32(c->out_fmt, "channel-count", c->channels);
    if (c->kind == CODEC_AVC || c->kind == CODEC_HEVC) {
        tl_AMediaFormat_setInt32(c->out_fmt, "color-format", 21);
        void *d0 = NULL, *d1 = NULL;
        size_t s0 = 0, s1 = 0;
        if (tl_AMediaFormat_getBuffer(vfmt, "csd-0", &d0, &s0) && d0 && s0) feed_video_annexb(c, d0, s0, 0, true);
        if (tl_AMediaFormat_getBuffer(vfmt, "csd-1", &d1, &s1) && d1 && s1) feed_video_annexb(c, d1, s1, 0, true);
    }
    tl_log_line("libmediandk: AMediaCodec_configure(%s): %dx%d rate=%d ch=%d", c->mime, c->width, c->height, c->rate, c->channels);
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}

int tl_AMediaCodec_start(void *vc)
{
    husk_media_codec *c = vc;
    if (!c) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&c->lock);
    c->started = true;
    c->format_changed_pending = false;
    c->eos_sent = false;
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}

int tl_AMediaCodec_stop(void *vc)
{
    husk_media_codec *c = vc;
    if (!c) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&c->lock);
    c->started = false;
    vt_drop(c);
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}

int tl_AMediaCodec_flush(void *vc)
{
    husk_media_codec *c = vc;
    if (!c) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&c->lock);
    if (c->vt) VTDecompressionSessionWaitForAsynchronousFrames(c->vt);
    while (c->sorted) {
        vt_frame *f = c->sorted; c->sorted = f->next;
        CVPixelBufferRelease(f->pb); free(f);
    }
    c->nsorted = 0;
    for (int i = 0; i < MAX_IN_BUFS; i++) c->in_held[i] = false;
    for (int i = 0; i < MAX_OUT_BUFS; i++) { c->out[i].ready = false; c->out[i].in_use = false; }
    c->out_qhead = c->out_qtail = c->out_qcount = 0;
    c->eos_sent = false;
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}

ssize_t tl_AMediaCodec_dequeueInputBuffer(void *vc, int64_t timeoutUs)
{
    (void)timeoutUs;
    husk_media_codec *c = vc;
    if (!c) return -1;
    pthread_mutex_lock(&c->lock);
    ssize_t res = -1;
    for (int i = 0; i < MAX_IN_BUFS; i++) {
        if (!c->in_held[i]) { c->in_held[i] = true; res = i; break; }
    }
    pthread_mutex_unlock(&c->lock);
    return res;
}

uint8_t *tl_AMediaCodec_getInputBuffer(void *vc, size_t idx, size_t *out_size)
{
    husk_media_codec *c = vc;
    if (!c || idx >= MAX_IN_BUFS) return NULL;
    if (out_size) *out_size = c->in_cap[idx];
    return c->in_buf[idx];
}

int tl_AMediaCodec_queueInputBuffer(void *vc, size_t idx, size_t offset, size_t size, uint64_t time, uint32_t flags)
{
    husk_media_codec *c = vc;
    if (!c || idx >= MAX_IN_BUFS) return AMEDIA_ERROR_INVALID_PARAMETER;
    @autoreleasepool {
        pthread_mutex_lock(&c->lock);
        const uint8_t *d = c->in_buf[idx] + offset;
        if (size > 0 && offset + size <= c->in_cap[idx]) {
            if (c->kind == CODEC_AVC || c->kind == CODEC_HEVC) {
                feed_video_annexb(c, d, size, (int64_t)time, false);
            } else {
                feed_audio_packet(c, d, size, (int64_t)time);
            }
        }
        c->in_held[idx] = false;
        if (flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
            if (c->kind == CODEC_AVC || c->kind == CODEC_HEVC) {
                if (c->vt) VTDecompressionSessionWaitForAsynchronousFrames(c->vt);
                drain_sorted(c, 0);
            }
            if (!c->eos_sent) {
                outq_push_data(c, NULL, 0, (int64_t)time, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                c->eos_sent = true;
            }
        }
        pthread_mutex_unlock(&c->lock);
    }
    return AMEDIA_OK;
}

ssize_t tl_AMediaCodec_dequeueOutputBuffer(void *vc, void *vinfo, int64_t timeoutUs)
{
    (void)timeoutUs;
    husk_media_codec *c = vc;
    husk_media_bufinfo *info = vinfo;
    if (!c || !info) return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
    pthread_mutex_lock(&c->lock);
    if (c->format_changed_pending) {
        c->format_changed_pending = false;
        pthread_mutex_unlock(&c->lock);
        return AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED;
    }
    if (c->out_qcount == 0) {
        pthread_mutex_unlock(&c->lock);
        return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
    }
    int slot = c->out_queue[c->out_qhead];
    c->out_qhead = (c->out_qhead + 1) % MAX_OUT_BUFS;
    c->out_qcount--;
    out_item *o = &c->out[slot];
    o->ready = false;
    o->in_use = true;
    info->offset = 0;
    info->size = (int32_t)o->size;
    info->presentationTimeUs = o->pts;
    info->flags = o->flags;
    pthread_mutex_unlock(&c->lock);
    return slot;
}

uint8_t *tl_AMediaCodec_getOutputBuffer(void *vc, size_t idx, size_t *out_size)
{
    husk_media_codec *c = vc;
    if (!c || idx >= MAX_OUT_BUFS) return NULL;
    if (out_size) *out_size = c->out[idx].size;
    return c->out[idx].data;
}

void *tl_AMediaCodec_getOutputFormat(void *vc)
{
    husk_media_codec *c = vc;
    if (!c || !c->out_fmt) return NULL;
    husk_media_format *out = tl_AMediaFormat_new();
    fmt_copy(out, c->out_fmt);
    return out;
}

int tl_AMediaCodec_releaseOutputBuffer(void *vc, size_t idx, bool render)
{
    (void)render;
    husk_media_codec *c = vc;
    if (!c || idx >= MAX_OUT_BUFS) return AMEDIA_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&c->lock);
    c->out[idx].in_use = false;
    c->out[idx].ready = false;
    if (c->kind == CODEC_AVC || c->kind == CODEC_HEVC) drain_sorted(c, c->eos_sent ? 0 : VT_REORDER);
    pthread_mutex_unlock(&c->lock);
    return AMEDIA_OK;
}

int tl_AMediaCodec_releaseOutputBufferAtTime(void *vc, size_t idx, int64_t timestampNs)
{
    (void)timestampNs;
    return tl_AMediaCodec_releaseOutputBuffer(vc, idx, true);
}

void *tl_AMediaCodec_createCodecByName(const char *name)
{
    if (!name) return NULL;
    tl_log_line("libmediandk: AMediaCodec_createCodecByName(%s)", name);
    if (strcasestr(name, "hevc") || strcasestr(name, "h265"))
        return tl_AMediaCodec_createDecoderByType("video/hevc");
    if (strcasestr(name, "avc") || strcasestr(name, "h264"))
        return tl_AMediaCodec_createDecoderByType("video/avc");
    if (strcasestr(name, "aac"))
        return tl_AMediaCodec_createDecoderByType("audio/mp4a-latm");
    if (strcasestr(name, "mp3"))
        return tl_AMediaCodec_createDecoderByType("audio/mpeg");
    return NULL;
}

void *tl_AMediaCodec_getInputFormat(void *vc)
{
    husk_media_codec *c = vc;
    if (!c) return NULL;
    husk_media_format *out = tl_AMediaFormat_new();
    tl_AMediaFormat_setString(out, "mime", c->mime);
    if (c->width > 0) tl_AMediaFormat_setInt32(out, "width", c->width);
    if (c->height > 0) tl_AMediaFormat_setInt32(out, "height", c->height);
    if (c->rate > 0) tl_AMediaFormat_setInt32(out, "sample-rate", c->rate);
    if (c->channels > 0) tl_AMediaFormat_setInt32(out, "channel-count", c->channels);
    return out;
}

void *tl_AMediaCodec_getBufferFormat(void *vc, size_t idx)
{
    (void)idx;
    return tl_AMediaCodec_getOutputFormat(vc);
}

int tl_AMediaCodec_getName(void *vc, char **out_name)
{
    husk_media_codec *c = vc;
    if (!c || !out_name) return AMEDIA_ERROR_INVALID_PARAMETER;
    const char *n = "OMX.Husk.decoder";
    if (c->kind == CODEC_AVC) n = "OMX.Husk.video.decoder.avc";
    else if (c->kind == CODEC_HEVC) n = "OMX.Husk.video.decoder.hevc";
    else if (c->kind == CODEC_AAC) n = "OMX.Husk.audio.decoder.aac";
    else if (c->kind == CODEC_MP3) n = "OMX.Husk.audio.decoder.mp3";
    *out_name = strdup(n);
    return AMEDIA_OK;
}

void tl_AMediaCodec_releaseName(void *vc, char *name)
{
    (void)vc;
    free(name);
}

int tl_AMediaCodec_setOutputSurface(void *vc, void *surface)
{
    (void)vc; (void)surface;
    return AMEDIA_OK;
}

int tl_AMediaCodec_setParameters(void *vc, const void *params)
{
    (void)vc; (void)params;
    return AMEDIA_OK;
}

int tl_AMediaCodec_signalEndOfInputStream(void *vc)
{
    (void)vc;
    return AMEDIA_OK;
}

int tl_AMediaCodec_setAsyncNotifyCallback(void *vc, void *callback, void *userdata)
{
    (void)vc; (void)callback; (void)userdata;
    return AMEDIA_OK;
}
