/*
 * Copyright (c) 2003 Fabrice Bellard
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/**
 * @file
 * simple media player based on the FFmpeg libraries
 */

#include "config.h"
#include "config_components.h"
#include <math.h>
#include <limits.h>
#include <time.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>

#include "libavutil/avstring.h"
#include "libavutil/channel_layout.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libavutil/dict.h"
#include "libavutil/fifo.h"
#include "libavutil/parseutils.h"
#include "libavutil/samplefmt.h"
#include "libavutil/spherical.h"
#include "libavutil/stereo3d.h"
#include "libavutil/time.h"
#include "libavutil/bprint.h"
#include "libavformat/avformat.h"
#include "libavdevice/avdevice.h"
#include "libswscale/swscale.h"
#include "libavutil/opt.h"
#include "libavutil/tx.h"
#include "libswresample/swresample.h"

#include "libavfilter/avfilter.h"
#include "libavfilter/buffersink.h"
#include "libavfilter/buffersrc.h"

#include <SDL.h>
#include <SDL_thread.h>

#include "cmdutils.h"
#include "ffplay_renderer.h"
#include "ffplay_fsr.h"
#include "ffplay_ui.h"
#include "ffplay_lada.h"
#include "ffplay_thumb.h"
#include "opt_common.h"

const char program_name[] = "ffplay";
const int program_birth_year = 2003;

#define MAX_QUEUE_SIZE (15 * 1024 * 1024)
#define MIN_FRAMES 25
#define EXTERNAL_CLOCK_MIN_FRAMES 2
#define EXTERNAL_CLOCK_MAX_FRAMES 10

/* Minimum SDL audio buffer size, in samples. */
#define SDL_AUDIO_MIN_BUFFER_SIZE 512
/* Calculate actual buffer size keeping in mind not cause too frequent audio callbacks */
#define SDL_AUDIO_MAX_CALLBACKS_PER_SEC 30

/* Step size for volume control in dB */
#define SDL_VOLUME_STEP (0.75)

/* no AV sync correction is done if below the minimum AV sync threshold */
#define AV_SYNC_THRESHOLD_MIN 0.04
/* AV sync correction is done if above the maximum AV sync threshold */
#define AV_SYNC_THRESHOLD_MAX 0.1
/* If a frame duration is longer than this, it will not be duplicated to compensate AV sync */
#define AV_SYNC_FRAMEDUP_THRESHOLD 0.1
/* no AV correction is done if too big error */
#define AV_NOSYNC_THRESHOLD 10.0

/* maximum audio speed change to get correct sync */
#define SAMPLE_CORRECTION_PERCENT_MAX 10

/* external clock speed adjustment constants for realtime sources based on buffer fullness */
#define EXTERNAL_CLOCK_SPEED_MIN  0.900
#define EXTERNAL_CLOCK_SPEED_MAX  1.010
#define EXTERNAL_CLOCK_SPEED_STEP 0.001

/* we use about AUDIO_DIFF_AVG_NB A-V differences to make the average */
#define AUDIO_DIFF_AVG_NB   20

/* polls for possible required screen refresh at least this often, should be less than 1/fps */
#define REFRESH_RATE 0.01

/* redraw cadence for the audio-only album visualizer (~60 fps spin) */
#define ALBUM_REFRESH (1.0 / 60.0)

/* mono samples handed to the bottom FFT visualizer each frame (>= its FFT) */
#define VIS_MONO 2048

/* NOTE: the size must be big enough to compensate the hardware audio buffersize size */
/* TODO: We assume that a decoded and resampled frame fits into this buffer */
#define SAMPLE_ARRAY_SIZE (8 * 65536)

#define CURSOR_HIDE_DELAY 1000000

#define USE_ONEPASS_SUBTITLE_RENDER 1

typedef struct MyAVPacketList {
    AVPacket *pkt;
    int serial;
} MyAVPacketList;

typedef struct PacketQueue {
    AVFifo *pkt_list;
    int nb_packets;
    int size;
    int64_t duration;
    int abort_request;
    int serial;
    SDL_mutex *mutex;
    SDL_cond *cond;
} PacketQueue;

#define VIDEO_PICTURE_QUEUE_SIZE 3
#define SUBPICTURE_QUEUE_SIZE 16
#define SAMPLE_QUEUE_SIZE 9
#define FRAME_QUEUE_SIZE FFMAX(SAMPLE_QUEUE_SIZE, FFMAX(VIDEO_PICTURE_QUEUE_SIZE, SUBPICTURE_QUEUE_SIZE))

typedef struct AudioParams {
    int freq;
    AVChannelLayout ch_layout;
    enum AVSampleFormat fmt;
    int frame_size;
    int bytes_per_sec;
} AudioParams;

typedef struct Clock {
    double pts;           /* clock base */
    double pts_drift;     /* clock base minus time at which we updated the clock */
    double last_updated;
    double speed;
    int serial;           /* clock is based on a packet with this serial */
    int paused;
    int *queue_serial;    /* pointer to the current packet queue serial, used for obsolete clock detection */
} Clock;

typedef struct FrameData {
    int64_t pkt_pos;
} FrameData;

/* Common struct for handling all types of decoded data and allocated render buffers. */
typedef struct Frame {
    AVFrame *frame;
    AVSubtitle sub;
    int serial;
    double pts;           /* presentation timestamp for the frame */
    double duration;      /* estimated duration of the frame */
    int64_t pos;          /* byte position of the frame in the input file */
    int width;
    int height;
    int format;
    AVRational sar;
    int uploaded;
    int flip_v;
} Frame;

typedef struct FrameQueue {
    Frame queue[FRAME_QUEUE_SIZE];
    int rindex;
    int windex;
    int size;
    int max_size;
    int keep_last;
    int rindex_shown;
    SDL_mutex *mutex;
    SDL_cond *cond;
    PacketQueue *pktq;
} FrameQueue;

enum {
    AV_SYNC_AUDIO_MASTER, /* default choice */
    AV_SYNC_VIDEO_MASTER,
    AV_SYNC_EXTERNAL_CLOCK, /* synchronize to an external clock */
};

typedef struct Decoder {
    AVPacket *pkt;
    PacketQueue *queue;
    AVCodecContext *avctx;
    int pkt_serial;
    int finished;
    int packet_pending;
    SDL_cond *empty_queue_cond;
    int64_t start_pts;
    AVRational start_pts_tb;
    int64_t next_pts;
    AVRational next_pts_tb;
    SDL_Thread *decoder_tid;
} Decoder;

typedef struct VideoState {
    SDL_Thread *read_tid;
    const AVInputFormat *iformat;
    int abort_request;
    int force_refresh;
    double fg_next;    /* absolute time of the next generated-frame present */
    int paused;
    int last_paused;
    int queue_attachments_req;
    int seek_req;
    int seek_flags;
    int64_t seek_pos;
    int64_t seek_rel;
    int64_t accurate_seek_target; /* AV_TIME_BASE; drop a/v frames before it
                                     after a seek so playback resumes at the
                                     clicked point, not the earlier keyframe */
    double seek_disp_ts;          /* seconds to pin on the seek bar while a seek
                                     is in flight (master clock is briefly NAN
                                     after the flush); NAN = show the live clock */
    int read_pause_return;
    AVFormatContext *ic;
    int realtime;

    Clock audclk;
    Clock vidclk;
    Clock extclk;

    FrameQueue pictq;
    FrameQueue subpq;
    FrameQueue sampq;

    Decoder auddec;
    Decoder viddec;
    Decoder subdec;

    int audio_stream;

    int av_sync_type;

    double audio_clock;
    int audio_clock_serial;
    double audio_diff_cum; /* used for AV difference average computation */
    double audio_diff_avg_coef;
    double audio_diff_threshold;
    int audio_diff_avg_count;
    AVStream *audio_st;
    PacketQueue audioq;
    int audio_hw_buf_size;
    uint8_t *audio_buf;
    uint8_t *audio_buf1;
    unsigned int audio_buf_size; /* in bytes */
    unsigned int audio_buf1_size;
    int audio_buf_index; /* in bytes */
    int audio_write_buf_size;
    int audio_volume;
    int muted;
    struct AudioParams audio_src;
    struct AudioParams audio_filter_src;
    struct AudioParams audio_tgt;
    struct SwrContext *swr_ctx;
    int frame_drops_early;
    int frame_drops_late;

    enum ShowMode {
        SHOW_MODE_NONE = -1, SHOW_MODE_VIDEO = 0, SHOW_MODE_WAVES, SHOW_MODE_RDFT, SHOW_MODE_NB
    } show_mode;
    int16_t sample_array[SAMPLE_ARRAY_SIZE];
    int sample_array_index;
    int last_i_start;
    AVTXContext *rdft;
    av_tx_fn rdft_fn;
    int rdft_bits;
    float *real_data;
    AVComplexFloat *rdft_data;
    int xpos;
    double last_vis_time;
    RenderParams render_params;
    SDL_Texture *vis_texture;
    SDL_Texture *sub_texture;
    SDL_Texture *vid_texture;

    int subtitle_stream;
    AVStream *subtitle_st;
    PacketQueue subtitleq;

    double frame_timer;
    double frame_last_returned_time;
    double frame_last_filter_delay;
    int video_stream;
    AVStream *video_st;
    PacketQueue videoq;
    double max_frame_duration;      // maximum duration of a frame - above this, we consider the jump a timestamp discontinuity
    struct SwsContext *sub_convert_ctx;
    int eof;

    char *filename;
    int width, height, xleft, ytop;
    int step;
    int album_cover_ready;          /* cover pushed to the album visualizer */

    int vfilter_idx;
    AVFilterContext *in_video_filter;   // the first filter in the video chain
    AVFilterContext *out_video_filter;  // the last filter in the video chain
    AVFilterContext *in_audio_filter;   // the first filter in the audio chain
    AVFilterContext *out_audio_filter;  // the last filter in the audio chain
    AVFilterGraph *agraph;              // audio filter graph

    int last_video_stream, last_audio_stream, last_subtitle_stream;

    SDL_cond *continue_read_thread;
} VideoState;

/* options specified by the user */
static const AVInputFormat *file_iformat;
static const char *input_filename;
static const char *window_title;
static int default_width  = 640;
static int default_height = 480;
static int screen_width  = 0;
static int screen_height = 0;
static int screen_left = SDL_WINDOWPOS_CENTERED;
static int screen_top = SDL_WINDOWPOS_CENTERED;
static int audio_disable;
static int video_disable;
static int subtitle_disable;
/* Runtime "자막 보이기" toggle from the context menu. Unlike subtitle_disable
 * (which stops the stream from being decoded at all), this only hides the
 * rendered subtitle so it can be turned back on without reopening anything. */
static int subtitle_shown = 1;
static const char* wanted_stream_spec[AVMEDIA_TYPE_NB] = {0};
/* Preferred subtitle language when a file has several and none is pinned with
 * -sst. av_find_best_stream() only looks at disposition/codec, so without this
 * a Korean track hides behind whatever comes first. "" disables the preference. */
static const char *subtitle_lang = "kor";
static int seek_by_bytes = -1;
static float seek_interval = 10;
static int display_disable;
static int borderless = 1; /* the on-screen UI provides its own title bar */
static int alwaysontop;
static int startup_volume = 100;
static int audio_stereo = 0; /* 0 = original layout, 1 = downmix to 2.0 stereo */
/* Upmix a stereo (or mono) source to the output device's surround layout.
 * Mutually exclusive with audio_stereo; the two are only ever set together,
 * through the 소리 출력 menu. */
static int audio_upmix = 0;
static int video_scaling = 0; /* 0 = keep aspect (fit), 1 = fill+crop, 2 = stretch */
static int show_status = -1;
static int av_sync_type = AV_SYNC_AUDIO_MASTER;
static int64_t start_time = AV_NOPTS_VALUE;
static int64_t duration = AV_NOPTS_VALUE;
static int fast = 0;
static int genpts = 0;
static int lowres = 0;
static int decoder_reorder_pts = -1;
static int autoexit;
static int exit_on_keydown;
static int exit_on_mousedown;
static int loop = 0; /* 0 = repeat forever by default; -loop 1 plays once */
static int framedrop = -1;
static int infinite_buffer = -1;
static enum ShowMode show_mode = SHOW_MODE_NONE;
/* Show the album-art LP visualizer for audio-only files (no video, or only an
 * attached cover picture) instead of the classic waveform/RDFT. */
static int album_view = 1;
/* Show the bottom LineBar visualizer during *video* playback too (audio-only
 * always shows it). Off by default, toggled with 'v', remembered in ffplay.ini. */
static int video_vis = 0;
static const char *audio_codec_name;
static const char *subtitle_codec_name;
static const char *video_codec_name;
double rdftspeed = 0.02;
static int64_t cursor_last_shown;
static int cursor_hidden = 0;
static const char **vfilters_list = NULL;
static int nb_vfilters = 0;
static char *afilters = NULL;
static int autorotate = 1;
static int find_stream_info = 1;
static int filter_nbthreads = 0;
static int enable_vulkan = 0;
static char *vulkan_params = NULL;
static char *video_background = NULL;
static const char *hwaccel = NULL;
static int fsr = -1; /* -1 = auto: on for any source resolution. Remembered in
                      * ffplay.ini once the user has toggled it with 'x'. */
static float fsr_sharpness = 0.0f; /* RCAS attenuation stops, 0 = maximum sharpness */
static int fsr_denoise = 0;
static int hdr_bright = 100;       /* HDR->SDR tone map exposure, percent:
                                    * 0 = BT.2446-A as specified, 100 = HDR
                                    * diffuse white exposed to SDR white.
                                    * Adjusted with 'h'/'H'. */
static int fsr_fg = 1;             /* frame generation (hardware optical flow),
                                    * remembered in ffplay.ini. Neither this nor
                                    * fsr is ever cleared on a boot failure (that
                                    * only warns), so the saved value is always
                                    * the user's own choice. */
static int fsr_rife = 0;           /* FG engine: 0 = optical-flow warp (default),
                                    * 1 = RIFE where it fits. RIFE only boots when
                                    * chosen at launch (its ~0.6s Vulkan+model load
                                    * can't run later), so starting from FLOW, 'r'
                                    * applies on the next launch. */
static int rife_booted = 0;        /* RIFE's Vulkan/model came up this session */
static int dlss_nr = -1;           /* DLSS 5 neural rendering: -1 = auto (on up
                                    * to ~1080p, where its 4.3 ms/frame always
                                    * fits), 0 = off, 1 = on at any size.
                                    * Remembered in ffplay.ini. */
/* How far the picture moves toward the model's answer. Fixed: the knob was
 * only ever useful for judging the pass, and once judged it wants one value,
 * not a cycle that can be left parked on 0 (which reads as "DLSS is broken"
 * rather than "you turned it down"). 35 keeps the synthesised grain out of
 * sight; it showed from about 100 up. */
#define DLSS_NR_STRENGTH 35
static int vsr = 1;                /* NVIDIA RTX Video Super Resolution. On for
                                    * sources up to 1080p, which is the only
                                    * size it runs at anyway; -novsr turns it
                                    * off. Remembered in ffplay.ini. */
static float saturation = 1.0f;   /* colour intensity, 1 = untouched */
static int vsr_scale = 2;          /* how far the model upscales, 2 to 4; what
                                    * a source actually gets is capped so the
                                    * processor stays within 4K */
static int dlss_fg = 0;            /* FG engine: DLSS-G instead of the warp or
                                    * RIFE. Needs what DLSS-NR needs plus
                                    * nvngx_dlssg.dll, and only makes the
                                    * midpoint of a pair, so 3X/4X still warp
                                    * the other phases. Remembered in
                                    * ffplay.ini. */
static int fg_debug = 0;           /* 'i': top-left red marker that blinks only on
                                    * a genuinely interpolated frame (see below) */
static int fg_rife_pref = 0;       /* persisted RIFE/FLOW choice; only the 'r'
                                    * hotkey changes it, so an audio-only file or
                                    * a failed RIFE boot (which force fsr_rife off
                                    * for the session) don't overwrite the user's
                                    * last engine pick in ffplay.ini */
static int fg_mult = 2;            /* interpolation factor: 2/3/4 -> source x2/x3/x4,
                                    * capped by the display refresh (cannot present
                                    * faster than the panel) */
static int lada = 0;               /* real-time mosaic restoration via the lada sidecar, toggled with 'L' */
static const char *lada_home = "D:/Source_AI/ffplay-fsr1/lada"; /* lada project root (.venv + lada_sidecar.py) */
static const char *jasna_home = "D:/Source_AI/ffplay-fsr1/jasna"; /* jasna source checkout (.venv + model_weights) */
static SDL_Texture *lada_texture = NULL; /* upload target for restored RGB24 frames */
static int show_fps = 0;           /* FPS overlay, toggled with TAB */
/* 360 viewer, off until asked for. It deliberately does not switch itself on:
 * these files mostly carry no spherical metadata at all - a Gear 360 writes
 * none, and a re-encoded VR release has had its boxes stripped - so the only
 * hint is the 2:1 frame shape, which every supported layout shares. Guessing
 * wrong is worse than not guessing. */
static int vr360;
/* Which layout the 2:1 frame holds; FSR_VR_* . The file is asked first and
 * wins when it answers, otherwise this is the remembered choice and the
 * 영상 형식 submenu changes it. */
static int vr360_proj = FSR_VR_DFISHEYE;
static int vr_look;                /* a video-area drag is steering the view */
static int vr_look_x, vr_look_y;
static VideoState *hud_is;         /* stream the TAB media info block reports on */
static int install_assoc = 0;      /* register .mp4/.mkv associations and exit */
static int uninstall_assoc = 0;
static double fg_refresh = 1.0 / 60.0; /* display refresh period for frame generation */

/* current context */
static int is_full_screen;
static int64_t audio_callback_time;

#define FF_QUIT_EVENT    (SDL_USEREVENT + 2)

static SDL_Window *window;
static SDL_Renderer *renderer;
static SDL_RendererInfo renderer_info = {0};
/* The audio device is opened once and then kept open and running for the whole
 * session, across every file switch - see audio_open() and audio_owner. It is
 * not started the moment it is opened, but once decoded samples are queued; see
 * audio_prebuffer_check(). */
static SDL_AudioDeviceID audio_dev;
static SDL_AudioSpec     audio_dev_spec;   /* format the open device runs with */
static VideoState       *audio_owner;      /* stream the callback feeds from   */
static int               audio_dev_started;
static int64_t           audio_dev_deadline;

static VkRenderer *vk_renderer;

static const struct TextureFormatEntry {
    enum AVPixelFormat format;
    int texture_fmt;
} sdl_texture_format_map[] = {
    { AV_PIX_FMT_RGB8,           SDL_PIXELFORMAT_RGB332 },
    { AV_PIX_FMT_RGB444,         SDL_PIXELFORMAT_RGB444 },
    { AV_PIX_FMT_RGB555,         SDL_PIXELFORMAT_RGB555 },
    { AV_PIX_FMT_BGR555,         SDL_PIXELFORMAT_BGR555 },
    { AV_PIX_FMT_RGB565,         SDL_PIXELFORMAT_RGB565 },
    { AV_PIX_FMT_BGR565,         SDL_PIXELFORMAT_BGR565 },
    { AV_PIX_FMT_RGB24,          SDL_PIXELFORMAT_RGB24 },
    { AV_PIX_FMT_BGR24,          SDL_PIXELFORMAT_BGR24 },
    { AV_PIX_FMT_0RGB32,         SDL_PIXELFORMAT_RGB888 },
    { AV_PIX_FMT_0BGR32,         SDL_PIXELFORMAT_BGR888 },
    { AV_PIX_FMT_NE(RGB0, 0BGR), SDL_PIXELFORMAT_RGBX8888 },
    { AV_PIX_FMT_NE(BGR0, 0RGB), SDL_PIXELFORMAT_BGRX8888 },
    { AV_PIX_FMT_RGB32,          SDL_PIXELFORMAT_ARGB8888 },
    { AV_PIX_FMT_RGB32_1,        SDL_PIXELFORMAT_RGBA8888 },
    { AV_PIX_FMT_BGR32,          SDL_PIXELFORMAT_ABGR8888 },
    { AV_PIX_FMT_BGR32_1,        SDL_PIXELFORMAT_BGRA8888 },
    { AV_PIX_FMT_YUV420P,        SDL_PIXELFORMAT_IYUV },
    { AV_PIX_FMT_YUYV422,        SDL_PIXELFORMAT_YUY2 },
    { AV_PIX_FMT_UYVY422,        SDL_PIXELFORMAT_UYVY },
};

static int opt_add_vfilter(void *optctx, const char *opt, const char *arg)
{
    int ret = GROW_ARRAY(vfilters_list, nb_vfilters);
    if (ret < 0)
        return ret;

    vfilters_list[nb_vfilters - 1] = av_strdup(arg);
    if (!vfilters_list[nb_vfilters - 1])
        return AVERROR(ENOMEM);

    return 0;
}

static inline
int cmp_audio_fmts(enum AVSampleFormat fmt1, int64_t channel_count1,
                   enum AVSampleFormat fmt2, int64_t channel_count2)
{
    /* If channel count == 1, planar and non-planar formats are the same */
    if (channel_count1 == 1 && channel_count2 == 1)
        return av_get_packed_sample_fmt(fmt1) != av_get_packed_sample_fmt(fmt2);
    else
        return channel_count1 != channel_count2 || fmt1 != fmt2;
}

static int packet_queue_put_private(PacketQueue *q, AVPacket *pkt)
{
    MyAVPacketList pkt1;
    int ret;

    if (q->abort_request)
       return -1;


    pkt1.pkt = pkt;
    pkt1.serial = q->serial;

    ret = av_fifo_write(q->pkt_list, &pkt1, 1);
    if (ret < 0)
        return ret;
    q->nb_packets++;
    q->size += pkt1.pkt->size + sizeof(pkt1);
    q->duration += pkt1.pkt->duration;
    /* XXX: should duplicate packet data in DV case */
    SDL_CondSignal(q->cond);
    return 0;
}

static int packet_queue_put(PacketQueue *q, AVPacket *pkt)
{
    AVPacket *pkt1;
    int ret;

    pkt1 = av_packet_alloc();
    if (!pkt1) {
        av_packet_unref(pkt);
        return -1;
    }
    av_packet_move_ref(pkt1, pkt);

    SDL_LockMutex(q->mutex);
    ret = packet_queue_put_private(q, pkt1);
    SDL_UnlockMutex(q->mutex);

    if (ret < 0)
        av_packet_free(&pkt1);

    return ret;
}

static int packet_queue_put_nullpacket(PacketQueue *q, AVPacket *pkt, int stream_index)
{
    pkt->stream_index = stream_index;
    return packet_queue_put(q, pkt);
}

/* packet queue handling */
static int packet_queue_init(PacketQueue *q)
{
    memset(q, 0, sizeof(PacketQueue));
    q->pkt_list = av_fifo_alloc2(1, sizeof(MyAVPacketList), AV_FIFO_FLAG_AUTO_GROW);
    if (!q->pkt_list)
        return AVERROR(ENOMEM);
    q->mutex = SDL_CreateMutex();
    if (!q->mutex) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateMutex(): %s\n", SDL_GetError());
        return AVERROR(ENOMEM);
    }
    q->cond = SDL_CreateCond();
    if (!q->cond) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateCond(): %s\n", SDL_GetError());
        return AVERROR(ENOMEM);
    }
    q->abort_request = 1;
    return 0;
}

static void packet_queue_flush(PacketQueue *q)
{
    MyAVPacketList pkt1;

    SDL_LockMutex(q->mutex);
    while (av_fifo_read(q->pkt_list, &pkt1, 1) >= 0)
        av_packet_free(&pkt1.pkt);
    q->nb_packets = 0;
    q->size = 0;
    q->duration = 0;
    q->serial++;
    SDL_UnlockMutex(q->mutex);
}

static void packet_queue_destroy(PacketQueue *q)
{
    packet_queue_flush(q);
    av_fifo_freep2(&q->pkt_list);
    SDL_DestroyMutex(q->mutex);
    SDL_DestroyCond(q->cond);
}

static void packet_queue_abort(PacketQueue *q)
{
    SDL_LockMutex(q->mutex);

    q->abort_request = 1;

    SDL_CondSignal(q->cond);

    SDL_UnlockMutex(q->mutex);
}

static void packet_queue_start(PacketQueue *q)
{
    SDL_LockMutex(q->mutex);
    q->abort_request = 0;
    q->serial++;
    SDL_UnlockMutex(q->mutex);
}

/* return < 0 if aborted, 0 if no packet and > 0 if packet.  */
static int packet_queue_get(PacketQueue *q, AVPacket *pkt, int block, int *serial)
{
    MyAVPacketList pkt1;
    int ret;

    SDL_LockMutex(q->mutex);

    for (;;) {
        if (q->abort_request) {
            ret = -1;
            break;
        }

        if (av_fifo_read(q->pkt_list, &pkt1, 1) >= 0) {
            q->nb_packets--;
            q->size -= pkt1.pkt->size + sizeof(pkt1);
            q->duration -= pkt1.pkt->duration;
            av_packet_move_ref(pkt, pkt1.pkt);
            if (serial)
                *serial = pkt1.serial;
            av_packet_free(&pkt1.pkt);
            ret = 1;
            break;
        } else if (!block) {
            ret = 0;
            break;
        } else {
            SDL_CondWait(q->cond, q->mutex);
        }
    }
    SDL_UnlockMutex(q->mutex);
    return ret;
}

static int decoder_init(Decoder *d, AVCodecContext *avctx, PacketQueue *queue, SDL_cond *empty_queue_cond) {
    memset(d, 0, sizeof(Decoder));
    d->pkt = av_packet_alloc();
    if (!d->pkt)
        return AVERROR(ENOMEM);
    d->avctx = avctx;
    d->queue = queue;
    d->empty_queue_cond = empty_queue_cond;
    d->start_pts = AV_NOPTS_VALUE;
    d->pkt_serial = -1;
    return 0;
}

static int decoder_decode_frame(Decoder *d, AVFrame *frame, AVSubtitle *sub) {
    int ret = AVERROR(EAGAIN);

    for (;;) {
        if (d->queue->serial == d->pkt_serial) {
            do {
                if (d->queue->abort_request)
                    return -1;

                switch (d->avctx->codec_type) {
                    case AVMEDIA_TYPE_VIDEO:
                        ret = avcodec_receive_frame(d->avctx, frame);
                        if (ret >= 0) {
                            if (decoder_reorder_pts == -1) {
                                frame->pts = frame->best_effort_timestamp;
                            } else if (!decoder_reorder_pts) {
                                frame->pts = frame->pkt_dts;
                            }
                        }
                        break;
                    case AVMEDIA_TYPE_AUDIO:
                        ret = avcodec_receive_frame(d->avctx, frame);
                        if (ret >= 0) {
                            AVRational tb = (AVRational){1, frame->sample_rate};
                            if (frame->pts != AV_NOPTS_VALUE)
                                frame->pts = av_rescale_q(frame->pts, d->avctx->pkt_timebase, tb);
                            else if (d->next_pts != AV_NOPTS_VALUE)
                                frame->pts = av_rescale_q(d->next_pts, d->next_pts_tb, tb);
                            if (frame->pts != AV_NOPTS_VALUE) {
                                d->next_pts = frame->pts + frame->nb_samples;
                                d->next_pts_tb = tb;
                            }
                        }
                        break;
                }
                if (ret == AVERROR_EOF) {
                    d->finished = d->pkt_serial;
                    avcodec_flush_buffers(d->avctx);
                    return 0;
                }
                if (ret >= 0)
                    return 1;
            } while (ret != AVERROR(EAGAIN));
        }

        do {
            if (d->queue->nb_packets == 0)
                SDL_CondSignal(d->empty_queue_cond);
            if (d->packet_pending) {
                d->packet_pending = 0;
            } else {
                int old_serial = d->pkt_serial;
                if (packet_queue_get(d->queue, d->pkt, 1, &d->pkt_serial) < 0)
                    return -1;
                if (old_serial != d->pkt_serial) {
                    avcodec_flush_buffers(d->avctx);
                    d->finished = 0;
                    d->next_pts = d->start_pts;
                    d->next_pts_tb = d->start_pts_tb;
                }
            }
            if (d->queue->serial == d->pkt_serial)
                break;
            av_packet_unref(d->pkt);
        } while (1);

        if (d->avctx->codec_type == AVMEDIA_TYPE_SUBTITLE) {
            int got_frame = 0;
            ret = avcodec_decode_subtitle2(d->avctx, sub, &got_frame, d->pkt);
            if (ret < 0) {
                ret = AVERROR(EAGAIN);
            } else {
                if (got_frame && !d->pkt->data) {
                    d->packet_pending = 1;
                }
                ret = got_frame ? 0 : (d->pkt->data ? AVERROR(EAGAIN) : AVERROR_EOF);
            }
            av_packet_unref(d->pkt);
        } else {
            if (d->pkt->buf && !d->pkt->opaque_ref) {
                FrameData *fd;

                d->pkt->opaque_ref = av_buffer_allocz(sizeof(*fd));
                if (!d->pkt->opaque_ref)
                    return AVERROR(ENOMEM);
                fd = (FrameData*)d->pkt->opaque_ref->data;
                fd->pkt_pos = d->pkt->pos;
            }

            if (avcodec_send_packet(d->avctx, d->pkt) == AVERROR(EAGAIN)) {
                av_log(d->avctx, AV_LOG_ERROR, "Receive_frame and send_packet both returned EAGAIN, which is an API violation.\n");
                d->packet_pending = 1;
            } else {
                av_packet_unref(d->pkt);
            }
        }
    }
}

static void decoder_destroy(Decoder *d) {
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->avctx);
}

static void frame_queue_unref_item(Frame *vp)
{
    av_frame_unref(vp->frame);
    avsubtitle_free(&vp->sub);
}

static int frame_queue_init(FrameQueue *f, PacketQueue *pktq, int max_size, int keep_last)
{
    int i;
    memset(f, 0, sizeof(FrameQueue));
    if (!(f->mutex = SDL_CreateMutex())) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateMutex(): %s\n", SDL_GetError());
        return AVERROR(ENOMEM);
    }
    if (!(f->cond = SDL_CreateCond())) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateCond(): %s\n", SDL_GetError());
        return AVERROR(ENOMEM);
    }
    f->pktq = pktq;
    f->max_size = FFMIN(max_size, FRAME_QUEUE_SIZE);
    f->keep_last = !!keep_last;
    for (i = 0; i < f->max_size; i++)
        if (!(f->queue[i].frame = av_frame_alloc()))
            return AVERROR(ENOMEM);
    return 0;
}

static void frame_queue_destroy(FrameQueue *f)
{
    int i;
    for (i = 0; i < f->max_size; i++) {
        Frame *vp = &f->queue[i];
        frame_queue_unref_item(vp);
        av_frame_free(&vp->frame);
    }
    SDL_DestroyMutex(f->mutex);
    SDL_DestroyCond(f->cond);
}

static void frame_queue_signal(FrameQueue *f)
{
    SDL_LockMutex(f->mutex);
    SDL_CondSignal(f->cond);
    SDL_UnlockMutex(f->mutex);
}

static Frame *frame_queue_peek(FrameQueue *f)
{
    return &f->queue[(f->rindex + f->rindex_shown) % f->max_size];
}

static Frame *frame_queue_peek_next(FrameQueue *f)
{
    return &f->queue[(f->rindex + f->rindex_shown + 1) % f->max_size];
}

static Frame *frame_queue_peek_last(FrameQueue *f)
{
    return &f->queue[f->rindex];
}

static Frame *frame_queue_peek_writable(FrameQueue *f)
{
    /* wait until we have space to put a new frame */
    SDL_LockMutex(f->mutex);
    while (f->size >= f->max_size &&
           !f->pktq->abort_request) {
        SDL_CondWait(f->cond, f->mutex);
    }
    SDL_UnlockMutex(f->mutex);

    if (f->pktq->abort_request)
        return NULL;

    return &f->queue[f->windex];
}

static Frame *frame_queue_peek_readable(FrameQueue *f)
{
    /* wait until we have a readable a new frame */
    SDL_LockMutex(f->mutex);
    while (f->size - f->rindex_shown <= 0 &&
           !f->pktq->abort_request) {
        SDL_CondWait(f->cond, f->mutex);
    }
    SDL_UnlockMutex(f->mutex);

    if (f->pktq->abort_request)
        return NULL;

    return &f->queue[(f->rindex + f->rindex_shown) % f->max_size];
}

static void frame_queue_push(FrameQueue *f)
{
    if (++f->windex == f->max_size)
        f->windex = 0;
    SDL_LockMutex(f->mutex);
    f->size++;
    SDL_CondSignal(f->cond);
    SDL_UnlockMutex(f->mutex);
}

static void frame_queue_next(FrameQueue *f)
{
    if (f->keep_last && !f->rindex_shown) {
        f->rindex_shown = 1;
        return;
    }
    frame_queue_unref_item(&f->queue[f->rindex]);
    if (++f->rindex == f->max_size)
        f->rindex = 0;
    SDL_LockMutex(f->mutex);
    f->size--;
    SDL_CondSignal(f->cond);
    SDL_UnlockMutex(f->mutex);
}

/* return the number of undisplayed frames in the queue */
static int frame_queue_nb_remaining(FrameQueue *f)
{
    return f->size - f->rindex_shown;
}

/* return last shown position */
static int64_t frame_queue_last_pos(FrameQueue *f)
{
    Frame *fp = &f->queue[f->rindex];
    if (f->rindex_shown && fp->serial == f->pktq->serial)
        return fp->pos;
    else
        return -1;
}

static void decoder_abort(Decoder *d, FrameQueue *fq)
{
    packet_queue_abort(d->queue);
    frame_queue_signal(fq);
    SDL_WaitThread(d->decoder_tid, NULL);
    d->decoder_tid = NULL;
    packet_queue_flush(d->queue);
}

static inline void fill_rectangle(int x, int y, int w, int h)
{
    SDL_Rect rect;
    rect.x = x;
    rect.y = y;
    rect.w = w;
    rect.h = h;
    if (w && h)
        SDL_RenderFillRect(renderer, &rect);
}

static int realloc_texture(SDL_Texture **texture, Uint32 new_format, int new_width, int new_height, SDL_BlendMode blendmode, int init_texture)
{
    Uint32 format;
    int access, w, h;
    if (!*texture || SDL_QueryTexture(*texture, &format, &access, &w, &h) < 0 || new_width != w || new_height != h || new_format != format) {
        void *pixels;
        int pitch;
        if (*texture)
            SDL_DestroyTexture(*texture);
        if (!(*texture = SDL_CreateTexture(renderer, new_format, SDL_TEXTUREACCESS_STREAMING, new_width, new_height)))
            return -1;
        if (SDL_SetTextureBlendMode(*texture, blendmode) < 0)
            return -1;
        if (init_texture) {
            if (SDL_LockTexture(*texture, NULL, &pixels, &pitch) < 0)
                return -1;
            memset(pixels, 0, pitch * new_height);
            SDL_UnlockTexture(*texture);
        }
        av_log(NULL, AV_LOG_VERBOSE, "Created %dx%d texture with %s.\n", new_width, new_height, SDL_GetPixelFormatName(new_format));
    }
    return 0;
}

/* scaling: 0 = keep aspect (fit), 1 = fill+crop, 2 = stretch. Passed
 * explicitly (not read from the global) so window-size computation can force
 * fit even while the user's display mode is fill/stretch — otherwise the
 * INT_MAX "no limit" sentinel used for sizing would be treated as a real
 * window to cover, blowing the size up to INT_MAX. */
static void calculate_display_rect(SDL_Rect *rect,
                                   int scr_xleft, int scr_ytop, int scr_width, int scr_height,
                                   int pic_width, int pic_height, AVRational pic_sar,
                                   int scaling)
{
    AVRational aspect_ratio = pic_sar;
    int64_t width, height, x, y;

    if (av_cmp_q(aspect_ratio, av_make_q(0, 1)) <= 0)
        aspect_ratio = av_make_q(1, 1);

    aspect_ratio = av_mul_q(aspect_ratio, av_make_q(pic_width, pic_height));

    if (scaling == 2) {
        /* stretch: fill the window exactly, ignoring the aspect ratio */
        rect->x = scr_xleft;
        rect->y = scr_ytop;
        rect->w = FFMAX(scr_width,  1);
        rect->h = FFMAX(scr_height, 1);
        return;
    }

    /* XXX: we suppose the screen has a 1.0 pixel ratio */
    height = scr_height;
    width = av_rescale(height, aspect_ratio.num, aspect_ratio.den) & ~1;
    if (scaling == 1) {
        /* fill: scale up to cover the window (aspect kept), crop overflow */
        if (width < scr_width) {
            width = scr_width;
            height = av_rescale(width, aspect_ratio.den, aspect_ratio.num) & ~1;
        }
    } else if (width > scr_width) {
        /* fit (default): letterbox/pillarbox inside the window */
        width = scr_width;
        height = av_rescale(width, aspect_ratio.den, aspect_ratio.num) & ~1;
    }
    x = (scr_width - width) / 2;
    y = (scr_height - height) / 2;
    rect->x = scr_xleft + x; /* negative in fill mode -> cropped by the window */
    rect->y = scr_ytop  + y;
    rect->w = FFMAX((int)width,  1);
    rect->h = FFMAX((int)height, 1);
}

static void get_sdl_pix_fmt_and_blendmode(int format, Uint32 *sdl_pix_fmt, SDL_BlendMode *sdl_blendmode)
{
    int i;
    *sdl_blendmode = SDL_BLENDMODE_NONE;
    *sdl_pix_fmt = SDL_PIXELFORMAT_UNKNOWN;
    if (format == AV_PIX_FMT_RGB32   ||
        format == AV_PIX_FMT_RGB32_1 ||
        format == AV_PIX_FMT_BGR32   ||
        format == AV_PIX_FMT_BGR32_1)
        *sdl_blendmode = SDL_BLENDMODE_BLEND;
    for (i = 0; i < FF_ARRAY_ELEMS(sdl_texture_format_map); i++) {
        if (format == sdl_texture_format_map[i].format) {
            *sdl_pix_fmt = sdl_texture_format_map[i].texture_fmt;
            return;
        }
    }
}

