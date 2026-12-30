#include "media_shim.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_last_err[512] = "";

static void set_err(const char *msg) {
    if (msg == NULL) {
        g_last_err[0] = '\0';
        return;
    }
    snprintf(g_last_err, sizeof(g_last_err), "%s", msg);
}

static void set_av_err(const char *prefix, int errnum) {
    char avbuf[256] = "";
    av_strerror(errnum, avbuf, sizeof(avbuf));
    snprintf(g_last_err, sizeof(g_last_err), "%s: %s", prefix, avbuf);
}

static void copy_cstr(char *dst, size_t cap, const char *src) {
    if (cap == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", src);
}

void kmed_versions(char *buf, size_t cap) {
    unsigned vf = avformat_version();
    unsigned vc = avcodec_version();
    unsigned vu = avutil_version();
    snprintf(
        buf, cap,
        "avformat=%u.%u.%u avcodec=%u.%u.%u avutil=%u.%u.%u",
        AV_VERSION_MAJOR(vf), AV_VERSION_MINOR(vf), AV_VERSION_MICRO(vf),
        AV_VERSION_MAJOR(vc), AV_VERSION_MINOR(vc), AV_VERSION_MICRO(vc),
        AV_VERSION_MAJOR(vu), AV_VERSION_MINOR(vu), AV_VERSION_MICRO(vu)
    );
}

const char *kmed_last_error(void) {
    return g_last_err;
}

void kmed_set_log_quiet(bool quiet) {
    av_log_set_level(quiet ? AV_LOG_QUIET : AV_LOG_WARNING);
}

struct kmed_probe {
    AVFormatContext *fmt;
};

kmed_probe *kmed_probe_open(const char *path, kmed_probe_header *hdr) {
    AVFormatContext *fmt = NULL;
    int ret = avformat_open_input(&fmt, path, NULL, NULL);
    if (ret < 0) {
        set_av_err("failed to open media", ret);
        return NULL;
    }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0) {
        set_av_err("failed to find stream info", ret);
        avformat_close_input(&fmt);
        return NULL;
    }
    if (hdr != NULL) {
        memset(hdr, 0, sizeof(*hdr));
        copy_cstr(hdr->format_name, sizeof(hdr->format_name), fmt->iformat ? fmt->iformat->name : "");
        hdr->duration_sec = fmt->duration != AV_NOPTS_VALUE ? (double)fmt->duration / (double)AV_TIME_BASE : 0.0;
        hdr->bit_rate = fmt->bit_rate;
        hdr->stream_count = (int32_t)fmt->nb_streams;
    }
    kmed_probe *p = (kmed_probe *)calloc(1, sizeof(kmed_probe));
    if (p == NULL) {
        avformat_close_input(&fmt);
        set_err("out of memory");
        return NULL;
    }
    p->fmt = fmt;
    return p;
}

bool kmed_probe_stream(kmed_probe *p, int32_t idx, kmed_stream_info *out) {
    if (p == NULL || out == NULL || idx < 0 || (unsigned)idx >= p->fmt->nb_streams) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    AVStream *st = p->fmt->streams[idx];
    AVCodecParameters *par = st->codecpar;
    out->index = idx;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) out->media_type = 0;
    else if (par->codec_type == AVMEDIA_TYPE_AUDIO) out->media_type = 1;
    else if (par->codec_type == AVMEDIA_TYPE_SUBTITLE) out->media_type = 2;
    else out->media_type = 3;

    const AVCodecDescriptor *desc = avcodec_descriptor_get(par->codec_id);
    copy_cstr(out->codec_name, sizeof(out->codec_name), desc ? desc->name : "unknown");
    out->width = par->width;
    out->height = par->height;
    if (st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0) {
        out->fps = av_q2d(st->avg_frame_rate);
    } else if (st->r_frame_rate.den > 0 && st->r_frame_rate.num > 0) {
        out->fps = av_q2d(st->r_frame_rate);
    }
    out->sample_rate = par->sample_rate;
    out->channels = par->ch_layout.nb_channels;
    out->bit_rate = par->bit_rate;
    if (st->duration != AV_NOPTS_VALUE) {
        out->duration_sec = (double)st->duration * av_q2d(st->time_base);
    } else if (p->fmt->duration != AV_NOPTS_VALUE) {
        out->duration_sec = (double)p->fmt->duration / (double)AV_TIME_BASE;
    }
    return true;
}

