#include "media_shim.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* More pixels than this in a frame are refused. It is more than three times a frame in 8K. */
#define MOST_PIXELS 100000000
#define MOST_CHANNELS 64
#define MOST_RATE 768000

/* These formats have all they need in the file itself. Others, such as playlists and `concat`, name further files or
 * addresses, and a file from a stranger could make FFmpeg read those. */
#define FORMATS "mov,mp4,m4a,3gp,matroska,webm,avi,mpegts,mpeg,mpegvideo,m4v,flv,asf,ogg,wav,w64,mp3,aac,flac,aiff,caf,au," \
                "gif,h264,hevc,av1,obu,ivf,amr,ac3,eac3,dts,mxf,nut,rm,wv,tta,ape,y4m,yuv4mpegpipe,apng"

/* Each thread has its own, so that two tasks don't get the error of each other. */
static _Thread_local char g_last_err[512] = "";

static void set_err(const char *msg) {
    if (msg == NULL) {
        g_last_err[0] = '\0';
        return;
    }
    snprintf(g_last_err, sizeof(g_last_err), "%s", msg);
}

static void set_av_err(const char *prefix, int errnum) {
    if (errnum == 0) {
        snprintf(g_last_err, sizeof(g_last_err), "%s", prefix);
        return;
    }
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

/* `file:` in front, so that a path is never taken for an address such as `http://` or `concat:`. */
static char *file_url(const char *path) {
    size_t n = strlen(path);
    char *url = (char *)malloc(n + 6);
    if (url == NULL) {
        set_err("out of memory");
        return NULL;
    }
    memcpy(url, "file:", 5);
    memcpy(url + 5, path, n + 1);
    return url;
}

/* A file that is being written. It has a name of its own beside the one that it gets in the end, so that an error never costs
 * the file that was there before, and nobody ever finds half a file under the right name. */
typedef struct {
    char *target;
    /* NULL if it is written directly: to a pipe or a device, or if no new file can be made in the folder. */
    char *part;
    /* It is written directly, and it wasn't there before. So it goes away again if it doesn't get whole. */
    bool is_new;
} new_file;

static bool make_part(new_file *f, const struct stat *old) {
    static _Atomic unsigned number = 0;
    size_t room = strlen(f->target) + 48;
    char *part = (char *)malloc(room);
    if (part == NULL) return false;
    for (int i = 0; i < 100; i++) {
        snprintf(part, room, "%s.%ld-%u.part", f->target, (long)getpid(), number++);
        int fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0 && errno == EEXIST) continue;
        if (fd < 0) break;
        if (old != NULL) fchmod(fd, old->st_mode & 07777);
        close(fd);
        f->part = part;
        return true;
    }
    free(part);
    return false;
}

static int new_file_open(new_file *f, AVIOContext **pb, const char *path) {
    struct stat old, link;
    bool is_there = stat(path, &old) == 0;
    /* A link to a file that isn't there yet stays a link, and the file is made behind it. */
    bool is_link = !is_there && lstat(path, &link) == 0;
    /* A file that can't be changed stays as it is. */
    if (is_there && access(path, W_OK) != 0) return AVERROR(errno);
    /* If the name is a link, the file behind it gets replaced, and not the link. */
    f->target = is_there ? realpath(path, NULL) : strdup(path);
    if (f->target == NULL) return AVERROR(errno);
    if (!is_link && (!is_there || S_ISREG(old.st_mode))) make_part(f, is_there ? &old : NULL);
    char *url = file_url(f->part != NULL ? f->part : f->target);
    if (url == NULL) return AVERROR(ENOMEM);
    int ret = avio_open(pb, url, AVIO_FLAG_WRITE);
    free(url);
    f->is_new = ret >= 0 && f->part == NULL && !is_there;
    /* Now it has a path of its own, which isn't the one of the link. */
    char *behind = f->is_new && is_link ? realpath(path, NULL) : NULL;
    if (behind != NULL) {
        free(f->target);
        f->target = behind;
    }
    return ret;
}

/* Pictures are the formats of FFmpeg that open their files themselves, one for each frame. With a single name, each of them would
 * be written over the one before, and over a picture that was there already. */