static int upload_texture(SDL_Texture **tex, AVFrame *frame)
{
    int ret = 0;
    Uint32 sdl_pix_fmt;
    SDL_BlendMode sdl_blendmode;
    get_sdl_pix_fmt_and_blendmode(frame->format, &sdl_pix_fmt, &sdl_blendmode);
    if (realloc_texture(tex, sdl_pix_fmt == SDL_PIXELFORMAT_UNKNOWN ? SDL_PIXELFORMAT_ARGB8888 : sdl_pix_fmt, frame->width, frame->height, sdl_blendmode, 0) < 0)
        return -1;
    switch (sdl_pix_fmt) {
        case SDL_PIXELFORMAT_IYUV:
            if (frame->linesize[0] > 0 && frame->linesize[1] > 0 && frame->linesize[2] > 0) {
                ret = SDL_UpdateYUVTexture(*tex, NULL, frame->data[0], frame->linesize[0],
                                                       frame->data[1], frame->linesize[1],
                                                       frame->data[2], frame->linesize[2]);
            } else if (frame->linesize[0] < 0 && frame->linesize[1] < 0 && frame->linesize[2] < 0) {
                ret = SDL_UpdateYUVTexture(*tex, NULL, frame->data[0] + frame->linesize[0] * (frame->height                    - 1), -frame->linesize[0],
                                                       frame->data[1] + frame->linesize[1] * (AV_CEIL_RSHIFT(frame->height, 1) - 1), -frame->linesize[1],
                                                       frame->data[2] + frame->linesize[2] * (AV_CEIL_RSHIFT(frame->height, 1) - 1), -frame->linesize[2]);
            } else {
                av_log(NULL, AV_LOG_ERROR, "Mixed negative and positive linesizes are not supported.\n");
                return -1;
            }
            break;
        default:
            if (frame->linesize[0] < 0) {
                ret = SDL_UpdateTexture(*tex, NULL, frame->data[0] + frame->linesize[0] * (frame->height - 1), -frame->linesize[0]);
            } else {
                ret = SDL_UpdateTexture(*tex, NULL, frame->data[0], frame->linesize[0]);
            }
            break;
    }
    return ret;
}

static enum AVColorSpace sdl_supported_color_spaces[] = {
    AVCOL_SPC_BT709,
    AVCOL_SPC_BT470BG,
    AVCOL_SPC_SMPTE170M,
};

static enum AVAlphaMode sdl_supported_alpha_modes[] = {
    AVALPHA_MODE_UNSPECIFIED,
    AVALPHA_MODE_STRAIGHT,
};

static void set_sdl_yuv_conversion_mode(AVFrame *frame)
{
#if SDL_VERSION_ATLEAST(2,0,8)
    SDL_YUV_CONVERSION_MODE mode = SDL_YUV_CONVERSION_AUTOMATIC;
    if (frame && (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUYV422 || frame->format == AV_PIX_FMT_UYVY422)) {
        if (frame->color_range == AVCOL_RANGE_JPEG)
            mode = SDL_YUV_CONVERSION_JPEG;
        else if (frame->colorspace == AVCOL_SPC_BT709)
            mode = SDL_YUV_CONVERSION_BT709;
        else if (frame->colorspace == AVCOL_SPC_BT470BG || frame->colorspace == AVCOL_SPC_SMPTE170M)
            mode = SDL_YUV_CONVERSION_BT601;
    }
    SDL_SetYUVConversionMode(mode); /* FIXME: no support for linear transfer */
#endif
}

static void draw_video_background(VideoState *is)
{
    const int tile_size = VIDEO_BACKGROUND_TILE_SIZE;
    SDL_Rect *rect = &is->render_params.target_rect;
    SDL_BlendMode blendMode;

    if (!SDL_GetTextureBlendMode(is->vid_texture, &blendMode) && blendMode == SDL_BLENDMODE_BLEND) {
        switch (is->render_params.video_background_type) {
        case VIDEO_BACKGROUND_TILES:
            SDL_SetRenderDrawColor(renderer, 237, 237, 237, 255);
            fill_rectangle(rect->x, rect->y, rect->w, rect->h);
            SDL_SetRenderDrawColor(renderer, 222, 222, 222, 255);
            for (int x = 0; x < rect->w; x += tile_size * 2)
                fill_rectangle(rect->x + x, rect->y, FFMIN(tile_size, rect->w - x), rect->h);
            for (int y = 0; y < rect->h; y += tile_size * 2)
                fill_rectangle(rect->x, rect->y + y, rect->w, FFMIN(tile_size, rect->h - y));
            SDL_SetRenderDrawColor(renderer, 237, 237, 237, 255);
            for (int y = 0; y < rect->h; y += tile_size * 2) {
                int h = FFMIN(tile_size, rect->h - y);
                for (int x = 0; x < rect->w; x += tile_size * 2)
                    fill_rectangle(x + rect->x, y + rect->y, FFMIN(tile_size, rect->w - x), h);
            }
            break;
        case VIDEO_BACKGROUND_COLOR: {
            const uint8_t *c = is->render_params.video_background_color;
            SDL_SetRenderDrawColor(renderer, c[0], c[1], c[2], c[3]);
            fill_rectangle(rect->x, rect->y, rect->w, rect->h);
            break;
        }
        case VIDEO_BACKGROUND_NONE:
            SDL_SetTextureBlendMode(is->vid_texture, SDL_BLENDMODE_NONE);
            break;
        }
    }
}

static void video_image_display(VideoState *is)
{
    Frame *vp;
    Frame *sp = NULL;
    SDL_Rect *rect = &is->render_params.target_rect;
    int hw_drawn = 0;

    vp = frame_queue_peek_last(&is->pictq);
    calculate_display_rect(rect, is->xleft, is->ytop, is->width, is->height, vp->width, vp->height, vp->sar, video_scaling);
    if (vk_renderer) {
        vk_renderer_display(vk_renderer, vp->frame, &is->render_params);
        return;
    }

    if (is->subtitle_st && subtitle_shown) {
        if (frame_queue_nb_remaining(&is->subpq) > 0) {
            sp = frame_queue_peek(&is->subpq);

            if (vp->pts >= sp->pts + ((float) sp->sub.start_display_time / 1000)) {
                if (!sp->uploaded) {
                    uint8_t* pixels[4];
                    int pitch[4];
                    int i;
                    if (!sp->width || !sp->height) {
                        sp->width = vp->width;
                        sp->height = vp->height;
                    }
                    if (realloc_texture(&is->sub_texture, SDL_PIXELFORMAT_ARGB8888, sp->width, sp->height, SDL_BLENDMODE_BLEND, 1) < 0)
                        return;

                    for (i = 0; i < sp->sub.num_rects; i++) {
                        AVSubtitleRect *sub_rect = sp->sub.rects[i];

                        sub_rect->x = av_clip(sub_rect->x, 0, sp->width );
                        sub_rect->y = av_clip(sub_rect->y, 0, sp->height);
                        sub_rect->w = av_clip(sub_rect->w, 0, sp->width  - sub_rect->x);
                        sub_rect->h = av_clip(sub_rect->h, 0, sp->height - sub_rect->y);

                        is->sub_convert_ctx = sws_getCachedContext(is->sub_convert_ctx,
                            sub_rect->w, sub_rect->h, AV_PIX_FMT_PAL8,
                            sub_rect->w, sub_rect->h, AV_PIX_FMT_BGRA,
                            0, NULL, NULL, NULL);
                        if (!is->sub_convert_ctx) {
                            av_log(NULL, AV_LOG_FATAL, "Cannot initialize the conversion context\n");
                            return;
                        }
                        if (!SDL_LockTexture(is->sub_texture, (SDL_Rect *)sub_rect, (void **)pixels, pitch)) {
                            sws_scale(is->sub_convert_ctx, (const uint8_t * const *)sub_rect->data, sub_rect->linesize,
                                      0, sub_rect->h, pixels, pitch);
                            SDL_UnlockTexture(is->sub_texture);
                        }
                    }
                    sp->uploaded = 1;
                }
            } else
                sp = NULL;
        }
    }

    draw_video_background(is);

    /* lada: if a restored (de-mosaiced) frame for this pts is ready, display it in
     * place of the original and let it flow through the same FSR passes. When it is
     * not ready yet (buffering, or the sidecar is behind) we fall through to the
     * normal path and show the original frame - playback never stalls. */
    if (lada_active()) {
        const uint8_t *lrgb;
        int lw, lh;
        if (lada_frame_for(vp->pts, vp->duration, &lrgb, &lw, &lh) &&
            realloc_texture(&lada_texture, SDL_PIXELFORMAT_RGB24, lw, lh, SDL_BLENDMODE_NONE, 0) >= 0) {
            SDL_UpdateTexture(lada_texture, NULL, lrgb, lw * 3);
            if (!fsr || !fsr_draw(renderer, lada_texture, lw, lh, rect, 0, fsr_sharpness))
                SDL_RenderCopyEx(renderer, lada_texture, NULL, rect, 0, NULL, 0);
            hw_drawn = 1;   /* skip the original hardware/software draw below */
            goto lada_done;
        }
    }

    if (vp->frame->format == AV_PIX_FMT_D3D11) {
        hw_drawn = fsr_hw_draw(renderer, vp->frame, rect, fsr, fsr_sharpness);
        if (!hw_drawn) {
            /* Zero-copy display unavailable: convert this frame in place and
             * fall through to the regular upload path. Subsequent frames are
             * copied back on the decoder thread. */
            AVFrame *sw_frame = av_frame_alloc();

            if (!sw_frame)
                return;
            /* Properties too, not just pixels: set_sdl_yuv_conversion_mode
             * below picks the YUV->RGB matrix from colorspace and
             * color_range, which transfer_data alone leaves unset. */
            if (av_hwframe_transfer_data(sw_frame, vp->frame, 0) < 0 ||
                av_frame_copy_props(sw_frame, vp->frame) < 0) {
                av_frame_free(&sw_frame);
                return;
            }
            av_frame_unref(vp->frame);
            av_frame_move_ref(vp->frame, sw_frame);
            av_frame_free(&sw_frame);
        }
    }

    if (!hw_drawn) {
        set_sdl_yuv_conversion_mode(vp->frame);

        if (!vp->uploaded) {
            if (upload_texture(&is->vid_texture, vp->frame) < 0) {
                set_sdl_yuv_conversion_mode(NULL);
                return;
            }
            vp->uploaded = 1;
            vp->flip_v = vp->frame->linesize[0] < 0;
        }

        /* fsr_draw also carries the 360 viewer, so it is called when
         * either is wanted rather than only for FSR. */
        if ((!fsr && !fsr_sphere_active()) ||
            !fsr_draw(renderer, is->vid_texture, vp->width, vp->height, rect,
                      vp->flip_v, fsr_sharpness))
            SDL_RenderCopyEx(renderer, is->vid_texture, NULL, rect, 0, NULL, vp->flip_v ? SDL_FLIP_VERTICAL : 0);
        set_sdl_yuv_conversion_mode(NULL);
    }
lada_done:
    if (sp) {
#if USE_ONEPASS_SUBTITLE_RENDER
        SDL_RenderCopy(renderer, is->sub_texture, NULL, rect);
#else
        int i;
        double xratio = (double)rect->w / (double)sp->width;
        double yratio = (double)rect->h / (double)sp->height;
        for (i = 0; i < sp->sub.num_rects; i++) {
            SDL_Rect *sub_rect = (SDL_Rect*)sp->sub.rects[i];
            SDL_Rect target = {.x = rect.x + sub_rect->x * xratio,
                               .y = rect.y + sub_rect->y * yratio,
                               .w = sub_rect->w * xratio,
                               .h = sub_rect->h * yratio};
            SDL_RenderCopy(renderer, is->sub_texture, sub_rect, &target);
        }
#endif
    }
}

static inline int compute_mod(int a, int b)
{
    return a < 0 ? a%b + b : a%b;
}

static void video_audio_display(VideoState *s)
{
    int i, i_start, x, y1, y, ys, delay, n, nb_display_channels;
    int ch, channels, h, h2;
    int64_t time_diff;
    int rdft_bits, nb_freq;

    for (rdft_bits = 1; (1 << rdft_bits) < 2 * s->height; rdft_bits++)
        ;
    nb_freq = 1 << (rdft_bits - 1);

    /* compute display index : center on currently output samples */
    channels = s->audio_tgt.ch_layout.nb_channels;
    nb_display_channels = channels;
    if (!s->paused) {
        int data_used= s->show_mode == SHOW_MODE_WAVES ? s->width : (2*nb_freq);
        n = 2 * channels;
        delay = s->audio_write_buf_size;
        delay /= n;

        /* to be more precise, we take into account the time spent since
           the last buffer computation */
        if (audio_callback_time) {
            time_diff = av_gettime_relative() - audio_callback_time;
            delay -= (time_diff * s->audio_tgt.freq) / 1000000;
        }

        delay += 2 * data_used;
        if (delay < data_used)
            delay = data_used;

        i_start= x = compute_mod(s->sample_array_index - delay * channels, SAMPLE_ARRAY_SIZE);
        if (s->show_mode == SHOW_MODE_WAVES) {
            h = INT_MIN;
            for (i = 0; i < 1000; i += channels) {
                int idx = (SAMPLE_ARRAY_SIZE + x - i) % SAMPLE_ARRAY_SIZE;
                int a = s->sample_array[idx];
                int b = s->sample_array[(idx + 4 * channels) % SAMPLE_ARRAY_SIZE];
                int c = s->sample_array[(idx + 5 * channels) % SAMPLE_ARRAY_SIZE];
                int d = s->sample_array[(idx + 9 * channels) % SAMPLE_ARRAY_SIZE];
                int score = a - d;
                if (h < score && (b ^ c) < 0) {
                    h = score;
                    i_start = idx;
                }
            }
        }

        s->last_i_start = i_start;
    } else {
        i_start = s->last_i_start;
    }

    if (s->show_mode == SHOW_MODE_WAVES) {
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);

        /* total height for one channel */
        h = s->height / nb_display_channels;
        /* graph height / 2 */
        h2 = (h * 9) / 20;
        for (ch = 0; ch < nb_display_channels; ch++) {
            i = i_start + ch;
            y1 = s->ytop + ch * h + (h / 2); /* position of center line */
            for (x = 0; x < s->width; x++) {
                y = (s->sample_array[i] * h2) >> 15;
                if (y < 0) {
                    y = -y;
                    ys = y1 - y;
                } else {
                    ys = y1;
                }
                fill_rectangle(s->xleft + x, ys, 1, y);
                i += channels;
                if (i >= SAMPLE_ARRAY_SIZE)
                    i -= SAMPLE_ARRAY_SIZE;
            }
        }

        SDL_SetRenderDrawColor(renderer, 0, 0, 255, 255);

        for (ch = 1; ch < nb_display_channels; ch++) {
            y = s->ytop + ch * h;
            fill_rectangle(s->xleft, y, s->width, 1);
        }
    } else {
        int err = 0;
        if (realloc_texture(&s->vis_texture, SDL_PIXELFORMAT_ARGB8888, s->width, s->height, SDL_BLENDMODE_NONE, 1) < 0)
            return;

        if (s->xpos >= s->width)
            s->xpos = 0;
        nb_display_channels= FFMIN(nb_display_channels, 2);
        if (rdft_bits != s->rdft_bits) {
            const float rdft_scale = 1.0;
            av_tx_uninit(&s->rdft);
            av_freep(&s->real_data);
            av_freep(&s->rdft_data);
            s->rdft_bits = rdft_bits;
            s->real_data = av_malloc_array(nb_freq, 4 *sizeof(*s->real_data));
            s->rdft_data = av_malloc_array(nb_freq + 1, 2 *sizeof(*s->rdft_data));
            err = av_tx_init(&s->rdft, &s->rdft_fn, AV_TX_FLOAT_RDFT,
                             0, 1 << rdft_bits, &rdft_scale, 0);
        }
        if (err < 0 || !s->rdft_data) {
            av_log(NULL, AV_LOG_ERROR, "Failed to allocate buffers for RDFT, switching to waves display\n");
            s->show_mode = SHOW_MODE_WAVES;
        } else {
            float *data_in[2];
            AVComplexFloat *data[2];
            SDL_Rect rect = {.x = s->xpos, .y = 0, .w = 1, .h = s->height};
            uint32_t *pixels;
            int pitch;
            for (ch = 0; ch < nb_display_channels; ch++) {
                data_in[ch] = s->real_data + 2 * nb_freq * ch;
                data[ch] = s->rdft_data + nb_freq * ch;
                i = i_start + ch;
                for (x = 0; x < 2 * nb_freq; x++) {
                    double w = (x-nb_freq) * (1.0 / nb_freq);
                    data_in[ch][x] = s->sample_array[i] * (1.0 - w * w);
                    i += channels;
                    if (i >= SAMPLE_ARRAY_SIZE)
                        i -= SAMPLE_ARRAY_SIZE;
                }
                s->rdft_fn(s->rdft, data[ch], data_in[ch], sizeof(float));
                data[ch][0].im = data[ch][nb_freq].re;
                data[ch][nb_freq].re = 0;
            }
            /* Least efficient way to do this, we should of course
             * directly access it but it is more than fast enough. */
            if (!SDL_LockTexture(s->vis_texture, &rect, (void **)&pixels, &pitch)) {
                pitch >>= 2;
                pixels += pitch * s->height;
                for (y = 0; y < s->height; y++) {
                    double w = 1 / sqrt(nb_freq);
                    int a = sqrt(w * sqrt(data[0][y].re * data[0][y].re + data[0][y].im * data[0][y].im));
                    int b = (nb_display_channels == 2 ) ? sqrt(w * hypot(data[1][y].re, data[1][y].im))
                                                        : a;
                    a = FFMIN(a, 255);
                    b = FFMIN(b, 255);
                    pixels -= pitch;
                    *pixels = (a << 16) + (b << 8) + ((a+b) >> 1);
                }
                SDL_UnlockTexture(s->vis_texture);
            }
            SDL_RenderCopy(renderer, s->vis_texture, NULL, NULL);
        }
        if (!s->paused)
            s->xpos++;
    }
}

static void stream_component_close(VideoState *is, int stream_index)
{
    AVFormatContext *ic = is->ic;
    AVCodecParameters *codecpar;

    if (stream_index < 0 || stream_index >= ic->nb_streams)
        return;
    codecpar = ic->streams[stream_index]->codecpar;

    switch (codecpar->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        /* Detach the callback from this stream, but leave the device open and
         * running (it emits silence with no owner). Closing it here - what
         * stock ffplay does - tears down and re-creates the output stream on
         * every file switch, and the endpoint needs a moment to come back:
         * with PgDn through a music folder that swallows the opening of each
         * track. The device is closed for good in do_exit(). */
        SDL_LockAudioDevice(audio_dev);
        audio_owner = NULL;
        SDL_UnlockAudioDevice(audio_dev);
        decoder_abort(&is->auddec, &is->sampq);
        decoder_destroy(&is->auddec);
        swr_free(&is->swr_ctx);
        av_freep(&is->audio_buf1);
        is->audio_buf1_size = 0;
        is->audio_buf = NULL;

        if (is->rdft) {
            av_tx_uninit(&is->rdft);
            av_freep(&is->real_data);
            av_freep(&is->rdft_data);
            is->rdft = NULL;
            is->rdft_bits = 0;
        }
        break;
    case AVMEDIA_TYPE_VIDEO:
        decoder_abort(&is->viddec, &is->pictq);
        decoder_destroy(&is->viddec);
        break;
    case AVMEDIA_TYPE_SUBTITLE:
        decoder_abort(&is->subdec, &is->subpq);
        decoder_destroy(&is->subdec);
        break;
    default:
        break;
    }

    ic->streams[stream_index]->discard = AVDISCARD_ALL;
    switch (codecpar->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        is->audio_st = NULL;
        is->audio_stream = -1;
        break;
    case AVMEDIA_TYPE_VIDEO:
        is->video_st = NULL;
        is->video_stream = -1;
        break;
    case AVMEDIA_TYPE_SUBTITLE:
        is->subtitle_st = NULL;
        is->subtitle_stream = -1;
        break;
    default:
        break;
    }
}

static void stream_close(VideoState *is)
{
    if (hud_is == is)
        hud_is = NULL;          /* nothing left for the info block to read */
    /* XXX: use a special url_shutdown call to abort parse cleanly */
    is->abort_request = 1;
    SDL_WaitThread(is->read_tid, NULL);

    thumb_close();
    fsr_album_reset();
    fsr_vis_reset();

    /* close each stream */
    if (is->audio_stream >= 0)
        stream_component_close(is, is->audio_stream);
    if (is->video_stream >= 0)
        stream_component_close(is, is->video_stream);
    if (is->subtitle_stream >= 0)
        stream_component_close(is, is->subtitle_stream);

    avformat_close_input(&is->ic);

    packet_queue_destroy(&is->videoq);
    packet_queue_destroy(&is->audioq);
    packet_queue_destroy(&is->subtitleq);

    /* free all pictures */
    frame_queue_destroy(&is->pictq);
    frame_queue_destroy(&is->sampq);
    frame_queue_destroy(&is->subpq);
    SDL_DestroyCond(is->continue_read_thread);
    sws_freeContext(is->sub_convert_ctx);
    av_free(is->filename);
    if (is->vis_texture)
        SDL_DestroyTexture(is->vis_texture);
    if (is->vid_texture)
        SDL_DestroyTexture(is->vid_texture);
    if (is->sub_texture)
        SDL_DestroyTexture(is->sub_texture);
    av_free(is);
}

/* Query the display refresh rate for frame-generation pacing (remote
 * sessions switch it at runtime); generated output is paced to the display
 * refresh so a high-fps source (e.g. 60 fps on a 120/144 Hz panel) can still
 * be interpolated. Bounded to keep the optical-flow cost sane at 4K. */
static void update_fg_refresh(void)
{
    SDL_DisplayMode mode;

    if (window &&
        !SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(window), &mode) &&
        mode.refresh_rate > 0) {
        int rate = FFMIN(mode.refresh_rate, 240);

        fg_refresh = 1.0 / rate;
        av_log(NULL, AV_LOG_INFO, "FG: display refresh %d Hz, pacing %d fps\n",
               mode.refresh_rate, rate);
    }
}

/* ---- persisted settings: last (non-maximized) window size and volume */
static int last_normal_w, last_normal_h; /* latest windowed (not maximized/
                                            fullscreen) client size */

static char *settings_path(char *buf, size_t n)
{
    const char *base = getenv("APPDATA");

    if (!base)
        return NULL;
    snprintf(buf, n, "%s\\ffplay.ini", base);
    return buf;
}

static void load_settings(void)
{
    char path[1024], line[128];
    FILE *f;

    if (!settings_path(path, sizeof(path)) || !(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof(line), f)) {
        int v;

        if (sscanf(line, "width=%d", &v) == 1 && v >= 160 && v <= 7680)
            default_width = screen_width = last_normal_w = v;
        else if (sscanf(line, "height=%d", &v) == 1 && v >= 90 && v <= 4320)
            default_height = screen_height = last_normal_h = v;
        else if (sscanf(line, "volume=%d", &v) == 1 && v >= 0 && v <= 100)
            startup_volume = v;
        else if (sscanf(line, "audio_stereo=%d", &v) == 1)
            audio_stereo = !!v;
        else if (sscanf(line, "audio_upmix=%d", &v) == 1)
            audio_upmix = !!v;
        else if (sscanf(line, "video_scaling=%d", &v) == 1 && v >= 0 && v <= 2)
            video_scaling = v;
        else if (sscanf(line, "fsr=%d", &v) == 1)
            fsr = !!v;             /* a remembered pick replaces the -1 auto */
        else if (sscanf(line, "fsr_fg=%d", &v) == 1)
            fsr_fg = !!v;
        else if (sscanf(line, "fg_rife=%d", &v) == 1)
            fg_rife_pref = fsr_rife = !!v;
        else if (sscanf(line, "dlss_fg=%d", &v) == 1)
            dlss_fg = !!v;
        else if (sscanf(line, "video_vis=%d", &v) == 1)
            video_vis = !!v;
        else if (sscanf(line, "dlss_nr=%d", &v) == 1 && v >= -1 && v <= 1)
            dlss_nr = v;
        else if (sscanf(line, "vsr=%d", &v) == 1 && v >= 0 && v <= 1)
            vsr = v;
        else if (sscanf(line, "vsr_scale=%d", &v) == 1 && v >= 2 && v <= 4)
            vsr_scale = v;
        else if (sscanf(line, "vr360_proj=%d", &v) == 1 &&
                 v >= 0 && v < FSR_VR_PROJ_N)
            vr360_proj = v;
        else if (sscanf(line, "saturation=%d", &v) == 1 && v >= 0 && v <= 200)
            saturation = v / 100.0f;
        /* dlss_nr_str / dlss_nr_prev were the old adjustable strength; they are
         * read and dropped so an existing file does not carry a 0 back in. */
        else if (sscanf(line, "dlss_nr_str=%d", &v) == 1 ||
                 sscanf(line, "dlss_nr_prev=%d", &v) == 1)
            ;
    }
    fclose(f);
}

static void save_settings(VideoState *is)
{
    char path[1024];
    FILE *f;
    int w = last_normal_w, h = last_normal_h;
    int vol = is ? (int)lrint(is->audio_volume * 100.0 / SDL_MIX_MAXVOLUME)
                 : startup_volume;

    if (!settings_path(path, sizeof(path)))
        return;
    if (window && !(SDL_GetWindowFlags(window) &
                    (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN |
                     SDL_WINDOW_MINIMIZED)))
        SDL_GetWindowSize(window, &w, &h);
    if (!(f = fopen(path, "w")))
        return;
    if (w > 0 && h > 0)
        fprintf(f, "width=%d\nheight=%d\n", w, h);
    fprintf(f, "volume=%d\n", av_clip(vol, 0, 100));
    fprintf(f, "audio_stereo=%d\n", audio_stereo);
    fprintf(f, "audio_upmix=%d\n", audio_upmix);
    fprintf(f, "video_scaling=%d\n", video_scaling);
    /* fsr is still -1 if no video stream ever opened; auto resolves to on. */
    fprintf(f, "fsr=%d\n", fsr != 0);
    fprintf(f, "fsr_fg=%d\n", !!fsr_fg);
    fprintf(f, "fg_rife=%d\n", fg_rife_pref);
    fprintf(f, "dlss_fg=%d\n", dlss_fg);
    fprintf(f, "video_vis=%d\n", video_vis);
    fprintf(f, "vsr=%d\n", vsr);
    fprintf(f, "vsr_scale=%d\n", vsr_scale);
    fprintf(f, "vr360_proj=%d\n", vr360_proj);
    fprintf(f, "saturation=%d\n", (int)lrintf(saturation * 100.0f));
    fprintf(f, "dlss_nr=%d\n", dlss_nr);

    fclose(f);
}

static void do_exit(VideoState *is)
{
    save_settings(is);
    lada_stop();
    if (lada_texture)
        SDL_DestroyTexture(lada_texture);
    if (is) {
        stream_close(is);
    }
    /* kept open across file switches (see audio_open), so close it here */
    if (audio_dev)
        SDL_CloseAudioDevice(audio_dev);
    ui_uninit();
    fsr_uninit();
    if (renderer)
        SDL_DestroyRenderer(renderer);
    if (vk_renderer)
        vk_renderer_destroy(vk_renderer);
    if (window)
        SDL_DestroyWindow(window);
    uninit_opts();
    for (int i = 0; i < nb_vfilters; i++)
        av_freep(&vfilters_list[i]);
    av_freep(&vfilters_list);
    av_freep(&video_codec_name);
    av_freep(&audio_codec_name);
    av_freep(&subtitle_codec_name);
    av_freep(&input_filename);
    avformat_network_deinit();
    if (show_status)
        printf("\n");
    SDL_Quit();
    av_log(NULL, AV_LOG_QUIET, "%s", "");
    exit(0);
}

static void sigterm_handler(int sig)
{
    exit(123);
}

static void set_default_window_size(int width, int height, AVRational sar)
{
    SDL_Rect rect;
    int max_width  = screen_width  ? screen_width  : INT_MAX;
    int max_height = screen_height ? screen_height : INT_MAX;
    if (max_width == INT_MAX && max_height == INT_MAX)
        max_height = height;
    /* window sizing always uses fit; the fill/stretch display mode must not
     * turn the INT_MAX sentinel into an INT_MAX-sized default window */
    calculate_display_rect(&rect, 0, 0, max_width, max_height, width, height, sar, 0);
    default_width  = rect.w;
    default_height = rect.h;
}

static int video_open(VideoState *is)
{
    int w,h;

    w = screen_width ? screen_width : default_width;
    h = screen_height ? screen_height : default_height;

    if (!window_title)
        window_title = input_filename;
    SDL_SetWindowTitle(window, window_title);

    SDL_SetWindowSize(window, w, h);
    /* position (centered by default) only on the first reveal: opening
     * another file must not move the window around */
    if (!(SDL_GetWindowFlags(window) & SDL_WINDOW_SHOWN))
        SDL_SetWindowPosition(window, screen_left, screen_top);
    if (is_full_screen)
        SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
    SDL_ShowWindow(window);

    is->width  = w;
    is->height = h;

    return 0;
}

static int64_t hud_frames_shown;      /* frames presented, for the info block */
static int    hud_src_w, hud_src_h;   /* source video dimensions */
static double hud_src_fps;            /* source frame rate */
static int    hud_hw;                 /* hardware decoding in use */
static int    hud_album;              /* album view is up (audio playback) */

/* Refresh the TAB-toggled status overlay: source resolution, source ->
 * presented frame rate (incl. generated frames) and the current
 * FSR/denoise/sharpness/FG state. */
static int  hud_last_fps;     /* presented frame rate, shared with the info block */
static void info_hud_update(void);

static void status_hud_update(int fps)
{
    char buf[128];
    int n = 0;

    if (fps >= 0)
        hud_last_fps = fps;
    if (!show_fps || !renderer)
        return;
    if (hud_src_w && hud_src_h)
        n += snprintf(buf + n, sizeof(buf) - n, "%dX%d\n",
                      hud_src_w, hud_src_h);
    if (hud_src_fps > 0)
        n += snprintf(buf + n, sizeof(buf) - n, "%d -> %d FPS\n",
                      (int)lrint(hud_src_fps), hud_last_fps);
    else
        n += snprintf(buf + n, sizeof(buf) - n, "%d FPS\n", hud_last_fps);
    /* show FG's effective state for this file: it only runs on the hardware
     * zero-copy path and when the source interval leaves room before the next
     * display refresh (mirrors the pacing gate in video_refresh). The multiplier
     * is shown too, since the panel can cap the presented rate (a 4X of 30 fps
     * still tops out at 60 on a 60 Hz panel, indistinguishable from 2X by the
     * FPS reading alone). */
    {
        int fg_on = fsr_fg && hud_hw && !hud_album &&
                    (hud_src_fps <= 0 || 1.0 / hud_src_fps > fg_refresh * 1.5);
        char fg_state[16];

        if (fg_on)
            /* name the engine: RIFE only takes over for sources small enough
             * to fit the time budget, so a 4K file still reads FLOW here */
            snprintf(fg_state, sizeof(fg_state), "%s %dX",
                     fsr_fg_nv_active() ? "DLSS" :
                     fsr_rife_active(hud_src_w, hud_src_h) ? "RIFE" : "FLOW",
                     av_clip(fg_mult, 2, 4));
        else
            snprintf(fg_state, sizeof(fg_state), "OFF");
        /* Name the restoration detection model alongside the rest of the pipeline
         * state: which one runs depends on the weights installed beside the sidecar,
         * and they differ enough in speed that it is worth seeing on screen rather
         * than only in the log. Empty until the sidecar reports it (and while the
         * engine is off), and then the line is omitted entirely. */
        const char *model = strcmp(lada_status(), "OFF") ? lada_model_name() : "";

        n += snprintf(buf + n, sizeof(buf) - n,
                      "FSR %s\nSHARP %d\nNR %s\nFG %s%s%s",
                      fsr ? "ON" : "OFF",
                      (int)lrint((2.0f - fsr_sharpness) / 2.0f * 100.0f),
                      fsr_denoise ? "ON" : "OFF", fg_state,
                      *model ? "\nMODEL " : "", model);
        /* "NR" above is the RCAS denoise term; this line is the DLSS model.
         * N/A means it was asked for but could not run here - no RTX 50, no
         * snippet DLL, or a software-decoded source. */
        if (dlss_nr && n < (int)sizeof(buf)) {
            char nr_state[8];

            if (fsr_nr_active())
                snprintf(nr_state, sizeof(nr_state), "%d", DLSS_NR_STRENGTH);
            else
                snprintf(nr_state, sizeof(nr_state), "N/A");
            n += snprintf(buf + n, sizeof(buf) - n, "\nDLSS %s", nr_state);
        }
        /* Super resolution. N/A means it was asked for but the driver would
         * not run it - not an RTX card, too old a driver, or a
         * software-decoded source that never reaches the processor. */
        if ((vsr > 0 || fsr_vsr_active()) && n < (int)sizeof(buf)) {
            if (fsr_vsr_active())
                n += snprintf(buf + n, sizeof(buf) - n, "\nVSR %dX",
                              fsr_vsr_scale());
            else
                n += snprintf(buf + n, sizeof(buf) - n, "\nVSR N/A");
        }
        if (fsr_sphere_active() && n < (int)sizeof(buf))
            n += snprintf(buf + n, sizeof(buf) - n, "\n360 %d/%d %dFOV\n%s",
                          (int)lrintf(fsr_sphere_yaw_deg()),
                          (int)lrintf(fsr_sphere_pitch_deg()),
                          (int)lrintf(fsr_sphere_fov_deg()),
                          fsr_sphere_proj_name(fsr_sphere_proj()));
        /* only worth a line while it is actually changing the picture */
        if (saturation != 1.0f && n < (int)sizeof(buf))
            n += snprintf(buf + n, sizeof(buf) - n, "\nCOLOR %d",
                          (int)lrintf(saturation * 100.0f));
        /* only worth a line while there is a tone map to tune */
        if (fsr_hdr_active() && n < (int)sizeof(buf))
            snprintf(buf + n, sizeof(buf) - n, "\nHDR %d", hdr_bright);
    }
    fsr_hud_set(renderer, buf);
    info_hud_update();
    {   /* restore-engine status on the left (e.g. "JASNA ACTIVE" / "LADA WAIT"),
         * shown only while an engine is engaged - nothing when it is off, so no
         * stray "JASNA OFF" sits in the corner. */
        if (strcmp(lada_status(), "OFF")) {
            /* Engine and state only - the detection model goes in the right-hand
             * readout above, next to the other pipeline state. */
            char lbuf[64];
            snprintf(lbuf, sizeof(lbuf), "%s %s",
                     lada_engine_name(), lada_status());
            fsr_hud_left_set(renderer, lbuf);
        } else {
            fsr_hud_left_set(renderer, "");
        }
    }
}


/* h:mm:ss.mmm, the way a player writes a position. */
static void hud_hms(char *out, size_t size, double t)
{
    int64_t ms;

    if (isnan(t) || t < 0)
        t = 0;
    ms = (int64_t)llrint(t * 1000.0);
    snprintf(out, size, "%d:%02d:%02d.%03d", (int)(ms / 3600000),
             (int)(ms / 60000 % 60), (int)(ms / 1000 % 60), (int)(ms % 1000));
}

static double get_master_clock(VideoState *is);

/* The media info block PotPlayer puts in the top-left corner, built here
 * because this is the only place that can see the format context, both codec
 * contexts and the display-pipeline state at the same time. It is deliberately
 * separate from status_hud_update() above: that one is the short pipeline
 * readout people watch while tuning, this is the "what am I actually playing"
 * dump. TAB raises both.
 *
 * Every line is "Label: value" - ui_info_set() splits on the first colon that
 * has a space after it to colour the halves, which is why the wall clock in
 * the Current Time line does not confuse it. Leading spaces indent.
 *
 * Nothing here is invented: a field that cannot be answered from the stream or
 * from the pipeline is left off the line rather than guessed at. */
