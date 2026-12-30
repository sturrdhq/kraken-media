#ifndef KRAKEN_MEDIA_SHIM_H
#define KRAKEN_MEDIA_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct kmed_probe kmed_probe;
typedef struct kmed_video_reader kmed_video_reader;
typedef struct kmed_audio_reader kmed_audio_reader;
typedef struct kmed_video_writer kmed_video_writer;

typedef struct {
    int32_t index;
    int32_t media_type; /* 0=video, 1=audio, 2=subtitle, 3=other */
    char codec_name[64];
    int32_t width;
    int32_t height;
    double fps;
    int32_t sample_rate;
    int32_t channels;
    int64_t bit_rate;
    double duration_sec;
} kmed_stream_info;

typedef struct {
    char format_name[128];
    double duration_sec;
    int64_t bit_rate;
    int32_t stream_count;
} kmed_probe_header;

/* Library version info & last error */
void kmed_versions(char *buf, size_t cap);
const char *kmed_last_error(void);
void kmed_set_log_quiet(bool quiet);

/* Probing */
kmed_probe *kmed_probe_open(const char *path, kmed_probe_header *hdr);
bool kmed_probe_stream(kmed_probe *p, int32_t idx, kmed_stream_info *out);
void kmed_probe_close(kmed_probe *p);

/* Streaming video decoder (RGBA8 output with optional swscale target size) */
kmed_video_reader *kmed_vreader_open(const char *path, int32_t out_w, int32_t out_h);
void kmed_vreader_close(kmed_video_reader *r);
int32_t kmed_vreader_width(kmed_video_reader *r);
int32_t kmed_vreader_height(kmed_video_reader *r);
double kmed_vreader_fps(kmed_video_reader *r);
double kmed_vreader_duration(kmed_video_reader *r);
const char *kmed_vreader_codec(kmed_video_reader *r);
bool kmed_vreader_seek(kmed_video_reader *r, double sec);
/* Returns: 1 = frame decoded, 0 = EOF, -1 = error */
int32_t kmed_vreader_next(kmed_video_reader *r, uint8_t *rgba_out, size_t rgba_cap, double *pts_sec);

/* Streaming audio decoder (interleaved float32 PCM via libswresample) */
kmed_audio_reader *kmed_areader_open(const char *path, int32_t target_rate, int32_t target_channels);
void kmed_areader_close(kmed_audio_reader *r);
int32_t kmed_areader_sample_rate(kmed_audio_reader *r);
int32_t kmed_areader_channels(kmed_audio_reader *r);
double kmed_areader_duration(kmed_audio_reader *r);
const char *kmed_areader_codec(kmed_audio_reader *r);
/* Returns: >0 = floats written (allocated buffer, free with kmed_free_floats), 0 = EOF, -1 = error */
int32_t kmed_areader_next(kmed_audio_reader *r, float **out_samples);
void kmed_free_floats(float *ptr);
float kmed_get_float(const float *arr, size_t idx);

/* Video encoder (RGBA8 frames -> MP4 / MKV / AVI / MOV via libswscale + libavcodec + libavformat) */
kmed_video_writer *kmed_vwriter_create(
    const char *path,
    const char *codec_name,
    int32_t width,
    int32_t height,
    int32_t fps,
    int64_t bit_rate,
    int32_t gop_size
);
bool kmed_vwriter_write_rgba(kmed_video_writer *w, const uint8_t *rgba, size_t len);
bool kmed_vwriter_finish(kmed_video_writer *w);
void kmed_vwriter_close(kmed_video_writer *w);

/* Lossless container remuxing (packet stream copy without re-encoding) */
bool kmed_remux(const char *src_path, const char *dst_path);

/* Standard PCM WAV audio writer (zero codec compatibility issues across all players) */
bool kmed_write_wav_f32(
    const char *path,
    int32_t sample_rate,
    int32_t channels,
    const float *samples,
    size_t sample_count
);

#endif