static bool is_one_picture(const AVFormatContext *fmt, const char *path) {
    return strncmp(fmt->oformat->name, "image2", 6) == 0 && av_filename_number_test(path) != 1;
}

static const char ONE_PICTURE[] = "a video can't go into one picture, so the name needs a number in it, such as frame-%04d.png";

/* Ends it. Without `is_whole`, the file that was there before stays. */
static int new_file_end(new_file *f, bool is_whole) {
    int ret = 0;
    if (f->part != NULL) {
        if (!is_whole) unlink(f->part);
        else if (rename(f->part, f->target) != 0) {
            ret = AVERROR(errno);
            unlink(f->part);
        }
    } else if (f->is_new && !is_whole) {
        unlink(f->target);
    }
    f->is_new = false;
    free(f->part);
    free(f->target);
    f->part = NULL;
    f->target = NULL;
    return ret;
}

/* Opens a file and reads what is in it. */
static AVFormatContext *open_input(const char *path, const char *failed) {
    char *url = file_url(path);
    if (url == NULL) return NULL;
    AVDictionary *options = NULL;
    av_dict_set(&options, "protocol_whitelist", "file", 0);
    av_dict_set(&options, "format_whitelist", FORMATS, 0);
    AVFormatContext *fmt = NULL;
    int ret = avformat_open_input(&fmt, url, NULL, &options);
    av_dict_free(&options);
    free(url);
    if (ret < 0) {
        set_av_err(failed, ret);
        return NULL;
    }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0) {
        set_av_err("failed to find out what is in the file", ret);
        avformat_close_input(&fmt);
        return NULL;
    }
    return fmt;
}

/* A decoder for the best stream of a kind. */
static AVCodecContext *open_decoder(AVFormatContext *fmt, enum AVMediaType kind, int *index, const char *none) {
    int at = av_find_best_stream(fmt, kind, -1, -1, NULL, 0);
    if (at < 0) {
        set_err(none);
        return NULL;
    }
    AVCodecParameters *par = fmt->streams[at]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (codec == NULL) {
        snprintf(g_last_err, sizeof(g_last_err), "this FFmpeg can't decode %s", avcodec_get_name(par->codec_id));
        return NULL;
    }
    AVCodecContext *dec = avcodec_alloc_context3(codec);
    if (dec == NULL) {
        set_err("out of memory");
        return NULL;
    }
    dec->max_pixels = MOST_PIXELS;
    int ret = avcodec_parameters_to_context(dec, par);
    if (ret >= 0) {
        dec->pkt_timebase = fmt->streams[at]->time_base;
        ret = avcodec_open2(dec, codec, NULL);
    }
    if (ret < 0) {
        set_av_err("failed to open the decoder", ret);
        avcodec_free_context(&dec);
        return NULL;
    }
    *index = at;
    return dec;
}

/* After an error, the part behind it can often still be read. But some files give the same error for ever, so after this many
 * that don't get any further in the file, it ends. */
#define MOST_READ_ERRORS 16

typedef struct {
    int count;
    int64_t furthest;
} read_errors;

/* Gives the decoder its next packet. 1 = done, also if it was the end of the file, -1 = error. */
static int feed(AVFormatContext *fmt, AVCodecContext *dec, AVPacket *pkt, int index, bool *eof_sent, read_errors *errors) {
    int ret;
    while ((ret = av_read_frame(fmt, pkt)) >= 0) {
        errors->count = 0;
        if (pkt->stream_index != index) {
            av_packet_unref(pkt);
            continue;
        }
        ret = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            set_av_err("a damaged part in the file", ret);
            return -1;
        }
        return 1;
    }
    int64_t at = fmt->pb != NULL ? avio_tell(fmt->pb) : 0;
    if (at > errors->furthest) {
        errors->furthest = at;
        errors->count = 0;
    }
    if (ret == AVERROR_EOF || ++errors->count >= MOST_READ_ERRORS) {
        *eof_sent = true;
        avcodec_send_packet(dec, NULL);
    }
    if (ret != AVERROR_EOF) {
        set_av_err("failed to read the file", ret);
        return -1;
    }
    return 1;
}