static void info_hud_update(void)
{
    VideoState *is = hud_is;
    char buf[3072];
    int n = 0;

    if (!renderer)
        return;
    if (!show_fps || !is) {
        ui_info_set(renderer, NULL);
        return;
    }

    {   /* file, wall clock, and where in the track we are */
        const char *base = is->filename ? is->filename : "";
        time_t now = time(NULL);
        struct tm *lt = localtime(&now);
        double pos = get_master_clock(is);
        double dur = is->ic && is->ic->duration != AV_NOPTS_VALUE ?
                     is->ic->duration / (double)AV_TIME_BASE : 0.0;
        char cpos[32], cdur[32];

        for (const char *p = base; *p; p++)
            if (*p == '/' || *p == '\\')
                base = p + 1;
        if (isnan(pos))
            pos = 0;
        hud_hms(cpos, sizeof(cpos), pos);
        hud_hms(cdur, sizeof(cdur), dur);
        n += snprintf(buf + n, sizeof(buf) - n, "File Name: %s\n", base);
        n += snprintf(buf + n, sizeof(buf) - n, "Current Time: %02d:%02d:%02d",
                      lt ? lt->tm_hour : 0, lt ? lt->tm_min : 0,
                      lt ? lt->tm_sec : 0);
        n += snprintf(buf + n, sizeof(buf) - n, ", Track: %s/%s", cpos, cdur);
        if (dur > 0)
            n += snprintf(buf + n, sizeof(buf) - n, "(%.1f%%)", pos / dur * 100.0);
        /* Frame numbers are derived from the clock rather than counted,
         * because a seek lands wherever it lands and a counter would then be
         * wrong for the rest of the file. nb_frames when the container knows,
         * duration x rate when it does not. */
        if (hud_src_fps > 0) {
            int64_t total = is->video_st && is->video_st->nb_frames > 0 ?
                            is->video_st->nb_frames :
                            (int64_t)llrint(dur * hud_src_fps);

            n += snprintf(buf + n, sizeof(buf) - n, ", #Frame: %"PRId64,
                          (int64_t)llrint(pos * hud_src_fps));
            if (total > 0)
                n += snprintf(buf + n, sizeof(buf) - n, "/%"PRId64, total);
        }
        n += snprintf(buf + n, sizeof(buf) - n, "\n");
        n += snprintf(buf + n, sizeof(buf) - n,
                      "Version: ffplay %s, SDL %d.%d.%d\n", av_version_info(),
                      SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_PATCHLEVEL);
    }

    if (is->video_st && is->viddec.avctx) {
        AVCodecContext  *avc = is->viddec.avctx;
        AVCodecParameters *par = is->video_st->codecpar;
        enum AVPixelFormat sw = avc->sw_pix_fmt != AV_PIX_FMT_NONE ?
                                avc->sw_pix_fmt : avc->pix_fmt;
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(sw);
        AVRational sar = par->sample_aspect_ratio;
        double par_r = sar.num > 0 && sar.den > 0 ?
                       sar.num / (double)sar.den : 1.0;
        double dar = avc->height > 0 ?
                     avc->width * par_r / avc->height : 0.0;
        int64_t br = par->bit_rate;
        char tag[AV_FOURCC_MAX_STRING_SIZE] = "";
        int zero_copy = hud_hw && fsr_available() && !fsr_hw_interop_failed();

        if (par->codec_tag)
            av_fourcc_make_string(tag, par->codec_tag);
        n += snprintf(buf + n, sizeof(buf) - n, "\nVideo Codec: %s (%s)",
                      avc->codec ? avc->codec->name : "?",
                      hud_hw ? "D3D11 DXVA hardware decoder" : "software decoder");
        if (hud_hw && *fsr_gpu_name())
            n += snprintf(buf + n, sizeof(buf) - n, " - %s", fsr_gpu_name());
        n += snprintf(buf + n, sizeof(buf) - n, "\n");

        n += snprintf(buf + n, sizeof(buf) - n,
                      "Input: %s(%d bit), %dx%d(%.2f:1), FPS: %.3f",
                      tag[0] ? tag : (avc->codec ? avc->codec->name : "?"),
                      d ? d->comp[0].depth : 8, avc->width, avc->height,
                      dar, hud_src_fps > 0 ? hud_src_fps : 0.0);
        if (br > 0)
            n += snprintf(buf + n, sizeof(buf) - n, ", BitRate: %"PRId64"kbps",
                          br / 1000);
        n += snprintf(buf + n, sizeof(buf) - n, "\n");

        n += snprintf(buf + n, sizeof(buf) - n,
                      "Format: %dp, Pixel: %s, Range: %s, ChromaLoc: %s\n",
                      avc->height, av_get_pix_fmt_name(sw) ? av_get_pix_fmt_name(sw) : "?",
                      av_color_range_name(avc->color_range) ?
                          av_color_range_name(avc->color_range) : "unknown",
                      av_chroma_location_name(avc->chroma_sample_location) ?
                          av_chroma_location_name(avc->chroma_sample_location) : "unknown");

        n += snprintf(buf + n, sizeof(buf) - n,
                      "Output: %s, %dx%d, FPS: %.3f(%d presented)\n",
                      av_get_pix_fmt_name(avc->pix_fmt) ?
                          av_get_pix_fmt_name(avc->pix_fmt) : "?",
                      avc->width, avc->height,
                      hud_src_fps > 0 ? hud_src_fps : 0.0, hud_last_fps);

        /* ---- what this player then did with it ---- */
        n += snprintf(buf + n, sizeof(buf) - n, "Video Renderer: %s\n",
                      zero_copy ? "FSR1 OpenGL (D3D11 zero-copy)" :
                      fsr_available() ? "FSR1 OpenGL (copy-back)" :
                                        "SDL2 (no OpenGL)");
        n += snprintf(buf + n, sizeof(buf) - n,
                      "  - Pixel Format: %s(Input)->%s->RGBA8(Display)\n",
                      av_get_pix_fmt_name(sw) ? av_get_pix_fmt_name(sw) : "?",
                      zero_copy ? "BGRA8(VideoProcessor)" : "BGRA8(CPU)");
        {
            char chain[96];
            int c = 0;

            if (zero_copy)
                c += snprintf(chain + c, sizeof(chain) - c, "D3D11 VideoProcessor");
            if (fsr_vsr_active())
                c += snprintf(chain + c, sizeof(chain) - c, "%sVSR %dX",
                              c ? " + " : "", fsr_vsr_scale());
            if (fsr_nr_active())
                c += snprintf(chain + c, sizeof(chain) - c, "%sDLSS-NR", c ? " + " : "");
            {   /* EASU only engages on a genuine upscale, so mirror the test
                 * in fsr_hw_draw() instead of reporting the setting - a 4K
                 * source in a small window would otherwise read "EASU+RCAS"
                 * for a downscale EASU never touched. */
                const SDL_Rect *tr = &is->render_params.target_rect;
                int vs = fsr_vsr_scale();
                int up = tr->w > avc->width * vs || tr->h > avc->height * vs;

                c += snprintf(chain + c, sizeof(chain) - c, "%s%s", c ? " -> " : "",
                              !fsr ? "bilinear" : up ? "EASU+RCAS" : "RCAS");
            }
            n += snprintf(buf + n, sizeof(buf) - n,
                          "  - Resizer: %s, Device: %s\n", chain, fsr_gpu_name());
        }
        {
            SDL_RendererInfo ri;
            const char *drv = SDL_GetRendererInfo(renderer, &ri) == 0 ?
                              ri.name : "?";

            n += snprintf(buf + n, sizeof(buf) - n,
                          "  - Present: %s, Frame: %"PRId64", Dropped: %d, "
                          "Queue: %d, Refresh Rate: %.1fHz\n",
                          drv, hud_frames_shown,
                          is->frame_drops_early + is->frame_drops_late,
                          frame_queue_nb_remaining(&is->pictq),
                          fg_refresh > 0 ? 1.0 / fg_refresh : 0.0);
        }
        {
            SDL_Rect *tr = &is->render_params.target_rect;

            if (tr->w > 0 && tr->h > 0)
                n += snprintf(buf + n, sizeof(buf) - n,
                              "Video Frame Size: %dx%d(%.2f:1)\n",
                              tr->w, tr->h, tr->w / (double)tr->h);
        }
    }

    if (is->audio_st && is->auddec.avctx && n < (int)sizeof(buf)) {
        AVCodecContext *avc = is->auddec.avctx;
        AVCodecParameters *par = is->audio_st->codecpar;
        const char *drv = SDL_GetCurrentAudioDriver();

        n += snprintf(buf + n, sizeof(buf) - n, "\nAudio Codec: %s\n",
                      avc->codec ? avc->codec->name : "?");
        n += snprintf(buf + n, sizeof(buf) - n, "Input: %dHz, %dCh, %s",
                      par->sample_rate, par->ch_layout.nb_channels,
                      av_get_sample_fmt_name(avc->sample_fmt) ?
                          av_get_sample_fmt_name(avc->sample_fmt) : "?");
        if (par->bit_rate > 0)
            n += snprintf(buf + n, sizeof(buf) - n, ", %"PRId64"kbps",
                          par->bit_rate / 1000);
        n += snprintf(buf + n, sizeof(buf) - n, "\n");
        n += snprintf(buf + n, sizeof(buf) - n,
                      "Output: %dHz, %dCh, %s, Volume: %d%%\n",
                      is->audio_tgt.freq, is->audio_tgt.ch_layout.nb_channels,
                      av_get_sample_fmt_name(is->audio_tgt.fmt) ?
                          av_get_sample_fmt_name(is->audio_tgt.fmt) : "?",
                      is->muted ? 0 :
                          (int)lrint(is->audio_volume * 100.0 / SDL_MIX_MAXVOLUME));
        snprintf(buf + n, sizeof(buf) - n, "Audio Renderer: SDL2 (%s)\n",
                 drv ? drv : "?");
    }
    ui_info_set(renderer, buf);
}

static void fps_tick(void)
{
    static int64_t win_start;
    static int count;
    int64_t now = av_gettime_relative();

    count++;
    if (!win_start)
        win_start = now;
    hud_frames_shown++;
    if (now - win_start >= 500000) {
        status_hud_update((int)lrint(count * 1000000.0 / (now - win_start)));
        win_start = now;
        count = 0;
    }
}

/* The single place the DLSS neural-rendering strength changes, so the 'n'
 * cycle, the shift+D toggle and the context-menu item cannot drift apart.
 * Turning it on pins dlss_nr rather than leaving it at -1, because asking for
 * it explicitly should override the resolution cap the auto setting applies. */
static void apply_dlss_nr(int on)
{
    dlss_nr = !!on;
    fsr_nr_set_strength(DLSS_NR_STRENGTH / 100.0f);
    fsr_nr_set(dlss_nr);
    av_log(NULL, AV_LOG_INFO, "DLSS neural rendering: %s\n",
           dlss_nr ? "on" : "off");
    if (renderer)
        fsr_toast_show(renderer, dlss_nr ? "DLSS ON" : "DLSS OFF");
    if (show_fps)
        status_hud_update(-1);
}

/* The single place the frame-generation engine changes, so the 'r' cycle and
 * the three menu items cannot drift apart. 0 = the optical-flow warp,
 * 1 = RIFE, 2 = DLSS-G. Asking for DLSS-G where it cannot run falls back to
 * the warp rather than leaving frame generation silently doing nothing. */
static void apply_fg_engine(int engine)
{
    static const char *const names[3]  = { "optical flow", "RIFE", "DLSS-G" };
    static const char *const toasts[3] = { "FG FLOW", "FG RIFE", "FG DLSS" };

    if (engine == 2 && !fsr_fg_nv_possible())
        engine = 0;
    if (engine < 0 || engine > 2)
        engine = 0;
    dlss_fg  = engine == 2;
    fsr_rife = engine == 1;
    /* Only a deliberate pick is remembered, and this is the only path that
     * makes one - see fg_rife_pref. */
    fg_rife_pref = fsr_rife;
    fsr_rife_set(fsr_rife);
    fsr_fg_nv_set(dlss_fg);
    av_log(NULL, AV_LOG_INFO, "Frame generation: %s\n", names[engine]);
    if (renderer)
        fsr_toast_show(renderer,
                       engine == 1 && !rife_booted ? "FG RIFE (restart)"
                                                   : toasts[engine]);
    if (show_fps)
        status_hud_update(-1);   /* reflect the switch right away */
}

/* Draw the on-screen controls with the current position/duration. */
static void ui_draw_overlay(VideoState *is)
{
    double pos = get_master_clock(is);
    double dur = is->ic && is->ic->duration != AV_NOPTS_VALUE ?
                 is->ic->duration / (double)AV_TIME_BASE : 0.0;

    /* Right after a seek the master (audio) clock is NAN while the queues
     * refill, which would snap the bar to 0 and then jump to the target.
     * Hold it at the requested position until playback lands within ~0.5s. */
    if (!isnan(is->seek_disp_ts)) {
        if (isnan(pos) || fabs(pos - is->seek_disp_ts) > 0.5)
            pos = is->seek_disp_ts;
        else
            is->seek_disp_ts = NAN;
    }
    if (isnan(pos))
        pos = 0.0;
    if (subtitle_shown)
        ui_sub_draw(renderer, is->width, is->height, pos);
    ui_draw(renderer, is->width, is->height, pos, dur, is->paused,
            is->audio_volume / (double)SDL_MIX_MAXVOLUME);
}

/* Parse one LRC timestamp "[mm:ss.cc]" (or "[mm:ss]") at p; on success store
 * the time in seconds and return the pointer just past ']'. Returns NULL if the
 * bracket is not a numeric timestamp (e.g. a "[ti:]"/"[ar:]" metadata tag). */
static const char *parse_lrc_time(const char *p, const char *end, double *out)
{
    int mm = 0, ss = 0;
    double frac = 0.0, scale = 0.1;

    if (p >= end || *p != '[')                return NULL;
    p++;
    if (p >= end || *p < '0' || *p > '9')     return NULL;   /* not a time tag */
    while (p < end && *p >= '0' && *p <= '9') { mm = mm * 10 + (*p - '0'); p++; }
    if (p >= end || *p != ':')                return NULL;
    p++;
    if (p >= end || *p < '0' || *p > '9')     return NULL;
    while (p < end && *p >= '0' && *p <= '9') { ss = ss * 10 + (*p - '0'); p++; }
    if (p < end && (*p == '.' || *p == ':')) {                /* fractional part */
        p++;
        while (p < end && *p >= '0' && *p <= '9') {
            frac += (*p - '0') * scale; scale *= 0.1; p++;
        }
    }
    if (p >= end || *p != ']')                return NULL;
    *out = mm * 60.0 + ss + frac;
    return p + 1;
}

/* Show songs whose lyrics live in an ID3 "lyrics" metadata tag (LRC format)
 * as text subtitles, so they appear on the album view even without a real
 * subtitle stream. Each timestamped line is shown until the next one; lines
 * may carry several timestamps (repeated choruses) and non-time "[xx:...]"
 * tags are skipped. Only used when the file has no subtitle stream. */
struct LrcEvent { double t; char *txt; };

static void load_embedded_lyrics(VideoState *is)
{
    AVDictionaryEntry *e;
    struct LrcEvent ev[2048];
    int n = 0;
    const char *s;

    if (!is->ic)
        return;
    e = av_dict_get(is->ic->metadata, "lyrics", NULL, AV_DICT_IGNORE_SUFFIX);
    if (!e && is->audio_st)
        e = av_dict_get(is->audio_st->metadata, "lyrics", NULL, AV_DICT_IGNORE_SUFFIX);
    if (!e || !e->value)
        return;

    for (s = e->value; *s && n < 2048; ) {
        const char *nl  = strchr(s, '\n');
        const char *end = nl ? nl : s + strlen(s);
        const char *p   = s;
        double times[32];
        int    nt = 0;
        char  *txt;
        int    len;

        while (nt < 32) {                       /* leading timestamps */
            double t;
            const char *q = parse_lrc_time(p, end, &t);
            if (!q) break;
            times[nt++] = t;
            p = q;
        }
        if (nt > 0) {
            const char *te = end;
            while (p < te && (*p == ' ' || *p == '\t')) p++;      /* trim left  */
            while (te > p && (te[-1] == '\r' || te[-1] == ' ' ||
                              te[-1] == '\t')) te--;              /* trim right */
            len = (int)(te - p);
            txt = av_malloc(len + 1);
            if (txt) {
                memcpy(txt, p, len);
                txt[len] = '\0';
                for (int i = 0; i < nt && n < 2048; i++)
                    { ev[n].t = times[i]; ev[n].txt = txt; n++; }
                /* txt is shared across this line's events; freed once below */
            }
        }
        s = nl ? nl + 1 : end;
    }
    if (n == 0)
        return;

    /* sort events by time (insertion sort; n is small and near-sorted) */
    for (int i = 1; i < n; i++) {
        struct LrcEvent key = ev[i];
        int j = i - 1;
        while (j >= 0 && ev[j].t > key.t) { ev[j + 1] = ev[j]; j--; }
        ev[j + 1] = key;
    }

    subtitle_shown = 1;
    for (int i = 0; i < n; i++) {
        double startt = ev[i].t;
        double endt   = (i + 1 < n) ? ev[i + 1].t : startt + 5.0;
        if (endt <= startt) endt = startt + 0.5;
        if (endt > startt + 8.0) endt = startt + 8.0;      /* cap long gaps */
        if (ev[i].txt && ev[i].txt[0])
            ui_sub_add(startt, endt, ev[i].txt);
    }
    /* free each distinct text buffer once (adjacent duplicates share a pointer) */
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) if (ev[j].txt == ev[i].txt) { dup = 1; break; }
        if (!dup) av_free(ev[i].txt);
    }
}

/* display the current picture, if any */
/* True when playback is audio-only and should use the album-art LP visualizer:
 * an audio stream with either no video at all or only an attached cover
 * picture, and the user has not forced the classic waveform/RDFT view. */
static int audio_album_active(VideoState *is)
{
    if (!album_view || display_disable || !is->audio_st)
        return 0;
    if (show_mode == SHOW_MODE_WAVES || show_mode == SHOW_MODE_RDFT)
        return 0;
    return !is->video_st ||
           (is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC);
}

/* Feed the newest samples to the bottom LineBar (FFT) visualizer. sample_array
 * holds interleaved int16 samples written by the audio thread; gather a mono mix
 * of the most recent VIS_MONO samples ending at the write head. Reading it
 * unlocked is a benign race, matching stock ffplay's RDFT display. Shared by the
 * album view and (when video_vis is on) video playback. */
static void audio_vis_draw(VideoState *is)
{
    static float mono[VIS_MONO];
    int ch  = is->audio_tgt.ch_layout.nb_channels;
    int idx = is->sample_array_index;

    if (!is->audio_st)
        return;
    if (ch < 1)
        ch = 1;
    for (int i = 0; i < VIS_MONO; i++) {
        int base = idx - (VIS_MONO - i) * ch;
        int acc  = 0;

        base %= SAMPLE_ARRAY_SIZE;
        if (base < 0)
            base += SAMPLE_ARRAY_SIZE;
        for (int k = 0; k < ch; k++) {
            int j = base + k;
            if (j >= SAMPLE_ARRAY_SIZE)
                j -= SAMPLE_ARRAY_SIZE;
            acc += is->sample_array[j];
        }
        mono[i] = (float)acc / (ch * 32768.0f);
    }
    fsr_vis_draw(renderer, mono, VIS_MONO, !is->paused);
}

/* Draw the album-art visualizer, extracting the embedded cover once (from the
 * single attached-picture frame) and handing it to the FSR module. */
static void album_display(VideoState *is)
{
    if (!is->album_cover_ready && is->video_st &&
        (is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
        frame_queue_nb_remaining(&is->pictq) > 0) {
        Frame   *vp  = frame_queue_peek_last(&is->pictq);
        AVFrame *src = vp ? vp->frame : NULL;
        AVFrame *sw  = NULL;

        if (src && src->format == AV_PIX_FMT_D3D11) {
            sw = av_frame_alloc();
            if (sw && av_hwframe_transfer_data(sw, src, 0) == 0)
                src = sw;
        }
        if (src && src->width > 0 && src->height > 0) {
            int cw = src->width, ch = src->height, cap = 1024;
            uint8_t *bgra;
            struct SwsContext *sws;

            if (cw > cap || ch > cap) {                 /* cap the label size */
                if (cw >= ch) { ch = FFMAX(1, ch * cap / cw); cw = cap; }
                else          { cw = FFMAX(1, cw * cap / ch); ch = cap; }
            }
            bgra = av_malloc((size_t)cw * ch * 4);
            sws  = sws_getContext(src->width, src->height, src->format,
                                  cw, ch, AV_PIX_FMT_BGRA,
                                  SWS_LANCZOS | SWS_ACCURATE_RND, NULL, NULL, NULL);
            if (bgra && sws) {
                uint8_t *dd[4] = { bgra, NULL, NULL, NULL };
                int      dl[4] = { cw * 4, 0, 0, 0 };
                sws_scale(sws, (const uint8_t * const *)src->data, src->linesize,
                          0, src->height, dd, dl);
                fsr_album_set_cover(renderer, bgra, cw, ch);
            }
            sws_freeContext(sws);
            av_free(bgra);
        }
        av_frame_free(&sw);
        is->album_cover_ready = 1;
    }
    /* No attached cover picture at all: show a generated placeholder image. */
    if (!is->video_st)
        fsr_album_ensure_default(renderer);
    fsr_album_draw(renderer, !is->paused);
    audio_vis_draw(is);
}

/* Debug marker (toggled with 'i'): a top-left red square that appears ONLY on a
 * generated frame whose content actually differs from the previous presented
 * frame - i.e. a genuine interpolated frame. It hashes a centre patch of the
 * finished frame and compares it to the previous one (every frame, to keep the
 * baseline current); a generated frame identical to what came before (a no-op
 * duplicate, e.g. on static content) draws nothing. So a blinking red box means
 * FG is doing useful work; no box means no useful generation. */
static void fg_debug_marker(int generated)
{
    static uint32_t prev_hash;
    static uint32_t buf[96 * 96];
    int ow = 0, oh = 0, s, sw, sh;
    uint32_t hash = 2166136261u;
    int changed = 1;
    SDL_Rect r, sample;

    if (!fg_debug || !renderer)
        return;
    SDL_GetRendererOutputSize(renderer, &ow, &oh);
    if (ow <= 0 || oh <= 0)
        return;

    sw = ow < 96 ? ow : 96;
    sh = oh < 96 ? oh : 96;
    sample.x = (ow - sw) / 2;
    sample.y = (oh - sh) / 2;
    sample.w = sw;
    sample.h = sh;
    if (SDL_RenderReadPixels(renderer, &sample, SDL_PIXELFORMAT_ARGB8888,
                             buf, sw * 4) == 0) {
        for (int i = 0; i < sw * sh; i++)
            hash = (hash ^ buf[i]) * 16777619u;   /* FNV-1a over the patch */
        changed = hash != prev_hash;
        prev_hash = hash;
    }

    if (!generated || !changed)                   /* only real interpolated frames */
        return;
    s = oh / 36;
    if (s < 14)
        s = 14;
    r.x = 14;
    r.y = 14;
    r.w = s;
    r.h = s;
    SDL_SetRenderDrawColor(renderer, 255, 40, 40, 255);
    SDL_RenderFillRect(renderer, &r);
}

static void video_display(VideoState *is)
{
    if (!is->width)
        video_open(is);

    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    if (audio_album_active(is))
        album_display(is);
    else if (is->audio_st && is->show_mode != SHOW_MODE_VIDEO)
        video_audio_display(is);
    else if (is->video_st)
        video_image_display(is);
    if (video_vis && is->video_st && is->audio_st)
        audio_vis_draw(is);            /* LineBar over video when toggled on */
    ui_draw_overlay(is);
    fsr_toast_draw(renderer);
    fsr_hud_draw(renderer);
    fsr_hud_left_draw(renderer);
    /* under the restore-engine line when that is up, in its place when not */
    ui_info_draw(renderer, fsr_hud_left_bottom() ? fsr_hud_left_bottom() + 12 : 50);
    fg_debug_marker(0);                /* this path only ever shows a real frame */
    SDL_RenderPresent(renderer);
    fps_tick();
}

static double get_clock(Clock *c)
{
    if (*c->queue_serial != c->serial)
        return NAN;
    if (c->paused) {
        return c->pts;
    } else {
        double time = av_gettime_relative() / 1000000.0;
        return c->pts_drift + time - (time - c->last_updated) * (1.0 - c->speed);
    }
}

static void set_clock_at(Clock *c, double pts, int serial, double time)
{
    c->pts = pts;
    c->last_updated = time;
    c->pts_drift = c->pts - time;
    c->serial = serial;
}

static void set_clock(Clock *c, double pts, int serial)
{
    double time = av_gettime_relative() / 1000000.0;
    set_clock_at(c, pts, serial, time);
}

static void set_clock_speed(Clock *c, double speed)
{
    set_clock(c, get_clock(c), c->serial);
    c->speed = speed;
}

static void init_clock(Clock *c, int *queue_serial)
{
    c->speed = 1.0;
    c->paused = 0;
    c->queue_serial = queue_serial;
    set_clock(c, NAN, -1);
}

static void sync_clock_to_slave(Clock *c, Clock *slave)
{
    double clock = get_clock(c);
    double slave_clock = get_clock(slave);
    if (!isnan(slave_clock) && (isnan(clock) || fabs(clock - slave_clock) > AV_NOSYNC_THRESHOLD))
        set_clock(c, slave_clock, slave->serial);
}

static int get_master_sync_type(VideoState *is) {
    if (is->av_sync_type == AV_SYNC_VIDEO_MASTER) {
        if (is->video_st)
            return AV_SYNC_VIDEO_MASTER;
        else
            return AV_SYNC_AUDIO_MASTER;
    } else if (is->av_sync_type == AV_SYNC_AUDIO_MASTER) {
        if (is->audio_st)
            return AV_SYNC_AUDIO_MASTER;
        else
            return AV_SYNC_EXTERNAL_CLOCK;
    } else {
        return AV_SYNC_EXTERNAL_CLOCK;
    }
}

/* get the current master clock value */
static double get_master_clock(VideoState *is)
{
    double val;

    switch (get_master_sync_type(is)) {
        case AV_SYNC_VIDEO_MASTER:
            val = get_clock(&is->vidclk);
            break;
        case AV_SYNC_AUDIO_MASTER:
            val = get_clock(&is->audclk);
            break;
        default:
            val = get_clock(&is->extclk);
            break;
    }
    return val;
}

static void check_external_clock_speed(VideoState *is) {
   if (is->video_stream >= 0 && is->videoq.nb_packets <= EXTERNAL_CLOCK_MIN_FRAMES ||
       is->audio_stream >= 0 && is->audioq.nb_packets <= EXTERNAL_CLOCK_MIN_FRAMES) {
       set_clock_speed(&is->extclk, FFMAX(EXTERNAL_CLOCK_SPEED_MIN, is->extclk.speed - EXTERNAL_CLOCK_SPEED_STEP));
   } else if ((is->video_stream < 0 || is->videoq.nb_packets > EXTERNAL_CLOCK_MAX_FRAMES) &&
              (is->audio_stream < 0 || is->audioq.nb_packets > EXTERNAL_CLOCK_MAX_FRAMES)) {
       set_clock_speed(&is->extclk, FFMIN(EXTERNAL_CLOCK_SPEED_MAX, is->extclk.speed + EXTERNAL_CLOCK_SPEED_STEP));
   } else {
       double speed = is->extclk.speed;
       if (speed != 1.0)
           set_clock_speed(&is->extclk, speed + EXTERNAL_CLOCK_SPEED_STEP * (1.0 - speed) / fabs(1.0 - speed));
   }
}

/* seek in the stream */
static void stream_seek(VideoState *is, int64_t pos, int64_t rel, int by_bytes)
{
    if (!is->seek_req) {
        is->seek_pos = pos;
        is->seek_rel = rel;
        is->seek_flags &= ~AVSEEK_FLAG_BYTE;
        if (by_bytes)
            is->seek_flags |= AVSEEK_FLAG_BYTE;
        is->seek_req = 1;
        /* Pin the requested time on the seek bar until playback actually lands
         * there, so the bar doesn't flash back to 0 during the queue flush. */
        is->seek_disp_ts = by_bytes ? NAN : pos / (double)AV_TIME_BASE;
        /* Release any lada buffer-pause now, off the display thread, so the seek can't
         * deadlock playback in a permanent "LADA BUFFER" state (see lada_notify_seek). */
        lada_notify_seek();
        /* The neural-rendering model carries temporal history; landing
         * somewhere else in the film must not be blended against it. */
        fsr_nr_reset();
        fsr_fg_nv_reset();
        SDL_CondSignal(is->continue_read_thread);
    }
}

/* pause or resume the video */
static void stream_toggle_pause(VideoState *is)
{
    if (is->paused) {
        is->frame_timer += av_gettime_relative() / 1000000.0 - is->vidclk.last_updated;
        if (is->read_pause_return != AVERROR(ENOSYS)) {
            is->vidclk.paused = 0;
        }
        set_clock(&is->vidclk, get_clock(&is->vidclk), is->vidclk.serial);
    }
    set_clock(&is->extclk, get_clock(&is->extclk), is->extclk.serial);
    is->paused = is->audclk.paused = is->vidclk.paused = is->extclk.paused = !is->paused;
}

static int lada_auto_paused;   /* nonzero while playback is paused by lada buffering */

static void toggle_pause(VideoState *is)
{
    lada_auto_paused = 0;   /* a user pause/resume takes over from lada auto-buffering */
    stream_toggle_pause(is);
    is->step = 0;
}

/* Pause playback while the lada sidecar refills its restored-frame buffer, and resume
 * once it has enough again. Only engages after restoration has started (see
 * lada_should_buffer); during model loading / the initial lead, playback runs normally. */
static void lada_buffer_gate(VideoState *is)
{
    double dpts;

    if (!is || !lada_active()) {
        if (lada_auto_paused) {
            if (is && is->paused)
                stream_toggle_pause(is);   /* undo our pause if lada turned off */
            lada_auto_paused = 0;
        }
        return;
    }
    if (lada_auto_paused && !is->paused) {   /* user resumed our pause: hand back control */
        lada_auto_paused = 0;
        return;
    }
    dpts = get_master_clock(is);
    if (isnan(dpts))
        return;
    if (lada_should_buffer(dpts)) {
        if (!is->paused) {
            stream_toggle_pause(is);
            lada_auto_paused = 1;
            av_log(NULL, AV_LOG_VERBOSE, "lada: buffering (pause) at %.2f\n", dpts);
        }
    } else if (lada_auto_paused && is->paused) {
        stream_toggle_pause(is);
        lada_auto_paused = 0;
        av_log(NULL, AV_LOG_VERBOSE, "lada: buffered, resuming at %.2f\n", dpts);
    }
}

static void toggle_mute(VideoState *is)
{
    is->muted = !is->muted;
}

static void update_volume(VideoState *is, int sign, double step)
{
    double volume_level = is->audio_volume ? (20 * log(is->audio_volume / (double)SDL_MIX_MAXVOLUME) / log(10)) : -1000.0;
    int new_volume = lrint(SDL_MIX_MAXVOLUME * pow(10.0, (volume_level + sign * step) / 20.0));
    is->audio_volume = av_clip(is->audio_volume == new_volume ? (is->audio_volume + sign) : new_volume, 0, SDL_MIX_MAXVOLUME);
}

static void step_to_next_frame(VideoState *is)
{
    /* if the stream is paused unpause it, then step */
    if (is->paused)
        stream_toggle_pause(is);
    is->step = 1;
}

static double compute_target_delay(double delay, VideoState *is)
{
    double sync_threshold, diff = 0;

    /* update delay to follow master synchronisation source */
    if (get_master_sync_type(is) != AV_SYNC_VIDEO_MASTER) {
        /* if video is slave, we try to correct big delays by
           duplicating or deleting a frame */
        diff = get_clock(&is->vidclk) - get_master_clock(is);

        /* skip or repeat frame. We take into account the
           delay to compute the threshold. I still don't know
           if it is the best guess */
        sync_threshold = FFMAX(AV_SYNC_THRESHOLD_MIN, FFMIN(AV_SYNC_THRESHOLD_MAX, delay));
        if (!isnan(diff) && fabs(diff) < is->max_frame_duration) {
            if (diff <= -sync_threshold)
                delay = FFMAX(0, delay + diff);
            else if (diff >= sync_threshold && delay > AV_SYNC_FRAMEDUP_THRESHOLD)
                delay = delay + diff;
            else if (diff >= sync_threshold)
                delay = 2 * delay;
        }
    }

    av_log(NULL, AV_LOG_TRACE, "video: delay=%0.3f A-V=%f\n",
            delay, -diff);

    return delay;
}

static double vp_duration(VideoState *is, Frame *vp, Frame *nextvp) {
    if (vp->serial == nextvp->serial) {
        double duration = nextvp->pts - vp->pts;
        if (isnan(duration) || duration <= 0 || duration > is->max_frame_duration)
            return vp->duration;
        else
            return duration;
    } else {
        return 0.0;
    }
}

static void update_video_pts(VideoState *is, double pts, int serial)
{
    /* update current video pts */
    set_clock(&is->vidclk, pts, serial);
    sync_clock_to_slave(&is->extclk, &is->vidclk);
}

/* called to display each frame */
/* Present an interpolated frame halfway between the displayed frame and the
 * next queued one (2x frame generation). Skipped when unavailable. */
/* Precompute the optical flow for the current frame pair while the refresh
 * loop is idle, so the flow cost is paid before the first presentation slot
 * instead of eating into it. */
static void video_fg_prepare(VideoState *is)
{
    Frame *vp = frame_queue_peek_last(&is->pictq);
    Frame *nextvp = frame_queue_peek(&is->pictq);

    if (!is->width || vp->serial != nextvp->serial ||
        vp->frame->format != AV_PIX_FMT_D3D11 ||
        nextvp->frame->format != AV_PIX_FMT_D3D11)
        return;
    fsr_fg_prepare(renderer, vp->frame, nextvp->frame);
}

static void video_fg_display(VideoState *is, double phase)
{
    Frame *vp = frame_queue_peek_last(&is->pictq);
    Frame *nextvp = frame_queue_peek(&is->pictq);
    SDL_Rect *rect = &is->render_params.target_rect;
    int drew = 0;

    /* Only the D3D11 zero-copy path can be interpolated; if this pair is not
     * eligible, produce nothing (software content keeps its source rate). */
    if (!is->width || vp->serial != nextvp->serial ||
        vp->frame->format != AV_PIX_FMT_D3D11 ||
        nextvp->frame->format != AV_PIX_FMT_D3D11)
        return;

    calculate_display_rect(rect, is->xleft, is->ytop, is->width, is->height,
                           vp->width, vp->height, vp->sar, video_scaling);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    draw_video_background(is);
    drew = fsr_fg_draw(renderer, vp->frame, nextvp->frame, rect, fsr,
                       fsr_sharpness, (float)phase);
    if (drew) {
        /* Re-composite the currently shown (bitmap) subtitle, if any; it was
         * uploaded by the regular display path. */
        if (is->subtitle_st && frame_queue_nb_remaining(&is->subpq) > 0) {
            Frame *sp = frame_queue_peek(&is->subpq);

            if (sp->uploaded &&
                vp->pts >= sp->pts + ((float)sp->sub.start_display_time / 1000))
                SDL_RenderCopy(renderer, is->sub_texture, NULL, rect);
        }
        av_log(NULL, AV_LOG_VERBOSE, "FG: interpolated frame presented\n");
    } else {
        /* Interpolation skipped for this pair (shake detector, etc.): repeat
         * the current real frame so the output cadence stays fixed at the
         * display rate instead of dropping to the source frame rate. */
        video_image_display(is);
    }
    if (video_vis && is->audio_st)
        audio_vis_draw(is);            /* LineBar over video when toggled on */
    ui_draw_overlay(is);
    fsr_toast_draw(renderer);
    fsr_hud_draw(renderer);
    fsr_hud_left_draw(renderer);
    /* under the restore-engine line when that is up, in its place when not */
    ui_info_draw(renderer, fsr_hud_left_bottom() ? fsr_hud_left_bottom() + 12 : 50);
    fg_debug_marker(drew);             /* red on a genuinely interpolated frame */
    SDL_RenderPresent(renderer);
    fps_tick();
}

static void video_refresh(void *opaque, double *remaining_time)
{
    VideoState *is = opaque;
    double time;

    Frame *sp, *sp2;

    if (ui_wants_refresh())
        is->force_refresh = 1;

    if (!is->paused && get_master_sync_type(is) == AV_SYNC_EXTERNAL_CLOCK && is->realtime)
        check_external_clock_speed(is);

    /* Audio-only album visualizer: redraw continuously for the LP spin and
     * drifting background (attached-picture files also land here, so this
     * pre-empts the still-image video path). */
    /* Album playback returns before the frame-generation block below, so FG
     * never runs for music; record that so the status overlay says so too
     * (a cover-art file has a video stream and would otherwise read "on"). */
    hud_album = !display_disable && audio_album_active(is);
    if (hud_album) {
        time = av_gettime_relative() / 1000000.0;
        if (is->force_refresh || is->last_vis_time + ALBUM_REFRESH < time) {
            video_display(is);
            is->last_vis_time = time;
        }
        if (!is->paused)
            *remaining_time = FFMIN(*remaining_time,
                                    is->last_vis_time + ALBUM_REFRESH - time);
        is->force_refresh = 0;
        return;
    }

    if (!display_disable && is->show_mode != SHOW_MODE_VIDEO && is->audio_st) {
        time = av_gettime_relative() / 1000000.0;
        if (is->force_refresh || is->last_vis_time + rdftspeed < time) {
            video_display(is);
            is->last_vis_time = time;
        }
        *remaining_time = FFMIN(*remaining_time, is->last_vis_time + rdftspeed - time);
    }

    if (is->video_st) {
retry:
        if (frame_queue_nb_remaining(&is->pictq) == 0) {
            // nothing to do, no picture to display in the queue
        } else {
            double last_duration, duration, delay;
            Frame *vp, *lastvp;

            /* dequeue the picture */
            lastvp = frame_queue_peek_last(&is->pictq);
            vp = frame_queue_peek(&is->pictq);

            if (vp->serial != is->videoq.serial) {
                frame_queue_next(&is->pictq);
                goto retry;
            }

            if (lastvp->serial != vp->serial)
                is->frame_timer = av_gettime_relative() / 1000000.0;

            if (is->paused)
                goto display;

            /* compute nominal last_duration */
            last_duration = vp_duration(is, lastvp, vp);
            delay = compute_target_delay(last_duration, is);

            time= av_gettime_relative()/1000000.0;
            if (time < is->frame_timer + delay) {
                *remaining_time = FFMIN(is->frame_timer + delay - time, *remaining_time);
                /* Frame generation: fill the interval up to the display
                 * refresh rate with interpolated frames at refresh-aligned
                 * offsets (30fps -> 1 per interval, 24fps -> 2, ...). */
                /* No source-fps ceiling: whether a frame gets generated is
                 * decided purely by there being room before the next display
                 * refresh slot (delay > fg_refresh * 1.5), so a 60 fps source
                 * interpolates on a >60 Hz panel and does nothing on a 60 Hz one. */
                if (fsr_fg && !video_vis && !lada_active() && !is->paused &&
                    is->show_mode == SHOW_MODE_VIDEO && is->pictq.rindex_shown &&
                    frame_queue_nb_remaining(&is->pictq) > 0 &&
                    delay > fg_refresh * 1.5) {
                    /* Space the generated frames at delay/N (N = fg_mult) for an
                     * exact x2/x3/x4 of the source, but never closer than one
                     * display refresh, since the panel cannot show frames faster
                     * than it refreshes. */
                    double fg_interval = FFMAX(delay / av_clip(fg_mult, 2, 4),
                                               fg_refresh);

                    /* Re-arm fg_next at the interval start when it is stale
                     * (0 after a real-frame advance, or left far behind/ahead by
                     * a seek). The upper bound carries a full-interval of slack:
                     * without it, an fg_interval that is not exact in binary
                     * (delay/3) accumulates to a hair past frame_timer+delay after
                     * the last slot, which would wrongly re-arm and replay the
                     * same slots many times over within one interval. */
                    if (is->fg_next < is->frame_timer + fg_interval * 0.5 ||
                        is->fg_next > is->frame_timer + delay + fg_interval)
                        is->fg_next = is->frame_timer + fg_interval;
                    if (is->fg_next < is->frame_timer + delay - fg_interval * 0.2) {
                        if (time >= is->fg_next) {
                            video_fg_display(is, (is->fg_next - is->frame_timer) / delay);
                            is->fg_next += fg_interval;
                        } else {
                            /* Pay the flow cost now, while waiting for the
                             * slot. */
                            video_fg_prepare(is);
                        }
                        /* Sleep only until the next slot, not the whole
                         * real-frame interval, so every 60fps slot fires. */
                        time = av_gettime_relative() / 1000000.0;
                        *remaining_time = FFMIN(FFMAX(is->fg_next - time, 0.0),
                                                *remaining_time);
                    }
                } else if (video_vis && is->audio_st && !is->paused &&
                           is->show_mode == SHOW_MODE_VIDEO &&
                           is->pictq.rindex_shown) {
                    /* LineBar overlay on video: present the current real frame
                     * on a STEADY ~60fps cadence so the bars animate as smoothly
                     * as they do over audio. Frame generation is intentionally
                     * bypassed while the visualizer is on (its slot pacing is
                     * uneven, which made the bars look jerky); the video plays at
                     * its source rate, re-presented to fill the 60fps ticks. */
                    time = av_gettime_relative() / 1000000.0;
                    if (is->last_vis_time + ALBUM_REFRESH <= time) {
                        is->force_refresh = 1;
                        is->last_vis_time = time;
                    }
                    *remaining_time = FFMIN(*remaining_time,
                                            is->last_vis_time + ALBUM_REFRESH - time);
                }
                goto display;
            }

            is->frame_timer += delay;
            if (delay > 0 && time - is->frame_timer > AV_SYNC_THRESHOLD_MAX)
                is->frame_timer = time;

            SDL_LockMutex(is->pictq.mutex);
            if (!isnan(vp->pts))
                update_video_pts(is, vp->pts, vp->serial);
            SDL_UnlockMutex(is->pictq.mutex);

            if (frame_queue_nb_remaining(&is->pictq) > 1) {
                Frame *nextvp = frame_queue_peek_next(&is->pictq);
                duration = vp_duration(is, vp, nextvp);
                if(!is->step && (framedrop>0 || (framedrop && get_master_sync_type(is) != AV_SYNC_VIDEO_MASTER)) && time > is->frame_timer + duration){
                    is->frame_drops_late++;
                    frame_queue_next(&is->pictq);
                    goto retry;
                }
            }

            if (is->subtitle_st) {
                while (frame_queue_nb_remaining(&is->subpq) > 0) {
                    sp = frame_queue_peek(&is->subpq);

                    if (frame_queue_nb_remaining(&is->subpq) > 1)
                        sp2 = frame_queue_peek_next(&is->subpq);
                    else
                        sp2 = NULL;

                    if (sp->serial != is->subtitleq.serial
                            || (is->vidclk.pts > (sp->pts + ((float) sp->sub.end_display_time / 1000)))
                            || (sp2 && is->vidclk.pts > (sp2->pts + ((float) sp2->sub.start_display_time / 1000))))
                    {
                        if (sp->uploaded) {
                            int i;
                            for (i = 0; i < sp->sub.num_rects; i++) {
                                AVSubtitleRect *sub_rect = sp->sub.rects[i];
                                uint8_t *pixels;
                                int pitch, j;

                                if (!SDL_LockTexture(is->sub_texture, (SDL_Rect *)sub_rect, (void **)&pixels, &pitch)) {
                                    for (j = 0; j < sub_rect->h; j++, pixels += pitch)
                                        memset(pixels, 0, sub_rect->w << 2);
                                    SDL_UnlockTexture(is->sub_texture);
                                }
                            }
                        }
                        frame_queue_next(&is->subpq);
                    } else {
                        break;
                    }
                }
            }

            frame_queue_next(&is->pictq);
            is->force_refresh = 1;
            is->fg_next = 0;

            if (is->step && !is->paused)
                stream_toggle_pause(is);
        }
display:
        /* display picture */
        if (!display_disable && is->force_refresh && is->show_mode == SHOW_MODE_VIDEO && is->pictq.rindex_shown)
            video_display(is);
    }
    is->force_refresh = 0;
    if (show_status) {
        AVBPrint buf;
        static int64_t last_time;
        int64_t cur_time;
        int aqsize, vqsize, sqsize;
        double av_diff;

        cur_time = av_gettime_relative();
        if (!last_time || (cur_time - last_time) >= 30000) {
            aqsize = 0;
            vqsize = 0;
            sqsize = 0;
            if (is->audio_st)
                aqsize = is->audioq.size;
            if (is->video_st)
                vqsize = is->videoq.size;
            if (is->subtitle_st)
                sqsize = is->subtitleq.size;
            av_diff = 0;
            if (is->audio_st && is->video_st)
                av_diff = get_clock(&is->audclk) - get_clock(&is->vidclk);
            else if (is->video_st)
                av_diff = get_master_clock(is) - get_clock(&is->vidclk);
            else if (is->audio_st)
                av_diff = get_master_clock(is) - get_clock(&is->audclk);

            av_bprint_init(&buf, 0, AV_BPRINT_SIZE_AUTOMATIC);
            av_bprintf(&buf,
                      "%7.2f %s:%7.3f fd=%4d aq=%5dKB vq=%5dKB sq=%5dB \r",
                      get_master_clock(is),
                      (is->audio_st && is->video_st) ? "A-V" : (is->video_st ? "M-V" : (is->audio_st ? "M-A" : "   ")),
                      av_diff,
                      is->frame_drops_early + is->frame_drops_late,
                      aqsize / 1024,
                      vqsize / 1024,
                      sqsize);

            if (show_status == 1 && AV_LOG_INFO > av_log_get_level())
                fprintf(stderr, "%s", buf.str);
            else
                av_log(NULL, AV_LOG_INFO, "%s", buf.str);

            fflush(stderr);
            av_bprint_finalize(&buf, NULL);

            last_time = cur_time;
        }
    }
}

static int queue_picture(VideoState *is, AVFrame *src_frame, double pts, double duration, int64_t pos, int serial)
{
    Frame *vp;

#if defined(DEBUG_SYNC)
    printf("frame_type=%c pts=%0.3f\n",
           av_get_picture_type_char(src_frame->pict_type), pts);
#endif

    if (!(vp = frame_queue_peek_writable(&is->pictq)))
        return -1;

    vp->sar = src_frame->sample_aspect_ratio;
    vp->uploaded = 0;

    vp->width = src_frame->width;
    vp->height = src_frame->height;
    vp->format = src_frame->format;

    vp->pts = pts;
    vp->duration = duration;
    vp->pos = pos;
    vp->serial = serial;

    set_default_window_size(vp->width, vp->height, vp->sar);

    av_frame_move_ref(vp->frame, src_frame);
    frame_queue_push(&is->pictq);
    return 0;
}

/* The rotation this frame will be displayed with, read the same way
 * configure_video_filters() reads it: the frame's own display matrix first,
 * the stream's as a fallback. 0 when there is none. */
static double frame_rotation(VideoState *is, const AVFrame *frame)
{
    const int32_t   *displaymatrix = NULL;
    AVFrameSideData *sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);

    if (sd)
        displaymatrix = (const int32_t *)sd->data;
    if (!displaymatrix && is->video_st) {
        const AVPacketSideData *psd =
            av_packet_side_data_get(is->video_st->codecpar->coded_side_data,
                                    is->video_st->codecpar->nb_coded_side_data,
                                    AV_PKT_DATA_DISPLAYMATRIX);
        if (psd)
            displaymatrix = (const int32_t *)psd->data;
    }
    return get_rotation(displaymatrix);
}