void kmed_probe_close(kmed_probe *p) {
    if (p == NULL) return;
    if (p->fmt != NULL) avformat_close_input(&p->fmt);
    free(p);
}

struct kmed_video_reader {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    struct SwsContext *sws;
    AVPacket *pkt;
    AVFrame *frame;
    int stream_idx;
    int out_w;
    int out_h;
    bool eof_sent;
    char codec_name[64];
};

kmed_video_reader *kmed_vreader_open(const char *path, int32_t out_w, int32_t out_h) {
    AVFormatContext *fmt = NULL;
    int ret = avformat_open_input(&fmt, path, NULL, NULL);
    if (ret < 0) {
        set_av_err("failed to open video", ret);
        return NULL;
    }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0) {
        set_av_err("failed to read stream info", ret);
        avformat_close_input(&fmt);
        return NULL;
    }
    int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (vidx < 0) {
        set_err("no video stream found");
        avformat_close_input(&fmt);
        return NULL;
    }
    AVStream *st = fmt->streams[vidx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (codec == NULL) {
        set_err("no decoder available for video codec");
        avformat_close_input(&fmt);
        return NULL;
    }
    AVCodecContext *dec = avcodec_alloc_context3(codec);
    if (dec == NULL) {
        set_err("out of memory allocating decoder");
        avformat_close_input(&fmt);
        return NULL;
    }
    ret = avcodec_parameters_to_context(dec, st->codecpar);
    if (ret < 0 || (ret = avcodec_open2(dec, codec, NULL)) < 0) {
        set_av_err("failed to open video decoder", ret);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return NULL;
    }

    int tw = out_w > 0 ? out_w : dec->width;
    int th = out_h > 0 ? out_h : dec->height;
    kmed_video_reader *r = (kmed_video_reader *)calloc(1, sizeof(kmed_video_reader));
    if (r == NULL) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        set_err("out of memory");
        return NULL;
    }
    r->fmt = fmt;
    r->dec = dec;
    r->stream_idx = vidx;
    r->out_w = tw;
    r->out_h = th;
    r->pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    copy_cstr(r->codec_name, sizeof(r->codec_name), codec->name);
    return r;
}

void kmed_vreader_close(kmed_video_reader *r) {
    if (r == NULL) return;
    if (r->sws != NULL) sws_freeContext(r->sws);
    if (r->frame != NULL) av_frame_free(&r->frame);
    if (r->pkt != NULL) av_packet_free(&r->pkt);
    if (r->dec != NULL) avcodec_free_context(&r->dec);
    if (r->fmt != NULL) avformat_close_input(&r->fmt);
    free(r);
}

int32_t kmed_vreader_width(kmed_video_reader *r) { return r ? r->out_w : 0; }
int32_t kmed_vreader_height(kmed_video_reader *r) { return r ? r->out_h : 0; }
const char *kmed_vreader_codec(kmed_video_reader *r) { return r ? r->codec_name : ""; }

double kmed_vreader_fps(kmed_video_reader *r) {
    if (r == NULL) return 0.0;
    AVStream *st = r->fmt->streams[r->stream_idx];
    if (st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0) return av_q2d(st->avg_frame_rate);
    if (st->r_frame_rate.den > 0 && st->r_frame_rate.num > 0) return av_q2d(st->r_frame_rate);
    return 0.0;
}

double kmed_vreader_duration(kmed_video_reader *r) {
    if (r == NULL) return 0.0;
    AVStream *st = r->fmt->streams[r->stream_idx];
    if (st->duration != AV_NOPTS_VALUE) return (double)st->duration * av_q2d(st->time_base);
    if (r->fmt->duration != AV_NOPTS_VALUE) return (double)r->fmt->duration / (double)AV_TIME_BASE;
    return 0.0;
}