static double duration_of(AVFormatContext *fmt, AVStream *st) {
    if (st->duration != AV_NOPTS_VALUE) return (double)st->duration * av_q2d(st->time_base);
    if (fmt->duration != AV_NOPTS_VALUE) return (double)fmt->duration / (double)AV_TIME_BASE;
    return 0.0;
}

static double fps_of(AVStream *st) {
    if (st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0) return av_q2d(st->avg_frame_rate);
    if (st->r_frame_rate.den > 0 && st->r_frame_rate.num > 0) return av_q2d(st->r_frame_rate);
    return 0.0;
}

struct kmed_probe {
    AVFormatContext *fmt;
};

kmed_probe *kmed_probe_open(const char *path, kmed_probe_header *hdr) {
    AVFormatContext *fmt = open_input(path, "failed to open the file");
    if (fmt == NULL) return NULL;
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
    out->fps = par->codec_type == AVMEDIA_TYPE_VIDEO ? fps_of(st) : 0.0;
    out->sample_rate = par->sample_rate;
    out->channels = par->ch_layout.nb_channels;
    out->bit_rate = par->bit_rate;
    out->duration_sec = duration_of(p->fmt, st);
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
    /* The newest frame that came too early, see `kmed_vreader_next`. */
    AVFrame *early;
    int stream_idx;
    int out_w;
    int out_h;
    read_errors errors;
    bool eof_sent;
    char codec_name[64];
};

kmed_video_reader *kmed_vreader_open(const char *path, int32_t out_w, int32_t out_h) {
    kmed_video_reader *r = (kmed_video_reader *)calloc(1, sizeof(kmed_video_reader));
    if (r == NULL) {
        set_err("out of memory");
        return NULL;
    }
    r->fmt = open_input(path, "failed to open the video");
    if (r->fmt != NULL) r->dec = open_decoder(r->fmt, AVMEDIA_TYPE_VIDEO, &r->stream_idx, "there is no video in the file");
    if (r->dec == NULL) {
        kmed_vreader_close(r);
        return NULL;
    }
    r->out_w = out_w > 0 ? out_w : r->dec->width;
    r->out_h = out_h > 0 ? out_h : r->dec->height;
    if (r->out_w <= 0 || r->out_h <= 0) {
        set_err("the file doesn't say how large the video is, so give a width and a height");
        kmed_vreader_close(r);
        return NULL;
    }
    if ((int64_t)r->out_w * r->out_h > MOST_PIXELS) {
        set_err("a frame has too many pixels, the limit is 100 million");
        kmed_vreader_close(r);
        return NULL;
    }
    r->pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    r->early = av_frame_alloc();
    if (r->pkt == NULL || r->frame == NULL || r->early == NULL) {
        set_err("out of memory");
        kmed_vreader_close(r);
        return NULL;
    }
    copy_cstr(r->codec_name, sizeof(r->codec_name), r->dec->codec->name);
    return r;
}

void kmed_vreader_close(kmed_video_reader *r) {
    if (r == NULL) return;
    sws_freeContext(r->sws);
    av_frame_free(&r->frame);
    av_frame_free(&r->early);
    av_packet_free(&r->pkt);
    avcodec_free_context(&r->dec);
    avformat_close_input(&r->fmt);
    free(r);
}

int32_t kmed_vreader_width(kmed_video_reader *r) { return r->out_w; }
int32_t kmed_vreader_height(kmed_video_reader *r) { return r->out_h; }
const char *kmed_vreader_codec(kmed_video_reader *r) { return r->codec_name; }
double kmed_vreader_fps(kmed_video_reader *r) { return fps_of(r->fmt->streams[r->stream_idx]); }
double kmed_vreader_duration(kmed_video_reader *r) { return duration_of(r->fmt, r->fmt->streams[r->stream_idx]); }