static int get_video_frame(VideoState *is, AVFrame *frame)
{
    int got_picture;

    if ((got_picture = decoder_decode_frame(&is->viddec, frame, NULL)) < 0)
        return -1;

    if (got_picture) {
        double dpts = NAN;
        /* A stream carrying a display matrix is rotated by transpose/rotate
         * in the filter graph, and those cannot take a hardware frame. Left
         * on the GPU the graph simply fails to configure - "Impossible to
         * convert between the formats supported by the filter ffplay_buffer
         * and the filter auto_scale_0", src d3d11 - and the file does not
         * play at all. Phone clips carry one as a matter of course, so copy
         * those back and let the filter rotate them: the decode still runs
         * on the GPU, the frame just does not stay there. */
        int rotated  = autorotate && fabs(frame_rotation(is, frame)) > 1.0;
        /* Hardware-decoded frames are copied back to system memory (NV12)
         * so the regular SDL/FSR display path can consume them. The vulkan
         * renderer displays hardware frames directly instead, and D3D11
         * frames stay on the GPU when zero-copy GL interop is usable. */
        int on_gpu   = frame->format == AV_PIX_FMT_D3D11 && fsr_available() &&
                       !fsr_hw_interop_failed() && !rotated;

        if (frame->hw_frames_ctx && !vk_renderer && !on_gpu) {
            static int copyback_logged;
            AVFrame *sw_frame = av_frame_alloc();
            int ret;

            if (!sw_frame)
                return -1;
            ret = av_hwframe_transfer_data(sw_frame, frame, 0);
            /* transfer_data moves the pixels and nothing else - its own
             * documentation says to use av_frame_copy_props for the rest.
             * Without it the frame that replaces the hardware one below has
             * no pts, so dpts stays NAN for every copy-back frame: the
             * mosaic sidecar was then OPENed at NAN and could never match a
             * restored frame to a displayed one, and colour space, range and
             * SAR were lost along with it. */
            if (ret >= 0)
                ret = av_frame_copy_props(sw_frame, frame);
            if (ret < 0) {
                av_frame_free(&sw_frame);
                av_log(NULL, AV_LOG_ERROR,
                       "Failed to copy hardware frame to system memory: %s\n",
                       av_err2str(ret));
                return -1;
            }
            av_frame_unref(frame);
            av_frame_move_ref(frame, sw_frame);
            av_frame_free(&sw_frame);
            if (!copyback_logged) {
                av_log(NULL, AV_LOG_INFO, "Hardware decoding active (copy-back as %s)\n",
                       av_get_pix_fmt_name(frame->format));
                copyback_logged = 1;
            }
        }

        if (frame->pts != AV_NOPTS_VALUE)
            dpts = av_q2d(is->video_st->time_base) * frame->pts;

        /* Accurate seek: after a seek, drop frames before the requested time
         * so playback resumes there instead of at the earlier keyframe. The
         * target is left set (updated by each seek); frames past it in normal
         * playback are always >= target, so nothing extra is dropped. */
        if (is->accurate_seek_target != AV_NOPTS_VALUE && !isnan(dpts) &&
            dpts < is->accurate_seek_target / (double)AV_TIME_BASE - 0.01) {
            av_frame_unref(frame);
            return 0;
        }

        frame->sample_aspect_ratio = av_guess_sample_aspect_ratio(is->ic, is->video_st, frame);

        if (framedrop>0 || (framedrop && get_master_sync_type(is) != AV_SYNC_VIDEO_MASTER)) {
            if (frame->pts != AV_NOPTS_VALUE) {
                double diff = dpts - get_master_clock(is);
                if (!isnan(diff) && fabs(diff) < AV_NOSYNC_THRESHOLD &&
                    diff - is->frame_last_filter_delay < 0 &&
                    is->viddec.pkt_serial == is->vidclk.serial &&
                    is->videoq.nb_packets) {
                    is->frame_drops_early++;
                    av_frame_unref(frame);
                    got_picture = 0;
                }
            }
        }
    }

    return got_picture;
}

static int configure_filtergraph(AVFilterGraph *graph, const char *filtergraph,
                                 AVFilterContext *source_ctx, AVFilterContext *sink_ctx)
{
    int ret, i;
    int nb_filters = graph->nb_filters;
    AVFilterInOut *outputs = NULL, *inputs = NULL;

    if (filtergraph) {
        outputs = avfilter_inout_alloc();
        inputs  = avfilter_inout_alloc();
        if (!outputs || !inputs) {
            ret = AVERROR(ENOMEM);
            goto fail;
        }

        outputs->name       = av_strdup("in");
        outputs->filter_ctx = source_ctx;
        outputs->pad_idx    = 0;
        outputs->next       = NULL;

        inputs->name        = av_strdup("out");
        inputs->filter_ctx  = sink_ctx;
        inputs->pad_idx     = 0;
        inputs->next        = NULL;

        if ((ret = avfilter_graph_parse_ptr(graph, filtergraph, &inputs, &outputs, NULL)) < 0)
            goto fail;
    } else {
        if ((ret = avfilter_link(source_ctx, 0, sink_ctx, 0)) < 0)
            goto fail;
    }

    /* Reorder the filters to ensure that inputs of the custom filters are merged first */
    for (i = 0; i < graph->nb_filters - nb_filters; i++)
        FFSWAP(AVFilterContext*, graph->filters[i], graph->filters[i + nb_filters]);

    ret = avfilter_graph_config(graph, NULL);
fail:
    avfilter_inout_free(&outputs);
    avfilter_inout_free(&inputs);
    return ret;
}

static int configure_video_filters(AVFilterGraph *graph, VideoState *is, const char *vfilters, AVFrame *frame)
{
    enum AVPixelFormat pix_fmts[FF_ARRAY_ELEMS(sdl_texture_format_map) + 1];
    char sws_flags_str[512] = "";
    int ret;
    AVFilterContext *filt_src = NULL, *filt_out = NULL, *last_filter = NULL;
    AVCodecParameters *codecpar = is->video_st->codecpar;
    AVRational fr = av_guess_frame_rate(is->ic, is->video_st, NULL);
    const AVDictionaryEntry *e = NULL;
    int nb_pix_fmts = 0;
    int i, j;
    int d3d11_passthrough = hwaccel && fsr_available() && !fsr_hw_interop_failed();
    AVBufferSrcParameters *par = av_buffersrc_parameters_alloc();

    if (!par)
        return AVERROR(ENOMEM);

    for (i = 0; i < renderer_info.num_texture_formats; i++) {
        for (j = 0; j < FF_ARRAY_ELEMS(sdl_texture_format_map); j++) {
            if (renderer_info.texture_formats[i] == sdl_texture_format_map[j].texture_fmt) {
                pix_fmts[nb_pix_fmts++] = sdl_texture_format_map[j].format;
                break;
            }
        }
    }
    /* Let D3D11 hardware frames pass through untouched so they can be
     * displayed zero-copy via GL interop. */
    if (d3d11_passthrough)
        pix_fmts[nb_pix_fmts++] = AV_PIX_FMT_D3D11;

    while ((e = av_dict_iterate(sws_dict, e))) {
        if (!strcmp(e->key, "sws_flags")) {
            av_strlcatf(sws_flags_str, sizeof(sws_flags_str), "%s=%s:", "flags", e->value);
        } else
            av_strlcatf(sws_flags_str, sizeof(sws_flags_str), "%s=%s:", e->key, e->value);
    }
    if (strlen(sws_flags_str))
        sws_flags_str[strlen(sws_flags_str)-1] = '\0';

    graph->scale_sws_opts = av_strdup(sws_flags_str);


    filt_src = avfilter_graph_alloc_filter(graph, avfilter_get_by_name("buffer"),
                                           "ffplay_buffer");
    if (!filt_src) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    par->format              = frame->format;
    par->time_base           = is->video_st->time_base;
    par->width               = frame->width;
    par->height              = frame->height;
    par->sample_aspect_ratio = codecpar->sample_aspect_ratio;
    par->color_space         = frame->colorspace;
    par->color_range         = frame->color_range;
    par->alpha_mode          = frame->alpha_mode;
    par->frame_rate          = fr;
    par->hw_frames_ctx = frame->hw_frames_ctx;
    ret = av_buffersrc_parameters_set(filt_src, par);
    if (ret < 0)
        goto fail;

    ret = avfilter_init_dict(filt_src, NULL);
    if (ret < 0)
        goto fail;

    filt_out = avfilter_graph_alloc_filter(graph, avfilter_get_by_name("buffersink"),
                                           "ffplay_buffersink");
    if (!filt_out) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    if ((ret = av_opt_set_array(filt_out, "pixel_formats", AV_OPT_SEARCH_CHILDREN,
                                0, nb_pix_fmts, AV_OPT_TYPE_PIXEL_FMT, pix_fmts)) < 0)
        goto fail;
    /* A colorspace constraint would make lavfi insert a conversion filter,
     * which cannot operate on D3D11 hardware frames - skip it when they may
     * pass through (the GL path picks the matrix from frame metadata). */
    if (!vk_renderer && !d3d11_passthrough &&
        (ret = av_opt_set_array(filt_out, "colorspaces", AV_OPT_SEARCH_CHILDREN,
                                0, FF_ARRAY_ELEMS(sdl_supported_color_spaces),
                                AV_OPT_TYPE_INT, sdl_supported_color_spaces)) < 0)
        goto fail;

    if ((ret = av_opt_set_array(filt_out, "alphamodes", AV_OPT_SEARCH_CHILDREN,
                                0, FF_ARRAY_ELEMS(sdl_supported_alpha_modes),
                                AV_OPT_TYPE_INT, sdl_supported_alpha_modes)) < 0)
        goto fail;

    ret = avfilter_init_dict(filt_out, NULL);
    if (ret < 0)
        goto fail;

    last_filter = filt_out;

/* Note: this macro adds a filter before the lastly added filter, so the
 * processing order of the filters is in reverse */
#define INSERT_FILT(name, arg) do {                                          \
    AVFilterContext *filt_ctx;                                               \
                                                                             \
    ret = avfilter_graph_create_filter(&filt_ctx,                            \
                                       avfilter_get_by_name(name),           \
                                       "ffplay_" name, arg, NULL, graph);    \
    if (ret < 0)                                                             \
        goto fail;                                                           \
                                                                             \
    ret = avfilter_link(filt_ctx, 0, last_filter, 0);                        \
    if (ret < 0)                                                             \
        goto fail;                                                           \
                                                                             \
    last_filter = filt_ctx;                                                  \
} while (0)

    if (autorotate) {
        double theta = 0.0;
        int32_t *displaymatrix = NULL;
        AVFrameSideData *sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
        if (sd)
            displaymatrix = (int32_t *)sd->data;
        if (!displaymatrix) {
            const AVPacketSideData *psd = av_packet_side_data_get(is->video_st->codecpar->coded_side_data,
                                                                  is->video_st->codecpar->nb_coded_side_data,
                                                                  AV_PKT_DATA_DISPLAYMATRIX);
            if (psd)
                displaymatrix = (int32_t *)psd->data;
        }
        theta = get_rotation(displaymatrix);

        if (fabs(theta - 90) < 1.0) {
            INSERT_FILT("transpose", displaymatrix[3] > 0 ? "cclock_flip" : "clock");
        } else if (fabs(theta - 180) < 1.0) {
            if (displaymatrix[0] < 0)
                INSERT_FILT("hflip", NULL);
            if (displaymatrix[4] < 0)
                INSERT_FILT("vflip", NULL);
        } else if (fabs(theta - 270) < 1.0) {
            INSERT_FILT("transpose", displaymatrix[3] < 0 ? "clock_flip" : "cclock");
        } else if (fabs(theta) > 1.0) {
            char rotate_buf[64];
            snprintf(rotate_buf, sizeof(rotate_buf), "%f*PI/180", theta);
            INSERT_FILT("rotate", rotate_buf);
        } else {
            if (displaymatrix && displaymatrix[4] < 0)
                INSERT_FILT("vflip", NULL);
        }
    }

    if ((ret = configure_filtergraph(graph, vfilters, filt_src, last_filter)) < 0)
        goto fail;

    is->in_video_filter  = filt_src;
    is->out_video_filter = filt_out;

fail:
    av_freep(&par);
    return ret;
}


/* Write a pan description that mirrors the surround pair the source has into
 * the one it does not, or leave `out` empty when there is nothing to mirror.
 *
 * This exists because of a hole in how channels are matched: a conversion
 * leaves an output channel silent when the input has nothing to put in it, and
 * the back and side surround pairs do not count as each other. Shared-mode
 * WASAPI makes the endpoint's own mix format the only format an application
 * can write, so a Windows device configured for 7.1 takes eight channels
 * whatever the file holds - and a 5.1 film then plays with the side pair stone
 * dead. The matrix says so outright, its SL and SR rows come back all zeroes.
 * Letting SDL convert instead of the filter graph changes nothing; its own
 * 5.1 -> 7.1 upmix writes the same two columns of silence (measured).
 *
 * The copy goes in at full level rather than the -3 dB that would hold total
 * power constant. The case this exists for is a 5.1 rig on a 7.1-configured
 * endpoint, where only one of the two pairs is actually connected and
 * attenuating would just make the surrounds quiet; a real 7.1 rig gets the 5.1
 * surround out of two speakers per side instead of one, which is what a
 * receiver does with the same material anyway.
 *
 * Deliberately narrow: it bows out unless the output keeps every input channel
 * and the only gap is that one substitution, so the downmix paths - 5.1 to
 * stereo above all - are never touched. */
static void audio_surround_pan(char *out, size_t size,
                               const AVChannelLayout *in,
                               const AVChannelLayout *tgt)
{
    static const enum AVChannel sub[][2] = {
        { AV_CHAN_SIDE_LEFT,  AV_CHAN_BACK_LEFT  },
        { AV_CHAN_SIDE_RIGHT, AV_CHAN_BACK_RIGHT },
        { AV_CHAN_BACK_LEFT,  AV_CHAN_SIDE_LEFT  },
        { AV_CHAN_BACK_RIGHT, AV_CHAN_SIDE_RIGHT },
    };
    char name[32], layout[64];
    int mirrored = 0, n;

    *out = 0;
    if (in->nb_channels >= tgt->nb_channels || tgt->nb_channels > 16)
        return;
    for (int i = 0; i < in->nb_channels; i++) {
        enum AVChannel id = av_channel_layout_channel_from_index(in, i);

        if (id == AV_CHAN_NONE ||
            av_channel_layout_index_from_channel(tgt, id) < 0)
            return;             /* a channel would be dropped: not our case */
    }
    if (av_channel_layout_describe(tgt, layout, sizeof(layout)) < 0)
        return;

    n = snprintf(out, size, "pan=%s", layout);
    for (int o = 0; o < tgt->nb_channels && n > 0 && n < (int)size; o++) {
        enum AVChannel id = av_channel_layout_channel_from_index(tgt, o);
        enum AVChannel src = id;

        if (id == AV_CHAN_NONE)
            return;
        if (av_channel_layout_index_from_channel(in, id) < 0) {
            src = AV_CHAN_NONE;
            for (int p = 0; p < FF_ARRAY_ELEMS(sub); p++)
                if (id == sub[p][0] &&
                    av_channel_layout_index_from_channel(in, sub[p][1]) >= 0) {
                    src = sub[p][1];
                    mirrored++;
                    break;
                }
            if (src == AV_CHAN_NONE)
                continue;       /* pan leaves an unnamed output silent, as now */
        }
        av_channel_name(name, sizeof(name), id);
        n += snprintf(out + n, size - n, "|%s=", name);
        av_channel_name(name, sizeof(name), src);
        n += snprintf(out + n, size - n, "%s", name);
    }
    if (!mirrored || n <= 0 || n >= (int)size)
        *out = 0;
}

static int configure_audio_filters(VideoState *is, const char *afilters, int force_output_format)
{
    AVFilterContext *filt_asrc = NULL, *filt_asink = NULL;
    char aresample_swr_opts[512] = "";
    const AVDictionaryEntry *e = NULL;
    AVBPrint bp;
    char asrc_args[256];
    int ret;

    avfilter_graph_free(&is->agraph);
    if (!(is->agraph = avfilter_graph_alloc()))
        return AVERROR(ENOMEM);
    is->agraph->nb_threads = filter_nbthreads;

    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_AUTOMATIC);

    while ((e = av_dict_iterate(swr_opts, e)))
        av_strlcatf(aresample_swr_opts, sizeof(aresample_swr_opts), "%s=%s:", e->key, e->value);
    if (strlen(aresample_swr_opts))
        aresample_swr_opts[strlen(aresample_swr_opts)-1] = '\0';
    av_opt_set(is->agraph, "aresample_swr_opts", aresample_swr_opts, 0);

    av_channel_layout_describe_bprint(&is->audio_filter_src.ch_layout, &bp);

    ret = snprintf(asrc_args, sizeof(asrc_args),
                   "sample_rate=%d:sample_fmt=%s:time_base=%d/%d:channel_layout=%s",
                   is->audio_filter_src.freq, av_get_sample_fmt_name(is->audio_filter_src.fmt),
                   1, is->audio_filter_src.freq, bp.str);

    ret = avfilter_graph_create_filter(&filt_asrc,
                                       avfilter_get_by_name("abuffer"), "ffplay_abuffer",
                                       asrc_args, NULL, is->agraph);
    if (ret < 0)
        goto end;

    filt_asink = avfilter_graph_alloc_filter(is->agraph, avfilter_get_by_name("abuffersink"),
                                             "ffplay_abuffersink");
    if (!filt_asink) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    if ((ret = av_opt_set(filt_asink, "sample_formats", "s16", AV_OPT_SEARCH_CHILDREN)) < 0)
        goto end;

    if (audio_stereo) {
        /* Downmix everything to 2.0 stereo at the sink. */
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;

        if ((ret = av_opt_set_array(filt_asink, "channel_layouts", AV_OPT_SEARCH_CHILDREN,
                                    0, 1, AV_OPT_TYPE_CHLAYOUT, &stereo)) < 0)
            goto end;
        if (force_output_format &&
            (ret = av_opt_set_array(filt_asink, "samplerates", AV_OPT_SEARCH_CHILDREN,
                                    0, 1, AV_OPT_TYPE_INT, &is->audio_tgt.freq)) < 0)
            goto end;
    } else if (force_output_format) {
        if ((ret = av_opt_set_array(filt_asink, "channel_layouts", AV_OPT_SEARCH_CHILDREN,
                                    0, 1, AV_OPT_TYPE_CHLAYOUT, &is->audio_tgt.ch_layout)) < 0)
            goto end;
        if ((ret = av_opt_set_array(filt_asink, "samplerates", AV_OPT_SEARCH_CHILDREN,
                                    0, 1, AV_OPT_TYPE_INT, &is->audio_tgt.freq)) < 0)
            goto end;
    }

    ret = avfilter_init_dict(filt_asink, NULL);
    if (ret < 0)
        goto end;

    /* Batch the output into fixed-size frames. Some codecs (notably Dolby
     * TrueHD) emit very small frames - 40 samples, i.e. 1200 frames/second -
     * which flood ffplay's per-frame audio pipeline and tiny sample-frame
     * queue faster than it can keep up, so the audio master clock steadily
     * falls behind real time and the whole picture+sound judders. Re-framing
     * to ~1024-sample chunks at the sink fixes the drift; it is a harmless
     * no-op for normally-framed audio (AC-3, AAC, ...). */
    #define AUDIO_BATCH_FILTER "asetnsamples=n=1024:p=0"

    if (audio_stereo) {
        /* Downmix with a full-level (un-normalized) matrix via the pan
         * filter. FFmpeg's default channel-layout conversion normalizes the
         * downmix (~-7dB), which is why 5.1->2.0 sounds quiet compared with
         * other players; this matches their louder level. Named channels not
         * present in the source are ignored, so it is a no-op on stereo. */
        char af_stereo[600];

        snprintf(af_stereo, sizeof(af_stereo),
                 "pan=stereo|"
                 "FL=FL+0.707*FC+0.707*BL+0.707*SL|"
                 "FR=FR+0.707*FC+0.707*BR+0.707*SR"
                 ",volume=2.0,alimiter=limit=0.97%s%s,"
                 AUDIO_BATCH_FILTER,
                 afilters && *afilters ? "," : "",
                 afilters && *afilters ? afilters : "");
        if ((ret = configure_filtergraph(is->agraph, af_stereo, filt_asrc, filt_asink)) < 0)
            goto end;
    } else {
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        char af_all[960], mirror[256], upmix[128] = "";

        /* Stereo source, surround device, and the user asked for it: synthesise
         * the missing channels instead of leaving those speakers idle. The
         * surround filter is a real frequency-domain upmix - it pulls the
         * correlated middle of the mix out to the centre, sends what is left to
         * the surrounds and derives an LFE - not the copy of the front pair
         * that a plain matrix would give, which only smears the image. Measured
         * on a concert BD's AC3 2.0 track it runs at ~200x realtime, so the
         * cost does not matter.
         *
         * The gain after it is not a guess. Spreading two channels over six
         * costs the front pair about 3.5dB, which is what you hear, so 1.5x
         * puts it back: measured at six points across a 2-hour film the
         * upmixed peak then lands within half a dB of the source's own peak
         * every time (-2.22 vs -2.54, -7.12 vs -7.03, -12.49 vs -12.66 ...),
         * so the limiter behind it is a safety net for other material rather
         * than something this normally touches. The filter's own level_out is
         * what this should have used, but it does nothing in this build -
         * level_out=4 and level_out=0.25 produce bit-identical output, while
         * the per-channel fl_out does work.
         *
         * Stereo only, not mono: a 1.0 source has no soundfield to transform,
         * and the point here is to place what the two channels disagree about.
         *
         * Only with the sink pinned to the device layout: before that the graph
         * still carries the source's own layout and there is nothing to fill. */
        if (audio_upmix && force_output_format &&
            !av_channel_layout_compare(&is->audio_filter_src.ch_layout, &stereo) &&
            is->audio_tgt.ch_layout.nb_channels > 2) {
            char layout[64];

            if (av_channel_layout_describe(&is->audio_tgt.ch_layout,
                                           layout, sizeof(layout)) >= 0)
                snprintf(upmix, sizeof(upmix),
                         "surround=chl_out=%s,volume=1.5,alimiter=limit=0.97",
                         layout);
        }
        /* Only meaningful once the sink is pinned to the device layout; before
         * that the graph still outputs the source's own layout. The upmix
         * already lands on the device layout, so there is no gap left to fill. */
        audio_surround_pan(mirror, sizeof(mirror), &is->audio_filter_src.ch_layout,
                           *upmix || !force_output_format
                               ? &is->audio_filter_src.ch_layout
                               : &is->audio_tgt.ch_layout);
        if (*mirror) {
            /* the graph is rebuilt more than once per file; say this once */
            static char said[sizeof(mirror)];

            if (strcmp(said, mirror)) {
                av_strlcpy(said, mirror, sizeof(said));
                av_log(NULL, AV_LOG_INFO, "Audio: %s\n", mirror);
            }
        }
        snprintf(af_all, sizeof(af_all), "%s%s%s%s%s%s" AUDIO_BATCH_FILTER,
                 afilters && *afilters ? afilters : "",
                 afilters && *afilters ? "," : "",
                 upmix, *upmix ? "," : "",
                 mirror, *mirror ? "," : "");
        ret = configure_filtergraph(is->agraph, af_all, filt_asrc, filt_asink);
        if (ret < 0 && *upmix) {
            /* Never lose the audio over an upmix the graph would not take -
             * the filter's own list of output layouts is the one thing here we
             * do not control. Drop it and carry on unupmixed. */
            av_log(NULL, AV_LOG_WARNING,
                   "Audio: '%s' refused, playing without the upmix\n", upmix);
            snprintf(af_all, sizeof(af_all), "%s%s" AUDIO_BATCH_FILTER,
                     afilters && *afilters ? afilters : "",
                     afilters && *afilters ? "," : "");
            ret = configure_filtergraph(is->agraph, af_all, filt_asrc, filt_asink);
        }
        if (ret < 0)
            goto end;
    }

    #undef AUDIO_BATCH_FILTER

    is->in_audio_filter  = filt_asrc;
    is->out_audio_filter = filt_asink;

end:
    if (ret < 0)
        avfilter_graph_free(&is->agraph);
    av_bprint_finalize(&bp, NULL);

    return ret;
}

static int audio_thread(void *arg)
{
    VideoState *is = arg;
    AVFrame *frame = av_frame_alloc();
    Frame *af;
    int last_serial = -1;
    int reconfigure;
    int got_frame = 0;
    AVRational tb;
    int ret = 0;

    if (!frame)
        return AVERROR(ENOMEM);

    do {
        if ((got_frame = decoder_decode_frame(&is->auddec, frame, NULL)) < 0)
            goto the_end;

        if (got_frame) {
                tb = (AVRational){1, frame->sample_rate};

                reconfigure =
                    cmp_audio_fmts(is->audio_filter_src.fmt, is->audio_filter_src.ch_layout.nb_channels,
                                   frame->format, frame->ch_layout.nb_channels)    ||
                    av_channel_layout_compare(&is->audio_filter_src.ch_layout, &frame->ch_layout) ||
                    is->audio_filter_src.freq           != frame->sample_rate ||
                    is->auddec.pkt_serial               != last_serial;

                if (reconfigure) {
                    char buf1[1024], buf2[1024];
                    av_channel_layout_describe(&is->audio_filter_src.ch_layout, buf1, sizeof(buf1));
                    av_channel_layout_describe(&frame->ch_layout, buf2, sizeof(buf2));
                    av_log(NULL, AV_LOG_DEBUG,
                           "Audio frame changed from rate:%d ch:%d fmt:%s layout:%s serial:%d to rate:%d ch:%d fmt:%s layout:%s serial:%d\n",
                           is->audio_filter_src.freq, is->audio_filter_src.ch_layout.nb_channels, av_get_sample_fmt_name(is->audio_filter_src.fmt), buf1, last_serial,
                           frame->sample_rate, frame->ch_layout.nb_channels, av_get_sample_fmt_name(frame->format), buf2, is->auddec.pkt_serial);

                    is->audio_filter_src.fmt            = frame->format;
                    ret = av_channel_layout_copy(&is->audio_filter_src.ch_layout, &frame->ch_layout);
                    if (ret < 0)
                        goto the_end;
                    is->audio_filter_src.freq           = frame->sample_rate;
                    last_serial                         = is->auddec.pkt_serial;

                    if ((ret = configure_audio_filters(is, afilters, 1)) < 0)
                        goto the_end;
                }

            if ((ret = av_buffersrc_add_frame(is->in_audio_filter, frame)) < 0)
                goto the_end;

            while ((ret = av_buffersink_get_frame_flags(is->out_audio_filter, frame, 0)) >= 0) {
                FrameData *fd = frame->opaque_ref ? (FrameData*)frame->opaque_ref->data : NULL;
                tb = av_buffersink_get_time_base(is->out_audio_filter);
                /* accurate seek: drop audio before the requested time so it
                 * starts together with the video, not at the keyframe */
                if (is->accurate_seek_target != AV_NOPTS_VALUE &&
                    frame->pts != AV_NOPTS_VALUE &&
                    frame->pts * av_q2d(tb) <
                        is->accurate_seek_target / (double)AV_TIME_BASE - 0.01) {
                    av_frame_unref(frame);
                    continue;
                }
                if (!(af = frame_queue_peek_writable(&is->sampq)))
                    goto the_end;

                af->pts = (frame->pts == AV_NOPTS_VALUE) ? NAN : frame->pts * av_q2d(tb);
                af->pos = fd ? fd->pkt_pos : -1;
                af->serial = is->auddec.pkt_serial;
                af->duration = av_q2d((AVRational){frame->nb_samples, frame->sample_rate});

                av_frame_move_ref(af->frame, frame);
                frame_queue_push(&is->sampq);

                if (is->audioq.serial != is->auddec.pkt_serial)
                    break;
            }
            if (ret == AVERROR_EOF)
                is->auddec.finished = is->auddec.pkt_serial;
        }
    } while (ret >= 0 || ret == AVERROR(EAGAIN) || ret == AVERROR_EOF);
 the_end:
    avfilter_graph_free(&is->agraph);
    av_frame_free(&frame);
    return ret;
}

static int decoder_start(Decoder *d, int (*fn)(void *), const char *thread_name, void* arg)
{
    packet_queue_start(d->queue);
    d->decoder_tid = SDL_CreateThread(fn, thread_name, arg);
    if (!d->decoder_tid) {
        av_log(NULL, AV_LOG_ERROR, "SDL_CreateThread(): %s\n", SDL_GetError());
        return AVERROR(ENOMEM);
    }
    return 0;
}

static int video_thread(void *arg)
{
    VideoState *is = arg;
    AVFrame *frame = av_frame_alloc();
    double pts;
    double duration;
    int ret;
    AVRational tb = is->video_st->time_base;
    AVRational frame_rate = av_guess_frame_rate(is->ic, is->video_st, NULL);

    AVFilterGraph *graph = NULL;
    AVFilterContext *filt_out = NULL, *filt_in = NULL;
    int last_w = 0;
    int last_h = 0;
    enum AVPixelFormat last_format = -2;
    int last_serial = -1;
    int last_vfilter_idx = 0;

    if (!frame)
        return AVERROR(ENOMEM);

    for (;;) {
        ret = get_video_frame(is, frame);
        if (ret < 0)
            goto the_end;
        if (!ret)
            continue;

        if (   last_w != frame->width
            || last_h != frame->height
            || last_format != frame->format
            || last_serial != is->viddec.pkt_serial
            || last_vfilter_idx != is->vfilter_idx) {
            av_log(NULL, AV_LOG_DEBUG,
                   "Video frame changed from size:%dx%d format:%s serial:%d to size:%dx%d format:%s serial:%d\n",
                   last_w, last_h,
                   (const char *)av_x_if_null(av_get_pix_fmt_name(last_format), "none"), last_serial,
                   frame->width, frame->height,
                   (const char *)av_x_if_null(av_get_pix_fmt_name(frame->format), "none"), is->viddec.pkt_serial);
            avfilter_graph_free(&graph);
            graph = avfilter_graph_alloc();
            if (!graph) {
                ret = AVERROR(ENOMEM);
                goto the_end;
            }
            graph->nb_threads = filter_nbthreads;
            if ((ret = configure_video_filters(graph, is, vfilters_list ? vfilters_list[is->vfilter_idx] : NULL, frame)) < 0) {
                SDL_Event event;
                event.type = FF_QUIT_EVENT;
                event.user.data1 = is;
                SDL_PushEvent(&event);
                goto the_end;
            }
            filt_in  = is->in_video_filter;
            filt_out = is->out_video_filter;
            last_w = frame->width;
            last_h = frame->height;
            last_format = frame->format;
            last_serial = is->viddec.pkt_serial;
            last_vfilter_idx = is->vfilter_idx;
            frame_rate = av_buffersink_get_frame_rate(filt_out);
        }

        ret = av_buffersrc_add_frame(filt_in, frame);
        if (ret < 0)
            goto the_end;

        while (ret >= 0) {
            FrameData *fd;

            is->frame_last_returned_time = av_gettime_relative() / 1000000.0;

            ret = av_buffersink_get_frame_flags(filt_out, frame, 0);
            if (ret < 0) {
                if (ret == AVERROR_EOF)
                    is->viddec.finished = is->viddec.pkt_serial;
                ret = 0;
                break;
            }

            fd = frame->opaque_ref ? (FrameData*)frame->opaque_ref->data : NULL;

            is->frame_last_filter_delay = av_gettime_relative() / 1000000.0 - is->frame_last_returned_time;
            if (fabs(is->frame_last_filter_delay) > AV_NOSYNC_THRESHOLD / 10.0)
                is->frame_last_filter_delay = 0;
            tb = av_buffersink_get_time_base(filt_out);
            duration = (frame_rate.num && frame_rate.den ? av_q2d((AVRational){frame_rate.den, frame_rate.num}) : 0);
            pts = (frame->pts == AV_NOPTS_VALUE) ? NAN : frame->pts * av_q2d(tb);
            ret = queue_picture(is, frame, pts, duration, fd ? fd->pkt_pos : -1, is->viddec.pkt_serial);
            av_frame_unref(frame);
            if (is->videoq.serial != is->viddec.pkt_serial)
                break;
        }

        if (ret < 0)
            goto the_end;
    }
 the_end:
    avfilter_graph_free(&graph);
    av_frame_free(&frame);
    return 0;
}