bool kmed_vreader_seek(kmed_video_reader *r, double sec) {
    if (r == NULL) return false;
    if (sec < 0.0) sec = 0.0;
    int64_t ts = (int64_t)(sec * (double)AV_TIME_BASE);
    int ret = av_seek_frame(r->fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
    if (ret < 0) {
        set_av_err("seek failed", ret);
        return false;
    }
    avcodec_flush_buffers(r->dec);
    r->eof_sent = false;
    return true;
}

int32_t kmed_vreader_next(kmed_video_reader *r, uint8_t *rgba_out, size_t rgba_cap, double *pts_sec) {
    if (r == NULL || rgba_out == NULL) {
        set_err("invalid reader or buffer");
        return -1;
    }
    size_t need = (size_t)r->out_w * (size_t)r->out_h * 4;
    if (rgba_cap < need) {
        set_err("output RGBA buffer too small");
        return -1;
    }

    while (1) {
        int ret = avcodec_receive_frame(r->dec, r->frame);
        if (ret == 0) {
            if (r->sws == NULL) {
                r->sws = sws_getContext(
                    r->frame->width, r->frame->height, (enum AVPixelFormat)r->frame->format,
                    r->out_w, r->out_h, AV_PIX_FMT_RGBA,
                    SWS_BILINEAR, NULL, NULL, NULL
                );
                if (r->sws == NULL) {
                    set_err("failed to create swscale context");
                    return -1;
                }
            }
            uint8_t *dst_data[4] = {rgba_out, NULL, NULL, NULL};
            int dst_linesize[4] = {r->out_w * 4, 0, 0, 0};
            sws_scale(
                r->sws,
                (const uint8_t *const *)r->frame->data,
                r->frame->linesize,
                0,
                r->frame->height,
                dst_data,
                dst_linesize
            );
            AVStream *st = r->fmt->streams[r->stream_idx];
            int64_t pts = r->frame->best_effort_timestamp;
            if (pts_sec != NULL) {
                *pts_sec = pts != AV_NOPTS_VALUE ? (double)pts * av_q2d(st->time_base) : 0.0;
            }
            av_frame_unref(r->frame);
            return 1;
        }
        if (ret == AVERROR_EOF) {
            return 0;
        }
        if (ret != AVERROR(EAGAIN)) {
            set_av_err("video decode error", ret);
            return -1;
        }

        if (r->eof_sent) {
            return 0;
        }

        int got_pkt = 0;
        while ((ret = av_read_frame(r->fmt, r->pkt)) >= 0) {
            if (r->pkt->stream_index == r->stream_idx) {
                ret = avcodec_send_packet(r->dec, r->pkt);
                av_packet_unref(r->pkt);
                if (ret < 0 && ret != AVERROR(EAGAIN)) {
                    set_av_err("send packet failed", ret);
                    return -1;
                }
                got_pkt = 1;
                break;
            }
            av_packet_unref(r->pkt);
        }
        if (!got_pkt) {
            r->eof_sent = true;
            avcodec_send_packet(r->dec, NULL);
        }
    }
}

struct kmed_audio_reader {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    SwrContext *swr;
    AVPacket *pkt;
    AVFrame *frame;
    int stream_idx;
    int out_rate;
    int out_channels;
    bool eof_sent;
    char codec_name[64];
};

kmed_audio_reader *kmed_areader_open(const char *path, int32_t target_rate, int32_t target_channels) {
    AVFormatContext *fmt = NULL;
    int ret = avformat_open_input(&fmt, path, NULL, NULL);
    if (ret < 0) {
        set_av_err("failed to open audio", ret);
        return NULL;
    }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0) {
        set_av_err("failed to read audio stream info", ret);
        avformat_close_input(&fmt);
        return NULL;
    }
    int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (aidx < 0) {
        set_err("no audio stream found");
        avformat_close_input(&fmt);
        return NULL;
    }
    AVStream *st = fmt->streams[aidx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (codec == NULL) {
        set_err("no decoder available for audio codec");
        avformat_close_input(&fmt);
        return NULL;
    }
    AVCodecContext *dec = avcodec_alloc_context3(codec);
    if (dec == NULL) {
        avformat_close_input(&fmt);
        set_err("out of memory");
        return NULL;
    }
    ret = avcodec_parameters_to_context(dec, st->codecpar);
    if (ret < 0 || (ret = avcodec_open2(dec, codec, NULL)) < 0) {
        set_av_err("failed to open audio decoder", ret);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return NULL;
    }

    int out_rate = target_rate > 0 ? target_rate : dec->sample_rate;
    int out_ch = target_channels > 0 ? target_channels : dec->ch_layout.nb_channels;
    AVChannelLayout out_layout = {0};
    av_channel_layout_default(&out_layout, out_ch);

    SwrContext *swr = NULL;
    ret = swr_alloc_set_opts2(
        &swr,
        &out_layout, AV_SAMPLE_FMT_FLT, out_rate,
        &dec->ch_layout, dec->sample_fmt, dec->sample_rate,
        0, NULL
    );
    av_channel_layout_uninit(&out_layout);
    if (ret < 0 || (ret = swr_init(swr)) < 0) {
        set_av_err("failed to init audio resampler", ret);
        if (swr != NULL) swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return NULL;
    }

    kmed_audio_reader *r = (kmed_audio_reader *)calloc(1, sizeof(kmed_audio_reader));
    if (r == NULL) {
        swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        set_err("out of memory");
        return NULL;
    }
    r->fmt = fmt;
    r->dec = dec;
    r->swr = swr;
    r->stream_idx = aidx;
    r->out_rate = out_rate;
    r->out_channels = out_ch;
    r->pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    copy_cstr(r->codec_name, sizeof(r->codec_name), codec->name);
    return r;
}

void kmed_areader_close(kmed_audio_reader *r) {
    if (r == NULL) return;
    if (r->swr != NULL) swr_free(&r->swr);
    if (r->frame != NULL) av_frame_free(&r->frame);
    if (r->pkt != NULL) av_packet_free(&r->pkt);
    if (r->dec != NULL) avcodec_free_context(&r->dec);
    if (r->fmt != NULL) avformat_close_input(&r->fmt);
    free(r);
}

int32_t kmed_areader_sample_rate(kmed_audio_reader *r) { return r ? r->out_rate : 0; }
int32_t kmed_areader_channels(kmed_audio_reader *r) { return r ? r->out_channels : 0; }
const char *kmed_areader_codec(kmed_audio_reader *r) { return r ? r->codec_name : ""; }

double kmed_areader_duration(kmed_audio_reader *r) {
    if (r == NULL) return 0.0;
    AVStream *st = r->fmt->streams[r->stream_idx];
    if (st->duration != AV_NOPTS_VALUE) return (double)st->duration * av_q2d(st->time_base);
    if (r->fmt->duration != AV_NOPTS_VALUE) return (double)r->fmt->duration / (double)AV_TIME_BASE;
    return 0.0;
}

int32_t kmed_areader_next(kmed_audio_reader *r, float **out_samples) {
    if (r == NULL || out_samples == NULL) return -1;
    *out_samples = NULL;

    while (1) {
        int ret = avcodec_receive_frame(r->dec, r->frame);
        if (ret == 0) {
            int64_t delay = swr_get_delay(r->swr, r->dec->sample_rate);
            int max_out = (int)av_rescale_rnd(
                delay + r->frame->nb_samples, r->out_rate, r->dec->sample_rate, AV_ROUND_UP
            );
            if (max_out < 1) max_out = 1;
            float *buf = (float *)malloc((size_t)max_out * (size_t)r->out_channels * sizeof(float));
            if (buf == NULL) {
                av_frame_unref(r->frame);
                set_err("out of memory");
                return -1;
            }
            uint8_t *out_planes[1] = {(uint8_t *)buf};
            int converted = swr_convert(
                r->swr,
                out_planes,
                max_out,
                (const uint8_t **)r->frame->extended_data,
                r->frame->nb_samples
            );
            av_frame_unref(r->frame);
            if (converted < 0) {
                free(buf);
                set_av_err("audio resample error", converted);
                return -1;
            }
            if (converted == 0) {
                free(buf);
                continue;
            }
            *out_samples = buf;
            return converted * r->out_channels;
        }
        if (ret == AVERROR_EOF) {
            /* Flush any remaining samples in swr */
            int max_out = (int)swr_get_out_samples(r->swr, 0);
            if (max_out > 0) {
                float *buf = (float *)malloc((size_t)max_out * (size_t)r->out_channels * sizeof(float));
                if (buf != NULL) {
                    uint8_t *out_planes[1] = {(uint8_t *)buf};
                    int got = swr_convert(r->swr, out_planes, max_out, NULL, 0);
                    if (got > 0) {
                        *out_samples = buf;
                        return got * r->out_channels;
                    }
                    free(buf);
                }
            }
            return 0;
        }
        if (ret != AVERROR(EAGAIN)) {
            set_av_err("audio decode error", ret);
            return -1;
        }
        if (r->eof_sent) return 0;

        int got_pkt = 0;
        while ((ret = av_read_frame(r->fmt, r->pkt)) >= 0) {
            if (r->pkt->stream_index == r->stream_idx) {
                ret = avcodec_send_packet(r->dec, r->pkt);
                av_packet_unref(r->pkt);
                if (ret < 0 && ret != AVERROR(EAGAIN)) {
                    set_av_err("audio send packet failed", ret);
                    return -1;
                }
                got_pkt = 1;
                break;
            }
            av_packet_unref(r->pkt);
        }
        if (!got_pkt) {
            r->eof_sent = true;
            avcodec_send_packet(r->dec, NULL);
        }
    }
}

void kmed_free_floats(float *ptr) {
    if (ptr != NULL) free(ptr);
}

float kmed_get_float(const float *arr, size_t idx) {
    return arr ? arr[idx] : 0.0f;
}

struct kmed_video_writer {
    AVFormatContext *fmt;
    AVStream *stream;
    AVCodecContext *enc;
    struct SwsContext *sws;
    AVFrame *frame;
    AVPacket *pkt;
    int width;
    int height;
    int64_t next_pts;
    bool finished;
};

static bool drain_writer_packets(kmed_video_writer *w) {
    while (1) {
        int ret = avcodec_receive_packet(w->enc, w->pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return true;
        }
        if (ret < 0) {
            set_av_err("encode receive packet failed", ret);
            return false;
        }
        av_packet_rescale_ts(w->pkt, w->enc->time_base, w->stream->time_base);
        w->pkt->stream_index = w->stream->index;
        ret = av_interleaved_write_frame(w->fmt, w->pkt);
        av_packet_unref(w->pkt);
        if (ret < 0) {
            set_av_err("write packet failed", ret);
            return false;
        }
    }
}

kmed_video_writer *kmed_vwriter_create(
    const char *path,
    const char *codec_name,
    int32_t width,
    int32_t height,
    int32_t fps,
    int64_t bit_rate,
    int32_t gop_size
) {
    if (width <= 0 || height <= 0 || fps <= 0) {
        set_err("width, height, and fps must be positive");
        return NULL;
    }

    AVFormatContext *fmt = NULL;
    int ret = avformat_alloc_output_context2(&fmt, NULL, NULL, path);
    if (ret < 0 || fmt == NULL) {
        set_av_err("could not allocate output format context", ret);
        return NULL;
    }

    const AVCodec *codec = NULL;
    if (codec_name != NULL && codec_name[0] != '\0') {
        codec = avcodec_find_encoder_by_name(codec_name);
    }
    if (codec == NULL) {
        codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    }
    if (codec == NULL) {
        codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    }
    if (codec == NULL) {
        set_err("no video encoder found");
        avformat_free_context(fmt);
        return NULL;
    }

    AVStream *st = avformat_new_stream(fmt, NULL);
    if (st == NULL) {
        set_err("failed to create output stream");
        avformat_free_context(fmt);
        return NULL;
    }

    AVCodecContext *enc = avcodec_alloc_context3(codec);
    if (enc == NULL) {
        set_err("failed to allocate encoder context");
        avformat_free_context(fmt);
        return NULL;
    }
    enc->width = width;
    enc->height = height;
    enc->time_base = (AVRational){1, fps};
    enc->framerate = (AVRational){fps, 1};
    enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->bit_rate = bit_rate > 0 ? bit_rate : 1000000;
    enc->gop_size = gop_size > 0 ? gop_size : 12;
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) {
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    ret = avcodec_open2(enc, codec, NULL);
    if (ret < 0) {
        set_av_err("failed to open video encoder", ret);
        avcodec_free_context(&enc);
        avformat_free_context(fmt);
        return NULL;
    }

    ret = avcodec_parameters_from_context(st->codecpar, enc);
    if (ret < 0) {
        set_av_err("failed to copy encoder params", ret);
        avcodec_free_context(&enc);
        avformat_free_context(fmt);
        return NULL;
    }
    st->time_base = enc->time_base;
    st->avg_frame_rate = enc->framerate;

    if (!(fmt->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&fmt->pb, path, AVIO_FLAG_WRITE);
        if (ret < 0) {
            set_av_err("failed to open output video file", ret);
            avcodec_free_context(&enc);
            avformat_free_context(fmt);
            return NULL;
        }
    }

    ret = avformat_write_header(fmt, NULL);
    if (ret < 0) {
        set_av_err("failed to write video header", ret);
        if (!(fmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&fmt->pb);
        avcodec_free_context(&enc);
        avformat_free_context(fmt);
        return NULL;
    }

    AVFrame *frame = av_frame_alloc();
    frame->format = enc->pix_fmt;
    frame->width = width;
    frame->height = height;
    ret = av_frame_get_buffer(frame, 0);
    if (ret < 0) {
        set_av_err("failed to allocate video frame buffer", ret);
        av_frame_free(&frame);
        if (!(fmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&fmt->pb);
        avcodec_free_context(&enc);
        avformat_free_context(fmt);
        return NULL;
    }

    struct SwsContext *sws = sws_getContext(
        width, height, AV_PIX_FMT_RGBA,
        width, height, enc->pix_fmt,
        SWS_BILINEAR, NULL, NULL, NULL
    );

    kmed_video_writer *w = (kmed_video_writer *)calloc(1, sizeof(kmed_video_writer));
    w->fmt = fmt;
    w->stream = st;
    w->enc = enc;
    w->sws = sws;
    w->frame = frame;
    w->pkt = av_packet_alloc();
    w->width = width;
    w->height = height;
    return w;
}

bool kmed_vwriter_write_rgba(kmed_video_writer *w, const uint8_t *rgba, size_t len) {
    if (w == NULL || w->finished) {
        set_err("video writer is closed or already finished");
        return false;
    }
    size_t need = (size_t)w->width * (size_t)w->height * 4;
    if (len != need) {
        set_err("RGBA frame byte length does not match width * height * 4");
        return false;
    }
    int ret = av_frame_make_writable(w->frame);
    if (ret < 0) {
        set_av_err("frame not writable", ret);
        return false;
    }
    const uint8_t *src_planes[4] = {rgba, NULL, NULL, NULL};
    int src_linesize[4] = {w->width * 4, 0, 0, 0};
    sws_scale(w->sws, src_planes, src_linesize, 0, w->height, w->frame->data, w->frame->linesize);
    w->frame->pts = w->next_pts++;
    w->frame->duration = 1;
    ret = avcodec_send_frame(w->enc, w->frame);
    if (ret < 0) {
        set_av_err("send frame failed", ret);
        return false;
    }
    return drain_writer_packets(w);
}

bool kmed_vwriter_finish(kmed_video_writer *w) {
    if (w == NULL) return false;
    if (w->finished) return true;
    w->finished = true;
    avcodec_send_frame(w->enc, NULL);
    if (!drain_writer_packets(w)) return false;
    int ret = av_write_trailer(w->fmt);
    if (ret < 0) {
        set_av_err("write trailer failed", ret);
        return false;
    }
    return true;
}

void kmed_vwriter_close(kmed_video_writer *w) {
    if (w == NULL) return;
    if (!w->finished) {
        kmed_vwriter_finish(w);
    }
    if (w->sws != NULL) sws_freeContext(w->sws);
    if (w->frame != NULL) av_frame_free(&w->frame);
    if (w->pkt != NULL) av_packet_free(&w->pkt);
    if (w->enc != NULL) avcodec_free_context(&w->enc);
    if (w->fmt != NULL) {
        if (!(w->fmt->oformat->flags & AVFMT_NOFILE) && w->fmt->pb != NULL) {
            avio_closep(&w->fmt->pb);
        }
        avformat_free_context(w->fmt);
    }
    free(w);
}

bool kmed_remux(const char *src_path, const char *dst_path) {
    AVFormatContext *in_fmt = NULL;
    AVFormatContext *out_fmt = NULL;
    AVPacket *pkt = NULL;
    int *stream_map = NULL;
    bool ok = false;

    int ret = avformat_open_input(&in_fmt, src_path, NULL, NULL);
    if (ret < 0) {
        set_av_err("remux open input failed", ret);
        goto cleanup;
    }
    ret = avformat_find_stream_info(in_fmt, NULL);
    if (ret < 0) {
        set_av_err("remux find stream info failed", ret);
        goto cleanup;
    }
    ret = avformat_alloc_output_context2(&out_fmt, NULL, NULL, dst_path);
    if (ret < 0 || out_fmt == NULL) {
        set_av_err("remux alloc output failed", ret);
        goto cleanup;
    }

    stream_map = (int *)calloc(in_fmt->nb_streams, sizeof(int));
    int out_idx = 0;
    for (unsigned i = 0; i < in_fmt->nb_streams; i++) {
        AVStream *in_st = in_fmt->streams[i];
        enum AVMediaType t = in_st->codecpar->codec_type;
        if (t != AVMEDIA_TYPE_VIDEO && t != AVMEDIA_TYPE_AUDIO && t != AVMEDIA_TYPE_SUBTITLE) {
            stream_map[i] = -1;
            continue;
        }
        AVStream *out_st = avformat_new_stream(out_fmt, NULL);
        if (out_st == NULL) {
            set_err("remux failed to create output stream");
            goto cleanup;
        }
        ret = avcodec_parameters_copy(out_st->codecpar, in_st->codecpar);
        if (ret < 0) {
            set_av_err("remux copy codec params failed", ret);
            goto cleanup;
        }
        out_st->codecpar->codec_tag = 0;
        stream_map[i] = out_idx++;
    }

    if (!(out_fmt->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&out_fmt->pb, dst_path, AVIO_FLAG_WRITE);
        if (ret < 0) {
            set_av_err("remux open output file failed", ret);
            goto cleanup;
        }
    }
    ret = avformat_write_header(out_fmt, NULL);
    if (ret < 0) {
        set_av_err("remux write header failed", ret);
        goto cleanup;
    }

    pkt = av_packet_alloc();
    while (av_read_frame(in_fmt, pkt) >= 0) {
        int mapped = stream_map[pkt->stream_index];
        if (mapped < 0) {
            av_packet_unref(pkt);
            continue;
        }
        AVStream *in_st = in_fmt->streams[pkt->stream_index];
        AVStream *out_st = out_fmt->streams[mapped];
        pkt->stream_index = mapped;
        av_packet_rescale_ts(pkt, in_st->time_base, out_st->time_base);
        pkt->pos = -1;
        ret = av_interleaved_write_frame(out_fmt, pkt);
        av_packet_unref(pkt);
        if (ret < 0) {
            set_av_err("remux write packet failed", ret);
            goto cleanup;
        }
    }

    ret = av_write_trailer(out_fmt);
    if (ret < 0) {
        set_av_err("remux write trailer failed", ret);
        goto cleanup;
    }
    ok = true;

cleanup:
    if (pkt != NULL) av_packet_free(&pkt);
    if (stream_map != NULL) free(stream_map);
    if (out_fmt != NULL) {
        if (!(out_fmt->oformat->flags & AVFMT_NOFILE) && out_fmt->pb != NULL) {
            avio_closep(&out_fmt->pb);
        }
        avformat_free_context(out_fmt);
    }
    if (in_fmt != NULL) avformat_close_input(&in_fmt);
    return ok;
}

static void write_u16_le(FILE *f, uint16_t v) {
    uint8_t b[2] = {(uint8_t)(v & 0xff), (uint8_t)((v >> 8) & 0xff)};
    fwrite(b, 1, 2, f);
}

static void write_u32_le(FILE *f, uint32_t v) {
    uint8_t b[4] = {
        (uint8_t)(v & 0xff),
        (uint8_t)((v >> 8) & 0xff),
        (uint8_t)((v >> 16) & 0xff),
        (uint8_t)((v >> 24) & 0xff)
    };
    fwrite(b, 1, 4, f);
}

bool kmed_write_wav_f32(
    const char *path,
    int32_t sample_rate,
    int32_t channels,
    const float *samples,
    size_t sample_count
) {
    if (sample_rate <= 0 || channels <= 0) {
        set_err("sample_rate and channels must be positive");
        return false;
    }
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        set_err("failed to open WAV file for writing");
        return false;
    }
    uint32_t data_bytes = (uint32_t)(sample_count * 2);
    uint32_t riff_size = 36 + data_bytes;
    uint16_t block_align = (uint16_t)(channels * 2);
    uint32_t byte_rate = (uint32_t)sample_rate * block_align;

    fwrite("RIFF", 1, 4, f);
    write_u32_le(f, riff_size);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    write_u32_le(f, 16);
    write_u16_le(f, 1); /* PCM */
    write_u16_le(f, (uint16_t)channels);
    write_u32_le(f, (uint32_t)sample_rate);
    write_u32_le(f, byte_rate);
    write_u16_le(f, block_align);
    write_u16_le(f, 16); /* bits per sample */
    fwrite("data", 1, 4, f);
    write_u32_le(f, data_bytes);

    for (size_t i = 0; i < sample_count; i++) {
        float s = samples[i];
        if (s > 1.0f) s = 1.0f;
        if (s < -1.0f) s = -1.0f;
        int16_t pcm = (int16_t)(s * 32767.0f);
        write_u16_le(f, (uint16_t)pcm);
    }
    fclose(f);
    return true;
}