bool kmed_vreader_seek(kmed_video_reader *r, double sec) {
    /* This way around, a nan is 0 too. */
    if (!(sec > 0.0)) sec = 0.0;
    if (sec > 1e9) sec = 1e9;
    int64_t ts = (int64_t)(sec * (double)AV_TIME_BASE);
    int ret = av_seek_frame(r->fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
    if (ret < 0) {
        set_av_err("failed to go to that time", ret);
        return false;
    }
    avcodec_flush_buffers(r->dec);
    av_frame_unref(r->early);
    r->eof_sent = false;
    r->errors = (read_errors){0, 0};
    return true;
}

static double seconds_of(kmed_video_reader *r, const AVFrame *frame) {
    int64_t pts = frame->best_effort_timestamp;
    return pts != AV_NOPTS_VALUE ? (double)pts * av_q2d(r->fmt->streams[r->stream_idx]->time_base) : 0.0;
}

int32_t kmed_vreader_next(kmed_video_reader *r, double from_sec) {
    av_frame_unref(r->frame);
    while (1) {
        int ret = avcodec_receive_frame(r->dec, r->frame);
        if (ret == 0) {
            if (seconds_of(r, r->frame) < from_sec) {
                av_frame_unref(r->early);
                av_frame_move_ref(r->early, r->frame);
                continue;
            }
            av_frame_unref(r->early);
            return 1;
        }
        if (ret == AVERROR_EOF || (ret == AVERROR(EAGAIN) && r->eof_sent)) {
            if (r->early->buf[0] == NULL) return 0;
            av_frame_move_ref(r->frame, r->early);
            return 1;
        }
        if (ret != AVERROR(EAGAIN)) {
            set_av_err("failed to decode a frame", ret);
            return -1;
        }
        if (feed(r->fmt, r->dec, r->pkt, r->stream_idx, &r->eof_sent, &r->errors) < 0) return -1;
    }
}

bool kmed_vreader_take(kmed_video_reader *r, uint8_t *rgba, double *pts_sec) {
    AVFrame *frame = r->frame;
    /* FFmpeg 6 ends the program here. These are the raw pictures of a camera, where each colour needs two rows. */
    const AVPixFmtDescriptor *kind = av_pix_fmt_desc_get((enum AVPixelFormat)frame->format);
    if (kind != NULL && (kind->flags & AV_PIX_FMT_FLAG_BAYER) && (frame->width < 2 || frame->height < 2)) {
        set_err("a raw picture of a camera needs at least 2x2 pixels");
        av_frame_unref(frame);
        return false;
    }
    /* The size and the format can change in the middle of a video. This only makes a new scaler then. */
    r->sws = sws_getCachedContext(
        r->sws, frame->width, frame->height, (enum AVPixelFormat)frame->format,
        r->out_w, r->out_h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL
    );
    if (r->sws == NULL) {
        set_err("this kind of pixels can't be changed to RGBA");
        av_frame_unref(frame);
        return false;
    }
    uint8_t *planes[4] = {rgba, NULL, NULL, NULL};
    int steps[4] = {r->out_w * 4, 0, 0, 0};
    int rows = sws_scale(r->sws, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height, planes, steps);
    *pts_sec = seconds_of(r, frame);
    av_frame_unref(frame);
    if (rows != r->out_h) {
        set_err("failed to change a frame to RGBA");
        return false;
    }
    return true;
}

struct kmed_audio_reader {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    SwrContext *swr;
    AVPacket *pkt;
    AVFrame *frame;
    float *samples;
    int64_t room;
    /* What the resampler was made for. It can change in the middle of a file. */
    AVChannelLayout in_layout;
    enum AVSampleFormat in_format;
    int in_rate;
    int stream_idx;
    int out_rate;
    int out_channels;
    /* There is a decoded frame that hasn't been resampled yet. */
    bool has_frame;
    read_errors errors;
    bool eof_sent;
    bool is_done;
    char codec_name[64];
};

static bool make_resampler(kmed_audio_reader *r, const AVChannelLayout *layout, enum AVSampleFormat format, int rate) {
    AVChannelLayout from = {0};
    AVChannelLayout to = {0};
    /* Some files only say how many channels there are. */
    if (layout->order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&from, layout->nb_channels);
    else if (av_channel_layout_copy(&from, layout) < 0) {
        set_err("out of memory");
        return false;
    }
    av_channel_layout_default(&to, r->out_channels);
    swr_free(&r->swr);
    int ret = swr_alloc_set_opts2(&r->swr, &to, AV_SAMPLE_FMT_FLT, r->out_rate, &from, format, rate, 0, NULL);
    if (ret >= 0) ret = swr_init(r->swr);
    av_channel_layout_uninit(&from);
    av_channel_layout_uninit(&to);
    if (ret >= 0) ret = av_channel_layout_copy(&r->in_layout, layout);
    if (ret < 0) {
        set_av_err("failed to set up the change of the sample rate", ret);
        return false;
    }
    r->in_format = format;
    r->in_rate = rate;
    return true;
}

kmed_audio_reader *kmed_areader_open(const char *path, int32_t target_rate, int32_t target_channels) {
    kmed_audio_reader *r = (kmed_audio_reader *)calloc(1, sizeof(kmed_audio_reader));
    if (r == NULL) {
        set_err("out of memory");
        return NULL;
    }
    r->fmt = open_input(path, "failed to open the audio");
    if (r->fmt != NULL) r->dec = open_decoder(r->fmt, AVMEDIA_TYPE_AUDIO, &r->stream_idx, "there is no audio in the file");
    if (r->dec == NULL) {
        kmed_areader_close(r);
        return NULL;
    }
    r->out_rate = target_rate > 0 ? target_rate : r->dec->sample_rate;
    r->out_channels = target_channels > 0 ? target_channels : r->dec->ch_layout.nb_channels;
    if (r->out_rate <= 0 || r->out_rate > MOST_RATE || r->out_channels <= 0 || r->out_channels > MOST_CHANNELS ||
        r->dec->sample_rate <= 0) {
        set_err("the file has an impossible sample rate or number of channels");
        kmed_areader_close(r);
        return NULL;
    }
    r->pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    if (r->pkt == NULL || r->frame == NULL) {
        set_err("out of memory");
        kmed_areader_close(r);
        return NULL;
    }
    if (!make_resampler(r, &r->dec->ch_layout, r->dec->sample_fmt, r->dec->sample_rate)) {
        kmed_areader_close(r);
        return NULL;
    }
    copy_cstr(r->codec_name, sizeof(r->codec_name), r->dec->codec->name);
    return r;
}

void kmed_areader_close(kmed_audio_reader *r) {
    if (r == NULL) return;
    swr_free(&r->swr);
    av_channel_layout_uninit(&r->in_layout);
    av_frame_free(&r->frame);
    av_packet_free(&r->pkt);
    avcodec_free_context(&r->dec);
    avformat_close_input(&r->fmt);
    free(r->samples);
    free(r);
}

int32_t kmed_areader_sample_rate(kmed_audio_reader *r) { return r->out_rate; }
int32_t kmed_areader_channels(kmed_audio_reader *r) { return r->out_channels; }
const char *kmed_areader_codec(kmed_audio_reader *r) { return r->codec_name; }
double kmed_areader_duration(kmed_audio_reader *r) { return duration_of(r->fmt, r->fmt->streams[r->stream_idx]); }

/* Resamples `frame`, or without one what the resampler still holds. Gives how many numbers are in `r->samples`, or -1. */
static int32_t resample(kmed_audio_reader *r, const AVFrame *frame) {
    int most = swr_get_out_samples(r->swr, frame != NULL ? frame->nb_samples : 0);
    if (most < 0) {
        set_av_err("failed to change the sample rate", most);
        return -1;
    }
    if (most == 0) return 0;
    int64_t needed = (int64_t)most * r->out_channels;
    if (needed > INT32_MAX / 4) {
        set_err("too many samples in one piece");
        return -1;
    }
    if (needed > r->room) {
        float *more = (float *)realloc(r->samples, (size_t)needed * sizeof(float));
        if (more == NULL) {
            set_err("out of memory");
            return -1;
        }
        r->samples = more;
        r->room = needed;
    }
    uint8_t *planes[1] = {(uint8_t *)r->samples};
    int got = swr_convert(
        r->swr, planes, most,
        frame != NULL ? (const uint8_t **)frame->extended_data : NULL, frame != NULL ? frame->nb_samples : 0
    );
    if (got < 0) {
        set_av_err("failed to change the sample rate", got);
        return -1;
    }
    return got * r->out_channels;
}

int32_t kmed_areader_next(kmed_audio_reader *r) {
    while (1) {
        if (r->has_frame) {
            bool is_same = r->frame->format == r->in_format && r->frame->sample_rate == r->in_rate &&
                           av_channel_layout_compare(&r->frame->ch_layout, &r->in_layout) == 0;
            if (!is_same) {
                /* First what is left of the part before. The frame stays for the next call. */
                int32_t rest = resample(r, NULL);
                if (rest > 0) return rest;
                if (rest < 0 ||
                    !make_resampler(r, &r->frame->ch_layout, (enum AVSampleFormat)r->frame->format, r->frame->sample_rate)) {
                    /* Otherwise the next call would try the same again. */
                    av_frame_unref(r->frame);
                    r->has_frame = false;
                    return -1;
                }
            }
            int32_t got = resample(r, r->frame);
            av_frame_unref(r->frame);
            r->has_frame = false;
            if (got != 0) return got;
        }
        int ret = avcodec_receive_frame(r->dec, r->frame);
        if (ret == 0) {
            r->has_frame = true;
            continue;
        }
        if (ret == AVERROR_EOF || (ret == AVERROR(EAGAIN) && r->eof_sent)) {
            int32_t rest = r->is_done ? 0 : resample(r, NULL);
            if (rest <= 0) r->is_done = true;
            return rest;
        }
        if (ret != AVERROR(EAGAIN)) {
            set_av_err("failed to decode the audio", ret);
            return -1;
        }
        if (feed(r->fmt, r->dec, r->pkt, r->stream_idx, &r->eof_sent, &r->errors) < 0) return -1;
    }
}

void kmed_areader_take(kmed_audio_reader *r, float *out, size_t count) {
    memcpy(out, r->samples, count * sizeof(float));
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
    new_file file;
    bool is_open;
    bool is_whole;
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
    const AVCodec *codec = codec_name[0] != '\0' ? avcodec_find_encoder_by_name(codec_name) : avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (codec == NULL || codec->type != AVMEDIA_TYPE_VIDEO) {
        snprintf(g_last_err, sizeof(g_last_err), "this FFmpeg has no video encoder '%s'", codec_name[0] != '\0' ? codec_name : "mpeg4");
        return NULL;
    }
    kmed_video_writer *w = (kmed_video_writer *)calloc(1, sizeof(kmed_video_writer));
    char *url = file_url(path);
    if (w == NULL || url == NULL) {
        set_err("out of memory");
        free(url);
        free(w);
        return NULL;
    }
    w->width = width;
    w->height = height;
    const char *failed = "failed to find a format for the name of the file";
    int ret = avformat_alloc_output_context2(&w->fmt, NULL, NULL, url);
    if (ret < 0) goto fail;
    failed = ONE_PICTURE;
    ret = 0;
    if (is_one_picture(w->fmt, path)) goto fail;
    failed = "out of memory";
    ret = AVERROR(ENOMEM);
    w->stream = avformat_new_stream(w->fmt, NULL);
    w->enc = avcodec_alloc_context3(codec);
    w->frame = av_frame_alloc();
    w->pkt = av_packet_alloc();
    if (w->stream == NULL || w->enc == NULL || w->frame == NULL || w->pkt == NULL) goto fail;
    w->enc->width = width;
    w->enc->height = height;
    w->enc->time_base = (AVRational){1, fps};
    w->enc->framerate = (AVRational){fps, 1};
    w->enc->pix_fmt = AV_PIX_FMT_YUV420P;
    w->enc->bit_rate = bit_rate;
    w->enc->gop_size = gop_size;
    if (w->fmt->oformat->flags & AVFMT_GLOBALHEADER) w->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    failed = "the encoder doesn't take these settings";
    if ((ret = avcodec_open2(w->enc, codec, NULL)) < 0) goto fail;
    if ((ret = avcodec_parameters_from_context(w->stream->codecpar, w->enc)) < 0) goto fail;
    w->stream->time_base = w->enc->time_base;
    w->stream->avg_frame_rate = w->enc->framerate;
    w->frame->format = w->enc->pix_fmt;
    w->frame->width = width;
    w->frame->height = height;
    failed = "failed to get memory for a frame";
    if ((ret = av_frame_get_buffer(w->frame, 0)) < 0) goto fail;
    w->sws = sws_getContext(
        width, height, AV_PIX_FMT_RGBA, width, height, w->enc->pix_fmt, SWS_BILINEAR, NULL, NULL, NULL
    );
    ret = AVERROR(ENOMEM);
    if (w->sws == NULL) goto fail;
    failed = "failed to open the new file";
    if (!(w->fmt->oformat->flags & AVFMT_NOFILE) && (ret = new_file_open(&w->file, &w->fmt->pb, path)) < 0) goto fail;
    failed = "this format can't hold such a video";
    if ((ret = avformat_write_header(w->fmt, NULL)) < 0) goto fail;
    w->is_open = true;
    free(url);
    return w;

fail:
    set_av_err(failed, ret);
    free(url);
    kmed_vwriter_close(w);
    return NULL;
}

bool kmed_vwriter_write_rgba(kmed_video_writer *w, const uint8_t *rgba, size_t len) {
    if (!w->is_open) {
        set_err("the video is finished already, or it has failed before");
        return false;
    }
    size_t need = (size_t)w->width * (size_t)w->height * 4;
    if (len != need) {
        set_err("a frame needs exactly width * height * 4 bytes");
        return false;
    }
    int ret = av_frame_make_writable(w->frame);
    if (ret < 0) {
        set_av_err("frame not writable", ret);
        return false;
    }
    const uint8_t *src_planes[4] = {rgba, NULL, NULL, NULL};
    int src_linesize[4] = {w->width * 4, 0, 0, 0};
    if (sws_scale(w->sws, src_planes, src_linesize, 0, w->height, w->frame->data, w->frame->linesize) != w->height) {
        set_err("failed to change a frame from RGBA");
        return false;
    }
    w->frame->pts = w->next_pts++;
    w->frame->duration = 1;
    ret = avcodec_send_frame(w->enc, w->frame);
    if (ret < 0) set_av_err("send frame failed", ret);
    /* A video without some of its frames isn't whole, so from here on it has failed. */
    if (ret < 0 || !drain_writer_packets(w)) w->is_open = false;
    return w->is_open;
}

bool kmed_vwriter_finish(kmed_video_writer *w) {
    if (!w->is_open) {
        set_err(w->is_whole ? "the video is finished already" : "the video has failed before, so its file isn't complete");
        return w->is_whole;
    }
    w->is_open = false;
    int ret = avcodec_send_frame(w->enc, NULL);
    if (ret < 0) {
        set_av_err("failed to encode the end of the video", ret);
        return false;
    }
    if (!drain_writer_packets(w)) return false;
    ret = av_write_trailer(w->fmt);
    /* The last bytes only go to the file here, and a full disk shows here. */
    if (!(w->fmt->oformat->flags & AVFMT_NOFILE)) {
        int closed = avio_closep(&w->fmt->pb);
        if (ret >= 0) ret = closed;
    }
    if (ret < 0) {
        set_av_err("failed to write the end of the video", ret);
        return false;
    }
    if ((ret = new_file_end(&w->file, true)) < 0) {
        set_av_err("failed to give the finished video its name", ret);
        return false;
    }
    w->is_whole = true;
    return true;
}

void kmed_vwriter_close(kmed_video_writer *w) {
    if (w == NULL) return;
    /* Without `finish`, the video isn't whole: the program has left early, for example because of an error. So the new file goes
     * away again, and the old one stays. */
    sws_freeContext(w->sws);
    av_frame_free(&w->frame);
    av_packet_free(&w->pkt);
    avcodec_free_context(&w->enc);
    if (w->fmt != NULL) {
        if (!(w->fmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&w->fmt->pb);
        avformat_free_context(w->fmt);
    }
    /* Nothing is left to do here if the video is whole. */
    new_file_end(&w->file, false);
    free(w);
}

bool kmed_remux(const char *src_path, const char *dst_path) {
    struct stat from, to;
    if (stat(src_path, &from) == 0 && stat(dst_path, &to) == 0 && from.st_dev == to.st_dev && from.st_ino == to.st_ino) {
        set_err("both paths lead to the same file");
        return false;
    }
    AVFormatContext *in_fmt = open_input(src_path, "failed to open the file");
    if (in_fmt == NULL) return false;
    AVFormatContext *out_fmt = NULL;
    new_file file = {NULL, NULL, false};
    bool ok = false;
    /* Reading can find more streams later. Those have no place in the new file. */
    unsigned count = in_fmt->nb_streams;
    int *stream_map = (int *)calloc((size_t)count + 1, sizeof(int));
    AVPacket *pkt = av_packet_alloc();
    char *url = file_url(dst_path);
    const char *failed = "out of memory";
    int ret = AVERROR(ENOMEM);
    if (stream_map == NULL || pkt == NULL || url == NULL) goto cleanup;
    failed = "failed to find a format for the name of the new file";
    if ((ret = avformat_alloc_output_context2(&out_fmt, NULL, NULL, url)) < 0) goto cleanup;
    failed = ONE_PICTURE;
    if (is_one_picture(out_fmt, dst_path)) goto cleanup;

    int out_idx = 0;
    for (unsigned i = 0; i < count; i++) {
        AVCodecParameters *par = in_fmt->streams[i]->codecpar;
        stream_map[i] = -1;
        if (par->codec_type != AVMEDIA_TYPE_VIDEO && par->codec_type != AVMEDIA_TYPE_AUDIO && par->codec_type != AVMEDIA_TYPE_SUBTITLE) {
            continue;
        }
        AVStream *out_st = avformat_new_stream(out_fmt, NULL);
        failed = "out of memory";
        ret = AVERROR(ENOMEM);
        if (out_st == NULL || (ret = avcodec_parameters_copy(out_st->codecpar, par)) < 0) goto cleanup;
        out_st->codecpar->codec_tag = 0;
        /* A WAV file can leave open which channel is which, and some formats end the whole program then. */
        AVChannelLayout *channels = &out_st->codecpar->ch_layout;
        if (par->codec_type == AVMEDIA_TYPE_AUDIO && channels->order == AV_CHANNEL_ORDER_UNSPEC && channels->nb_channels > 0) {
            av_channel_layout_default(channels, channels->nb_channels);
        }
        stream_map[i] = out_idx++;
    }
    failed = "failed to open the new file";
    if (!(out_fmt->oformat->flags & AVFMT_NOFILE) && (ret = new_file_open(&file, &out_fmt->pb, dst_path)) < 0) goto cleanup;
    failed = "the new format can't hold what is in the file";
    if ((ret = avformat_write_header(out_fmt, NULL)) < 0) goto cleanup;

    while ((ret = av_read_frame(in_fmt, pkt)) >= 0) {
        int from_idx = pkt->stream_index;
        if (from_idx < 0 || (unsigned)from_idx >= count || stream_map[from_idx] < 0) {
            av_packet_unref(pkt);
            continue;
        }
        pkt->stream_index = stream_map[from_idx];
        av_packet_rescale_ts(pkt, in_fmt->streams[from_idx]->time_base, out_fmt->streams[pkt->stream_index]->time_base);
        pkt->pos = -1;
        ret = av_interleaved_write_frame(out_fmt, pkt);
        av_packet_unref(pkt);
        failed = "failed to write to the new file";
        if (ret < 0) goto cleanup;
    }
    failed = "failed to read the file";
    if (ret != AVERROR_EOF) goto cleanup;
    failed = "failed to write the end of the new file";
    if ((ret = av_write_trailer(out_fmt)) < 0) goto cleanup;
    if (!(out_fmt->oformat->flags & AVFMT_NOFILE) && (ret = avio_closep(&out_fmt->pb)) < 0) goto cleanup;
    if ((ret = new_file_end(&file, true)) < 0) goto cleanup;
    ok = true;

cleanup:
    if (!ok) set_av_err(failed, ret);
    av_packet_free(&pkt);
    free(stream_map);
    free(url);
    if (out_fmt != NULL) {
        if (!(out_fmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&out_fmt->pb);
        avformat_free_context(out_fmt);
    }
    new_file_end(&file, false);
    avformat_close_input(&in_fmt);
    return ok;
}