/* Lenient UTF-8 validity check (truncated tail sequences are fine). */
static int buf_is_utf8(const uint8_t *b, int n)
{
    int i = 0;

    while (i < n) {
        int len;

        if (b[i] < 0x80) {
            i++;
            continue;
        }
        len = (b[i] & 0xE0) == 0xC0 ? 2 : (b[i] & 0xF0) == 0xE0 ? 3 :
              (b[i] & 0xF8) == 0xF0 ? 4 : 0;
        if (!len)
            return 0;
        if (i + len > n)
            break;
        for (int j = 1; j < len; j++)
            if ((b[i + j] & 0xC0) != 0x80)
                return 0;
        i += len;
    }
    return 1;
}

/* Look for an external subtitle file next to the media (same basename,
 * .srt/.smi/.ass/.ssa), decode all cues up front and hand them to the UI
 * renderer. Korean subtitle files are frequently CP949 - fall back to it
 * when the file is not valid UTF-8. */
/* Load sidecar subtitles (same basename, .srt/.smi/.ass/.ssa) into the UI
 * subtitle overlay. Returns 1 if at least one cue was loaded, so the caller
 * can suppress the embedded subtitle track in favour of the external file. */
static int load_external_subs(const char *media)
{
    static const char *const exts[] = { ".srt", ".smi", ".ass", ".ssa" };
    AVFormatContext *sic = NULL;
    AVCodecContext *dec_ctx = NULL;
    const AVCodec *dec;
    AVDictionary *opts = NULL;
    AVPacket *pkt = NULL;
    char path[2048];
    const char *dot = strrchr(media, '.');
    int si, count = 0;

    if (!dot || strchr(dot, '/') || strchr(dot, '\\'))
        return 0;
    for (int e = 0; e < (int)FF_ARRAY_ELEMS(exts); e++) {
        snprintf(path, sizeof(path), "%.*s%s", (int)(dot - media), media, exts[e]);
        if (avformat_open_input(&sic, path, NULL, NULL) == 0)
            break;
        sic = NULL;
    }
    if (!sic)
        return 0;
    if (avformat_find_stream_info(sic, NULL) < 0)
        goto done;
    si = av_find_best_stream(sic, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);
    if (si < 0)
        goto done;
    dec = avcodec_find_decoder(sic->streams[si]->codecpar->codec_id);
    if (!dec)
        goto done;
    dec_ctx = avcodec_alloc_context3(dec);
    if (!dec_ctx ||
        avcodec_parameters_to_context(dec_ctx, sic->streams[si]->codecpar) < 0)
        goto done;
    {
        SDL_RWops *rw = SDL_RWFromFile(path, "rb");

        if (rw) {
            uint8_t probe[8192];
            size_t got = SDL_RWread(rw, probe, 1, sizeof(probe));

            SDL_RWclose(rw);
            if (got > 0 && !buf_is_utf8(probe, (int)got))
                av_dict_set(&opts, "sub_charenc", "CP949", 0);
        }
    }
    if (avcodec_open2(dec_ctx, dec, &opts) < 0)
        goto done;
    pkt = av_packet_alloc();
    if (!pkt)
        goto done;
    while (av_read_frame(sic, pkt) >= 0) {
        if (pkt->stream_index == si) {
            AVSubtitle sub;
            int got = 0;

            if (avcodec_decode_subtitle2(dec_ctx, &sub, &got, pkt) >= 0 && got) {
                double base = sub.pts != AV_NOPTS_VALUE ?
                              sub.pts / (double)AV_TIME_BASE :
                              pkt->pts != AV_NOPTS_VALUE ?
                              pkt->pts * av_q2d(sic->streams[si]->time_base) : 0.0;
                double start = base + sub.start_display_time / 1000.0;
                double end   = sub.end_display_time ?
                               base + sub.end_display_time / 1000.0 : start + 5.0;

                for (unsigned i = 0; i < sub.num_rects; i++) {
                    if (sub.rects[i]->ass)
                        ui_sub_add_ass(start, end, sub.rects[i]->ass);
                    else if (sub.rects[i]->text)
                        ui_sub_add(start, end, sub.rects[i]->text);
                    count++;
                }
                avsubtitle_free(&sub);
            }
        }
        av_packet_unref(pkt);
    }
    av_log(NULL, AV_LOG_INFO, "Loaded external subtitles: %s (%d cues)\n",
           path, count);
done:
    av_packet_free(&pkt);
    avcodec_free_context(&dec_ctx);
    av_dict_free(&opts);
    avformat_close_input(&sic);
    return count > 0;
}

static int subtitle_thread(void *arg)
{
    VideoState *is = arg;
    Frame *sp;
    int got_subtitle;
    double pts;

    for (;;) {
        if (!(sp = frame_queue_peek_writable(&is->subpq)))
            return 0;

        if ((got_subtitle = decoder_decode_frame(&is->subdec, NULL, &sp->sub)) < 0)
            break;

        pts = 0;

        if (got_subtitle && sp->sub.format == 0) {
            if (sp->sub.pts != AV_NOPTS_VALUE)
                pts = sp->sub.pts / (double)AV_TIME_BASE;
            sp->pts = pts;
            sp->serial = is->subdec.pkt_serial;
            sp->width = is->subdec.avctx->width;
            sp->height = is->subdec.avctx->height;
            sp->uploaded = 0;

            /* now we can update the picture count */
            frame_queue_push(&is->subpq);
        } else if (got_subtitle) {
            if (sp->sub.format != 0) { /* text subtitles (SRT/SMI/ASS/...) */
                double start = sp->sub.pts != AV_NOPTS_VALUE ?
                               sp->sub.pts / (double)AV_TIME_BASE : 0.0;
                double end = start + (sp->sub.end_display_time ?
                                      sp->sub.end_display_time / 1000.0 : 5.0);

                start += sp->sub.start_display_time / 1000.0;
                for (unsigned i = 0; i < sp->sub.num_rects; i++) {
                    if (sp->sub.rects[i]->ass)
                        ui_sub_add_ass(start, end, sp->sub.rects[i]->ass);
                    else if (sp->sub.rects[i]->text)
                        ui_sub_add(start, end, sp->sub.rects[i]->text);
                }
            }
            avsubtitle_free(&sp->sub);
        }
    }
    return 0;
}

/* copy samples for viewing in editor window */
static void update_sample_display(VideoState *is, short *samples, int samples_size)
{
    int size, len;

    size = samples_size / sizeof(short);
    while (size > 0) {
        len = SAMPLE_ARRAY_SIZE - is->sample_array_index;
        if (len > size)
            len = size;
        memcpy(is->sample_array + is->sample_array_index, samples, len * sizeof(short));
        samples += len;
        is->sample_array_index += len;
        if (is->sample_array_index >= SAMPLE_ARRAY_SIZE)
            is->sample_array_index = 0;
        size -= len;
    }
}

/* return the wanted number of samples to get better sync if sync_type is video
 * or external master clock */
static int synchronize_audio(VideoState *is, int nb_samples)
{
    int wanted_nb_samples = nb_samples;

    /* if not master, then we try to remove or add samples to correct the clock */
    if (get_master_sync_type(is) != AV_SYNC_AUDIO_MASTER) {
        double diff, avg_diff;
        int min_nb_samples, max_nb_samples;

        diff = get_clock(&is->audclk) - get_master_clock(is);

        if (!isnan(diff) && fabs(diff) < AV_NOSYNC_THRESHOLD) {
            is->audio_diff_cum = diff + is->audio_diff_avg_coef * is->audio_diff_cum;
            if (is->audio_diff_avg_count < AUDIO_DIFF_AVG_NB) {
                /* not enough measures to have a correct estimate */
                is->audio_diff_avg_count++;
            } else {
                /* estimate the A-V difference */
                avg_diff = is->audio_diff_cum * (1.0 - is->audio_diff_avg_coef);

                if (fabs(avg_diff) >= is->audio_diff_threshold) {
                    wanted_nb_samples = nb_samples + (int)(diff * is->audio_src.freq);
                    min_nb_samples = ((nb_samples * (100 - SAMPLE_CORRECTION_PERCENT_MAX) / 100));
                    max_nb_samples = ((nb_samples * (100 + SAMPLE_CORRECTION_PERCENT_MAX) / 100));
                    wanted_nb_samples = av_clip(wanted_nb_samples, min_nb_samples, max_nb_samples);
                }
                av_log(NULL, AV_LOG_TRACE, "diff=%f adiff=%f sample_diff=%d apts=%0.3f %f\n",
                        diff, avg_diff, wanted_nb_samples - nb_samples,
                        is->audio_clock, is->audio_diff_threshold);
            }
        } else {
            /* too big difference : may be initial PTS errors, so
               reset A-V filter */
            is->audio_diff_avg_count = 0;
            is->audio_diff_cum       = 0;
        }
    }

    return wanted_nb_samples;
}

/**
 * Decode one audio frame and return its uncompressed size.
 *
 * The processed audio frame is decoded, converted if required, and
 * stored in is->audio_buf, with size in bytes given by the return
 * value.
 */
static int audio_decode_frame(VideoState *is)
{
    int data_size, resampled_data_size;
    av_unused double audio_clock0;
    int wanted_nb_samples;
    Frame *af;

    if (is->paused)
        return -1;

    do {
#if defined(_WIN32)
        while (frame_queue_nb_remaining(&is->sampq) == 0) {
            if ((av_gettime_relative() - audio_callback_time) > 1000000LL * is->audio_hw_buf_size / is->audio_tgt.bytes_per_sec / 2)
                return -1;
            av_usleep (1000);
        }
#endif
        if (!(af = frame_queue_peek_readable(&is->sampq)))
            return -1;
        frame_queue_next(&is->sampq);
    } while (af->serial != is->audioq.serial);

    data_size = av_samples_get_buffer_size(NULL, af->frame->ch_layout.nb_channels,
                                           af->frame->nb_samples,
                                           af->frame->format, 1);

    wanted_nb_samples = synchronize_audio(is, af->frame->nb_samples);

    if (af->frame->format        != is->audio_src.fmt            ||
        av_channel_layout_compare(&af->frame->ch_layout, &is->audio_src.ch_layout) ||
        af->frame->sample_rate   != is->audio_src.freq           ||
        (wanted_nb_samples       != af->frame->nb_samples && !is->swr_ctx)) {
        int ret;
        swr_free(&is->swr_ctx);
        ret = swr_alloc_set_opts2(&is->swr_ctx,
                            &is->audio_tgt.ch_layout, is->audio_tgt.fmt, is->audio_tgt.freq,
                            &af->frame->ch_layout, af->frame->format, af->frame->sample_rate,
                            0, NULL);
        if (ret < 0 || swr_init(is->swr_ctx) < 0) {
            av_log(NULL, AV_LOG_ERROR,
                   "Cannot create sample rate converter for conversion of %d Hz %s %d channels to %d Hz %s %d channels!\n",
                    af->frame->sample_rate, av_get_sample_fmt_name(af->frame->format), af->frame->ch_layout.nb_channels,
                    is->audio_tgt.freq, av_get_sample_fmt_name(is->audio_tgt.fmt), is->audio_tgt.ch_layout.nb_channels);
            swr_free(&is->swr_ctx);
            return -1;
        }
        if (av_channel_layout_copy(&is->audio_src.ch_layout, &af->frame->ch_layout) < 0)
            return -1;
        is->audio_src.freq = af->frame->sample_rate;
        is->audio_src.fmt = af->frame->format;
    }

    if (is->swr_ctx) {
        const uint8_t **in = (const uint8_t **)af->frame->extended_data;
        uint8_t **out = &is->audio_buf1;
        int out_count = (int64_t)wanted_nb_samples * is->audio_tgt.freq / af->frame->sample_rate + 256;
        int out_size  = av_samples_get_buffer_size(NULL, is->audio_tgt.ch_layout.nb_channels, out_count, is->audio_tgt.fmt, 0);
        int len2;
        if (out_size < 0) {
            av_log(NULL, AV_LOG_ERROR, "av_samples_get_buffer_size() failed\n");
            return -1;
        }
        if (wanted_nb_samples != af->frame->nb_samples) {
            if (swr_set_compensation(is->swr_ctx, (wanted_nb_samples - af->frame->nb_samples) * is->audio_tgt.freq / af->frame->sample_rate,
                                        wanted_nb_samples * is->audio_tgt.freq / af->frame->sample_rate) < 0) {
                av_log(NULL, AV_LOG_ERROR, "swr_set_compensation() failed\n");
                return -1;
            }
        }
        av_fast_malloc(&is->audio_buf1, &is->audio_buf1_size, out_size);
        if (!is->audio_buf1)
            return AVERROR(ENOMEM);
        len2 = swr_convert(is->swr_ctx, out, out_count, in, af->frame->nb_samples);
        if (len2 < 0) {
            av_log(NULL, AV_LOG_ERROR, "swr_convert() failed\n");
            return -1;
        }
        if (len2 == out_count) {
            av_log(NULL, AV_LOG_WARNING, "audio buffer is probably too small\n");
            if (swr_init(is->swr_ctx) < 0)
                swr_free(&is->swr_ctx);
        }
        is->audio_buf = is->audio_buf1;
        resampled_data_size = len2 * is->audio_tgt.ch_layout.nb_channels * av_get_bytes_per_sample(is->audio_tgt.fmt);
    } else {
        is->audio_buf = af->frame->data[0];
        resampled_data_size = data_size;
    }

    audio_clock0 = is->audio_clock;
    /* update the audio clock with the pts */
    if (!isnan(af->pts))
        is->audio_clock = af->pts + (double) af->frame->nb_samples / af->frame->sample_rate;
    else
        is->audio_clock = NAN;
    is->audio_clock_serial = af->serial;
#ifdef DEBUG
    {
        static double last_clock;
        printf("audio: delay=%0.3f clock=%0.3f clock0=%0.3f\n",
               is->audio_clock - last_clock,
               is->audio_clock, audio_clock0);
        last_clock = is->audio_clock;
    }
#endif
    return resampled_data_size;
}

/* prepare a new audio buffer */
static void sdl_audio_callback(void *opaque, Uint8 *stream, int len)
{
    /* Not the userdata handed to SDL_OpenAudioDevice: the device outlives the
     * VideoState it was opened for, so the stream to read from is whatever
     * audio_owner currently points at (NULL between files -> silence). */
    VideoState *is = audio_owner;
    int audio_size, len1;

    if (!is) {
        memset(stream, 0, len);
        return;
    }
    audio_callback_time = av_gettime_relative();

    while (len > 0) {
        if (is->audio_buf_index >= is->audio_buf_size) {
           audio_size = audio_decode_frame(is);
           if (audio_size < 0) {
                /* if error, just output silence */
               is->audio_buf = NULL;
               is->audio_buf_size = SDL_AUDIO_MIN_BUFFER_SIZE / is->audio_tgt.frame_size * is->audio_tgt.frame_size;
           } else {
               /* Feed the sample ring for any non-video display, for the album
                * visualizer on attached-picture files (show_mode is VIDEO there,
                * so it would otherwise never be filled), and for the LineBar
                * overlaid on video when the 'v' toggle is on. */
               if (is->show_mode != SHOW_MODE_VIDEO || audio_album_active(is) ||
                   video_vis)
                   update_sample_display(is, (int16_t *)is->audio_buf, audio_size);
               is->audio_buf_size = audio_size;
           }
           is->audio_buf_index = 0;
        }
        len1 = is->audio_buf_size - is->audio_buf_index;
        if (len1 > len)
            len1 = len;
        if (!is->muted && is->audio_buf && is->audio_volume == SDL_MIX_MAXVOLUME)
            memcpy(stream, (uint8_t *)is->audio_buf + is->audio_buf_index, len1);
        else {
            memset(stream, 0, len1);
            if (!is->muted && is->audio_buf)
                SDL_MixAudioFormat(stream, (uint8_t *)is->audio_buf + is->audio_buf_index, AUDIO_S16SYS, len1, is->audio_volume);
        }
        len -= len1;
        stream += len1;
        is->audio_buf_index += len1;
    }
    is->audio_write_buf_size = is->audio_buf_size - is->audio_buf_index;
    /* Let's assume the audio driver that is used by SDL has two periods. */
    if (!isnan(is->audio_clock)) {
        set_clock_at(&is->audclk, is->audio_clock - (double)(2 * is->audio_hw_buf_size + is->audio_write_buf_size) / is->audio_tgt.bytes_per_sec, is->audio_clock_serial, audio_callback_time / 1000000.0);
        sync_clock_to_slave(&is->extclk, &is->audclk);
    }
}

static int audio_open(void *opaque, AVChannelLayout *wanted_channel_layout, int wanted_sample_rate, struct AudioParams *audio_hw_params)
{
    SDL_AudioSpec wanted_spec, spec;
    const char *env;
    static const int next_nb_channels[] = {0, 0, 1, 6, 2, 6, 4, 6};
    static const int next_sample_rates[] = {0, 44100, 48000, 96000, 192000};
    int next_sample_rate_idx = FF_ARRAY_ELEMS(next_sample_rates) - 1;
    int wanted_nb_channels = wanted_channel_layout->nb_channels;

    /* An already-open device is reused as-is (see audio_dev_spec): the output
     * endpoint is shared-mode WASAPI, so its format does not follow the file
     * anyway - SDL was asked with ALLOW_FREQUENCY_CHANGE|ALLOW_CHANNELS_CHANGE
     * and hands back the endpoint's own mix format, which reopening would only
     * hand back again. swr converts whatever the new file decodes into it. */
    if (audio_dev)
        goto reuse;

    env = SDL_getenv("SDL_AUDIO_CHANNELS");
    if (env) {
        wanted_nb_channels = atoi(env);
        av_channel_layout_uninit(wanted_channel_layout);
        av_channel_layout_default(wanted_channel_layout, wanted_nb_channels);
    }
    if (wanted_channel_layout->order != AV_CHANNEL_ORDER_NATIVE) {
        av_channel_layout_uninit(wanted_channel_layout);
        av_channel_layout_default(wanted_channel_layout, wanted_nb_channels);
    }
    wanted_nb_channels = wanted_channel_layout->nb_channels;
    wanted_spec.channels = wanted_nb_channels;
    wanted_spec.freq = wanted_sample_rate;
    if (wanted_spec.freq <= 0 || wanted_spec.channels <= 0) {
        av_log(NULL, AV_LOG_ERROR, "Invalid sample rate or channel count!\n");
        return -1;
    }
    while (next_sample_rate_idx && next_sample_rates[next_sample_rate_idx] >= wanted_spec.freq)
        next_sample_rate_idx--;
    wanted_spec.format = AUDIO_S16SYS;
    wanted_spec.silence = 0;
    wanted_spec.samples = FFMAX(SDL_AUDIO_MIN_BUFFER_SIZE, 2 << av_log2(wanted_spec.freq / SDL_AUDIO_MAX_CALLBACKS_PER_SEC));
    wanted_spec.callback = sdl_audio_callback;
    wanted_spec.userdata = opaque;
    while (!(audio_dev = SDL_OpenAudioDevice(NULL, 0, &wanted_spec, &spec, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_CHANNELS_CHANGE))) {
        av_log(NULL, AV_LOG_WARNING, "SDL_OpenAudio (%d channels, %d Hz): %s\n",
               wanted_spec.channels, wanted_spec.freq, SDL_GetError());
        wanted_spec.channels = next_nb_channels[FFMIN(7, wanted_spec.channels)];
        if (!wanted_spec.channels) {
            wanted_spec.freq = next_sample_rates[next_sample_rate_idx--];
            wanted_spec.channels = wanted_nb_channels;
            if (!wanted_spec.freq) {
                av_log(NULL, AV_LOG_ERROR,
                       "No more combinations to try, audio open failed\n");
                return -1;
            }
        }
        av_channel_layout_default(wanted_channel_layout, wanted_spec.channels);
    }
    if (spec.format != AUDIO_S16SYS) {
        av_log(NULL, AV_LOG_ERROR,
               "SDL advised audio format %d is not supported!\n", spec.format);
        return -1;
    }
    audio_dev_spec = spec;

reuse:
    spec = audio_dev_spec;
    if (spec.channels != wanted_channel_layout->nb_channels) {
        av_channel_layout_uninit(wanted_channel_layout);
        av_channel_layout_default(wanted_channel_layout, spec.channels);
        if (wanted_channel_layout->order != AV_CHANNEL_ORDER_NATIVE) {
            av_log(NULL, AV_LOG_ERROR,
                   "SDL advised channel count %d is not supported!\n", spec.channels);
            return -1;
        }
    }

    if (spec.channels != wanted_nb_channels)
        av_log(NULL, AV_LOG_INFO,
               "Audio: %d-channel source into a %d-channel output device\n",
               wanted_nb_channels, spec.channels);

    audio_hw_params->fmt = AV_SAMPLE_FMT_S16;
    audio_hw_params->freq = spec.freq;
    if (av_channel_layout_copy(&audio_hw_params->ch_layout, wanted_channel_layout) < 0)
        return -1;
    audio_hw_params->frame_size = av_samples_get_buffer_size(NULL, audio_hw_params->ch_layout.nb_channels, 1, audio_hw_params->fmt, 1);
    audio_hw_params->bytes_per_sec = av_samples_get_buffer_size(NULL, audio_hw_params->ch_layout.nb_channels, audio_hw_params->freq, audio_hw_params->fmt, 1);
    if (audio_hw_params->bytes_per_sec <= 0 || audio_hw_params->frame_size <= 0) {
        av_log(NULL, AV_LOG_ERROR, "av_samples_get_buffer_size failed\n");
        return -1;
    }
    return spec.size;
}

/* Does this decoder carry a hwaccel config for `type` (via hw_device_ctx)? */
static int codec_supports_hwtype(const AVCodec *codec, enum AVHWDeviceType type)
{
    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg)
            return 0;
        if (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX &&
            cfg->device_type == type)
            return 1;
    }
}

/* Find any decoder for codec_id that can use `type`. The default decoder for a
 * codec is often a software wrapper (e.g. libdav1d for AV1, which has no hwaccel
 * config); the *native* decoder is the one carrying the d3d11va/dxva2 configs.
 * Returns NULL when nothing supports it. */
static const AVCodec *find_hw_decoder(enum AVCodecID id, enum AVHWDeviceType type)
{
    void *it = NULL;
    const AVCodec *c;

    while ((c = av_codec_iterate(&it))) {
        if (c->id == id && av_codec_is_decoder(c) &&
            codec_supports_hwtype(c, type))
            return c;
    }
    return NULL;
}

/* On success, *codecp may be swapped to a hw-capable decoder for the same codec
 * (see find_hw_decoder). *codecp is only changed when a device is created. */
/* Commit a hardware decoder swap once a device is created. A created device
 * does not prove the GPU can decode this codec: on GPUs without an AV1 decode
 * block the D3D11 device is still created, but the swapped-in native (hw-only)
 * AV1 decoder then fails every frame with no software fallback. Verify the
 * device really supports the codec before committing; otherwise drop the
 * device and report ENOTSUP so the original software decoder is kept. */
static int commit_hwaccel(const AVCodec **codecp, const AVCodec *hwcodec,
                          AVBufferRef **device_ctx)
{
    if (hwcodec != *codecp &&
        !fsr_d3d11_supports_codec(*device_ctx, hwcodec->id)) {
        av_log(NULL, AV_LOG_VERBOSE,
               "Hardware cannot decode %s, keeping software decoder %s\n",
               avcodec_get_name(hwcodec->id), (*codecp)->name);
        av_buffer_unref(device_ctx);
        return AVERROR(ENOTSUP);
    }
    *codecp = hwcodec;
    return 0;
}

static int create_hwaccel_type(enum AVHWDeviceType type, const AVCodec **codecp,
                               AVBufferRef **device_ctx)
{
    const AVCodec *codec = *codecp;
    const AVCodec *hwcodec;
    int ret;

    hwcodec = codec_supports_hwtype(codec, type) ? codec
                                                 : find_hw_decoder(codec->id, type);
    if (!hwcodec) {
        av_log(NULL, AV_LOG_VERBOSE, "No decoder for %s supports %s hardware decoding\n",
               avcodec_get_name(codec->id), av_hwdevice_get_type_name(type));
        return AVERROR(ENOTSUP);
    }

    if (vk_renderer) {
        AVBufferRef *vk_dev;

        ret = vk_renderer_get_hw_dev(vk_renderer, &vk_dev);
        if (ret < 0)
            return ret;
        ret = av_hwdevice_ctx_create_derived(device_ctx, type, vk_dev, 0);
        if (!ret)
            return commit_hwaccel(codecp, hwcodec, device_ctx);
        if (ret != AVERROR(ENOSYS))
            return ret;
        av_log(NULL, AV_LOG_WARNING, "Derive %s from vulkan not supported.\n",
               av_hwdevice_get_type_name(type));
    }
    /* Create the D3D11 device on the same GPU as the GL context so decoded
     * frames can be displayed zero-copy (multi-adapter systems default to
     * adapter 0, which may be a different GPU). */
    if (type == AV_HWDEVICE_TYPE_D3D11VA) {
        int idx = fsr_d3d11_adapter_index();

        if (idx >= 0) {
            char buf[16];

            snprintf(buf, sizeof(buf), "%d", idx);
            if (av_hwdevice_ctx_create(device_ctx, type, buf, NULL, 0) >= 0)
                return commit_hwaccel(codecp, hwcodec, device_ctx);
        }
    }
    ret = av_hwdevice_ctx_create(device_ctx, type, NULL, NULL, 0);
    if (ret >= 0)
        return commit_hwaccel(codecp, hwcodec, device_ctx);
    return ret;
}

/* *codec may be swapped to a hw-capable decoder for the same codec on success. */
static int create_hwaccel(const AVCodec **codec, AVBufferRef **device_ctx)
{
    const AVCodec *orig = *codec;
    enum AVHWDeviceType type;
    int ret;

    *device_ctx = NULL;

    if (!hwaccel || !strcmp(hwaccel, "none"))
        return 0;

    if (!strcmp(hwaccel, "auto")) {
        static const char *const candidates[] = { "d3d11va", "cuda", "dxva2", NULL };

        for (int i = 0; candidates[i]; i++) {
            type = av_hwdevice_find_type_by_name(candidates[i]);
            if (type == AV_HWDEVICE_TYPE_NONE)
                continue;
            if (create_hwaccel_type(type, codec, device_ctx) >= 0) {
                av_log(NULL, AV_LOG_INFO, "Using %s hardware decoding (%s decoder)\n",
                       candidates[i], (*codec)->name);
                return 0;
            }
        }
        av_log(NULL, AV_LOG_WARNING,
               "No usable hardware decoder found, using software decoding\n");
        return 0;
    }

    type = av_hwdevice_find_type_by_name(hwaccel);
    if (type == AV_HWDEVICE_TYPE_NONE) {
        av_log(NULL, AV_LOG_ERROR, "Unknown hwaccel type '%s'. Available:", hwaccel);
        while ((type = av_hwdevice_iterate_types(type)) != AV_HWDEVICE_TYPE_NONE)
            av_log(NULL, AV_LOG_ERROR, " %s", av_hwdevice_get_type_name(type));
        av_log(NULL, AV_LOG_ERROR, "\n");
        return AVERROR(ENOTSUP);
    }
    ret = create_hwaccel_type(type, codec, device_ctx);
    if (ret < 0) {
        /* Codecs the hwaccel simply does not cover are expected with
         * hardware decoding enabled by default - stay quiet about them. */
        av_log(NULL, ret == AVERROR(ENOTSUP) ? AV_LOG_VERBOSE : AV_LOG_WARNING,
               "Cannot initialize %s hardware decoding, using software decoding\n", hwaccel);
        av_buffer_unref(device_ctx);
        *codec = orig;
        return 0;
    }
    av_log(NULL, AV_LOG_INFO, "Using %s hardware decoding (%s decoder)\n",
           hwaccel, (*codec)->name);
    return 0;
}

/* open a given stream. Return 0 if OK */
/* The OpenGL pipeline carries the 360 viewer as well as FSR, so either one
 * needs it up. Built at most once: fsr_init() rebuilds every program and
 * texture from scratch, so a second call would strand the first set, and a
 * pipeline that failed once fails for the same reason every time. */
static int ensure_gl_pipeline(void)
{
    static int tried;

    if (fsr_available())
        return 1;
    if (tried || !renderer)
        return 0;
    tried = 1;
    if (fsr_init(renderer) < 0) {
        av_log(NULL, AV_LOG_WARNING,
               "FSR: OpenGL pipeline unavailable, falling back to standard SDL rendering\n");
        return 0;
    }
    return 1;
}

/* The file's own answer about its sphere, when it has one. Most VR releases
 * are re-encodes with every box stripped, so this usually finds nothing and
 * the remembered choice stands. */
static int vr_proj_from_metadata(const AVStream *st)
{
    const AVPacketSideData *sd;
    enum AVStereo3DType stereo = AV_STEREO3D_2D;

    if (!st || !st->codecpar)
        return -1;
    sd = av_packet_side_data_get(st->codecpar->coded_side_data,
                                 st->codecpar->nb_coded_side_data,
                                 AV_PKT_DATA_STEREO3D);
    if (sd && sd->size >= sizeof(AVStereo3D))
        stereo = ((const AVStereo3D *)sd->data)->type;

    sd = av_packet_side_data_get(st->codecpar->coded_side_data,
                                 st->codecpar->nb_coded_side_data,
                                 AV_PKT_DATA_SPHERICAL);
    if (!sd || sd->size < sizeof(AVSphericalMapping))
        return -1;
    switch (((const AVSphericalMapping *)sd->data)->projection) {
    case AV_SPHERICAL_HALF_EQUIRECTANGULAR:
        /* 180 content only fills a 2:1 frame when it is a stereo pair. */
        return FSR_VR_SBS180;
    case AV_SPHERICAL_EQUIRECTANGULAR:
        return stereo == AV_STEREO3D_SIDEBYSIDE ? FSR_VR_SBS180
                                                : FSR_VR_EQUI360;
    default:
        return -1;
    }
}

static int stream_component_open(VideoState *is, int stream_index)
{
    AVFormatContext *ic = is->ic;
    AVCodecContext *avctx;
    const AVCodec *codec;
    const char *forced_codec_name = NULL;
    AVDictionary *opts = NULL;
    int sample_rate;
    AVChannelLayout ch_layout = { 0 };
    int ret = 0;
    int stream_lowres = lowres;

    if (stream_index < 0 || stream_index >= ic->nb_streams)
        return -1;

    avctx = avcodec_alloc_context3(NULL);
    if (!avctx)
        return AVERROR(ENOMEM);

    ret = avcodec_parameters_to_context(avctx, ic->streams[stream_index]->codecpar);
    if (ret < 0)
        goto fail;
    avctx->pkt_timebase = ic->streams[stream_index]->time_base;

    codec = avcodec_find_decoder(avctx->codec_id);

    switch(avctx->codec_type){
        case AVMEDIA_TYPE_AUDIO   : is->last_audio_stream    = stream_index; forced_codec_name =    audio_codec_name; break;
        case AVMEDIA_TYPE_SUBTITLE: is->last_subtitle_stream = stream_index; forced_codec_name = subtitle_codec_name; break;
        case AVMEDIA_TYPE_VIDEO   : is->last_video_stream    = stream_index; forced_codec_name =    video_codec_name; break;
    }
    if (forced_codec_name)
        codec = avcodec_find_decoder_by_name(forced_codec_name);
    if (!codec) {
        if (forced_codec_name) av_log(NULL, AV_LOG_WARNING,
                                      "No codec could be found with name '%s'\n", forced_codec_name);
        else                   av_log(NULL, AV_LOG_WARNING,
                                      "No decoder could be found for codec %s\n", avcodec_get_name(avctx->codec_id));
        ret = AVERROR(EINVAL);
        goto fail;
    }

    avctx->codec_id = codec->id;
    if (stream_lowres > codec->max_lowres) {
        av_log(avctx, AV_LOG_WARNING, "The maximum value for lowres supported by the decoder is %d\n",
                codec->max_lowres);
        stream_lowres = codec->max_lowres;
    }
    avctx->lowres = stream_lowres;

    if (fast)
        avctx->flags2 |= AV_CODEC_FLAG2_FAST;

    ret = filter_codec_opts(codec_opts, avctx->codec_id, ic,
                            ic->streams[stream_index], codec, &opts, NULL);
    if (ret < 0)
        goto fail;

    if (!av_dict_get(opts, "threads", NULL, 0))
        av_dict_set(&opts, "threads", "auto", 0);
    /* A cover picture is a single still frame: frame-threading it only spawns
     * and tears down a thread per core on every file open, delaying the start
     * of playback for nothing. */
    if (ic->streams[stream_index]->disposition & AV_DISPOSITION_ATTACHED_PIC)
        av_dict_set(&opts, "threads", "1", 0);
    if (stream_lowres)
        av_dict_set_int(&opts, "lowres", stream_lowres, 0);

    av_dict_set(&opts, "flags", "+copy_opaque", AV_DICT_MULTIKEY);

    if (avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        /* Auto mode: FSR is on by default for any source resolution (it only
         * actually engages when the window is larger than the frame, so it
         * stays a no-op otherwise); press 'x' to disable. */
        if (fsr < 0)
            fsr = 1;
        ret = create_hwaccel(&codec, &avctx->hw_device_ctx);
        if (ret < 0)
            goto fail;
    }

    if ((ret = avcodec_open2(avctx, codec, &opts)) < 0) {
        goto fail;
    }
    ret = check_avoptions(opts);
    if (ret < 0)
        goto fail;

    is->eof = 0;
    ic->streams[stream_index]->discard = AVDISCARD_DEFAULT;
    switch (avctx->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        {
            AVFilterContext *sink;

            is->audio_filter_src.freq           = avctx->sample_rate;
            ret = av_channel_layout_copy(&is->audio_filter_src.ch_layout, &avctx->ch_layout);
            if (ret < 0)
                goto fail;
            is->audio_filter_src.fmt            = avctx->sample_fmt;
            if ((ret = configure_audio_filters(is, afilters, 0)) < 0)
                goto fail;
            sink = is->out_audio_filter;
            sample_rate    = av_buffersink_get_sample_rate(sink);
            ret = av_buffersink_get_ch_layout(sink, &ch_layout);
            if (ret < 0)
                goto fail;
        }

        /* prepare audio output */
        if ((ret = audio_open(is, &ch_layout, sample_rate, &is->audio_tgt)) < 0)
            goto fail;
        is->audio_hw_buf_size = ret;
        is->audio_src = is->audio_tgt;
        is->audio_buf_size  = 0;
        is->audio_buf_index = 0;

        /* init averaging filter */
        is->audio_diff_avg_coef  = exp(log(0.01) / AUDIO_DIFF_AVG_NB);
        is->audio_diff_avg_count = 0;
        /* since we do not have a precise anough audio FIFO fullness,
           we correct audio sync only if larger than this threshold */
        is->audio_diff_threshold = (double)(is->audio_hw_buf_size) / is->audio_tgt.bytes_per_sec;

        is->audio_stream = stream_index;
        is->audio_st = ic->streams[stream_index];

        if ((ret = decoder_init(&is->auddec, avctx, &is->audioq, is->continue_read_thread)) < 0)
            goto fail;
        if (is->ic->iformat->flags & AVFMT_NOTIMESTAMPS) {
            is->auddec.start_pts = is->audio_st->start_time;
            is->auddec.start_pts_tb = is->audio_st->time_base;
        }
        if ((ret = decoder_start(&is->auddec, audio_thread, "audio_decoder", is)) < 0)
            goto out;
        /* Leave the device paused for now: the read thread starts it once the
         * first samples are decoded (audio_prebuffer_check). */
        audio_dev_started  = 0;
        audio_dev_deadline = av_gettime_relative() + 300000;
        {
            char aname[16], chans[8];
            int ch = avctx->ch_layout.nb_channels;

            switch (avctx->codec_id) {
            case AV_CODEC_ID_EAC3:   snprintf(aname, sizeof(aname), "DD+");    break;
            case AV_CODEC_ID_AC3:    snprintf(aname, sizeof(aname), "DD");     break;
            case AV_CODEC_ID_TRUEHD: snprintf(aname, sizeof(aname), "TRUEHD"); break;
            default:
                snprintf(aname, sizeof(aname), "%s", avcodec_get_name(avctx->codec_id));
                for (char *p = aname; *p; p++)
                    *p = av_toupper(*p);
            }
            snprintf(chans, sizeof(chans), "%d.%d",
                     ch > 2 ? ch - 1 : ch, ch > 2 ? 1 : 0);
            ui_set_badges(NULL, NULL, NULL, aname, chans);
        }
        break;
    case AVMEDIA_TYPE_VIDEO:
        is->video_stream = stream_index;
        is->video_st = ic->streams[stream_index];

        if ((ret = decoder_init(&is->viddec, avctx, &is->videoq, is->continue_read_thread)) < 0)
            goto fail;
        if ((ret = decoder_start(&is->viddec, video_thread, "video_decoder", is)) < 0)
            goto out;
        is->queue_attachments_req = 1;
        {
            char vname[16];
            const char *hdr;
            AVRational fr = av_guess_frame_rate(ic, is->video_st, NULL);

            snprintf(vname, sizeof(vname), "%s", avcodec_get_name(avctx->codec_id));
            for (char *p = vname; *p; p++)
                *p = av_toupper(*p);
            /* Dolby Vision brings its own transfer function, so the
             * configuration record has to be checked before the color_trc
             * tags: a profile 5 stream leaves color_trc unset and would
             * otherwise be reported as SDR. */
            if (av_packet_side_data_get(is->video_st->codecpar->coded_side_data,
                                        is->video_st->codecpar->nb_coded_side_data,
                                        AV_PKT_DATA_DOVI_CONF))
                hdr = "DV";
            else if (avctx->color_trc == AVCOL_TRC_SMPTE2084)
                hdr = "HDR10";
            else if (avctx->color_trc == AVCOL_TRC_ARIB_STD_B67)
                hdr = "HLG";
            else
                hdr = "SDR";
            ui_set_badges(avctx->hw_device_ctx ? "H/W" : "S/W", vname, hdr,
                          NULL, NULL);
            {   /* a file that states its own layout overrules the setting */
                int p = vr_proj_from_metadata(is->video_st);

                if (p >= 0 && p != vr360_proj) {
                    vr360_proj = p;
                    av_log(NULL, AV_LOG_INFO, "360: file declares %s\n",
                           fsr_sphere_proj_name(p));
                }
            }
            fsr_sphere_set_proj(vr360_proj);
            /* Only for a frame that can actually hold a sphere; asking for it
             * on anything else would map garbage. */
            fsr_sphere_set(vr360 && fsr_sphere_fits(avctx->width, avctx->height));
            hud_src_w   = avctx->width;
            hud_src_h   = avctx->height;
            /* picks the restoration head start - see LADA_LEAD_SEC */
            lada_set_source_size(avctx->width, avctx->height);
            hud_src_fps = fr.num && fr.den ? av_q2d(fr) : 0.0;
            hud_hw      = !!avctx->hw_device_ctx;
        }
        break;
    case AVMEDIA_TYPE_SUBTITLE:
        is->subtitle_stream = stream_index;
        is->subtitle_st = ic->streams[stream_index];

        if ((ret = decoder_init(&is->subdec, avctx, &is->subtitleq, is->continue_read_thread)) < 0)
            goto fail;
        if ((ret = decoder_start(&is->subdec, subtitle_thread, "subtitle_decoder", is)) < 0)
            goto out;
        break;
    default:
        break;
    }
    goto out;

fail:
    avcodec_free_context(&avctx);
out:
    av_channel_layout_uninit(&ch_layout);
    av_dict_free(&opts);

    return ret;
}

static int decode_interrupt_cb(void *ctx)
{
    VideoState *is = ctx;
    return is->abort_request;
}

static int stream_has_enough_packets(AVStream *st, int stream_id, PacketQueue *queue) {
    return stream_id < 0 ||
           queue->abort_request ||
           (st->disposition & AV_DISPOSITION_ATTACHED_PIC) ||
           queue->nb_packets > MIN_FRAMES && (!queue->duration || av_q2d(st->time_base) * queue->duration > 1.0);
}

static int is_realtime(AVFormatContext *s)
{
    if(   !strcmp(s->iformat->name, "rtp")
       || !strcmp(s->iformat->name, "rtsp")
       || !strcmp(s->iformat->name, "sdp")
    )
        return 1;

    if(s->pb && (   !strncmp(s->url, "rtp:", 4)
                 || !strncmp(s->url, "udp:", 4)
                )
    )
        return 1;
    return 0;
}

/* Does a stream's "language" tag name this language? Accepts the ISO 639-2/T,
 * 639-2/B and 639-1 spellings so e.g. "kor"/"ko"/"korean" all match "kor". */
static int stream_lang_matches(AVStream *st, const char *want)
{
    const AVDictionaryEntry *e = av_dict_get(st->metadata, "language", NULL, 0);
    const char *tag = e ? e->value : NULL;

    if (!tag || !want || !*want)
        return 0;
    if (!av_strcasecmp(tag, want))
        return 1;
    if ((!av_strcasecmp(want, "kor") || !av_strcasecmp(want, "ko")) &&
        (!av_strcasecmp(tag, "kor") || !av_strcasecmp(tag, "ko") ||
         !av_strcasecmp(tag, "korean")))
        return 1;
    return 0;
}

/* Pick the best stream of a type in the wanted language, or -1 if none. Among
 * matches, prefer a full track over a FORCED (foreign-parts-only) one, then a
 * DEFAULT-flagged one, then the lowest index. */
static int find_stream_by_language(AVFormatContext *ic, enum AVMediaType type,
                                   const char *want)
{
    int best = -1, best_score = -1;
    unsigned i;

    for (i = 0; i < ic->nb_streams; i++) {
        AVStream *st = ic->streams[i];
        int score;

        if (st->codecpar->codec_type != type || !stream_lang_matches(st, want))
            continue;
        score = 0;
        if (!(st->disposition & AV_DISPOSITION_FORCED))  score += 2;
        if (st->disposition & AV_DISPOSITION_DEFAULT)    score += 1;
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    return best;
}

/* Start the SDL audio device once a few decoded frames are waiting, instead of
 * the moment the audio stream is opened (what stock ffplay does).
 *
 * The device runs on a ~43ms buffer and, on Windows, audio_decode_frame()
 * busy-waits half a buffer for samples before giving up and emitting silence.
 * Starting it at stream-open time means it asks for samples while the rest of
 * the open is still running - the attached cover picture is decoded, lyrics and
 * subtitles are set up, the first packets have not even been read - so the
 * opening of the file comes out chopped: fragments of real audio interleaved
 * with silence. Most audible on a PgDn track switch, where that whole sequence
 * runs again with the device already live.
 *
 * Four frames cover about two hardware buffers at the usual frame sizes (1152
 * samples for MP3, 1024 for AAC). The EOF test and the deadline make sure a
 * file that decodes little or no audio still gets its device running. */
static void audio_prebuffer_check(VideoState *is)
{
    if (audio_dev_started || is->audio_stream < 0)
        return;
    if (frame_queue_nb_remaining(&is->sampq) < 4 && !is->eof &&
        av_gettime_relative() < audio_dev_deadline)
        return;
    SDL_LockAudioDevice(audio_dev);
    audio_owner = is;
    SDL_UnlockAudioDevice(audio_dev);
    SDL_PauseAudioDevice(audio_dev, 0);   /* only does anything the first time */
    audio_dev_started = 1;
}

/* this thread gets the stream from the disk or the network */
static int read_thread(void *arg)
{
    VideoState *is = arg;
    AVFormatContext *ic = NULL;
    int err, i, ret;
    int st_index[AVMEDIA_TYPE_NB];
    AVPacket *pkt = NULL;
    int64_t stream_start_time;
    char metadata_description[96];
    int pkt_in_play_range = 0;
    const AVDictionaryEntry *t;
    SDL_mutex *wait_mutex = SDL_CreateMutex();
    int scan_all_pmts_set = 0;
    int64_t pkt_ts;
    int have_external_subs = 0;

    if (!wait_mutex) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateMutex(): %s\n", SDL_GetError());
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    memset(st_index, -1, sizeof(st_index));
    is->eof = 0;

    pkt = av_packet_alloc();
    if (!pkt) {
        av_log(NULL, AV_LOG_FATAL, "Could not allocate packet.\n");
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    ic = avformat_alloc_context();
    if (!ic) {
        av_log(NULL, AV_LOG_FATAL, "Could not allocate context.\n");
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    ic->interrupt_callback.callback = decode_interrupt_cb;
    ic->interrupt_callback.opaque = is;
    if (!av_dict_get(format_opts, "scan_all_pmts", NULL, AV_DICT_MATCH_CASE)) {
        av_dict_set(&format_opts, "scan_all_pmts", "1", AV_DICT_DONT_OVERWRITE);
        scan_all_pmts_set = 1;
    }
    err = avformat_open_input(&ic, is->filename, is->iformat, &format_opts);
    if (err < 0) {
        print_error(is->filename, err);
        ret = -1;
        goto fail;
    }
    if (scan_all_pmts_set)
        av_dict_set(&format_opts, "scan_all_pmts", NULL, AV_DICT_MATCH_CASE);
    remove_avoptions(&format_opts, codec_opts);

    ret = check_avoptions(format_opts);
    if (ret < 0)
        goto fail;
    is->ic = ic;

    if (genpts)
        ic->flags |= AVFMT_FLAG_GENPTS;

    if (find_stream_info) {
        AVDictionary **opts;
        int orig_nb_streams = ic->nb_streams;

        err = setup_find_stream_info_opts(ic, codec_opts, &opts);
        if (err < 0) {
            av_log(NULL, AV_LOG_ERROR,
                   "Error setting up avformat_find_stream_info() options\n");
            ret = err;
            goto fail;
        }

        err = avformat_find_stream_info(ic, opts);

        for (i = 0; i < orig_nb_streams; i++)
            av_dict_free(&opts[i]);
        av_freep(&opts);

        if (err < 0) {
            av_log(NULL, AV_LOG_WARNING,
                   "%s: could not find codec parameters\n", is->filename);
            ret = -1;
            goto fail;
        }
    }

    if (ic->pb)
        ic->pb->eof_reached = 0; // FIXME hack, ffplay maybe should not use avio_feof() to test for the end

    if (seek_by_bytes < 0)
        seek_by_bytes = !(ic->iformat->flags & AVFMT_NO_BYTE_SEEK) &&
                        !!(ic->iformat->flags & AVFMT_TS_DISCONT) &&
                        strcmp("ogg", ic->iformat->name);

    is->max_frame_duration = (ic->iformat->flags & AVFMT_TS_DISCONT) ? 10.0 : 3600.0;

    /* feed chapter positions to the seek bar */
    if (ic->nb_chapters > 0 && ic->duration > 0) {
        double fracs[128];
        double dur   = ic->duration / (double)AV_TIME_BASE;
        double start = ic->start_time != AV_NOPTS_VALUE ?
                       ic->start_time / (double)AV_TIME_BASE : 0.0;
        int n = 0;

        for (unsigned i = 0; i < ic->nb_chapters && n < 128; i++) {
            double sec = ic->chapters[i]->start * av_q2d(ic->chapters[i]->time_base);
            double f   = (sec - start) / dur;

            if (f > 0.002 && f < 0.998)
                fracs[n++] = f;
        }
        ui_set_chapters(fracs, n);
    }

    have_external_subs = load_external_subs(is->filename);

    if (!window_title && (t = av_dict_get(ic->metadata, "title", NULL, 0)))
        window_title = av_asprintf("%s - %s", t->value, input_filename);

    /* if seeking requested, we execute it */
    if (start_time != AV_NOPTS_VALUE) {
        int64_t timestamp;

        timestamp = start_time;
        /* add the stream start time */
        if (ic->start_time != AV_NOPTS_VALUE)
            timestamp += ic->start_time;
        ret = avformat_seek_file(ic, -1, INT64_MIN, timestamp, INT64_MAX, 0);
        if (ret < 0) {
            av_log(NULL, AV_LOG_WARNING, "%s: could not seek to position %0.3f\n",
                    is->filename, (double)timestamp / AV_TIME_BASE);
        }
    }

    is->realtime = is_realtime(ic);

    if (show_status) {
        fprintf(stderr, "\x1b[2K\r");
        av_dump_format(ic, 0, is->filename, 0);
    }

    for (i = 0; i < ic->nb_streams; i++) {
        AVStream *st = ic->streams[i];
        enum AVMediaType type = st->codecpar->codec_type;
        st->discard = AVDISCARD_ALL;
        if (type >= 0 && wanted_stream_spec[type] && st_index[type] == -1)
            if (avformat_match_stream_specifier(ic, st, wanted_stream_spec[type]) > 0)
                st_index[type] = i;
        // Clear all pre-existing metadata update flags to avoid printing
        // initial metadata as update.
        st->event_flags &= ~AVSTREAM_EVENT_FLAG_METADATA_UPDATED;
    }
    ic->event_flags &= ~AVFMT_EVENT_FLAG_METADATA_UPDATED;
    for (i = 0; i < AVMEDIA_TYPE_NB; i++) {
        if (wanted_stream_spec[i] && st_index[i] == -1) {
            av_log(NULL, AV_LOG_ERROR, "Stream specifier %s does not match any %s stream\n", wanted_stream_spec[i], av_get_media_type_string(i));
            st_index[i] = INT_MAX;
        }
    }

    if (!video_disable)
        st_index[AVMEDIA_TYPE_VIDEO] =
            av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO,
                                st_index[AVMEDIA_TYPE_VIDEO], -1, NULL, 0);
    if (!audio_disable)
        st_index[AVMEDIA_TYPE_AUDIO] =
            av_find_best_stream(ic, AVMEDIA_TYPE_AUDIO,
                                st_index[AVMEDIA_TYPE_AUDIO],
                                st_index[AVMEDIA_TYPE_VIDEO],
                                NULL, 0);
    /* An external .srt/.smi/.ass/.ssa sidecar takes priority: when one was
     * loaded, don't auto-select an embedded subtitle track so the embedded
     * subtitles stay hidden (a track explicitly pinned with -sst still opens). */
    if (have_external_subs && st_index[AVMEDIA_TYPE_SUBTITLE] < 0)
        av_log(NULL, AV_LOG_INFO,
               "External subtitles present; embedded subtitle track disabled\n");
    if (!video_disable && !subtitle_disable && !have_external_subs) {
        /* When the user didn't pin a subtitle with -sst, prefer the wanted
         * language (default Korean) among several tracks; av_find_best_stream
         * would otherwise ignore language and pick by disposition/order. */
        if (st_index[AVMEDIA_TYPE_SUBTITLE] < 0 && subtitle_lang && *subtitle_lang) {
            int k = find_stream_by_language(ic, AVMEDIA_TYPE_SUBTITLE, subtitle_lang);
            if (k >= 0) {
                st_index[AVMEDIA_TYPE_SUBTITLE] = k;
                av_log(NULL, AV_LOG_INFO,
                       "Selecting '%s' subtitle stream #%d\n", subtitle_lang, k);
            }
        }
        st_index[AVMEDIA_TYPE_SUBTITLE] =
            av_find_best_stream(ic, AVMEDIA_TYPE_SUBTITLE,
                                st_index[AVMEDIA_TYPE_SUBTITLE],
                                (st_index[AVMEDIA_TYPE_AUDIO] >= 0 ?
                                 st_index[AVMEDIA_TYPE_AUDIO] :
                                 st_index[AVMEDIA_TYPE_VIDEO]),
                                NULL, 0);
    }

    is->show_mode = show_mode;
    if (st_index[AVMEDIA_TYPE_VIDEO] >= 0) {
        AVStream *st = ic->streams[st_index[AVMEDIA_TYPE_VIDEO]];
        AVCodecParameters *codecpar = st->codecpar;
        AVRational sar = av_guess_sample_aspect_ratio(ic, st, NULL);
        if (codecpar->width)
            set_default_window_size(codecpar->width, codecpar->height, sar);
    }

    /* open the streams */
    if (st_index[AVMEDIA_TYPE_AUDIO] >= 0) {
        stream_component_open(is, st_index[AVMEDIA_TYPE_AUDIO]);
    }

    ret = -1;
    if (st_index[AVMEDIA_TYPE_VIDEO] >= 0) {
        ret = stream_component_open(is, st_index[AVMEDIA_TYPE_VIDEO]);
    }
    if (is->show_mode == SHOW_MODE_NONE)
        is->show_mode = ret >= 0 ? SHOW_MODE_VIDEO : SHOW_MODE_RDFT;

    if (st_index[AVMEDIA_TYPE_SUBTITLE] >= 0) {
        stream_component_open(is, st_index[AVMEDIA_TYPE_SUBTITLE]);
    }

    /* No subtitle stream? Fall back to embedded LRC lyrics (common in music
     * files), so audio-only playback still shows synced words. */
    if (is->subtitle_stream < 0) {
        load_embedded_lyrics(is);

        /* For album (audio-only) playback, show "Title / Artist" in the caption
         * area whenever no lyric line is active: a persistent full-duration cue
         * at t=0 that any timed lyric line (later start) supersedes. */
        if (is->audio_st &&
            (!is->video_st ||
             (is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC))) {
            AVDictionaryEntry *t = av_dict_get(is->ic->metadata, "title", NULL, 0);
            AVDictionaryEntry *a = av_dict_get(is->ic->metadata, "artist", NULL, 0);
            char cap[512];

            if (!a) a = av_dict_get(is->ic->metadata, "album_artist", NULL, 0);
            cap[0] = '\0';
            if (t && a && t->value[0] && a->value[0])
                snprintf(cap, sizeof(cap), "%s / %s", t->value, a->value);
            else if (t && t->value[0])
                snprintf(cap, sizeof(cap), "%s", t->value);
            else if (a && a->value[0])
                snprintf(cap, sizeof(cap), "%s", a->value);
            if (cap[0]) {
                double dur = is->ic->duration != AV_NOPTS_VALUE ?
                             is->ic->duration / (double)AV_TIME_BASE : 0.0;
                subtitle_shown = 1;
                ui_sub_add(0.0, dur > 1.0 ? dur : 1e9, cap);
            }
        }
    }

    if (is->video_stream < 0 && is->audio_stream < 0) {
        av_log(NULL, AV_LOG_FATAL, "Failed to open file '%s' or configure filtergraph\n",
               is->filename);
        ret = -1;
        goto fail;
    }

    if (infinite_buffer < 0 && is->realtime)
        infinite_buffer = 1;

    /* Seek-bar hover previews: a private software decoder on the same file.
     * Only worthwhile with a real, seekable, non-realtime video stream. A
     * music file's cover art is a video stream too, and thumb_open() would
     * reject it - but only after a second avformat_open_input() plus
     * avformat_find_stream_info() on the same file. That is dead weight on
     * every track switch, right where the audio is trying to start, so skip
     * it here instead. */
    if (is->video_stream >= 0 && !display_disable && !is->realtime &&
        !(is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC))
        thumb_open(is->filename,
                   ic->duration != AV_NOPTS_VALUE ?
                   ic->duration / (double)AV_TIME_BASE : 0.0);

    for (;;) {
        if (is->abort_request)
            break;
        audio_prebuffer_check(is);
        if (is->paused != is->last_paused) {
            is->last_paused = is->paused;
            if (is->paused)
                is->read_pause_return = av_read_pause(ic);
            else
                av_read_play(ic);
        }
#if CONFIG_RTSP_DEMUXER || CONFIG_MMSH_PROTOCOL
        if (is->paused &&
                (!strcmp(ic->iformat->name, "rtsp") ||
                 (ic->pb && !strncmp(input_filename, "mmsh:", 5)))) {
            /* wait 10 ms to avoid trying to get another packet */
            /* XXX: horrible */
            SDL_Delay(10);
            continue;
        }
#endif
        if (is->seek_req) {
            int64_t seek_target = is->seek_pos;
            int64_t seek_min    = is->seek_rel > 0 ? seek_target - is->seek_rel + 2: INT64_MIN;
            int64_t seek_max    = is->seek_rel < 0 ? seek_target - is->seek_rel - 2: INT64_MAX;
// FIXME the +-2 is due to rounding being not done in the correct direction in generation
//      of the seek_pos/seek_rel variables

            ret = avformat_seek_file(is->ic, -1, seek_min, seek_target, seek_max, is->seek_flags);
            if (ret < 0) {
                av_log(NULL, AV_LOG_ERROR,
                       "%s: error while seeking\n", is->ic->url);
            } else {
                if (is->audio_stream >= 0)
                    packet_queue_flush(&is->audioq);
                if (is->subtitle_stream >= 0)
                    packet_queue_flush(&is->subtitleq);
                if (is->video_stream >= 0)
                    packet_queue_flush(&is->videoq);
                if (is->seek_flags & AVSEEK_FLAG_BYTE) {
                   set_clock(&is->extclk, NAN, 0);
                   is->accurate_seek_target = AV_NOPTS_VALUE;
                } else {
                   set_clock(&is->extclk, seek_target / (double)AV_TIME_BASE, 0);
                   /* land at the requested time, not the keyframe before it */
                   is->accurate_seek_target = seek_target;
                }
            }
            is->seek_req = 0;
            is->queue_attachments_req = 1;
            is->eof = 0;
            if (is->paused)
                step_to_next_frame(is);
        }
        if (is->queue_attachments_req) {
            if (is->video_st && is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC) {
                if ((ret = av_packet_ref(pkt, &is->video_st->attached_pic)) < 0)
                    goto fail;
                packet_queue_put(&is->videoq, pkt);
                packet_queue_put_nullpacket(&is->videoq, pkt, is->video_stream);
            }
            is->queue_attachments_req = 0;
        }

        /* if the queue are full, no need to read more */
        if (infinite_buffer<1 &&
              (is->audioq.size + is->videoq.size + is->subtitleq.size > MAX_QUEUE_SIZE
            || (stream_has_enough_packets(is->audio_st, is->audio_stream, &is->audioq) &&
                stream_has_enough_packets(is->video_st, is->video_stream, &is->videoq) &&
                stream_has_enough_packets(is->subtitle_st, is->subtitle_stream, &is->subtitleq)))) {
            /* wait 10 ms */
            SDL_LockMutex(wait_mutex);
            SDL_CondWaitTimeout(is->continue_read_thread, wait_mutex, 10);
            SDL_UnlockMutex(wait_mutex);
            continue;
        }
        if (!is->paused &&
            (!is->audio_st || (is->auddec.finished == is->audioq.serial && frame_queue_nb_remaining(&is->sampq) == 0)) &&
            /* A cover-art "video" is a single still that the album view peeks
             * but never advances out of pictq, so its queue never drains to 0.
             * Treat it like no video for end-of-file detection, or attached-
             * picture music would never reach the loop/autoexit branch below. */
            (!is->video_st || (is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC) ||
             (is->viddec.finished == is->videoq.serial && frame_queue_nb_remaining(&is->pictq) == 0))) {
            if (autoexit) {
                /* -autoexit wins over the default repeat, so scripts and
                 * -t/-autoexit runs still terminate at EOF. */
                ret = AVERROR_EOF;
                goto fail;
            } else if (loop != 1 && (!loop || --loop)) {
                stream_seek(is, start_time != AV_NOPTS_VALUE ? start_time : 0, 0, 0);
            }
        }
        ret = av_read_frame(ic, pkt);
        if (ret < 0) {
            if ((ret == AVERROR_EOF || avio_feof(ic->pb)) && !is->eof) {
                if (is->video_stream >= 0)
                    packet_queue_put_nullpacket(&is->videoq, pkt, is->video_stream);
                if (is->audio_stream >= 0)
                    packet_queue_put_nullpacket(&is->audioq, pkt, is->audio_stream);
                if (is->subtitle_stream >= 0)
                    packet_queue_put_nullpacket(&is->subtitleq, pkt, is->subtitle_stream);
                is->eof = 1;
            }
            if (ic->pb && ic->pb->error) {
                if (autoexit)
                    goto fail;
                else
                    break;
            }
            SDL_LockMutex(wait_mutex);
            SDL_CondWaitTimeout(is->continue_read_thread, wait_mutex, 10);
            SDL_UnlockMutex(wait_mutex);
            continue;
        } else {
            is->eof = 0;
        }

        if (show_status) {
            if (ic->event_flags & AVFMT_EVENT_FLAG_METADATA_UPDATED) {
                fprintf(stderr, "\x1b[2K\r");
                dump_dictionary(NULL, ic->metadata,
                                "\r  New metadata", "    ", AV_LOG_INFO);
            }
            if (ic->streams[pkt->stream_index]->event_flags &
                AVSTREAM_EVENT_FLAG_METADATA_UPDATED) {
                fprintf(stderr, "\x1b[2K\r");
                snprintf(metadata_description,
                         sizeof(metadata_description),
                         "\r  New metadata for stream %d",
                         pkt->stream_index);
                dump_dictionary(NULL, ic->streams[pkt->stream_index]->metadata,
                                   metadata_description, "    ", AV_LOG_INFO);
            }
        }
        ic->event_flags &= ~AVFMT_EVENT_FLAG_METADATA_UPDATED;
        ic->streams[pkt->stream_index]->event_flags &= ~AVSTREAM_EVENT_FLAG_METADATA_UPDATED;

        /* check if packet is in play range specified by user, then queue, otherwise discard */
        stream_start_time = ic->streams[pkt->stream_index]->start_time;
        pkt_ts = pkt->pts == AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
        pkt_in_play_range = duration == AV_NOPTS_VALUE ||
                (pkt_ts - (stream_start_time != AV_NOPTS_VALUE ? stream_start_time : 0)) *
                av_q2d(ic->streams[pkt->stream_index]->time_base) -
                (double)(start_time != AV_NOPTS_VALUE ? start_time : 0) / 1000000
                <= ((double)duration / 1000000);
        if (pkt->stream_index == is->audio_stream && pkt_in_play_range) {
            packet_queue_put(&is->audioq, pkt);
        } else if (pkt->stream_index == is->video_stream && pkt_in_play_range
                   && !(is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            packet_queue_put(&is->videoq, pkt);
        } else if (pkt->stream_index == is->subtitle_stream && pkt_in_play_range) {
            packet_queue_put(&is->subtitleq, pkt);
        } else {
            av_packet_unref(pkt);
        }
    }

    ret = 0;
 fail:
    if (ic && !is->ic)
        avformat_close_input(&ic);

    av_packet_free(&pkt);
    if (ret != 0) {
        SDL_Event event;

        event.type = FF_QUIT_EVENT;
        event.user.data1 = is;
        SDL_PushEvent(&event);
    }
    SDL_DestroyMutex(wait_mutex);
    return 0;
}

static VideoState *stream_open(const char *filename,
                               const AVInputFormat *iformat)
{
    VideoState *is;

    is = av_mallocz(sizeof(VideoState));
    if (!is)
        return NULL;
    is->last_video_stream = is->video_stream = -1;
    is->last_audio_stream = is->audio_stream = -1;
    is->accurate_seek_target = AV_NOPTS_VALUE;
    is->seek_disp_ts = NAN;
    is->last_subtitle_stream = is->subtitle_stream = -1;
    is->filename = av_strdup(filename);
    hud_is = is;                /* what the TAB media info block reports on */
    if (!is->filename)
        goto fail;
    is->iformat = iformat;
    is->ytop    = 0;
    is->xleft   = 0;

    /* start video display */
    if (frame_queue_init(&is->pictq, &is->videoq, VIDEO_PICTURE_QUEUE_SIZE, 1) < 0)
        goto fail;
    if (frame_queue_init(&is->subpq, &is->subtitleq, SUBPICTURE_QUEUE_SIZE, 0) < 0)
        goto fail;
    if (frame_queue_init(&is->sampq, &is->audioq, SAMPLE_QUEUE_SIZE, 1) < 0)
        goto fail;

    if (packet_queue_init(&is->videoq) < 0 ||
        packet_queue_init(&is->audioq) < 0 ||
        packet_queue_init(&is->subtitleq) < 0)
        goto fail;

    if (!(is->continue_read_thread = SDL_CreateCond())) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateCond(): %s\n", SDL_GetError());
        goto fail;
    }

    init_clock(&is->vidclk, &is->videoq.serial);
    init_clock(&is->audclk, &is->audioq.serial);
    init_clock(&is->extclk, &is->extclk.serial);
    is->audio_clock_serial = -1;
    if (startup_volume < 0)
        av_log(NULL, AV_LOG_WARNING, "-volume=%d < 0, setting to 0\n", startup_volume);
    if (startup_volume > 100)
        av_log(NULL, AV_LOG_WARNING, "-volume=%d > 100, setting to 100\n", startup_volume);
    if (video_background) {
        if (!strcmp(video_background, "none")) {
            is->render_params.video_background_type = VIDEO_BACKGROUND_NONE;
        } else if (strcmp(video_background, "tiles")) {
            if (av_parse_color(is->render_params.video_background_color, video_background, -1, NULL) >= 0)
                is->render_params.video_background_type = VIDEO_BACKGROUND_COLOR;
            else
                goto fail;
        }
    }
    startup_volume = av_clip(startup_volume, 0, 100);
    startup_volume = av_clip(SDL_MIX_MAXVOLUME * startup_volume / 100, 0, SDL_MIX_MAXVOLUME);
    is->audio_volume = startup_volume;
    is->muted = 0;
    is->av_sync_type = av_sync_type;
    is->read_tid     = SDL_CreateThread(read_thread, "read_thread", is);
    if (!is->read_tid) {
        av_log(NULL, AV_LOG_FATAL, "SDL_CreateThread(): %s\n", SDL_GetError());
fail:
        stream_close(is);
        return NULL;
    }
    return is;
}

static void stream_cycle_channel(VideoState *is, int codec_type)
{
    AVFormatContext *ic = is->ic;
    int start_index, stream_index;
    int old_index;
    AVStream *st;
    AVProgram *p = NULL;
    int nb_streams = is->ic->nb_streams;

    if (codec_type == AVMEDIA_TYPE_VIDEO) {
        start_index = is->last_video_stream;
        old_index = is->video_stream;
    } else if (codec_type == AVMEDIA_TYPE_AUDIO) {
        start_index = is->last_audio_stream;
        old_index = is->audio_stream;
    } else {
        start_index = is->last_subtitle_stream;
        old_index = is->subtitle_stream;
    }
    stream_index = start_index;

    if (codec_type != AVMEDIA_TYPE_VIDEO && is->video_stream != -1) {
        p = av_find_program_from_stream(ic, NULL, is->video_stream);
        if (p) {
            nb_streams = p->nb_stream_indexes;
            for (start_index = 0; start_index < nb_streams; start_index++)
                if (p->stream_index[start_index] == stream_index)
                    break;
            if (start_index == nb_streams)
                start_index = -1;
            stream_index = start_index;
        }
    }

    for (;;) {
        if (++stream_index >= nb_streams)
        {
            if (codec_type == AVMEDIA_TYPE_SUBTITLE)
            {
                stream_index = -1;
                is->last_subtitle_stream = -1;
                goto the_end;
            }
            if (start_index == -1)
                return;
            stream_index = 0;
        }
        if (stream_index == start_index)
            return;
        st = is->ic->streams[p ? p->stream_index[stream_index] : stream_index];
        if (st->codecpar->codec_type == codec_type) {
            /* check that parameters are OK */
            switch (codec_type) {
            case AVMEDIA_TYPE_AUDIO:
                if (st->codecpar->sample_rate != 0 &&
                    st->codecpar->ch_layout.nb_channels != 0)
                    goto the_end;
                break;
            case AVMEDIA_TYPE_VIDEO:
            case AVMEDIA_TYPE_SUBTITLE:
                goto the_end;
            default:
                break;
            }
        }
    }
 the_end:
    if (p && stream_index != -1)
        stream_index = p->stream_index[stream_index];
    av_log(NULL, AV_LOG_INFO, "Switch %s stream from #%d to #%d\n",
           av_get_media_type_string(codec_type),
           old_index,
           stream_index);

    stream_component_close(is, old_index);
    stream_component_open(is, stream_index);
}

/* Re-open the current audio stream so a changed output layout (original vs
 * 2.0 stereo downmix) takes effect immediately; video keeps playing. */
static void reopen_audio(VideoState *is)
{
    int idx = is->audio_stream;

    if (idx < 0)
        return;
    stream_component_close(is, idx);
    stream_component_open(is, idx);
}

/* Describe every audio stream of the current file for the "소리 선택"
 * submenu, marking the one being played. map[i] receives the AVFormatContext
 * stream index of entry i, so a UI_MENU_ATRACK_BASE + i command can be
 * turned back into a stream to open. */
static void build_audio_tracks(VideoState *is, UIAudioTracks *t, int *map)
{
    t->nb  = 0;
    t->cur = -1;
    if (!is || !is->ic)
        return;
    for (unsigned i = 0; i < is->ic->nb_streams && t->nb < UI_MAX_ATRACKS; i++) {
        AVStream *st = is->ic->streams[i];
        const AVDictionaryEntry *lang, *title;
        char chans[64] = "";
        int n = t->nb;

        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        lang  = av_dict_get(st->metadata, "language", NULL, 0);
        /* Matroska stores the track name under "title"; MP4 maps it to the
         * track header's "name" instead. */
        title = av_dict_get(st->metadata, "title", NULL, 0);
        if (!title)
            title = av_dict_get(st->metadata, "name", NULL, 0);
        av_channel_layout_describe(&st->codecpar->ch_layout, chans, sizeof(chans));
        snprintf(t->name[n], sizeof(t->name[n]), "%d. %s%s%s [%s %s]", n + 1,
                 lang  ? lang->value  : "und",
                 title ? " - " : "",
                 title ? title->value : "",
                 avcodec_get_name(st->codecpar->codec_id), chans);
        if ((int)i == is->audio_stream)
            t->cur = n;
        map[n] = i;
        t->nb++;
    }
}

/* Switch playback to audio stream `idx` (an AVFormatContext stream index).
 * Video keeps playing; the clock re-syncs from the new stream. */
static void select_audio_track(VideoState *is, int idx)
{
    if (!is || idx < 0 || idx == is->audio_stream)
        return;
    if (is->audio_stream >= 0)
        stream_component_close(is, is->audio_stream);
    stream_component_open(is, idx);
}


/* Set the video scaling mode (0 keep-aspect / 1 fill+crop / 2 stretch),
 * show a toast and force a redraw so the new display rect takes effect. */
static void set_video_scaling(VideoState *is, int mode)
{
    video_scaling = mode;
    if (renderer)
        fsr_toast_show(renderer, mode == 0 ? "ASPECT" :
                                 mode == 1 ? "FULL"   : "STRETCH");
    av_log(NULL, AV_LOG_INFO, "Video scaling: %s\n",
           mode == 0 ? "keep aspect" : mode == 1 ? "fill" : "stretch");
    if (is)
        is->force_refresh = 1;
}

static void toggle_full_screen(VideoState *is)
{
    static int saved_x, saved_y, saved_w, saved_h, have_saved, was_maximized;

    if (!is_full_screen) {
        /* Entering fullscreen: remember the windowed geometry. SDL drops it
         * for borderless windows and restores at the monitor's top-left. */
        was_maximized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
        if (was_maximized)
            SDL_RestoreWindow(window); /* capture the pre-maximize rect */
        SDL_GetWindowPosition(window, &saved_x, &saved_y);
        SDL_GetWindowSize(window, &saved_w, &saved_h);
        have_saved = 1;
    }
    is_full_screen = !is_full_screen;
    SDL_SetWindowFullscreen(window, is_full_screen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    if (!is_full_screen && have_saved) {
        /* Returning to windowed: restore the saved geometry explicitly. */
        if (was_maximized) {
            SDL_MaximizeWindow(window);
        } else {
            SDL_SetWindowSize(window, saved_w, saved_h);
            SDL_SetWindowPosition(window, saved_x, saved_y);
        }
    }
}

static void toggle_audio_display(VideoState *is)
{
    int next = is->show_mode;
    do {
        next = (next + 1) % SHOW_MODE_NB;
    } while (next != is->show_mode && (next == SHOW_MODE_VIDEO && !is->video_st || next != SHOW_MODE_VIDEO && !is->audio_st));
    if (is->show_mode != next) {
        is->force_refresh = 1;
        is->show_mode = next;
    }
}

static void refresh_loop_wait_event(VideoState *is, SDL_Event *event) {
    double remaining_time = 0.0;
    SDL_PumpEvents();
    while (!SDL_PeepEvents(event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT)) {
        if (!cursor_hidden && av_gettime_relative() - cursor_last_shown > CURSOR_HIDE_DELAY) {
            SDL_ShowCursor(0);
            cursor_hidden = 1;
        }
        if (remaining_time > 0.0)
            fsr_precise_sleep((int64_t)(remaining_time * 1000000.0));
        remaining_time = REFRESH_RATE;
        {   /* surface lada status changes ("LADA ACTIVE" / "LADA FAILED") as toasts */
            char lt[24];
            if (lada_poll_toast(lt, sizeof(lt))) {
                if (renderer)
                    fsr_toast_show(renderer, lt);
                if (strstr(lt, "FAILED")) {   /* "LADA FAILED" or "JASNA FAILED" */
                    lada_stop();
                    lada = 0;
                }
                is->force_refresh = 1;
            }
        }
        lada_buffer_gate(is);   /* pause/resume playback to keep the restored buffer full */
        if (lada_auto_paused)
            is->force_refresh = 1;   /* keep the frame + status overlay live while buffering */
        if (fsr_toast_active())
            is->force_refresh = 1;
        if (is->show_mode != SHOW_MODE_NONE && (!is->paused || is->force_refresh))
            video_refresh(is, &remaining_time);
        SDL_PumpEvents();
    }
}

static void seek_chapter(VideoState *is, int incr)
{
    int64_t pos = get_master_clock(is) * AV_TIME_BASE;
    int i;

    if (!is->ic->nb_chapters)
        return;

    /* find the current chapter */
    for (i = 0; i < is->ic->nb_chapters; i++) {
        AVChapter *ch = is->ic->chapters[i];
        if (av_compare_ts(pos, AV_TIME_BASE_Q, ch->start, ch->time_base) < 0) {
            i--;
            break;
        }
    }

    i += incr;
    i = FFMAX(i, 0);
    if (i >= is->ic->nb_chapters)
        return;

    av_log(NULL, AV_LOG_VERBOSE, "Seeking to chapter %d.\n", i);
    stream_seek(is, av_rescale_q(is->ic->chapters[i]->start, is->ic->chapters[i]->time_base,
                                 AV_TIME_BASE_Q), 0, 0);
}

/* handle an event sent by the GUI */
/* Seek to a 0..1 fraction of the input (same math as right-click seek). */
static void stream_seek_frac(VideoState *is, double frac)
{
    if (seek_by_bytes || is->ic->duration <= 0) {
        uint64_t size = avio_size(is->ic->pb);

        stream_seek(is, size * frac, 0, 1);
    } else {
        int64_t ts = frac * is->ic->duration;

        if (is->ic->start_time != AV_NOPTS_VALUE)
            ts += is->ic->start_time;
        stream_seek(is, ts, 0, 0);
    }
}

/* Close the current stream (if any) and start playing filename. */
static VideoState *switch_input(VideoState *old, char *filename)
{
    VideoState *new_is;
    int carry_volume = -1, carry_muted = 0;

    if (old) {
        /* preserve the user's runtime volume/mute across the switch: a fresh
         * VideoState would otherwise reset to startup_volume (stream_open). */
        carry_volume = old->audio_volume;
        carry_muted  = old->muted;
        stream_close(old);
    }
    /* Re-point the restoration sidecar rather than restarting it: its models
     * take seconds to load and are not file-specific, so stepping through a
     * folder should not pay for them again. Only spawn one when there is
     * none to re-point. */
    if (lada && lada_retarget(filename) == 0) {
        input_filename = filename;
        ui_set_window(window, filename);
        new_is = stream_open(filename, NULL);
        lada_set_enabled(1);
    } else {
        lada_stop();
        input_filename = filename;
        ui_set_window(window, filename);
        new_is = stream_open(filename, NULL);
        if (lada && lada_start(filename, lada_home, "cuda") == 0)
            lada_set_enabled(1);
    }
    if (!new_is) {
        av_log(NULL, AV_LOG_FATAL, "Failed to initialize VideoState!\n");
        do_exit(NULL);
    }
    if (carry_volume >= 0) {
        new_is->audio_volume = carry_volume;
        new_is->muted        = carry_muted;
    }
    return new_is;
}

/* Idle screen shown when ffplay starts without a file: an empty window
 * with the controls, waiting for a drop or the open button. Returns the
 * chosen file (av_strdup'ed); exits on quit. */
static char *wait_for_input_file(void)
{
    /* paint both swap-chain buffers before revealing the window, so no
     * unpainted outline flashes */
    for (int i = 0; i < 2; i++) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        SDL_RenderPresent(renderer);
    }
    SDL_ShowWindow(window);
    for (;;) {
        SDL_Event ev;
        int w, h;
        double frac = 0.0;

        SDL_GetWindowSize(window, &w, &h);
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_MOUSEBUTTONDOWN &&
                ev.button.button == SDL_BUTTON_RIGHT) {
                /* No file open yet: no audio tracks to offer. */
                UIMenuState st = { 0 };

                /* No file yet: the toggles still record a choice for when one
                 * opens, so the menu shows them rather than an empty shell. */
                st.fsr        = fsr;
                st.nr         = fsr_denoise;
                st.fg         = fsr_fg;
                st.fg_mult    = fg_mult;
                st.fg_rife    = fsr_rife;
                st.fg_debug   = fg_debug;
                st.lada       = lada && !lada_is_jasna();
                st.jasna      = lada && lada_is_jasna();
                st.dlss       = dlss_nr > 0;
                st.vsr        = vsr > 0;
                st.vsr_scale  = vsr_scale;
                st.vr360      = vr360;
                st.vr_proj    = vr360_proj;
                st.vis        = video_vis;
                st.status     = show_fps;
                st.aout_mode  = audio_stereo ? 1 : audio_upmix ? 2 : 0;
                st.scale_mode = video_scaling;
                st.sub_on     = subtitle_shown;
                st.sharp_pct  = (int)lrintf((2.0f - fsr_sharpness) / 2.0f * 100.0f);
                st.colour_pct = (int)lrintf(saturation * 100.0f);
                st.hdr_pct    = hdr_bright;
                switch (ui_context_menu(&st, NULL, NULL)) {
                case UI_MENU_OPEN: {
                    char *f = ui_open_file_dialog();

                    if (f)
                        return f;
                    break;
                }
                case UI_MENU_CLOSE:
                    do_exit(NULL);
                    break;
                case UI_MENU_FSR: fsr = !fsr; break; /* no video: flip only */
                case UI_MENU_NR:  fsr_denoise = !fsr_denoise; break;
                case UI_MENU_FG:  fsr_fg = !fsr_fg; break;
                case UI_MENU_JASNA: lada = !lada; break; /* no video: flip restoration intent */
                case UI_MENU_DLSSNR:
                    /* No video yet, so just record the choice; it takes
                     * effect when a file opens. */
                    dlss_nr = !dlss_nr;
                    break;
                case UI_MENU_AOUT_ORIG:
                    audio_stereo = audio_upmix = 0;
                    break;
                case UI_MENU_AOUT_STEREO:
                    audio_stereo = 1; audio_upmix = 0;
                    break;
                case UI_MENU_AOUT_SURROUND:
                    audio_stereo = 0; audio_upmix = 1;
                    break;
                case UI_MENU_SCALE_FIT:     video_scaling = 0; break;
                case UI_MENU_SCALE_FILL:    video_scaling = 1; break;
                case UI_MENU_SCALE_STRETCH: video_scaling = 2; break;
                case UI_MENU_SUB_SHOW: subtitle_shown = !subtitle_shown; break;
                case UI_MENU_FGMULT_2X: fg_mult = 2; break;
                case UI_MENU_FGMULT_3X: fg_mult = 3; break;
                case UI_MENU_FGMULT_4X: fg_mult = 4; break;
                }
                continue;
            }
            switch (ui_handle_event(&ev, w, h, &frac)) {
            case UI_ACT_CLOSE:
                do_exit(NULL);
                break;
            case UI_ACT_MINIMIZE:
                SDL_MinimizeWindow(window);
                break;
            case UI_ACT_MAXIMIZE:
                if (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED)
                    SDL_RestoreWindow(window);
                else
                    SDL_MaximizeWindow(window);
                break;
            case UI_ACT_OPEN: {
                char *f = ui_open_file_dialog();

                if (f)
                    return f;
                break;
            }
            }
            if (ev.type == SDL_QUIT ||
                (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_q))
                do_exit(NULL);
            if (ev.type == SDL_DROPFILE) {
                char *f = av_strdup(ev.drop.file);

                SDL_free(ev.drop.file);
                if (f)
                    return f;
            }
        }
        ui_ping(); /* keep the controls visible on the empty window */
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        ui_draw(renderer, w, h, 0, 0, 1, startup_volume / 100.0);
        fsr_toast_draw(renderer);
        SDL_RenderPresent(renderer);
        SDL_Delay(33);
    }
    return NULL;
}

/* Present one video frame; called on a timer while the context menu's modal
 * loop is open so playback keeps advancing behind it. */
static void menu_idle_present(void *opaque)
{
    double remaining = 0.0;

    video_refresh(opaque, &remaining);
}

/* Runtime restoration-engine switch (lada <-> jasna) from the context menu. Clicking the
 * engine that is already active turns restoration off; otherwise tear down any running
 * sidecar and bring up the requested engine, enabled. Switching engines reloads models
 * (~seconds) since they are separate sidecar processes. */
static void apply_engine(VideoState *is, int to_jasna)
{
    if (lada_active() && lada_is_jasna() == to_jasna) {
        lada_set_enabled(0);       /* same engine already on -> turn it off */
        lada = 0;
    } else {
        if (lada_active())         /* different engine running -> tear it down first */
            lada_stop();
        lada_set_engine(to_jasna, jasna_home);
        if (input_filename && lada_start(input_filename, lada_home, "cuda") == 0) {
            lada_set_enabled(1);
            lada = 1;
        } else {
            lada = 0;
        }
    }
    if (renderer) {
        /* Name the detection model when it is already known (re-enabling an engine that has
         * loaded once); on a first enable the sidecar has not reported it yet, so the toast
         * is just "<ENGINE> LOADING" and the status overlay fills the model in shortly. */
        const char *model = lada_active() ? lada_model_name() : "";
        char tmsg[64];
        snprintf(tmsg, sizeof(tmsg), "%s %s%s%s", lada_engine_name(),
                 lada_active() ? "LOADING" : "OFF", *model ? " " : "", model);
        fsr_toast_show(renderer, tmsg);
    }
    if (is)
        is->force_refresh = 1;
}

/* Route mouse events through the on-screen controls; returns nonzero when
 * the event was consumed (default handling must be skipped), 2 when the
 * open-file dialog was requested. */
/* Everything the context menu ticks, greys or prints. One place, so the menu
 * cannot drift from what the keys actually do. */
static void fill_menu_state(VideoState *is, UIMenuState *st,
                            const UIAudioTracks *atracks)
{
    memset(st, 0, sizeof(*st));
    st->fsr        = fsr;
    st->nr         = fsr_denoise;
    st->fg         = fsr_fg;
    st->fg_mult    = fg_mult;
    st->fg_rife    = fsr_rife;
    st->fg_dlss    = dlss_fg;
    st->fg_dlss_ok = fsr_fg_nv_possible();
    st->fg_debug   = fg_debug;
    st->lada       = lada_active() && !lada_is_jasna();
    st->jasna      = lada_active() && lada_is_jasna();
    st->dlss       = dlss_nr > 0;
    st->vsr        = fsr_vsr_setting() > 0;
    st->vsr_scale  = vsr_scale;
    st->vr360      = fsr_sphere_setting();
    st->vr360_ok   = fsr_sphere_fits(hud_src_w, hud_src_h);
    st->vr_proj    = vr360_proj;
    st->vis        = video_vis;
    st->status     = show_fps;
    st->aout_mode  = audio_stereo ? 1 : audio_upmix ? 2 : 0;
    st->scale_mode = video_scaling;
    st->sub_on     = subtitle_shown;
    st->sharp_pct  = (int)lrintf((2.0f - fsr_sharpness) / 2.0f * 100.0f);
    st->colour_pct = (int)lrintf(saturation * 100.0f);
    st->hdr_pct    = hdr_bright;
    st->hdr_active = fsr_hdr_active();
    st->fullscreen = is_full_screen;
    st->atracks    = atracks;
    (void)is;
}

static int handle_ui_event(VideoState *cur_stream, const SDL_Event *event)
{
    double seek_frac = 0.0;
    int act;

    if (event->type != SDL_MOUSEMOTION &&
        event->type != SDL_MOUSEBUTTONDOWN &&
        event->type != SDL_MOUSEBUTTONUP &&
        event->type != SDL_WINDOWEVENT)
        return 0;
    if (event->type == SDL_MOUSEBUTTONDOWN &&
        event->button.button == SDL_BUTTON_RIGHT) {
        UIAudioTracks atracks;
        int amap[UI_MAX_ATRACKS];
        int sym = 0, mod = 0, cmd;
        UIMenuState st;

        build_audio_tracks(cur_stream, &atracks, amap);
        fill_menu_state(cur_stream, &st, &atracks);
        cmd = ui_context_menu(&st, menu_idle_present, cur_stream);
        switch (cmd) {
        case UI_MENU_OPEN:
            return 2; /* caller runs the dialog and switches the input */
        case UI_MENU_CLOSE:
            do_exit(cur_stream); /* does not return */
        case UI_MENU_FSR: sym = SDLK_x; break;
        case UI_MENU_NR:  sym = SDLK_d; break;
        case UI_MENU_FG:  sym = SDLK_g; break;
        /* Each of these is its hotkey, pushed as a key event, so the menu and
         * the key cannot behave differently. */
        case UI_MENU_SHARP_UP:    sym = SDLK_EQUALS; break;
        case UI_MENU_SHARP_DOWN:  sym = SDLK_MINUS;  break;
        case UI_MENU_FG_DEBUG:    sym = SDLK_i;      break;
        /* Three engines now, so the menu sets the one that was picked
         * instead of replaying 'r': a cycle would need two presses to get
         * from the warp to DLSS. */
        case UI_MENU_FG_FLOW:
        case UI_MENU_FG_RIFE:
        case UI_MENU_FG_DLSS:
            apply_fg_engine(cmd == UI_MENU_FG_RIFE ? 1 :
                            cmd == UI_MENU_FG_DLSS ? 2 : 0);
            break;
        case UI_MENU_VSR:         sym = SDLK_u;      break;
        case UI_MENU_VR360:       sym = SDLK_z;      break;
        /* No hotkey of its own: it is a three-way pick, not a toggle. */
        case UI_MENU_VR_DFISH:
        case UI_MENU_VR_SBS180:
        case UI_MENU_VR_EQUI360: {
            vr360_proj = cmd == UI_MENU_VR_DFISH   ? FSR_VR_DFISHEYE :
                         cmd == UI_MENU_VR_SBS180  ? FSR_VR_SBS180
                                                   : FSR_VR_EQUI360;
            fsr_sphere_set_proj(vr360_proj);
            av_log(NULL, AV_LOG_INFO, "360 source layout: %s\n",
                   fsr_sphere_proj_name(vr360_proj));
            if (renderer && fsr_sphere_active())
                fsr_toast_show(renderer, fsr_sphere_proj_name(vr360_proj));
            if (show_fps)
                status_hud_update(-1);
            cur_stream->force_refresh = 1;
            break;
        }
        case UI_MENU_VR360_RESET: sym = SDLK_z; mod = KMOD_SHIFT; break;
        case UI_MENU_COLOUR_UP:   sym = SDLK_k;      break;
        case UI_MENU_COLOUR_DOWN: sym = SDLK_k; mod = KMOD_SHIFT; break;
        case UI_MENU_HDR_UP:      sym = SDLK_h;      break;
        case UI_MENU_HDR_DOWN:    sym = SDLK_h; mod = KMOD_SHIFT; break;
        case UI_MENU_WIN_50:      sym = SDLK_1;      break;
        case UI_MENU_WIN_100:     sym = SDLK_2;      break;
        case UI_MENU_WIN_150:     sym = SDLK_3;      break;
        case UI_MENU_WIN_200:     sym = SDLK_4;      break;
        case UI_MENU_FULLSCREEN:  sym = SDLK_f;      break;
        case UI_MENU_VIS:         sym = SDLK_v;      break;
        case UI_MENU_STATUS:      sym = SDLK_TAB;    break;
        case UI_MENU_SUB_NEXT:    sym = SDLK_t;      break;
        case UI_MENU_FILE_PREV:   sym = SDLK_PAGEUP; break;
        case UI_MENU_FILE_NEXT:   sym = SDLK_PAGEDOWN; break;
        case UI_MENU_FILE_DELETE: sym = SDLK_DELETE; break;
        /* The VSR factor has no key of its own that lands on a given value -
         * shift+u only steps - so set it here and say so the same way. */
        case UI_MENU_VSR_2X:
        case UI_MENU_VSR_3X:
        case UI_MENU_VSR_4X: {
            char toast[16];

            vsr_scale = cmd == UI_MENU_VSR_2X ? 2 :
                        cmd == UI_MENU_VSR_3X ? 3 : 4;
            fsr_vsr_set_scale(vsr_scale);
            snprintf(toast, sizeof(toast), "VSR %dX", vsr_scale);
            av_log(NULL, AV_LOG_INFO, "VSR scale: %dx\n", vsr_scale);
            if (renderer)
                fsr_toast_show(renderer, toast);
            cur_stream->force_refresh = 1;
            break;
        }
        case UI_MENU_JASNA: apply_engine(cur_stream, 1); break;
        case UI_MENU_DLSSNR:
            apply_dlss_nr(!dlss_nr);
            cur_stream->force_refresh = 1;
            break;
        case UI_MENU_SCALE_FIT:     set_video_scaling(cur_stream, 0); break;
        case UI_MENU_SCALE_FILL:    set_video_scaling(cur_stream, 1); break;
        case UI_MENU_SCALE_STRETCH: set_video_scaling(cur_stream, 2); break;
        case UI_MENU_AOUT_ORIG:
            if (audio_stereo || audio_upmix) {
                audio_stereo = audio_upmix = 0;
                reopen_audio(cur_stream);
                if (renderer)
                    fsr_toast_show(renderer, "SOURCE");
            }
            break;
        case UI_MENU_AOUT_STEREO:
            if (!audio_stereo) {
                audio_stereo = 1;
                audio_upmix  = 0;
                reopen_audio(cur_stream);
                if (renderer)
                    fsr_toast_show(renderer, "STEREO 2.0");
            }
            break;
        case UI_MENU_AOUT_SURROUND:
            if (!audio_upmix) {
                audio_upmix  = 1;
                audio_stereo = 0;
                reopen_audio(cur_stream);
                if (renderer)
                    fsr_toast_show(renderer, "SURROUND UPMIX");
            }
            break;
        case UI_MENU_SUB_SHOW:
            subtitle_shown = !subtitle_shown;
            if (renderer)
                fsr_toast_show(renderer, subtitle_shown ? "SUBTITLE ON"
                                                        : "SUBTITLE OFF");
            break;
        case UI_MENU_FGMULT_2X:
        case UI_MENU_FGMULT_3X:
        case UI_MENU_FGMULT_4X:
            fg_mult = cmd == UI_MENU_FGMULT_2X ? 2 :
                      cmd == UI_MENU_FGMULT_3X ? 3 : 4;
            cur_stream->fg_next = 0; /* re-pace from the next real frame */
            if (renderer)
                fsr_toast_show(renderer, fg_mult == 2 ? "FG 2X" :
                                         fg_mult == 3 ? "FG 3X" : "FG 4X");
            break;
        }
        if (cmd >= UI_MENU_ATRACK_BASE && cmd < UI_MENU_ATRACK_BASE + atracks.nb)
            select_audio_track(cur_stream, amap[cmd - UI_MENU_ATRACK_BASE]);
        if (sym) { /* replay the item's own hotkey: one implementation */
            SDL_Event kev = { 0 };

            kev.type = SDL_KEYDOWN;
            kev.key.keysym.sym = sym;
            kev.key.keysym.mod = mod;
            SDL_PushEvent(&kev);
        }
        cur_stream->force_refresh = 1; /* repaint after the modal menu */
        return 1;
    }
    /* The 360 viewer steers with the same left drag that otherwise moves the
     * window, so it only gets what the overlay did not want: ui_handle_event
     * runs first and UI_ACT_NONE means the press landed on the picture. */
    /* Outside the fsr_sphere_active() test on purpose: if the viewer is
     * switched off - or the file changes - in the middle of a drag, the guard
     * would skip this and the pointer would stay captured for good, which
     * takes the keyboard with it. */
    if (event->type == SDL_MOUSEBUTTONUP &&
        event->button.button == SDL_BUTTON_LEFT && vr_look) {
        vr_look = 0;
        SDL_CaptureMouse(SDL_FALSE);
        return 1;
    }
    if (fsr_sphere_active()) {
        if (event->type == SDL_MOUSEMOTION && vr_look) {
            /* a drag across the window turns by about the view angle */
            const float k = fsr_sphere_fov_deg() * (float)M_PI / 180.0f /
                            FFMAX(cur_stream->width, 1);

            /* Both axes are negated: the drag pulls the world, and the
             * shader flips the ray's y to match SDL's target orientation,
             * which reverses pitch along with it. */
            fsr_sphere_look(-(event->motion.x - vr_look_x) * k,
                            -(event->motion.y - vr_look_y) * k);
            vr_look_x = event->motion.x;
            vr_look_y = event->motion.y;
            cur_stream->force_refresh = 1;
            return 1;
        }
    }

    act = ui_handle_event(event, cur_stream->width, cur_stream->height,
                          &seek_frac);
    if (fsr_sphere_active() && act == UI_ACT_NONE &&
        event->type == SDL_MOUSEBUTTONDOWN &&
        event->button.button == SDL_BUTTON_LEFT) {
        /* Deliberately not consumed: returning 1 here makes the caller skip
         * its own event switch, which is where a double-click toggles
         * fullscreen - and with no way into fullscreen, Escape had nothing to
         * leave either. Arming the look-drag does not need the event. */
        static int64_t last_press;
        int64_t now = av_gettime_relative();

        ui_cancel_window_drag();      /* this drag looks around instead */
        if (now - last_press > 500000) {
            vr_look   = 1;
            vr_look_x = event->button.x;
            vr_look_y = event->button.y;
            SDL_CaptureMouse(SDL_TRUE);
        } else {
            /* second click of a double-click: it belongs to fullscreen, and a
             * look armed here would drag the view as the window resizes under
             * the pointer */
            vr_look = 0;
            SDL_CaptureMouse(SDL_FALSE);
        }
        last_press = now;
    }
    switch (act) {
    case UI_ACT_TOGGLE_PAUSE:
        toggle_pause(cur_stream);
        break;
    case UI_ACT_STOP:
        stream_seek_frac(cur_stream, 0.0);
        if (!cur_stream->paused)
            toggle_pause(cur_stream);
        break;
    case UI_ACT_SEEK_BACK:
    case UI_ACT_SEEK_FWD: {
        SDL_Event kev = { 0 };

        kev.type = SDL_KEYDOWN;
        kev.key.keysym.sym = act == UI_ACT_SEEK_BACK ? SDLK_LEFT : SDLK_RIGHT;
        SDL_PushEvent(&kev);
        break;
    }
    case UI_ACT_SEEK_FRAC:
        stream_seek_frac(cur_stream, seek_frac);
        break;
    case UI_ACT_MINIMIZE:
        SDL_MinimizeWindow(window);
        break;
    case UI_ACT_MAXIMIZE:
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP)
            toggle_full_screen(cur_stream);
        else if (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED)
            SDL_RestoreWindow(window);
        else
            SDL_MaximizeWindow(window);
        break;
    case UI_ACT_CLOSE:
        do_exit(cur_stream); /* does not return */
        break;
    case UI_ACT_SET_VOLUME:
        cur_stream->audio_volume = av_clip((int)lrint(seek_frac * SDL_MIX_MAXVOLUME),
                                           0, SDL_MIX_MAXVOLUME);
        break;
    case UI_ACT_OPEN:
        return 2; /* caller runs the dialog and switches the input */
    case UI_ACT_CONSUMED:
        break;
    default:
        return 0;
    }
    cur_stream->force_refresh = 1;
    return 1;
}

static void event_loop(VideoState *cur_stream)
{
    SDL_Event event;
    double incr, pos, frac;

    for (;;) {
        double x;
        char *forwarded = fsr_single_instance_take_path();

        if (forwarded) {            /* another launch handed us a file to play */
            cur_stream = switch_input(cur_stream, forwarded);
            continue;
        }
        refresh_loop_wait_event(cur_stream, &event);
        switch (handle_ui_event(cur_stream, &event)) {
        case 2: { /* open-file dialog */
            char *f = ui_open_file_dialog();

            if (f)
                cur_stream = switch_input(cur_stream, f);
            continue;
        }
        case 1:
            continue;
        }
        switch (event.type) {
        case SDL_KEYDOWN:
            /* ESC leaves fullscreen (toggle_full_screen restores the windowed
             * geometry it saved on the way in). It intentionally does NOT
             * quit, in fullscreen or out of it; use 'q' to quit. Checked
             * before the cur_stream->width guard below so it still works
             * while the stream is opening. */
            if (event.key.keysym.sym == SDLK_ESCAPE && !exit_on_keydown) {
                if (is_full_screen) {
                    toggle_full_screen(cur_stream);
                    cur_stream->force_refresh = 1;
                }
                break;
            }
            if (exit_on_keydown || event.key.keysym.sym == SDLK_q) {
                do_exit(cur_stream);
                break;
            }
            // If we don't yet have a window, skip all key events, because read_thread might still be initializing...
            if (!cur_stream->width)
                continue;
            switch (event.key.keysym.sym) {
            case SDLK_F5:
                if (event.key.keysym.mod & KMOD_CTRL) {
                    set_video_scaling(cur_stream, (video_scaling + 1) % 3);
                }
                break;
            case SDLK_f:
                toggle_full_screen(cur_stream);
                cur_stream->force_refresh = 1;
                break;
            case SDLK_p:
            case SDLK_SPACE:
                toggle_pause(cur_stream);
                break;
            case SDLK_m:
                toggle_mute(cur_stream);
                break;
            case SDLK_KP_MULTIPLY:
            case SDLK_0:
                update_volume(cur_stream, 1, SDL_VOLUME_STEP);
                break;
            case SDLK_KP_DIVIDE:
            case SDLK_9:
                update_volume(cur_stream, -1, SDL_VOLUME_STEP);
                break;
            case SDLK_s: // S: Step to next frame
                step_to_next_frame(cur_stream);
                break;
            case SDLK_a:
                stream_cycle_channel(cur_stream, AVMEDIA_TYPE_AUDIO);
                break;
            case SDLK_v:
                /* Toggle the bottom LineBar visualizer over video playback
                 * (audio-only always shows it); remembered in ffplay.ini. */
                video_vis = !video_vis;
                if (renderer)
                    fsr_toast_show(renderer, video_vis ? "VIS ON" : "VIS OFF");
                cur_stream->force_refresh = 1;
                break;
            case SDLK_c:
                stream_cycle_channel(cur_stream, AVMEDIA_TYPE_VIDEO);
                stream_cycle_channel(cur_stream, AVMEDIA_TYPE_AUDIO);
                stream_cycle_channel(cur_stream, AVMEDIA_TYPE_SUBTITLE);
                break;
            case SDLK_t:
                stream_cycle_channel(cur_stream, AVMEDIA_TYPE_SUBTITLE);
                break;
            case SDLK_x:
                fsr = !fsr;
                av_log(NULL, AV_LOG_INFO, "FSR %s%s\n",
                       fsr ? "enabled" : "disabled",
                       fsr_available() ? "" : " (unavailable, using standard rendering)");
                if (renderer)
                    fsr_toast_show(renderer, !fsr ? "FSR OFF" :
                                   fsr_available() ? "FSR ON" : "FSR N/A");
                cur_stream->force_refresh = 1;
                break;
            case SDLK_g:
                fsr_fg = !fsr_fg;
                av_log(NULL, AV_LOG_INFO, "FG %s\n", fsr_fg ? "enabled" : "disabled");
                if (renderer)
                    fsr_toast_show(renderer, fsr_fg ? "FG ON" : "FG OFF");
                cur_stream->force_refresh = 1;
                break;
            case SDLK_l:
                if (!lada_active()) {
                    /* Spawn the sidecar once (persistent, keeps models resident) and
                     * enable streaming; re-enabling later is instant. */
                    if (input_filename && lada_start(input_filename, lada_home, "cuda") == 0) {
                        lada_set_enabled(1);
                        lada = 1;
                    }
                } else {
                    lada_set_enabled(0);   /* keep the process alive for instant re-enable */
                    lada = 0;
                }
                av_log(NULL, AV_LOG_INFO, "lada mosaic restoration %s\n",
                       lada_active() ? "enabled" : "disabled");
                if (renderer) {
                    const char *model = lada_active() ? lada_model_name() : "";
                    char tmsg[64];
                    snprintf(tmsg, sizeof(tmsg), "%s %s%s%s", lada_engine_name(),
                             lada_active() ? "LOADING" : "OFF", *model ? " " : "", model);
                    fsr_toast_show(renderer, tmsg);
                }
                cur_stream->force_refresh = 1;
                break;
            case SDLK_i:
                /* Debug: a top-left red marker that blinks only on a genuinely
                 * interpolated (generated and changed) frame - see FG at work. */
                fg_debug = !fg_debug;
                av_log(NULL, AV_LOG_INFO, "FG debug marker %s\n",
                       fg_debug ? "on" : "off");
                if (renderer)
                    fsr_toast_show(renderer, fg_debug ? "FG DEBUG ON" : "FG DEBUG OFF");
                cur_stream->force_refresh = 1;
                break;
            case SDLK_r:
                /* A/B the frame-generation engines on the same scene. DLSS-G
                 * joins the cycle only when it could actually run, so the key
                 * never parks on an engine that would do nothing. */
                {
                    int n = fsr_fg_nv_possible() ? 3 : 2;
                    int cur = dlss_fg ? 2 : fsr_rife ? 1 : 0;

                    apply_fg_engine((cur + 1) % n);
                }
                cur_stream->force_refresh = 1;
                break;
            case SDLK_u:
                /* VSR lives on the D3D11 processor, so either of these
                 * rebuilds it and the next frame arrives through the new one.
                 * Shift+U steps the factor instead of toggling, because
                 * judging 3x against 2x needs them back to back on the same
                 * shot. Stepping it implies wanting the pass on, so the key
                 * always does something whatever state it was in. */
                if (event.key.keysym.mod & KMOD_SHIFT) {
                    char toast[16];

                    vsr_scale = vsr_scale >= 4 ? 2 : vsr_scale + 1;
                    fsr_vsr_set_scale(vsr_scale);
                    if (!vsr) {
                        vsr = 1;
                        fsr_vsr_set(vsr);
                    }
                    /* The factor asked for; a source too large for it is
                     * capped down, which the TAB overlay reports. */
                    snprintf(toast, sizeof(toast), "VSR %dX", vsr_scale);
                    if (renderer)
                        fsr_toast_show(renderer, toast);
                } else {
                    vsr = fsr_vsr_setting() ? 0 : 1;
                    fsr_vsr_set(vsr);
                    if (renderer)
                        fsr_toast_show(renderer, vsr ? "VSR ON" : "VSR OFF");
                }
                if (show_fps)
                    status_hud_update(-1);
                cur_stream->force_refresh = 1;
                break;
            case SDLK_k: {
                /* Colour intensity in 10% steps; shift walks back down.
                 * Clamped rather than wrapped so holding one key settles
                 * at an end instead of jumping to the other. */
                char toast[24];

                saturation += (event.key.keysym.mod & KMOD_SHIFT) ? -0.1f : 0.1f;
                saturation = av_clipf(saturation, 0.0f, 2.0f);
                fsr_set_saturation(saturation);
                snprintf(toast, sizeof(toast), "COLOR %d",
                         (int)lrintf(saturation * 100.0f));
                if (renderer)
                    fsr_toast_show(renderer, toast);
                if (show_fps)
                    status_hud_update(-1);
                cur_stream->force_refresh = 1;
                break;
            }
            case SDLK_n:
                /* On/off. The strength behind it is fixed, so there is
                 * nothing left for this key to step through. */
                apply_dlss_nr(!dlss_nr);
                cur_stream->force_refresh = 1;
                break;
            case SDLK_h: {
                /* HDR->SDR exposure, in 25% steps. 'h' brighter, shift+'h'
                 * darker; clamped rather than wrapped so holding one key
                 * settles at an end instead of jumping back. */
                int up = !(event.key.keysym.mod & KMOD_SHIFT);
                char toast[16];

                hdr_bright = av_clip(hdr_bright + (up ? 25 : -25), 0, 200);
                fsr_set_hdr_brightness(hdr_bright / 100.0f);
                av_log(NULL, AV_LOG_INFO, "HDR->SDR brightness: %d%%%s\n",
                       hdr_bright, fsr_hdr_active() ? "" : " (SDR source)");
                snprintf(toast, sizeof(toast), "HDR %d", hdr_bright);
                if (renderer)
                    fsr_toast_show(renderer, toast);
                cur_stream->force_refresh = 1;
                break;
            }
            case SDLK_d:
                /* Shift+D is the DLSS on/off next to it; plain 'd' stays the
                 * RCAS denoise term it has always been. */
                if (event.key.keysym.mod & KMOD_SHIFT) {
                    apply_dlss_nr(!dlss_nr);
                    cur_stream->force_refresh = 1;
                    break;
                }
                fsr_denoise = !fsr_denoise;
                fsr_set_denoise(renderer, fsr_denoise);
                av_log(NULL, AV_LOG_INFO, "FSR RCAS denoise %s\n",
                       fsr_denoise ? "enabled" : "disabled");
                if (renderer)
                    fsr_toast_show(renderer, fsr_denoise ? "NR ON" : "NR OFF");
                cur_stream->force_refresh = 1;
                break;
            case SDLK_PLUS:
            case SDLK_EQUALS:
            case SDLK_KP_PLUS:
            case SDLK_MINUS:
            case SDLK_KP_MINUS: {
                int softer = event.key.keysym.sym == SDLK_MINUS ||
                             event.key.keysym.sym == SDLK_KP_MINUS;
                char toast[16];

                /* fsr_sharpness is RCAS attenuation in stops (0 = sharpest);
                 * '+' sharpens, '-' softens, shown as a 0-100 level. */
                fsr_sharpness = av_clipf(fsr_sharpness + (softer ? 0.1f : -0.1f),
                                         0.0f, 2.0f);
                av_log(NULL, AV_LOG_INFO, "FSR sharpness: %.1f stops\n", fsr_sharpness);
                snprintf(toast, sizeof(toast), "SHARP %d",
                         (int)lrint((2.0f - fsr_sharpness) / 2.0f * 100.0f));
                if (renderer)
                    fsr_toast_show(renderer, toast);
                cur_stream->force_refresh = 1;
                break;
            }
            case SDLK_1:
            case SDLK_2:
            case SDLK_3:
            case SDLK_4:
                if (cur_stream->video_st) {
                    double factor = event.key.keysym.sym == SDLK_1 ? 0.5 :
                                    event.key.keysym.sym == SDLK_2 ? 1.0 :
                                    event.key.keysym.sym == SDLK_3 ? 1.5 : 2.0;
                    Frame *vp = frame_queue_peek_last(&cur_stream->pictq);
                    if (is_full_screen) {
                        av_log(NULL, AV_LOG_INFO, "Window scaling ignored in fullscreen\n");
                    } else if (vp && vp->width > 0 && vp->height > 0) {
                        double sar = vp->sar.num > 0 ? av_q2d(vp->sar) : 1.0;
                        int w = lrint(vp->width * sar * factor);
                        int h = lrint(vp->height * factor);
                        if (w > 0 && h > 0) {
                            SDL_SetWindowSize(window, w, h);
                            av_log(NULL, AV_LOG_INFO, "Window scaled to %.1fx (%dx%d)\n",
                                   factor, w, h);
                        }
                    }
                }
                break;
            case SDLK_w:
                if (cur_stream->show_mode == SHOW_MODE_VIDEO && cur_stream->vfilter_idx < nb_vfilters - 1) {
                    if (++cur_stream->vfilter_idx >= nb_vfilters)
                        cur_stream->vfilter_idx = 0;
                } else {
                    cur_stream->vfilter_idx = 0;
                    toggle_audio_display(cur_stream);
                }
                break;
            case SDLK_PAGEUP:
            case SDLK_PAGEDOWN: {
                /* Playlist navigation: jump to the previous/next media file in
                 * the current file's directory (sorted by name, wrapping). */
                int fwd = event.key.keysym.sym == SDLK_PAGEDOWN;
                char *sib = cur_stream->filename ?
                    fsr_sibling_media_path(cur_stream->filename, fwd ? 1 : -1) : NULL;

                av_log(NULL, AV_LOG_INFO, "Playlist %s: %s\n",
                       fwd ? "next" : "prev", sib ? sib : "(none)");
                if (sib) {
                    if (renderer)
                        fsr_toast_show(renderer, fwd ? "NEXT" : "PREV");
                    cur_stream = switch_input(cur_stream, sib);
                } else if (renderer) {
                    fsr_toast_show(renderer, "NO OTHER FILE");
                }
                continue;
            }
            case SDLK_DELETE: {
                /* Delete the current file and play the next one in the
                 * folder. The demuxer holds the file open, so the stream
                 * must be closed before the delete: switch to the next file
                 * first (that releases the handle), then delete the old
                 * path; when it is the only file, close and quit.
                 *
                 * The .nfo, .jpg and numbered screenshots named after the
                 * video go with it - see fsr_delete_file - since they are
                 * orphans once it is gone.
                 *
                 * Nothing is asked first and nothing is recoverable after:
                 * this key exists for a keep-or-bin pass over a folder, and
                 * a dialog per discard is the entire cost of that pass, so
                 * the confirmation went and fsr_delete_file unlinks rather
                 * than filling the Recycle Bin. One press, one file gone.
                 * Deliberate, and the reason DEL sits nowhere near the
                 * transport keys. */
                char *cur = cur_stream->filename ?
                            av_strdup(cur_stream->filename) : NULL;
                char *nxt = cur ? fsr_sibling_media_path(cur, 1) : NULL;

                if (cur) {
                    if (nxt) {
                        cur_stream = switch_input(cur_stream, nxt);
                        nxt = NULL;                 /* owned by switch_input */
                        fsr_delete_file(cur);
                        if (renderer)
                            fsr_toast_show(renderer, "DELETED");
                    } else {                        /* only file in the folder */
                        stream_close(cur_stream);
                        fsr_delete_file(cur);
                        do_exit(NULL);              /* nothing left to play */
                    }
                }
                av_free(cur);
                av_free(nxt);
                continue;
            }
            case SDLK_LEFT:
                incr = seek_interval ? -seek_interval : -10.0;
                goto do_seek;
            case SDLK_RIGHT:
                incr = seek_interval ? seek_interval : 10.0;
                goto do_seek;
            case SDLK_UP:
            case SDLK_DOWN: {
                char toast[12];

                update_volume(cur_stream, event.key.keysym.sym == SDLK_UP ? 1 : -1,
                              SDL_VOLUME_STEP);
                snprintf(toast, sizeof(toast), "VOL %d",
                         (int)lrint(cur_stream->audio_volume * 100.0 / SDL_MIX_MAXVOLUME));
                av_log(NULL, AV_LOG_INFO, "Volume: %d%%\n",
                       (int)lrint(cur_stream->audio_volume * 100.0 / SDL_MIX_MAXVOLUME));
                if (renderer)
                    fsr_toast_show(renderer, toast);
                cur_stream->force_refresh = 1;
                break;
            }
            case SDLK_z:
                if (event.key.keysym.mod & KMOD_SHIFT) {
                    fsr_sphere_reset();
                    if (renderer && fsr_sphere_active())
                        fsr_toast_show(renderer, "360 CENTER");
                } else {
                    int on = !fsr_sphere_setting();

                    if (on && !fsr_sphere_fits(hud_src_w, hud_src_h)) {
                        av_log(NULL, AV_LOG_INFO,
                               "360: %dx%d cannot hold a sphere (needs 2:1)\n",
                               hud_src_w, hud_src_h);
                        if (renderer)
                            fsr_toast_show(renderer, "360 N/A");
                    } else if (on && !ensure_gl_pipeline()) {
                        av_log(NULL, AV_LOG_WARNING,
                               "360: the OpenGL path is unavailable\n");
                        if (renderer)
                            fsr_toast_show(renderer, "360 N/A");
                    } else {
                        vr360 = on;
                        fsr_sphere_set(on);
                        av_log(NULL, AV_LOG_INFO, "360 viewer: %s (%s)\n",
                               on ? "on" : "off",
                               fsr_sphere_proj_name(vr360_proj));
                        /* The layout is named on the way in: the wrong one
                         * looks broken rather than empty, so the toast is
                         * what points at the 영상 형식 menu. */
                        if (renderer) {
                            char t[32];

                            snprintf(t, sizeof(t), "360 %s",
                                     on ? fsr_sphere_proj_name(vr360_proj)
                                        : "OFF");
                            fsr_toast_show(renderer, t);
                        }
                    }
                }
                if (show_fps)
                    status_hud_update(-1);
                cur_stream->force_refresh = 1;
                break;
            case SDLK_TAB:
                show_fps = !show_fps;
                av_log(NULL, AV_LOG_INFO, "Status display %s\n", show_fps ? "on" : "off");
                if (show_fps) {
                    status_hud_update(-1);
                } else {
                    fsr_hud_set(renderer, NULL);
                    fsr_hud_left_set(renderer, NULL);
                    ui_info_set(renderer, NULL);
                }
                cur_stream->force_refresh = 1;
                break;
            do_seek:
                    if (seek_by_bytes) {
                        pos = -1;
                        if (pos < 0 && cur_stream->video_stream >= 0)
                            pos = frame_queue_last_pos(&cur_stream->pictq);
                        if (pos < 0 && cur_stream->audio_stream >= 0)
                            pos = frame_queue_last_pos(&cur_stream->sampq);
                        if (pos < 0)
                            pos = avio_tell(cur_stream->ic->pb);
                        if (cur_stream->ic->bit_rate)
                            incr *= cur_stream->ic->bit_rate / 8.0;
                        else
                            incr *= 180000.0;
                        pos += incr;
                        stream_seek(cur_stream, pos, incr, 1);
                    } else {
                        pos = get_master_clock(cur_stream);
                        if (isnan(pos))
                            pos = (double)cur_stream->seek_pos / AV_TIME_BASE;
                        pos += incr;
                        if (cur_stream->ic->start_time != AV_NOPTS_VALUE && pos < cur_stream->ic->start_time / (double)AV_TIME_BASE)
                            pos = cur_stream->ic->start_time / (double)AV_TIME_BASE;
                        stream_seek(cur_stream, (int64_t)(pos * AV_TIME_BASE), (int64_t)(incr * AV_TIME_BASE), 0);
                    }
                break;
            default:
                break;
            }
            break;
        case SDL_DROPFILE: {
            char *f = av_strdup(event.drop.file);

            SDL_free(event.drop.file);
            if (f)
                cur_stream = switch_input(cur_stream, f);
            break;
        }
        case SDL_MOUSEWHEEL:
            if (event.wheel.y) {
                char toast[12];
                int up = event.wheel.y > 0;

                if (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED)
                    up = !up;
                if (fsr_sphere_active()) {
                    fsr_sphere_zoom(up ? 1 : -1);
                    snprintf(toast, sizeof(toast), "FOV %d",
                             (int)lrintf(fsr_sphere_fov_deg()));
                    if (renderer)
                        fsr_toast_show(renderer, toast);
                    cur_stream->force_refresh = 1;
                    break;
                }
                update_volume(cur_stream, up ? 1 : -1, SDL_VOLUME_STEP);
                snprintf(toast, sizeof(toast), "VOL %d",
                         (int)lrint(cur_stream->audio_volume * 100.0 / SDL_MIX_MAXVOLUME));
                av_log(NULL, AV_LOG_INFO, "Volume: %d%%\n",
                       (int)lrint(cur_stream->audio_volume * 100.0 / SDL_MIX_MAXVOLUME));
                if (renderer)
                    fsr_toast_show(renderer, toast);
                cur_stream->force_refresh = 1;
            }
            break;
        case SDL_MOUSEBUTTONDOWN:
            if (exit_on_mousedown) {
                do_exit(cur_stream);
                break;
            }
            if (event.button.button == SDL_BUTTON_LEFT) {
                static int64_t last_mouse_left_click = 0;
                if (av_gettime_relative() - last_mouse_left_click <= 500000) {
                    toggle_full_screen(cur_stream);
                    cur_stream->force_refresh = 1;
                    last_mouse_left_click = 0;
                } else {
                    last_mouse_left_click = av_gettime_relative();
                }
            }
        case SDL_MOUSEMOTION:
            if (cursor_hidden) {
                SDL_ShowCursor(1);
                cursor_hidden = 0;
            }
            cursor_last_shown = av_gettime_relative();
            if (event.type == SDL_MOUSEBUTTONDOWN) {
                if (event.button.button != SDL_BUTTON_RIGHT)
                    break;
                x = event.button.x;
            } else {
                if (!(event.motion.state & SDL_BUTTON_RMASK))
                    break;
                x = event.motion.x;
            }
                if (seek_by_bytes || cur_stream->ic->duration <= 0) {
                    uint64_t size =  avio_size(cur_stream->ic->pb);
                    stream_seek(cur_stream, size*x/cur_stream->width, 0, 1);
                } else {
                    int64_t ts;
                    int ns, hh, mm, ss;
                    int tns, thh, tmm, tss;
                    tns  = cur_stream->ic->duration / 1000000LL;
                    thh  = tns / 3600;
                    tmm  = (tns % 3600) / 60;
                    tss  = (tns % 60);
                    frac = x / cur_stream->width;
                    ns   = frac * tns;
                    hh   = ns / 3600;
                    mm   = (ns % 3600) / 60;
                    ss   = (ns % 60);
                    av_log(NULL, AV_LOG_INFO,
                           "Seek to %2.0f%% (%2d:%02d:%02d) of total duration (%2d:%02d:%02d)       \n", frac*100,
                            hh, mm, ss, thh, tmm, tss);
                    ts = frac * cur_stream->ic->duration;
                    if (cur_stream->ic->start_time != AV_NOPTS_VALUE)
                        ts += cur_stream->ic->start_time;
                    stream_seek(cur_stream, ts, 0, 0);
                }
            break;
        case SDL_WINDOWEVENT:
            switch (event.window.event) {
                case SDL_WINDOWEVENT_SIZE_CHANGED:
                    screen_width  = cur_stream->width  = event.window.data1;
                    screen_height = cur_stream->height = event.window.data2;
                    if (!(SDL_GetWindowFlags(window) &
                          (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN))) {
                        last_normal_w = event.window.data1;
                        last_normal_h = event.window.data2;
                    }
                    if (cur_stream->vis_texture) {
                        SDL_DestroyTexture(cur_stream->vis_texture);
                        cur_stream->vis_texture = NULL;
                    }
                    if (vk_renderer)
                        vk_renderer_resize(vk_renderer, screen_width, screen_height);
                case SDL_WINDOWEVENT_EXPOSED:
                    cur_stream->force_refresh = 1;
                    break;
                case SDL_WINDOWEVENT_DISPLAY_CHANGED:
                    update_fg_refresh(); /* moved to another monitor */
                    break;
            }
            break;
        case SDL_QUIT:
        case FF_QUIT_EVENT:
            do_exit(cur_stream);
            break;
        default:
            break;
        }
    }
}

static int opt_width(void *optctx, const char *opt, const char *arg)
{
    double num;
    int ret = parse_number(opt, arg, OPT_TYPE_INT64, 1, INT_MAX, &num);
    if (ret < 0)
        return ret;

    screen_width = num;
    return 0;
}

static int opt_height(void *optctx, const char *opt, const char *arg)
{
    double num;
    int ret = parse_number(opt, arg, OPT_TYPE_INT64, 1, INT_MAX, &num);
    if (ret < 0)
        return ret;

    screen_height = num;
    return 0;
}

static int opt_format(void *optctx, const char *opt, const char *arg)
{
    file_iformat = av_find_input_format(arg);
    if (!file_iformat) {
        av_log(NULL, AV_LOG_FATAL, "Unknown input format: %s\n", arg);
        return AVERROR(EINVAL);
    }
    return 0;
}

static int opt_sync(void *optctx, const char *opt, const char *arg)
{
    if (!strcmp(arg, "audio"))
        av_sync_type = AV_SYNC_AUDIO_MASTER;
    else if (!strcmp(arg, "video"))
        av_sync_type = AV_SYNC_VIDEO_MASTER;
    else if (!strcmp(arg, "ext"))
        av_sync_type = AV_SYNC_EXTERNAL_CLOCK;
    else {
        av_log(NULL, AV_LOG_ERROR, "Unknown value for %s: %s\n", opt, arg);
        exit(1);
    }
    return 0;
}

static int opt_show_mode(void *optctx, const char *opt, const char *arg)
{
    show_mode = !strcmp(arg, "video") ? SHOW_MODE_VIDEO :
                !strcmp(arg, "waves") ? SHOW_MODE_WAVES :
                !strcmp(arg, "rdft" ) ? SHOW_MODE_RDFT  : SHOW_MODE_NONE;

    if (show_mode == SHOW_MODE_NONE) {
        double num;
        int ret = parse_number(opt, arg, OPT_TYPE_INT, 0, SHOW_MODE_NB-1, &num);
        if (ret < 0)
            return ret;
        show_mode = num;
    }
    return 0;
}

static int opt_input_file(void *optctx, const char *filename)
{
    if (input_filename) {
        av_log(NULL, AV_LOG_FATAL,
               "Argument '%s' provided as input filename, but '%s' was already specified.\n",
                filename, input_filename);
        return AVERROR(EINVAL);
    }
    if (!strcmp(filename, "-"))
        filename = "fd:";
    input_filename = av_strdup(filename);
    if (!input_filename)
        return AVERROR(ENOMEM);

    return 0;
}

static int opt_codec(void *optctx, const char *opt, const char *arg)
{
   const char *spec = strchr(opt, ':');
   const char **name;
   if (!spec) {
       av_log(NULL, AV_LOG_ERROR,
              "No media specifier was specified in '%s' in option '%s'\n",
               arg, opt);
       return AVERROR(EINVAL);
   }
   spec++;

   switch (spec[0]) {
   case 'a' : name = &audio_codec_name;    break;
   case 's' : name = &subtitle_codec_name; break;
   case 'v' : name = &video_codec_name;    break;
   default:
       av_log(NULL, AV_LOG_ERROR,
              "Invalid media specifier '%s' in option '%s'\n", spec, opt);
       return AVERROR(EINVAL);
   }

   av_freep(name);
   *name = av_strdup(arg);
   return *name ? 0 : AVERROR(ENOMEM);
}

static int dummy;

static const OptionDef options[] = {
    CMDUTILS_COMMON_OPTIONS
    { "x",                  OPT_TYPE_FUNC, OPT_FUNC_ARG, { .func_arg = opt_width }, "force displayed width", "width" },
    { "y",                  OPT_TYPE_FUNC, OPT_FUNC_ARG, { .func_arg = opt_height }, "force displayed height", "height" },
    { "fs",                 OPT_TYPE_BOOL,            0, { &is_full_screen }, "force full screen" },
    { "an",                 OPT_TYPE_BOOL,            0, { &audio_disable }, "disable audio" },
    { "vn",                 OPT_TYPE_BOOL,            0, { &video_disable }, "disable video" },
    { "sn",                 OPT_TYPE_BOOL,            0, { &subtitle_disable }, "disable subtitling" },
    { "ast",                OPT_TYPE_STRING, OPT_EXPERT, { &wanted_stream_spec[AVMEDIA_TYPE_AUDIO] }, "select desired audio stream", "stream_specifier" },
    { "vst",                OPT_TYPE_STRING, OPT_EXPERT, { &wanted_stream_spec[AVMEDIA_TYPE_VIDEO] }, "select desired video stream", "stream_specifier" },
    { "sst",                OPT_TYPE_STRING, OPT_EXPERT, { &wanted_stream_spec[AVMEDIA_TYPE_SUBTITLE] }, "select desired subtitle stream", "stream_specifier" },
    { "slang",              OPT_TYPE_STRING,          0, { &subtitle_lang }, "preferred subtitle language when several exist (default kor; \"\" to disable)", "lang" },
    { "ss",                 OPT_TYPE_TIME,            0, { &start_time }, "seek to a given position in seconds", "pos" },
    { "t",                  OPT_TYPE_TIME,            0, { &duration }, "play  \"duration\" seconds of audio/video", "duration" },
    { "bytes",              OPT_TYPE_INT,             0, { &seek_by_bytes }, "seek by bytes 0=off 1=on -1=auto", "val" },
    { "seek_interval",      OPT_TYPE_FLOAT,           0, { &seek_interval }, "set seek interval for left/right keys, in seconds", "seconds" },
    { "nodisp",             OPT_TYPE_BOOL,            0, { &display_disable }, "disable graphical display" },
    { "noborder",           OPT_TYPE_BOOL,            0, { &borderless }, "borderless window (default; -nonoborder restores the system frame)" },
    { "alwaysontop",        OPT_TYPE_BOOL,            0, { &alwaysontop }, "window always on top" },
    { "volume",             OPT_TYPE_INT,             0, { &startup_volume}, "set startup volume 0=min 100=max", "volume" },
    { "f",                  OPT_TYPE_FUNC, OPT_FUNC_ARG, { .func_arg = opt_format }, "force format", "fmt" },
    { "stats",              OPT_TYPE_BOOL,   OPT_EXPERT, { &show_status }, "show status", "" },
    { "vr360",              OPT_TYPE_BOOL,   OPT_EXPERT, { &vr360 }, "360/VR viewer for a 2:1 frame. Drag with the left button to look around, the wheel zooms, 'z' toggles it and shift+'z' recentres. Off unless asked for: every supported layout is 2:1, so the shape cannot say which one a file holds, and the file itself usually does not either - see -vr360_proj", "" },
    { "vr360_proj",         OPT_TYPE_INT,    OPT_EXPERT, { &vr360_proj }, "how the 2:1 frame lays the sphere out: 0 dual fisheye, as a Samsung Gear 360 records; 1 VR180 side-by-side, two 180x180 equirectangular eyes, which is what 8K VR releases are; 2 one equirectangular 360 panorama. Remembered across runs, overruled by the file's own spherical metadata when it has any, and changed at runtime from the 영상 효과 > 영상 형식 menu", "layout" },
    { "fast",               OPT_TYPE_BOOL,   OPT_EXPERT, { &fast }, "non spec compliant optimizations", "" },
    { "genpts",             OPT_TYPE_BOOL,   OPT_EXPERT, { &genpts }, "generate pts", "" },
    { "drp",                OPT_TYPE_INT,    OPT_EXPERT, { &decoder_reorder_pts }, "let decoder reorder pts 0=off 1=on -1=auto", ""},
    { "lowres",             OPT_TYPE_INT,    OPT_EXPERT, { &lowres }, "", "" },
    { "sync",               OPT_TYPE_FUNC, OPT_FUNC_ARG | OPT_EXPERT, { .func_arg = opt_sync }, "set audio-video sync. type (type=audio/video/ext)", "type" },
    { "autoexit",           OPT_TYPE_BOOL,   OPT_EXPERT, { &autoexit }, "exit at the end", "" },
    { "exitonkeydown",      OPT_TYPE_BOOL,   OPT_EXPERT, { &exit_on_keydown }, "exit on key down", "" },
    { "exitonmousedown",    OPT_TYPE_BOOL,   OPT_EXPERT, { &exit_on_mousedown }, "exit on mouse down", "" },
    { "loop",               OPT_TYPE_INT,    OPT_EXPERT, { &loop }, "number of times to loop playback (0 = forever, the default; 1 = play once)", "loop count" },
    { "framedrop",          OPT_TYPE_BOOL,   OPT_EXPERT, { &framedrop }, "drop frames when cpu is too slow", "" },
    { "infbuf",             OPT_TYPE_BOOL,   OPT_EXPERT, { &infinite_buffer }, "don't limit the input buffer size (useful with realtime streams)", "" },
    { "window_title",       OPT_TYPE_STRING,          0, { &window_title }, "set window title", "window title" },
    { "left",               OPT_TYPE_INT,    OPT_EXPERT, { &screen_left }, "set the x position for the left of the window", "x pos" },
    { "top",                OPT_TYPE_INT,    OPT_EXPERT, { &screen_top }, "set the y position for the top of the window", "y pos" },
    { "vf",                 OPT_TYPE_FUNC, OPT_FUNC_ARG | OPT_EXPERT, { .func_arg = opt_add_vfilter }, "set video filters", "filter_graph" },
    { "af",                 OPT_TYPE_STRING,          0, { &afilters }, "set audio filters", "filter_graph" },
    { "rdftspeed",          OPT_TYPE_INT, OPT_AUDIO | OPT_EXPERT, { &rdftspeed }, "rdft speed", "msecs" },
    { "showmode",           OPT_TYPE_FUNC, OPT_FUNC_ARG, { .func_arg = opt_show_mode}, "select show mode (0 = video, 1 = waves, 2 = RDFT)", "mode" },
    { "i",                  OPT_TYPE_BOOL,            0, { &dummy}, "read specified file", "input_file"},
    { "codec",              OPT_TYPE_FUNC, OPT_FUNC_ARG, { .func_arg = opt_codec}, "force decoder", "decoder_name" },
    { "acodec",             OPT_TYPE_STRING, OPT_EXPERT, {    &audio_codec_name }, "force audio decoder",    "decoder_name" },
    { "scodec",             OPT_TYPE_STRING, OPT_EXPERT, { &subtitle_codec_name }, "force subtitle decoder", "decoder_name" },
    { "vcodec",             OPT_TYPE_STRING, OPT_EXPERT, {    &video_codec_name }, "force video decoder",    "decoder_name" },
    { "autorotate",         OPT_TYPE_BOOL,            0, { &autorotate }, "automatically rotate video", "" },
    { "find_stream_info",   OPT_TYPE_BOOL, OPT_INPUT | OPT_EXPERT, { &find_stream_info },
        "read and decode the streams to fill missing information with heuristics" },
    { "filter_threads",     OPT_TYPE_INT,    OPT_EXPERT, { &filter_nbthreads }, "number of filter threads per graph" },
    { "enable_vulkan",      OPT_TYPE_BOOL,            0, { &enable_vulkan }, "enable vulkan renderer" },
    { "vulkan_params",      OPT_TYPE_STRING, OPT_EXPERT, { &vulkan_params }, "vulkan configuration using a list of key=value pairs separated by ':'" },
    { "video_bg",           OPT_TYPE_STRING, OPT_EXPERT, { &video_background }, "set video background for transparent videos" },
    { "hwaccel",            OPT_TYPE_STRING, OPT_EXPERT, { &hwaccel }, "HW accelerated decoding: d3d11va (default), auto, dxva2, cuda, ..., none disables", "type" },
    { "fsr",                OPT_TYPE_BOOL,            0, { &fsr }, "upscale video output with FSR1 (EASU+RCAS); default: on for sources up to 1080p, off above; toggle at runtime with 'x' (remembered across runs)" },
    { "fsr_sharpness",      OPT_TYPE_FLOAT, OPT_EXPERT, { &fsr_sharpness }, "FSR RCAS sharpness attenuation in stops (0=sharpest, adjust at runtime with +/-)", "stops" },
    { "fsr_denoise",        OPT_TYPE_BOOL,  OPT_EXPERT, { &fsr_denoise }, "reduce FSR sharpening of noise and film grain; toggle at runtime with 'd'" },
    { "hdr_brightness",     OPT_TYPE_INT,   OPT_EXPERT, { &hdr_bright }, "brightness of HDR sources tone-mapped to SDR, percent: 0 = BT.2446-A as specified, 100 (default) exposes HDR diffuse white to SDR white like a studio SDR grade, up to 200; adjust at runtime with 'h'/'H'", "percent" },
    { "fsr_fg",             OPT_TYPE_BOOL,  OPT_EXPERT, { &fsr_fg }, "frame generation via NVIDIA hardware optical flow, on by default (-nofsr_fg disables); toggle at runtime with 'g' (remembered across runs)" },
    { "dlss_fg",            OPT_TYPE_BOOL,  OPT_EXPERT, { &dlss_fg }, "generate the in-between frames with DLSS-G (NVIDIA frame generation) instead of the block-grid optical-flow warp. It reuses the flow field this player already computes as its motion vectors, so there is nothing extra to set up beyond nvngx_dlssg.dll beside ffplay.exe, on top of what -dlss_nr needs (RTX 50 series, hardware decoding). Only the midpoint of a frame pair comes from it, so 3X/4X still warps the other phases; cycle the engines at runtime with 'r' (remembered across runs)" },
    { "rife",               OPT_TYPE_BOOL,  OPT_EXPERT, { &fsr_rife }, "start with RIFE (per-pixel, ncnn+Vulkan) as the frame-generation engine instead of the block-grid optical flow; off by default (optical flow), remembered per session; RIFE still loads so 'r' toggles it at runtime" },
    { "fg_mult",            OPT_TYPE_INT,   OPT_EXPERT, { &fg_mult }, "frame generation factor: 2, 3 or 4 (source x2/x3/x4, capped by display refresh); pick at runtime from the right-click menu", "N" },
    { "lada",               OPT_TYPE_BOOL,           0, { &lada }, "real-time mosaic (JAV) restoration via the lada sidecar; off by default, toggle at runtime with 'L'" },
    { "lada_home",          OPT_TYPE_STRING, OPT_EXPERT, { &lada_home }, "path to the lada project root (contains .venv and lada_sidecar.py)", "dir" },
    { "jasna_home",         OPT_TYPE_STRING, OPT_EXPERT, { &jasna_home }, "path to the jasna source checkout (contains .venv and model_weights)", "dir" },
    { "dlss_nr",            OPT_TYPE_BOOL,  OPT_EXPERT, { &dlss_nr }, "DLSS 5 neural rendering: resynthesise detail a low-bitrate encode threw away; default is on up to ~1080p and off above (-dlss_nr forces it on at any size, -nodlss_nr off). Needs an RTX 50 series GPU, hardware decoding, and nvngx_dlssnr.dll beside ffplay.exe; toggle at runtime with 'n' or shift+'d' (remembered across runs)" },
    { "vsr",                OPT_TYPE_BOOL,  OPT_EXPERT, { &vsr }, "NVIDIA RTX Video Super Resolution: the D3D11 VideoProcessor that already does the colour conversion renders the frame at 2x through NVIDIA's model, and the FSR passes take it from there. On by default for sources up to 1080p; above that the source already has the detail and 2x would mean 8K slot textures, so it is refused and -vsr does not override that. -novsr turns it off. Needs an RTX card, a recent driver and hardware decoding; toggle at runtime with 'u' (remembered across runs)" },
    { "saturation",         OPT_TYPE_FLOAT, OPT_EXPERT, { &saturation }, "colour intensity, 0 to 2: 1 leaves the picture alone (default), 0 is greyscale, 1.2 or so lifts a flat-looking transfer. Luma-preserving, so it moves colour without moving brightness; 'k' steps it at runtime and shift+'k' steps back (remembered across runs)", "factor" },
    { "vsr_scale",          OPT_TYPE_INT,   OPT_EXPERT, { &vsr_scale }, "how far RTX Video Super Resolution upscales, 2 to 4 (default 2). Capped per source so the VideoProcessor never outputs more than 4K, which leaves a small source free to take the whole factor while 1080p settles at 2x by itself; every slot texture grows with it. Shift+'u' steps it at runtime (remembered across runs)", "factor" },
    { "install",            OPT_TYPE_BOOL,  OPT_EXPERT, { &install_assoc }, "register .mp4/.mkv file associations for the current user and exit" },
    { "uninstall",          OPT_TYPE_BOOL,  OPT_EXPERT, { &uninstall_assoc }, "remove the .mp4/.mkv file associations and exit" },
    { NULL, },
};

static void show_usage(void)
{
    av_log(NULL, AV_LOG_INFO, "Simple media player\n");
    av_log(NULL, AV_LOG_INFO, "usage: %s [options] input_file\n", program_name);
    av_log(NULL, AV_LOG_INFO, "\n");
}

void show_help_default(const char *opt, const char *arg)
{
    av_log_set_callback(log_callback_help);
    show_usage();
    show_help_options(options, "Main options:", 0, OPT_EXPERT);
    show_help_options(options, "Advanced options:", OPT_EXPERT, 0);
    printf("\n");
    show_help_children(avcodec_get_class(), AV_OPT_FLAG_DECODING_PARAM);
    show_help_children(avformat_get_class(), AV_OPT_FLAG_DECODING_PARAM);
    show_help_children(avfilter_get_class(), AV_OPT_FLAG_FILTERING_PARAM);
    printf("\nWhile playing:\n"
           "q, ESC              quit\n"
           "f                   toggle full screen\n"
           "p, SPC              pause\n"
           "m                   toggle mute\n"
           "9, 0                decrease and increase volume respectively\n"
           "/, *                decrease and increase volume respectively\n"
           "a                   cycle audio channel in the current program\n"
           "v                   cycle video channel\n"
           "t                   cycle subtitle channel in the current program\n"
           "c                   cycle program\n"
           "w                   cycle video filters or show modes\n"
           "s                   activate frame-step mode\n"
           "x                   toggle FSR upscaling\n"
           "+, -                increase and decrease FSR sharpness respectively\n"
           "d                   toggle FSR noise/grain-aware sharpening (denoise)\n"
           "g                   toggle 2x frame generation (NVIDIA optical flow)\n"
           "r                   switch frame-generation engine (RIFE / optical flow)\n"
           "shift+d             toggle DLSS neural rendering (also in the right-click 영상 효과 menu)\n"
           "n, shift+n          cycle DLSS neural rendering strength (off, 35, 60, 100%%)\n"
           "h, shift+h          increase and decrease the brightness of HDR tone-mapped to SDR\n"
           "tab                 toggle the status overlay (FPS, FSR, sharpness, denoise, FG, DLSS)\n"
           "1, 2, 3, 4          scale window to 0.5x, 1x, 1.5x, 2x of the video size\n"
           "left/right          seek backward/forward by 10 seconds or a custom interval if -seek_interval is set\n"
           "down/up             decrease and increase volume respectively\n"
           "page down/page up   seek to previous/next chapter or backward/forward 10 minutes if no chapters\n"
           "right mouse click   seek to percentage in file corresponding to fraction of width\n"
           "left double-click   toggle full screen\n"
           );
}

/* Nonzero if the input carries a real video stream (a cover picture does not
 * count). RIFE's Vulkan device has to be created before SDL_CreateRenderer,
 * i.e. before the file is opened for playback, so peek at it here to avoid
 * spending ~1 s loading the model for a music file that will never generate
 * a frame. Unknown/unopenable inputs answer "yes", leaving RIFE available. */
static int input_has_video(const char *filename)
{
    AVFormatContext *ic = NULL;
    int has = 0;

    if (!filename || avformat_open_input(&ic, filename, NULL, NULL) < 0)
        return 1;
    if (avformat_find_stream_info(ic, NULL) >= 0) {
        for (unsigned i = 0; i < ic->nb_streams; i++) {
            const AVStream *st = ic->streams[i];

            if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
                has = 1;
                break;
            }
        }
    } else {
        has = 1;                        /* could not probe: assume video */
    }
    avformat_close_input(&ic);
    return has;
}

/* Called from the main */
int main(int argc, char **argv)
{
    int flags, ret;
    VideoState *is;

    fsr_detach_console();
    init_dynload();

    av_log_set_flags(AV_LOG_SKIP_REPEATED);
    parse_loglevel(argc, argv, options);
    load_settings(); /* remembered window size/volume; CLI options override */
    lada = lada_default_on(); /* ffplay_lada.exe defaults lada ON; -nolada overrides */

    /* register all codecs, demux and protocols */
#if CONFIG_AVDEVICE
    avdevice_register_all();
#endif
    avformat_network_init();

    signal(SIGINT , sigterm_handler); /* Interrupt (ANSI).    */
    signal(SIGTERM, sigterm_handler); /* Termination (ANSI).  */

    show_banner(argc, argv, options);

    ret = parse_options(NULL, argc, argv, options, opt_input_file);
    if (ret < 0)
        exit(ret == AVERROR_EXIT ? 0 : 1);

    lada_set_engine(1, jasna_home);   /* jasna is the only restoration engine */

    if (install_assoc || uninstall_assoc) {
        if (fsr_register_associations(install_assoc) == 0) {
            av_log(NULL, AV_LOG_INFO, install_assoc ?
                   "ffplay registered for .mp4/.mkv files (current user); "
                   "pick it via \"Open with\" if another player is the default\n" :
                   "ffplay file associations removed\n");
            exit(0);
        }
        av_log(NULL, AV_LOG_ERROR, "updating file associations failed\n");
        exit(1);
    }

    /* Single instance: if a player is already running, hand it this file and
     * exit so the click reuses the open window instead of spawning another. */
    if (!display_disable && !fsr_single_instance_begin()) {
        if (input_filename && fsr_single_instance_forward(input_filename) == 0)
            exit(0);
        /* primary not reachable (still starting?): fall through and run
         * normally rather than dropping the file. */
    }

    if (!input_filename && display_disable) {
        show_usage();
        av_log(NULL, AV_LOG_FATAL, "An input file must be specified\n");
        av_log(NULL, AV_LOG_FATAL,
               "Use -h to get full help or, even better, run 'man %s'\n", program_name);
        exit(1);
    }

    if (display_disable) {
        video_disable = 1;
    }
    flags = SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER;
    if (audio_disable)
        flags &= ~SDL_INIT_AUDIO;
    if (display_disable)
        flags &= ~SDL_INIT_VIDEO;
    if (SDL_Init (flags)) {
        av_log(NULL, AV_LOG_FATAL, "Could not initialize SDL - %s\n", SDL_GetError());
        av_log(NULL, AV_LOG_FATAL, "(Did you set the DISPLAY variable?)\n");
        exit(1);
    }

    SDL_EventState(SDL_SYSWMEVENT, SDL_IGNORE);
    SDL_EventState(SDL_USEREVENT, SDL_IGNORE);

    if (!display_disable) {
        int flags = SDL_WINDOW_HIDDEN;
        if (alwaysontop)
#if SDL_VERSION_ATLEAST(2,0,5)
            flags |= SDL_WINDOW_ALWAYS_ON_TOP;
#else
            av_log(NULL, AV_LOG_WARNING, "Your SDL version doesn't support SDL_WINDOW_ALWAYS_ON_TOP. Feature will be inactive.\n");
#endif
        /* resizable even when borderless: maximize and the edge resize
         * hit-test need WS_THICKFRAME/WS_MAXIMIZEBOX on Windows, which SDL
         * only applies to borderless windows with these hints set */
        SDL_SetHint("SDL_BORDERLESS_WINDOWED_STYLE", "1");
        SDL_SetHint("SDL_BORDERLESS_RESIZABLE_STYLE", "1");
        flags |= SDL_WINDOW_RESIZABLE;
        if (borderless)
            flags |= SDL_WINDOW_BORDERLESS;

#ifdef SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR
        SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
        if (enable_vulkan) {
            vk_renderer = vk_get_renderer();
            if (vk_renderer) {
#if SDL_VERSION_ATLEAST(2, 0, 6)
                flags |= SDL_WINDOW_VULKAN;
#endif
            } else {
                av_log(NULL, AV_LOG_WARNING, "Doesn't support vulkan renderer, fallback to SDL renderer\n");
                enable_vulkan = 0;
            }
        }
        window = SDL_CreateWindow(program_name, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, default_width, default_height, flags);
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
        if (!window) {
            av_log(NULL, AV_LOG_FATAL, "Failed to create window: %s", SDL_GetError());
            do_exit(NULL);
        }

        if (vk_renderer) {
            AVDictionary *dict = NULL;

            if (vulkan_params) {
                int ret = av_dict_parse_string(&dict, vulkan_params, "=", ":", 0);
                if (ret < 0) {
                    av_log(NULL, AV_LOG_FATAL, "Failed to parse, %s\n", vulkan_params);
                    do_exit(NULL);
                }
            }
            ret = vk_renderer_create(vk_renderer, window, dict);
            av_dict_free(&dict);
            if (ret < 0) {
                av_log(NULL, AV_LOG_FATAL, "Failed to create vulkan renderer, %s\n", av_err2str(ret));
                do_exit(NULL);
            }
        } else {
            /* The 360 viewer, neural rendering and VSR are all passes in
             * the same GL pipeline, so each needs the opengl driver just as
             * much as FSR: asking for it only for fsr left a -nofsr run on
             * direct3d, where the pipeline cannot come up at all and the raw
             * frame was shown instead. That silently killed -vr360, and
             * -dlss_nr and -vsr with it - the two the user is most likely to
             * pair with -nofsr, since they are the reason to turn the
             * upscaler off and keep the rest. */
            if (fsr || vr360 || dlss_nr || vsr)
                SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengl");
            /* Before the renderer: ncnn's Vulkan device must exist first or
             * the SDL OpenGL renderer is left broken (see fsr_rife_boot), and
             * it can only be brought up here - not later. So boot RIFE for any
             * video input regardless of which engine starts active, so the 'r'
             * hotkey can switch to it; skip only for audio-only input, where
             * frame generation never runs and the model load would be wasted. */
            /* RIFE's Vulkan device + model load costs ~0.6s and must run before
             * the renderer (it cannot be brought up later). Only pay it when
             * RIFE is the chosen engine (-rife or the remembered fg_rife=1);
             * with the default optical-flow engine, skip it entirely for a fast
             * start. Starting from FLOW, 'r' therefore takes effect next launch. */
            if (!fsr_rife) {
                /* FLOW engine: no RIFE boot */
            } else if (!input_has_video(input_filename)) {
                av_log(NULL, AV_LOG_INFO,
                       "RIFE: audio-only input, skipping the model load\n");
                fsr_rife = 0;
            } else if (fsr_rife_boot() < 0) {
                av_log(NULL, AV_LOG_WARNING,
                       "RIFE: unavailable, using optical-flow frame generation\n");
                fsr_rife = 0;
            } else {
                rife_booted = 1;
            }
            renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
            if (!renderer) {
                av_log(NULL, AV_LOG_WARNING, "Failed to initialize a hardware accelerated renderer: %s\n", SDL_GetError());
                renderer = SDL_CreateRenderer(window, -1, 0);
            }
            if (renderer) {
                if (!SDL_GetRendererInfo(renderer, &renderer_info))
                    av_log(NULL, AV_LOG_VERBOSE, "Initialized %s renderer.\n", renderer_info.name);
            }
            if (!renderer || !renderer_info.num_texture_formats) {
                av_log(NULL, AV_LOG_FATAL, "Failed to create window or renderer: %s", SDL_GetError());
                do_exit(NULL);
            }
            fsr_timer_init();
            ui_init(renderer);
            ui_set_window(window, input_filename ? input_filename : program_name);
            /* vr360, neural rendering and VSR count as much as fsr here:
             * each is a pass inside this same pipeline, and without them a
             * -nofsr run used to fall back to copy-back and quietly show the
             * raw frame. Mirrors the render-driver hint above; keep the two
             * conditions identical, or the driver is asked for and the
             * pipeline then never built (or the reverse). */
            if (fsr || vr360 || dlss_nr || vsr)
                ensure_gl_pipeline();
            fsr_set_denoise(renderer, fsr_denoise);
            hdr_bright = av_clip(hdr_bright, 0, 200);
            fsr_set_hdr_brightness(hdr_bright / 100.0f);
            if (fsr_fg && fsr_fg_boot() < 0)
                av_log(NULL, AV_LOG_WARNING,
                       "FG: hardware optical flow unavailable, frame generation disabled\n");
            /* RIFE loads lazily on the first generated frame; if its model or
             * Vulkan is missing the optical-flow warp just keeps being used. */
            fsr_rife_set(fsr_rife);
            fsr_fg_nv_set(dlss_fg);
            /* Neural rendering comes up with the first hardware frame, so
             * this only records the preference. */
            fsr_nr_set_strength(DLSS_NR_STRENGTH / 100.0f);
            fsr_nr_set(dlss_nr);
            vsr_scale = av_clip(vsr_scale, 2, 4);
            saturation = av_clipf(saturation, 0.0f, 2.0f);
            fsr_set_saturation(saturation);
            fsr_vsr_set_scale(vsr_scale);
            fsr_vsr_set(vsr);
            vr360_proj = av_clip(vr360_proj, 0, FSR_VR_PROJ_N - 1);
            fsr_sphere_set_proj(vr360_proj);
            update_fg_refresh();
            if (lada && input_filename) {
                if (lada_start(input_filename, lada_home, "cuda") < 0)
                    av_log(NULL, AV_LOG_WARNING,
                           "lada: sidecar unavailable, mosaic restoration disabled\n");
                else
                    lada_set_enabled(1);
            }
        }
        /* Tag this window as the primary and start receiving forwarded files
         * from later launches (single-instance). */
        if (window)
            fsr_single_instance_setup(window);
    }

    /* Hardware decoding by default on Windows; explicit -hwaccel (or 'none')
     * and the vulkan renderer keep their own configuration. */
    if (!hwaccel && !enable_vulkan)
        hwaccel = "d3d11va";

    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);

    /* started without a file: empty window until one is opened/dropped */
    if (!input_filename)
        input_filename = wait_for_input_file();
#if 0 /* disabled: the intermediate 640x480 stage was more distracting than
       * the wait; the window now first appears at the video size */
    else if (window && renderer) {
        /* Immediate feedback for double-click launches: show the window
         * and paint it black right away (an unpainted window flashes its
         * outline/leftover pixels); it is resized on the first frame. */
        SDL_ShowWindow(window);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        SDL_RenderPresent(renderer);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        SDL_RenderPresent(renderer); /* both buffers of the swap chain */
    }
#endif

    is = stream_open(input_filename, file_iformat);
    if (!is) {
        av_log(NULL, AV_LOG_FATAL, "Failed to initialize VideoState!\n");
        do_exit(NULL);
    }

    event_loop(is);

    /* never returns */

    return 0;
}
