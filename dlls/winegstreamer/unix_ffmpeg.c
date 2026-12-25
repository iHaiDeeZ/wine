/*
 * winegstreamer Unix library on FFmpeg
 *
 * WinePS4: the PS4 has no GStreamer. This file gives winegstreamer's PE side (the Media
 * Foundation and DMO decoders, the DirectShow parsers and transforms, the WM reader) the
 * same Unix interface as wg_parser.c and wg_transform.c, on libavformat, libavcodec,
 * libswscale and libswresample. Muxing (wg_muxer) is not implemented.
 *
 * WINEPS4_MEDIA=0 turns it off (no decoders, as before), WINEPS4_MEDIA_LOG=1 writes each
 * parser's and transform's streams, formats and frame counts to stderr.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#ifdef HAVE_FFMPEG
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "winternl.h"
#include "windef.h"
#include "winbase.h"
#include "mferror.h"

#include "unixlib.h"

static NTSTATUS wg_muxer_create(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS wg_muxer_destroy(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS wg_muxer_add_stream(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS wg_muxer_start(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS wg_muxer_push_sample(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS wg_muxer_read_data(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS wg_muxer_finalize(void *args)
{
    return STATUS_NOT_IMPLEMENTED;
}

#ifdef HAVE_FFMPEG

#define MEDIA_MIN(a, b) ((a) < (b) ? (a) : (b))
#define ALIGN_UP(n, a) (((n) + (a) - 1) / (a) * (a))
#define FCC(a, b, c, d) ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) | ((DWORD)(BYTE)(d) << 24))

#define VIDEO_THREADS 4
#define PARSER_IO_SIZE (128 * 1024)
#define STREAM_QUEUE_LIMIT (32u * 1024 * 1024)

static const AVRational time_100ns = {1, 10000000};

/* logging */

static int media_log, media_off;
static pthread_once_t media_once = PTHREAD_ONCE_INIT;

static void media_trace(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void media_trace(const char *format, ...)
{
    char buffer[768];
    va_list args;

    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    fprintf(stderr, "wineps4: media: %s\n", buffer);
}

#define LOG(...) do { if (media_log) media_trace(__VA_ARGS__); } while (0)

static void ffmpeg_log(void *context, int level, const char *format, va_list args)
{
    char buffer[512];
    size_t len;

    if (!media_log || level > AV_LOG_WARNING)
        return;
    vsnprintf(buffer, sizeof(buffer), format, args);
    len = strlen(buffer);
    while (len && (buffer[len - 1] == '\n' || buffer[len - 1] == '\r'))
        buffer[--len] = 0;
    if (len)
        fprintf(stderr, "wineps4: media: ffmpeg: %s\n", buffer);
}

static void media_init_once(void)
{
    const char *env;

    if ((env = getenv("WINEPS4_MEDIA_LOG")))
        media_log = *env && strcmp(env, "0");
    if ((env = getenv("WINEPS4_MEDIA")))
        media_off = !strcmp(env, "0");
    /* FFmpeg's own messages only with the log on */
    av_log_set_callback(ffmpeg_log);
}

static BOOL media_enabled(void)
{
    pthread_once(&media_once, media_init_once);
    return !media_off;
}

/* formats */

static const BYTE base_guid_data4[8] = {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
static const GUID major_audio = {0x73647561, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID major_video = {0x73646976, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID subtype_h264_es = {0x3f40f4f0, 0x5622, 0x4ff8, {0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e}};
static const GUID subtype_mpeg1_packet = {0xe436eb80, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID subtype_mpeg1_payload = {0xe436eb81, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID subtype_mpeg2_video = {0xe06d8026, 0xdb46, 0x11cf, {0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea}};

static BOOL guid_equal(const GUID *a, const GUID *b)
{
    return !memcmp(a, b, sizeof(*a));
}

static BOOL guid_is_base(const GUID *guid)
{
    return guid->Data2 == 0 && guid->Data3 == 0x0010 && !memcmp(guid->Data4, base_guid_data4, sizeof(base_guid_data4));
}

static wg_video_format video_format_from_fourcc(DWORD fourcc)
{
    switch (fourcc)
    {
    case 21: return WG_VIDEO_FORMAT_BGRA;  /* D3DFMT_A8R8G8B8, MFVideoFormat_ARGB32 */
    case 22: return WG_VIDEO_FORMAT_BGRx;  /* D3DFMT_X8R8G8B8, MFVideoFormat_RGB32 */
    case 20: return WG_VIDEO_FORMAT_BGR;   /* D3DFMT_R8G8B8, MFVideoFormat_RGB24 */
    case 32: return WG_VIDEO_FORMAT_RGBA;  /* D3DFMT_A8B8G8R8, MFVideoFormat_ABGR32 */
    case 24: return WG_VIDEO_FORMAT_RGB15; /* D3DFMT_X1R5G5B5, MFVideoFormat_RGB555 */
    case 23: return WG_VIDEO_FORMAT_RGB16; /* D3DFMT_R5G6B5, MFVideoFormat_RGB565 */
    case FCC('A','Y','U','V'): return WG_VIDEO_FORMAT_AYUV;
    case FCC('I','4','2','0'):
    case FCC('I','Y','U','V'): return WG_VIDEO_FORMAT_I420;
    case FCC('N','V','1','2'): return WG_VIDEO_FORMAT_NV12;
    case FCC('P','0','1','0'): return WG_VIDEO_FORMAT_P010_10LE;
    case FCC('U','Y','V','Y'): return WG_VIDEO_FORMAT_UYVY;
    case FCC('Y','U','Y','2'): return WG_VIDEO_FORMAT_YUY2;
    case FCC('Y','V','1','2'): return WG_VIDEO_FORMAT_YV12;
    case FCC('Y','V','Y','U'): return WG_VIDEO_FORMAT_YVYU;
    }
    return WG_VIDEO_FORMAT_UNKNOWN;
}

static enum AVPixelFormat video_format_to_av(wg_video_format format)
{
    switch (format)
    {
    case WG_VIDEO_FORMAT_BGRA: return AV_PIX_FMT_BGRA;
    case WG_VIDEO_FORMAT_BGRx: return AV_PIX_FMT_BGR0;
    case WG_VIDEO_FORMAT_BGR: return AV_PIX_FMT_BGR24;
    case WG_VIDEO_FORMAT_RGB15: return AV_PIX_FMT_RGB555LE;
    case WG_VIDEO_FORMAT_RGB16: return AV_PIX_FMT_RGB565LE;
    case WG_VIDEO_FORMAT_RGBA: return AV_PIX_FMT_RGBA;
    case WG_VIDEO_FORMAT_AYUV: return AV_PIX_FMT_VUYA;
    case WG_VIDEO_FORMAT_I420: return AV_PIX_FMT_YUV420P;
    case WG_VIDEO_FORMAT_YV12: return AV_PIX_FMT_YUV420P;
    case WG_VIDEO_FORMAT_NV12: return AV_PIX_FMT_NV12;
    case WG_VIDEO_FORMAT_P010_10LE: return AV_PIX_FMT_P010LE;
    case WG_VIDEO_FORMAT_UYVY: return AV_PIX_FMT_UYVY422;
    case WG_VIDEO_FORMAT_YUY2: return AV_PIX_FMT_YUYV422;
    case WG_VIDEO_FORMAT_YVYU: return AV_PIX_FMT_YVYU422;
    default: return AV_PIX_FMT_NONE;
    }
}

static const char *video_format_name(wg_video_format format)
{
    static const char *const names[] =
    {
        "unknown", "BGRA", "BGRx", "BGR", "RGB15", "RGB16", "RGBA", "AYUV", "I420", "NV12", "P010",
        "UYVY", "YUY2", "YV12", "YVYU", "WMV1", "WMV2", "WMV3", "WMVA", "WVC1",
    };
    return format < ARRAY_SIZE(names) ? names[format] : "?";
}

static const char *audio_format_name(enum AVSampleFormat format, BOOL s24)
{
    if (s24)
        return "S24LE";
    switch (format)
    {
    case AV_SAMPLE_FMT_U8: return "U8";
    case AV_SAMPLE_FMT_S16: return "S16LE";
    case AV_SAMPLE_FMT_S32: return "S32LE";
    case AV_SAMPLE_FMT_FLT: return "F32LE";
    case AV_SAMPLE_FMT_DBL: return "F64LE";
    default: return "?";
    }
}

static BOOL wg_audio_to_av(wg_audio_format format, enum AVSampleFormat *av_format, unsigned int *bytes, BOOL *s24)
{
    *s24 = FALSE;
    switch (format)
    {
    case WG_AUDIO_FORMAT_U8: *av_format = AV_SAMPLE_FMT_U8; *bytes = 1; return TRUE;
    case WG_AUDIO_FORMAT_S16LE: *av_format = AV_SAMPLE_FMT_S16; *bytes = 2; return TRUE;
    case WG_AUDIO_FORMAT_S24LE: *av_format = AV_SAMPLE_FMT_S32; *bytes = 3; *s24 = TRUE; return TRUE;
    case WG_AUDIO_FORMAT_S32LE: *av_format = AV_SAMPLE_FMT_S32; *bytes = 4; return TRUE;
    case WG_AUDIO_FORMAT_F32LE: *av_format = AV_SAMPLE_FMT_FLT; *bytes = 4; return TRUE;
    case WG_AUDIO_FORMAT_F64LE: *av_format = AV_SAMPLE_FMT_DBL; *bytes = 8; return TRUE;
    default: return FALSE;
    }
}

static void set_channel_layout(AVChannelLayout *layout, unsigned int channels, UINT32 mask)
{
    av_channel_layout_uninit(layout);
    if (mask && (unsigned int)__builtin_popcount(mask) == channels && !av_channel_layout_from_mask(layout, mask))
        return;
    av_channel_layout_default(layout, channels);
}

static UINT32 channel_layout_mask(const AVChannelLayout *layout)
{
    AVChannelLayout fallback = {0};

    if (layout->order == AV_CHANNEL_ORDER_NATIVE)
        return layout->u.mask;
    av_channel_layout_default(&fallback, layout->nb_channels);
    return fallback.order == AV_CHANNEL_ORDER_NATIVE ? fallback.u.mask : 0;
}

/* Media Foundation format blocks (wg_media_type) */

struct audio_desc
{
    enum AVCodecID codec;             /* AV_CODEC_ID_NONE: uncompressed */
    BOOL parse;
    enum AVSampleFormat sample_format; /* uncompressed: packed; S32 for 24-bit */
    unsigned int sample_bytes;
    BOOL s24;
    unsigned int channels, rate, channel_mask, block_align, bitrate, depth;
    const BYTE *extra;
    unsigned int extra_size;
    BYTE asc[2];
};

static void aac_default_config(struct audio_desc *desc)
{
    static const unsigned int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    unsigned int index = 4, channels = desc->channels == 8 ? 7 : MEDIA_MIN(desc->channels, 7), i;

    for (i = 0; i < ARRAY_SIZE(rates); ++i)
        if (rates[i] == desc->rate) index = i;
    desc->asc[0] = (2 << 3) | (index >> 1);
    desc->asc[1] = ((index & 1) << 7) | (channels << 3);
    desc->extra = desc->asc;
    desc->extra_size = 2;
}

static BOOL audio_desc_init(struct audio_desc *desc, const void *format, UINT32 size)
{
    const WAVEFORMATEX *wfx = format;
    const BYTE *extra;
    UINT32 extra_size;
    DWORD tag;

    memset(desc, 0, sizeof(*desc));
    desc->sample_format = AV_SAMPLE_FMT_NONE;
    if (!wfx || size < sizeof(*wfx))
        return FALSE;

    tag = wfx->wFormatTag;
    extra = (const BYTE *)(wfx + 1);
    extra_size = MEDIA_MIN(wfx->cbSize, size - sizeof(*wfx));
    if (tag == WAVE_FORMAT_EXTENSIBLE && size >= sizeof(WAVEFORMATEXTENSIBLE))
    {
        const WAVEFORMATEXTENSIBLE *ext = format;

        tag = ext->SubFormat.Data1;
        desc->channel_mask = ext->dwChannelMask;
        extra = (const BYTE *)(ext + 1);
        extra_size = size - sizeof(*ext);
    }

    desc->channels = wfx->nChannels;
    desc->rate = wfx->nSamplesPerSec;
    desc->block_align = wfx->nBlockAlign;
    desc->bitrate = wfx->nAvgBytesPerSec * 8;
    desc->depth = wfx->wBitsPerSample;
    desc->extra = extra_size ? extra : NULL;
    desc->extra_size = extra_size;

    switch (tag)
    {
    case WAVE_FORMAT_PCM:
        desc->extra = NULL;
        desc->extra_size = 0;
        switch (desc->depth)
        {
        case 8: desc->sample_format = AV_SAMPLE_FMT_U8; desc->sample_bytes = 1; break;
        case 16: desc->sample_format = AV_SAMPLE_FMT_S16; desc->sample_bytes = 2; break;
        case 24: desc->sample_format = AV_SAMPLE_FMT_S32; desc->sample_bytes = 3; desc->s24 = TRUE; break;
        case 32: desc->sample_format = AV_SAMPLE_FMT_S32; desc->sample_bytes = 4; break;
        default: return FALSE;
        }
        return desc->channels && desc->rate;

    case WAVE_FORMAT_IEEE_FLOAT:
        desc->extra = NULL;
        desc->extra_size = 0;
        switch (desc->depth)
        {
        case 32: desc->sample_format = AV_SAMPLE_FMT_FLT; desc->sample_bytes = 4; break;
        case 64: desc->sample_format = AV_SAMPLE_FMT_DBL; desc->sample_bytes = 8; break;
        default: return FALSE;
        }
        return desc->channels && desc->rate;

    case WAVE_FORMAT_MPEG:
    {
        const MPEG1WAVEFORMAT *mpeg = format;

        desc->codec = AV_CODEC_ID_MP2;
        if (size >= sizeof(*mpeg))
        {
            if (mpeg->fwHeadLayer & ACM_MPEG_LAYER1) desc->codec = AV_CODEC_ID_MP1;
            else if (mpeg->fwHeadLayer & ACM_MPEG_LAYER3) desc->codec = AV_CODEC_ID_MP3;
        }
        desc->extra = NULL;
        desc->extra_size = 0;
        desc->parse = TRUE;
        return TRUE;
    }

    case WAVE_FORMAT_MPEGLAYER3:
        desc->codec = AV_CODEC_ID_MP3;
        desc->extra = NULL;
        desc->extra_size = 0;
        desc->parse = TRUE;
        return TRUE;

    case WAVE_FORMAT_MPEG_HEAAC:
    {
        const HEAACWAVEINFO *info = format;

        if (size < sizeof(*info))
            return FALSE;
        desc->codec = AV_CODEC_ID_AAC;
        desc->extra = size > sizeof(*info) ? (const BYTE *)format + sizeof(*info) : NULL;
        desc->extra_size = size - sizeof(*info);
        switch (info->wPayloadType)
        {
        case 0:
            if (!desc->extra_size)
                aac_default_config(desc);
            return TRUE;
        case 1:
            desc->extra = NULL;
            desc->extra_size = 0;
            desc->parse = TRUE;
            return TRUE;
        default:
            return FALSE;
        }
    }

    case WAVE_FORMAT_MPEG_ADTS_AAC:
        desc->codec = AV_CODEC_ID_AAC;
        desc->extra = NULL;
        desc->extra_size = 0;
        desc->parse = TRUE;
        return TRUE;

    case WAVE_FORMAT_RAW_AAC1:
        desc->codec = AV_CODEC_ID_AAC;
        if (!desc->extra_size)
            aac_default_config(desc);
        return TRUE;

    case WAVE_FORMAT_MSAUDIO1:
        desc->codec = AV_CODEC_ID_WMAV1;
        return TRUE;
    case WAVE_FORMAT_WMAUDIO2:
        desc->codec = AV_CODEC_ID_WMAV2;
        return TRUE;
    case WAVE_FORMAT_WMAUDIO3:
        desc->codec = AV_CODEC_ID_WMAPRO;
        return TRUE;
    }

    return FALSE;
}

struct video_desc
{
    enum AVCodecID codec;   /* AV_CODEC_ID_NONE: uncompressed */
    BOOL parse;
    wg_video_format raw;
    unsigned int width, height;          /* frame size */
    unsigned int pic_width, pic_height;  /* picture (aperture) */
    BOOL flip;                           /* bottom-up */
    AVRational fps, par;
    const BYTE *extra;
    unsigned int extra_size;
};

static enum AVCodecID video_codec_from_subtype(const GUID *subtype, BOOL *parse)
{
    *parse = FALSE;
    if (guid_equal(subtype, &subtype_h264_es))
    {
        *parse = TRUE;
        return AV_CODEC_ID_H264;
    }
    if (guid_equal(subtype, &subtype_mpeg1_payload) || guid_equal(subtype, &subtype_mpeg1_packet))
    {
        *parse = TRUE;
        return AV_CODEC_ID_MPEG1VIDEO;
    }
    if (guid_equal(subtype, &subtype_mpeg2_video))
    {
        *parse = TRUE;
        return AV_CODEC_ID_MPEG2VIDEO;
    }
    if (!guid_is_base(subtype))
        return AV_CODEC_ID_NONE;

    switch (subtype->Data1)
    {
    case FCC('H','2','6','4'):
    case FCC('h','2','6','4'):
    case FCC('X','2','6','4'):
    case FCC('x','2','6','4'):
        *parse = TRUE; /* Annex B in any chunks, as h264parse took it */
        return AV_CODEC_ID_H264;
    case FCC('A','V','C','1'):
    case FCC('a','v','c','1'):
        return AV_CODEC_ID_H264;
    case FCC('H','E','V','C'):
    case FCC('H','2','6','5'):
        *parse = TRUE;
        return AV_CODEC_ID_HEVC;
    case FCC('h','e','v','1'):
    case FCC('h','v','c','1'):
        return AV_CODEC_ID_HEVC;
    case FCC('W','M','V','1'):
        return AV_CODEC_ID_WMV1;
    case FCC('W','M','V','2'):
        return AV_CODEC_ID_WMV2;
    case FCC('W','M','V','3'):
        return AV_CODEC_ID_WMV3;
    case FCC('W','M','V','A'):
    case FCC('W','V','C','1'):
        return AV_CODEC_ID_VC1;
    case FCC('M','P','4','V'):
    case FCC('m','p','4','v'):
    case FCC('M','4','S','2'):
    case FCC('M','P','4','S'):
    case FCC('X','V','I','D'):
    case FCC('x','v','i','d'):
    case FCC('D','I','V','X'):
    case FCC('D','X','5','0'):
    case FCC('F','M','P','4'):
        return AV_CODEC_ID_MPEG4;
    case FCC('M','P','G','1'):
        *parse = TRUE;
        return AV_CODEC_ID_MPEG1VIDEO;
    case FCC('M','P','G','2'):
        *parse = TRUE;
        return AV_CODEC_ID_MPEG2VIDEO;
    case FCC('M','J','P','G'):
        return AV_CODEC_ID_MJPEG;
    case FCC('V','P','8','0'):
        return AV_CODEC_ID_VP8;
    }
    return AV_CODEC_ID_NONE;
}

static BOOL is_annexb(const BYTE *data, unsigned int size)
{
    return (size >= 3 && !data[0] && !data[1] && data[2] == 1)
            || (size >= 4 && !data[0] && !data[1] && !data[2] && data[3] == 1);
}

static BOOL video_desc_init(struct video_desc *desc, const void *format, UINT32 size)
{
    const MFVIDEOFORMAT *video = format;
    const MFVideoArea *aperture;

    memset(desc, 0, sizeof(*desc));
    if (!video || size < sizeof(*video))
        return FALSE;

    desc->width = video->videoInfo.dwWidth;
    desc->height = video->videoInfo.dwHeight;
    desc->pic_width = desc->width;
    desc->pic_height = desc->height;
    aperture = &video->videoInfo.MinimumDisplayAperture;
    if (aperture->Area.cx > 0 && aperture->Area.cy > 0)
    {
        desc->pic_width = MEDIA_MIN((unsigned int)aperture->Area.cx, desc->width ? desc->width : ~0u);
        desc->pic_height = MEDIA_MIN((unsigned int)aperture->Area.cy, desc->height ? desc->height : ~0u);
    }
    desc->flip = !!(video->videoInfo.VideoFlags & MFVideoFlag_BottomUpLinearRep);
    desc->fps.num = video->videoInfo.FramesPerSecond.Numerator;
    desc->fps.den = video->videoInfo.FramesPerSecond.Denominator;
    desc->par.num = video->videoInfo.PixelAspectRatio.Numerator;
    desc->par.den = video->videoInfo.PixelAspectRatio.Denominator;

    if (guid_is_base(&video->guidFormat)
            && (desc->raw = video_format_from_fourcc(video->guidFormat.Data1)))
        return TRUE;

    if (!(desc->codec = video_codec_from_subtype(&video->guidFormat, &desc->parse)))
        return FALSE;

    if (guid_equal(&video->guidFormat, &subtype_mpeg1_payload) || guid_equal(&video->guidFormat, &subtype_mpeg1_packet)
            || guid_equal(&video->guidFormat, &subtype_mpeg2_video))
    {
        const struct mpeg_video_format *mpeg = format;

        if (size >= sizeof(*mpeg) && mpeg->sequence_header_count)
        {
            desc->extra = mpeg->sequence_header;
            desc->extra_size = MEDIA_MIN(mpeg->sequence_header_count, size - sizeof(*mpeg));
        }
    }
    else if (video->dwSize > sizeof(*video) && size > sizeof(*video))
    {
        desc->extra = (const BYTE *)(video + 1);
        desc->extra_size = MEDIA_MIN(video->dwSize, size) - sizeof(*video);
    }

    /* MFVideoFormat_H264 is an Annex B stream; avcC user data would make
     * libavcodec expect length-prefixed NAL units. */
    if (desc->codec == AV_CODEC_ID_H264 && desc->extra && !is_annexb(desc->extra, desc->extra_size)
            && video->guidFormat.Data1 != FCC('A','V','C','1') && video->guidFormat.Data1 != FCC('a','v','c','1'))
    {
        desc->extra = NULL;
        desc->extra_size = 0;
    }
    return TRUE;
}

/* raw video layouts, as GStreamer's defaults and Wine's PE side expect them */

struct video_layout
{
    unsigned int planes;
    unsigned int stride[3];
    unsigned int offset[3];
    unsigned int rows[3];
    unsigned int size;
};

static BOOL video_layout_init(struct video_layout *layout, wg_video_format format,
        unsigned int width, unsigned int height, BOOL nv12_stride2)
{
    unsigned int height2 = ALIGN_UP(height, 2);

    memset(layout, 0, sizeof(*layout));
    if (!width || !height)
        return FALSE;
    layout->planes = 1;
    layout->rows[0] = height;

    switch (format)
    {
    case WG_VIDEO_FORMAT_BGRA:
    case WG_VIDEO_FORMAT_BGRx:
    case WG_VIDEO_FORMAT_RGBA:
    case WG_VIDEO_FORMAT_AYUV:
        layout->stride[0] = width * 4;
        break;
    case WG_VIDEO_FORMAT_BGR:
        layout->stride[0] = ALIGN_UP(width * 3, 4);
        break;
    case WG_VIDEO_FORMAT_RGB15:
    case WG_VIDEO_FORMAT_RGB16:
        layout->stride[0] = ALIGN_UP(width * 2, 4);
        break;
    case WG_VIDEO_FORMAT_UYVY:
    case WG_VIDEO_FORMAT_YUY2:
    case WG_VIDEO_FORMAT_YVYU:
        layout->stride[0] = ALIGN_UP(ALIGN_UP(width, 2) * 2, 4);
        break;
    case WG_VIDEO_FORMAT_I420:
    case WG_VIDEO_FORMAT_YV12:
        layout->planes = 3;
        layout->stride[0] = ALIGN_UP(width, 4);
        layout->stride[1] = layout->stride[2] = ALIGN_UP(ALIGN_UP(width, 2) / 2, 4);
        layout->rows[1] = layout->rows[2] = height2 / 2;
        layout->offset[1] = layout->stride[0] * height2;
        layout->offset[2] = layout->offset[1] + layout->stride[1] * (height2 / 2);
        layout->size = layout->offset[2] + layout->stride[2] * (height2 / 2);
        return TRUE;
    case WG_VIDEO_FORMAT_NV12:
    case WG_VIDEO_FORMAT_P010_10LE:
        layout->planes = 2;
        if (format == WG_VIDEO_FORMAT_P010_10LE)
            layout->stride[0] = ALIGN_UP(width * 2, 4);
        else
            layout->stride[0] = nv12_stride2 ? ALIGN_UP(width, 2) : ALIGN_UP(width, 4);
        layout->stride[1] = layout->stride[0];
        layout->rows[1] = height2 / 2;
        layout->offset[1] = layout->stride[0] * height2;
        layout->size = layout->offset[1] + layout->stride[1] * (height2 / 2);
        return TRUE;
    default:
        return FALSE;
    }

    layout->size = layout->stride[0] * height;
    return TRUE;
}

static unsigned int plane_bytes(wg_video_format format, unsigned int plane, unsigned int width)
{
    switch (format)
    {
    case WG_VIDEO_FORMAT_BGRA:
    case WG_VIDEO_FORMAT_BGRx:
    case WG_VIDEO_FORMAT_RGBA:
    case WG_VIDEO_FORMAT_AYUV: return width * 4;
    case WG_VIDEO_FORMAT_BGR: return width * 3;
    case WG_VIDEO_FORMAT_RGB15:
    case WG_VIDEO_FORMAT_RGB16: return width * 2;
    case WG_VIDEO_FORMAT_UYVY:
    case WG_VIDEO_FORMAT_YUY2:
    case WG_VIDEO_FORMAT_YVYU: return ALIGN_UP(width, 2) * 2;
    case WG_VIDEO_FORMAT_I420:
    case WG_VIDEO_FORMAT_YV12: return plane ? (width + 1) / 2 : width;
    case WG_VIDEO_FORMAT_NV12: return plane ? ALIGN_UP(width, 2) : width;
    case WG_VIDEO_FORMAT_P010_10LE: return plane ? ALIGN_UP(width, 2) * 2 : width * 2;
    default: return 0;
    }
}

static unsigned int plane_rows(wg_video_format format, unsigned int plane, unsigned int height)
{
    if (plane && (format == WG_VIDEO_FORMAT_I420 || format == WG_VIDEO_FORMAT_YV12
            || format == WG_VIDEO_FORMAT_NV12 || format == WG_VIDEO_FORMAT_P010_10LE))
        return (height + 1) / 2;
    return height;
}

static unsigned int plane_black(wg_video_format format, unsigned int plane, BYTE *pattern)
{
    switch (format)
    {
    case WG_VIDEO_FORMAT_BGRA:
    case WG_VIDEO_FORMAT_RGBA:
        pattern[0] = pattern[1] = pattern[2] = 0; pattern[3] = 0xff;
        return 4;
    case WG_VIDEO_FORMAT_AYUV: /* V, U, Y, A */
        pattern[0] = pattern[1] = 128; pattern[2] = 16; pattern[3] = 0xff;
        return 4;
    case WG_VIDEO_FORMAT_I420:
    case WG_VIDEO_FORMAT_YV12:
    case WG_VIDEO_FORMAT_NV12:
        pattern[0] = plane ? 128 : 16;
        return 1;
    case WG_VIDEO_FORMAT_P010_10LE:
        pattern[0] = 0; pattern[1] = plane ? 0x80 : 0x10;
        return 2;
    case WG_VIDEO_FORMAT_YUY2:
    case WG_VIDEO_FORMAT_YVYU:
        pattern[0] = 16; pattern[1] = 128;
        return 2;
    case WG_VIDEO_FORMAT_UYVY:
        pattern[0] = 128; pattern[1] = 16;
        return 2;
    default:
        pattern[0] = 0;
        return 1;
    }
}

static void fill_pattern(BYTE *dst, unsigned int size, const BYTE *pattern, unsigned int len)
{
    unsigned int i;

    if (len == 1)
    {
        memset(dst, pattern[0], size);
        return;
    }
    for (i = 0; i < size; ++i)
        dst[i] = pattern[i % len];
}

static void fill_padding(BYTE *dst, const struct video_layout *layout, wg_video_format format,
        unsigned int pic_width, unsigned int pic_height, BOOL flip)
{
    unsigned int plane, row;

    for (plane = 0; plane < layout->planes; ++plane)
    {
        unsigned int rows = layout->rows[plane], stride = layout->stride[plane];
        unsigned int pic_rows = MEDIA_MIN(plane_rows(format, plane, pic_height), rows);
        unsigned int pic_bytes = MEDIA_MIN(plane_bytes(format, plane, pic_width), stride);
        BYTE pattern[4];
        unsigned int len = plane_black(format, plane, pattern);

        for (row = 0; row < rows; ++row)
        {
            BYTE *line = dst + layout->offset[plane] + (size_t)stride * (flip ? rows - 1 - row : row);

            if (row >= pic_rows)
                fill_pattern(line, stride, pattern, len);
            else if (pic_bytes < stride)
                fill_pattern(line + pic_bytes, stride - pic_bytes, pattern, len);
        }
    }
}

struct scaler
{
    struct SwsContext *context;
    struct SwsContext *configured;
    int colorspace, src_range;
    BYTE *room;  /* (v01.57) a picture with room behind it (write_video_frame) */
    size_t room_size;
};

static BOOL pixel_format_is_rgb(enum AVPixelFormat format)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(format);
    return desc && (desc->flags & AV_PIX_FMT_FLAG_RGB);
}

static void scaler_free(struct scaler *scaler)
{
    sws_freeContext(scaler->context);
    free(scaler->room);
    memset(scaler, 0, sizeof(*scaler));
}

/* Write a picture into a raw video buffer of format/width/height: the picture goes top-left
 * (bottom-left in memory when flipped), scaled to pic_width x pic_height, padding black.
 * swscale may write past each row's end, past the last one's too (see write_video_frame). */
static NTSTATUS write_picture(struct scaler *scaler, const AVFrame *src, wg_video_format format,
        unsigned int width, unsigned int height, unsigned int pic_width, unsigned int pic_height,
        BOOL flip, BOOL nv12_stride2, BYTE *dst, UINT32 capacity, UINT32 *size)
{
    enum AVPixelFormat dst_format = video_format_to_av(format);
    struct video_layout layout;
    uint8_t *planes[4] = {0};
    int strides[4] = {0};
    int colorspace, src_range;
    unsigned int i;

    *size = 0;
    if (dst_format == AV_PIX_FMT_NONE || !video_layout_init(&layout, format, width, height, nv12_stride2))
        return STATUS_NOT_SUPPORTED;
    *size = layout.size;
    if (layout.size > capacity)
        return STATUS_BUFFER_TOO_SMALL;
    if (!pic_width || pic_width > width)
        pic_width = width;
    if (!pic_height || pic_height > height)
        pic_height = height;

    for (i = 0; i < layout.planes; ++i)
    {
        planes[i] = dst + layout.offset[i];
        strides[i] = layout.stride[i];
        if (flip)
        {
            planes[i] += (size_t)layout.stride[i] * (layout.rows[i] - 1);
            strides[i] = -strides[i];
        }
    }
    if (format == WG_VIDEO_FORMAT_YV12)
    {
        uint8_t *plane = planes[1];
        int stride = strides[1];
        planes[1] = planes[2];
        strides[1] = strides[2];
        planes[2] = plane;
        strides[2] = stride;
    }

    if (pic_width < width || pic_height < height)
        fill_padding(dst, &layout, format, pic_width, pic_height, flip);

    if (!(scaler->context = sws_getCachedContext(scaler->context, src->width, src->height, src->format,
            pic_width, pic_height, dst_format,
            (src->width == (int)pic_width && src->height == (int)pic_height) ? SWS_POINT : SWS_BILINEAR,
            NULL, NULL, NULL)))
        return STATUS_UNSUCCESSFUL;

    if (src->colorspace == AVCOL_SPC_BT709)
        colorspace = SWS_CS_ITU709;
    else if (src->colorspace == AVCOL_SPC_BT2020_NCL || src->colorspace == AVCOL_SPC_BT2020_CL)
        colorspace = SWS_CS_BT2020;
    else if (src->colorspace == AVCOL_SPC_UNSPECIFIED || src->colorspace == AVCOL_SPC_RGB)
        colorspace = src->height >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    else
        colorspace = SWS_CS_ITU601;
    src_range = src->color_range == AVCOL_RANGE_JPEG || pixel_format_is_rgb(src->format)
            || src->format == AV_PIX_FMT_YUVJ420P || src->format == AV_PIX_FMT_YUVJ422P
            || src->format == AV_PIX_FMT_YUVJ444P;
    if (scaler->configured != scaler->context || scaler->colorspace != colorspace || scaler->src_range != src_range)
    {
        sws_setColorspaceDetails(scaler->context, sws_getCoefficients(colorspace), src_range,
                sws_getCoefficients(colorspace), pixel_format_is_rgb(dst_format), 0, 1 << 16, 1 << 16);
        scaler->configured = scaler->context;
        scaler->colorspace = colorspace;
        scaler->src_range = src_range;
    }

    sws_scale(scaler->context, (const uint8_t *const *)src->data, src->linesize, 0, src->height, planes, strides);
    return STATUS_SUCCESS;
}

static BOOL grow_buffer(BYTE **buffer, size_t *capacity, size_t size);

/* As write_picture, and nothing outside the buffer. (v01.57) swscale writes 16 to 64 pixels at a time: with a width that
 * is no multiple, up to 32 bytes past the last row's end (an 854 wide YUY2 or RGB32 picture's), into whatever is behind
 * the reader's buffer, and over the starts of the rows already written when the picture is flipped. Such a picture is
 * made in a buffer of our own and copied. */
static NTSTATUS write_video_frame(struct scaler *scaler, const AVFrame *src, wg_video_format format,
        unsigned int width, unsigned int height, unsigned int pic_width, unsigned int pic_height,
        BOOL flip, BOOL nv12_stride2, BYTE *dst, UINT32 capacity, UINT32 *size)
{
    struct video_layout layout;
    unsigned int i, y;
    NTSTATUS status;

    if (!(pic_width && pic_width <= width ? pic_width % 64 : width % 64)
            || !video_layout_init(&layout, format, width, height, nv12_stride2) || layout.size > capacity)
        return write_picture(scaler, src, format, width, height, pic_width, pic_height, flip, nv12_stride2, dst,
                capacity, size);

    if (!grow_buffer(&scaler->room, &scaler->room_size, (size_t)layout.size + 256))
        return STATUS_NO_MEMORY;
    if ((status = write_picture(scaler, src, format, width, height, pic_width, pic_height, FALSE, nv12_stride2,
            scaler->room, layout.size, size)))
        return status;
    if (!flip)
    {
        memcpy(dst, scaler->room, layout.size);
        return STATUS_SUCCESS;
    }
    for (i = 0; i < layout.planes; ++i)
        for (y = 0; y < layout.rows[i]; ++y)
            memcpy(dst + layout.offset[i] + (size_t)layout.stride[i] * (layout.rows[i] - 1 - y),
                    scaler->room + layout.offset[i] + (size_t)layout.stride[i] * y, layout.stride[i]);
    return STATUS_SUCCESS;
}

/* audio conversion */

struct audio_out
{
    enum AVSampleFormat format; /* packed; S32 when s24 */
    unsigned int sample_bytes;  /* in the output buffer */
    BOOL s24;
    unsigned int channels, rate, block_align;
    AVChannelLayout layout;
};

static BOOL audio_out_init(struct audio_out *out, enum AVSampleFormat format, unsigned int sample_bytes, BOOL s24,
        unsigned int channels, unsigned int rate, UINT32 mask)
{
    if (format == AV_SAMPLE_FMT_NONE || !channels || !rate || !sample_bytes)
        return FALSE;
    out->format = format;
    out->sample_bytes = sample_bytes;
    out->s24 = s24;
    out->channels = channels;
    out->rate = rate;
    out->block_align = sample_bytes * channels;
    set_channel_layout(&out->layout, channels, mask);
    return TRUE;
}

struct audio_conv
{
    SwrContext *swr;
    int in_format, in_rate, out_format, out_rate;
    AVChannelLayout in_layout, out_layout;
};

static void audio_conv_reset(struct audio_conv *conv)
{
    swr_free(&conv->swr);
    av_channel_layout_uninit(&conv->in_layout);
    av_channel_layout_uninit(&conv->out_layout);
}

static void pack_s24(BYTE *data, size_t count)
{
    const BYTE *src = data;
    BYTE *dst = data;
    size_t i;

    for (i = 0; i < count; ++i, src += 4, dst += 3)
    {
        dst[0] = src[1];
        dst[1] = src[2];
        dst[2] = src[3];
    }
}

static BOOL grow_buffer(BYTE **buffer, size_t *capacity, size_t size)
{
    BYTE *new_buffer;

    if (size <= *capacity)
        return TRUE;
    size = MEDIA_MIN((size_t)UINT_MAX, size + size / 4 + 4096);
    if (!(new_buffer = realloc(*buffer, size)))
        return FALSE;
    *buffer = new_buffer;
    *capacity = size;
    return TRUE;
}

/* Converts a decoded audio frame into *buffer; returns the sample frames written. */
static int convert_audio(struct audio_conv *conv, const struct audio_out *out, const AVFrame *frame,
        BYTE **buffer, size_t *capacity)
{
    enum AVSampleFormat out_format = out->s24 ? AV_SAMPLE_FMT_S32 : out->format;
    AVChannelLayout in_layout = {0};
    uint8_t *dst;
    int max_samples, count;

    if (!frame->nb_samples || !frame->sample_rate)
        return 0;
    if (frame->ch_layout.nb_channels && frame->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC)
        av_channel_layout_copy(&in_layout, &frame->ch_layout);
    else
        av_channel_layout_default(&in_layout, frame->ch_layout.nb_channels ? frame->ch_layout.nb_channels : 2);

    if (!conv->swr || conv->in_format != frame->format || conv->in_rate != frame->sample_rate
            || av_channel_layout_compare(&conv->in_layout, &in_layout)
            || conv->out_format != out_format || conv->out_rate != (int)out->rate
            || av_channel_layout_compare(&conv->out_layout, &out->layout))
    {
        audio_conv_reset(conv);
        if (swr_alloc_set_opts2(&conv->swr, &out->layout, out_format, out->rate,
                &in_layout, frame->format, frame->sample_rate, 0, NULL) < 0 || swr_init(conv->swr) < 0)
        {
            LOG("audio: cannot convert %d Hz %d ch %s to %u Hz %u ch %s", frame->sample_rate, in_layout.nb_channels,
                    av_get_sample_fmt_name(frame->format), out->rate, out->channels, audio_format_name(out->format, out->s24));
            swr_free(&conv->swr);
            av_channel_layout_uninit(&in_layout);
            return -1;
        }
        conv->in_format = frame->format;
        conv->in_rate = frame->sample_rate;
        av_channel_layout_copy(&conv->in_layout, &in_layout);
        conv->out_format = out_format;
        conv->out_rate = out->rate;
        av_channel_layout_copy(&conv->out_layout, &out->layout);
    }
    av_channel_layout_uninit(&in_layout);

    if ((max_samples = swr_get_out_samples(conv->swr, frame->nb_samples)) <= 0)
        return 0;
    if (!grow_buffer(buffer, capacity, (size_t)max_samples * out->channels * av_get_bytes_per_sample(out_format)))
        return -1;
    dst = *buffer;
    if ((count = swr_convert(conv->swr, &dst, max_samples, (const uint8_t *const *)frame->extended_data,
            frame->nb_samples)) <= 0)
        return count;
    if (out->s24)
        pack_s24(*buffer, (size_t)count * out->channels);
    return count;
}

/* packet queues */

struct packet_node
{
    struct packet_node *next;
    AVPacket *packet;
};

struct packet_queue
{
    struct packet_node *head, *tail;
    unsigned int count;
    size_t bytes;
};

static BOOL queue_push(struct packet_queue *queue, AVPacket *packet)
{
    struct packet_node *node;

    if (!(node = malloc(sizeof(*node))))
        return FALSE;
    node->next = NULL;
    node->packet = packet;
    if (queue->tail)
        queue->tail->next = node;
    else
        queue->head = node;
    queue->tail = node;
    queue->count++;
    queue->bytes += packet->size;
    return TRUE;
}

static BOOL queue_push_front(struct packet_queue *queue, AVPacket *packet)
{
    struct packet_node *node;

    if (!(node = malloc(sizeof(*node))))
        return FALSE;
    node->next = queue->head;
    node->packet = packet;
    queue->head = node;
    if (!queue->tail)
        queue->tail = node;
    queue->count++;
    queue->bytes += packet->size;
    return TRUE;
}

static AVPacket *queue_pop(struct packet_queue *queue)
{
    struct packet_node *node = queue->head;
    AVPacket *packet;

    if (!node)
        return NULL;
    if (!(queue->head = node->next))
        queue->tail = NULL;
    packet = node->packet;
    queue->count--;
    queue->bytes -= packet->size;
    free(node);
    return packet;
}

static void queue_clear(struct packet_queue *queue)
{
    AVPacket *packet;

    while ((packet = queue_pop(queue)))
        av_packet_free(&packet);
}

static int set_extradata(AVCodecContext *context, const BYTE *data, unsigned int size)
{
    if (!data || !size)
        return 0;
    if (!(context->extradata = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE)))
        return AVERROR(ENOMEM);
    memcpy(context->extradata, data, size);
    context->extradata_size = size;
    return 0;
}

/*
 * wg_transform: one decoder (or converter) MFT, DMO or DirectShow transform.
 */

enum transform_kind
{
    KIND_DECODE_AUDIO,
    KIND_DECODE_VIDEO,
    KIND_RAW_AUDIO,
    KIND_RAW_VIDEO,
};

struct wg_transform
{
    pthread_mutex_t mutex;
    struct wg_transform_attrs attrs;
    enum transform_kind kind;
    BYTE *input_format, *output_format;
    UINT32 input_format_size, output_format_size;

    struct audio_desc in_audio;
    struct video_desc in_video;
    struct audio_out out_audio;
    struct video_desc out_video;

    const AVCodec *decoder;
    AVCodecContext *codec;
    AVCodecParserContext *parser;
    BOOL codec_failed;
    struct packet_queue queue;
    BOOL draining, eof_sent, discontinuity;

    AVFrame *frame;
    BOOL have_frame;
    AVPacket *raw_packet;
    BYTE *raw_buffer;
    size_t raw_capacity;

    struct scaler scaler;
    int dec_width, dec_height;

    struct audio_conv conv;
    BYTE *audio;
    size_t audio_size, audio_pos, audio_capacity;
    INT64 audio_pts, next_pts;

    UINT64 input_count, output_count;
    char name[160];
};

static struct wg_transform *get_transform(wg_transform_t handle)
{
    return (struct wg_transform *)(ULONG_PTR)handle;
}

static BYTE *copy_format(const void *format, UINT32 size)
{
    BYTE *copy;

    if (!format || !size || !(copy = malloc(size)))
        return NULL;
    memcpy(copy, format, size);
    return copy;
}

static BOOL transform_update_audio_output(struct wg_transform *transform)
{
    struct audio_desc desc;

    if (!audio_desc_init(&desc, transform->output_format, transform->output_format_size) || desc.codec)
        return FALSE;
    return audio_out_init(&transform->out_audio, desc.sample_format, desc.sample_bytes, desc.s24,
            desc.channels, desc.rate, desc.channel_mask);
}

static BOOL transform_update_video_output(struct wg_transform *transform)
{
    struct video_desc desc;

    if (!video_desc_init(&desc, transform->output_format, transform->output_format_size) || desc.codec)
        return FALSE;
    if (!sws_isSupportedOutput(video_format_to_av(desc.raw)))
        return FALSE;
    transform->out_video = desc;
    return TRUE;
}

static void transform_describe(struct wg_transform *transform)
{
    char input[64], output[64];

    switch (transform->kind)
    {
    case KIND_DECODE_AUDIO:
    case KIND_RAW_AUDIO:
        if (transform->kind == KIND_DECODE_AUDIO)
            snprintf(input, sizeof(input), "%s %u Hz %u ch", avcodec_get_name(transform->in_audio.codec),
                    transform->in_audio.rate, transform->in_audio.channels);
        else
            snprintf(input, sizeof(input), "%s %u Hz %u ch", audio_format_name(transform->in_audio.sample_format,
                    transform->in_audio.s24), transform->in_audio.rate, transform->in_audio.channels);
        snprintf(output, sizeof(output), "%s %u Hz %u ch", audio_format_name(transform->out_audio.format,
                transform->out_audio.s24), transform->out_audio.rate, transform->out_audio.channels);
        break;
    default:
        snprintf(input, sizeof(input), "%s %ux%u", transform->kind == KIND_DECODE_VIDEO
                ? avcodec_get_name(transform->in_video.codec) : video_format_name(transform->in_video.raw),
                transform->in_video.width, transform->in_video.height);
        snprintf(output, sizeof(output), "%s %ux%u%s", video_format_name(transform->out_video.raw),
                transform->out_video.width, transform->out_video.height, transform->out_video.flip ? " bottom-up" : "");
        break;
    }
    snprintf(transform->name, sizeof(transform->name), "%s -> %s", input, output);
}

static void transform_free(struct wg_transform *transform)
{
    queue_clear(&transform->queue);
    if (transform->parser)
        av_parser_close(transform->parser);
    avcodec_free_context(&transform->codec);
    av_frame_free(&transform->frame);
    av_packet_free(&transform->raw_packet);
    scaler_free(&transform->scaler);
    audio_conv_reset(&transform->conv);
    av_channel_layout_uninit(&transform->out_audio.layout);
    free(transform->audio);
    free(transform->raw_buffer);
    free(transform->input_format);
    free(transform->output_format);
    pthread_mutex_destroy(&transform->mutex);
    free(transform);
}

static NTSTATUS wg_transform_create(void *args)
{
    struct wg_transform_create_params *params = args;
    struct wg_transform *transform;

    if (!media_enabled())
        return STATUS_NOT_SUPPORTED;
    if (!(transform = calloc(1, sizeof(*transform))))
        return STATUS_NO_MEMORY;
    pthread_mutex_init(&transform->mutex, NULL);
    transform->attrs = params->attrs;
    transform->discontinuity = TRUE;
    transform->next_pts = AV_NOPTS_VALUE;

    if (!(transform->input_format = copy_format(params->input_type.u.format, params->input_type.format_size))
            || !(transform->output_format = copy_format(params->output_type.u.format, params->output_type.format_size))
            || !(transform->frame = av_frame_alloc()))
    {
        transform_free(transform);
        return STATUS_NO_MEMORY;
    }
    transform->input_format_size = params->input_type.format_size;
    transform->output_format_size = params->output_type.format_size;

    if (guid_equal(&params->input_type.major, &major_audio) && guid_equal(&params->output_type.major, &major_audio))
    {
        if (!audio_desc_init(&transform->in_audio, transform->input_format, transform->input_format_size)
                || !transform_update_audio_output(transform))
            goto unsupported;
        transform->kind = transform->in_audio.codec ? KIND_DECODE_AUDIO : KIND_RAW_AUDIO;
        if (transform->kind == KIND_DECODE_AUDIO && !(transform->decoder = avcodec_find_decoder(transform->in_audio.codec)))
            goto unsupported;
    }
    else if (guid_equal(&params->input_type.major, &major_video) && guid_equal(&params->output_type.major, &major_video))
    {
        if (!video_desc_init(&transform->in_video, transform->input_format, transform->input_format_size)
                || !transform_update_video_output(transform))
            goto unsupported;
        transform->kind = transform->in_video.codec ? KIND_DECODE_VIDEO : KIND_RAW_VIDEO;
        if (transform->kind == KIND_DECODE_VIDEO && !(transform->decoder = avcodec_find_decoder(transform->in_video.codec)))
            goto unsupported;
        if (transform->kind == KIND_RAW_VIDEO && !sws_isSupportedInput(video_format_to_av(transform->in_video.raw)))
            goto unsupported;
    }
    else
    {
        goto unsupported;
    }

    transform_describe(transform);
    LOG("transform %p: %s (queue %u, align %u%s%s)", transform, transform->name, transform->attrs.input_queue_length,
            transform->attrs.output_plane_align, transform->attrs.allow_format_change ? ", format changes" : "",
            transform->attrs.low_latency ? ", low latency" : "");
    params->transform = (wg_transform_t)(ULONG_PTR)transform;
    return STATUS_SUCCESS;

unsupported:
    if (media_log)
    {
        const GUID *subtype = NULL;
        DWORD tag = 0;

        if (guid_equal(&params->input_type.major, &major_video) && params->input_type.format_size >= sizeof(MFVIDEOFORMAT))
            subtype = &params->input_type.u.video->guidFormat;
        else if (guid_equal(&params->input_type.major, &major_audio) && params->input_type.format_size >= sizeof(WAVEFORMATEX))
            tag = params->input_type.u.audio->wFormatTag;
        if (subtype)
            media_trace("transform: unsupported video input %08x-%04x-%04x or output", (unsigned int)subtype->Data1,
                    subtype->Data2, subtype->Data3);
        else
            media_trace("transform: unsupported audio input (format tag %#x) or output", (unsigned int)tag);
    }
    transform_free(transform);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS wg_transform_destroy(void *args)
{
    struct wg_transform *transform = get_transform(*(wg_transform_t *)args);

    LOG("transform %p: done, %llu in, %llu out (%s)", transform, (unsigned long long)transform->input_count,
            (unsigned long long)transform->output_count, transform->name);
    transform_free(transform);
    return STATUS_SUCCESS;
}

static BOOL transform_open_codec(struct wg_transform *transform)
{
    AVCodecContext *context;
    int ret;

    if (transform->codec)
        return TRUE;
    if (transform->codec_failed || !transform->decoder)
        return FALSE;
    if (!(context = avcodec_alloc_context3(transform->decoder)))
        return FALSE;
    context->pkt_timebase = time_100ns;

    if (transform->kind == KIND_DECODE_AUDIO)
    {
        const struct audio_desc *desc = &transform->in_audio;

        context->sample_rate = desc->rate;
        set_channel_layout(&context->ch_layout, desc->channels, desc->channel_mask);
        context->block_align = desc->block_align;
        context->bit_rate = desc->bitrate;
        context->bits_per_coded_sample = desc->depth;
        ret = set_extradata(context, desc->extra, desc->extra_size);
    }
    else
    {
        const struct video_desc *desc = &transform->in_video;

        context->width = desc->width;
        context->height = desc->height;
        context->thread_count = VIDEO_THREADS;
        if (transform->attrs.low_latency)
        {
            context->thread_type = FF_THREAD_SLICE;
            context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        }
        else
        {
            context->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        }
        ret = set_extradata(context, desc->extra, desc->extra_size);
    }

    if (ret < 0 || (ret = avcodec_open2(context, transform->decoder, NULL)) < 0)
    {
        LOG("transform %p: cannot open the %s decoder: %s", transform, transform->decoder->name, av_err2str(ret));
        avcodec_free_context(&context);
        transform->codec_failed = TRUE;
        return FALSE;
    }

    if ((transform->kind == KIND_DECODE_AUDIO && transform->in_audio.parse)
            || (transform->kind == KIND_DECODE_VIDEO && transform->in_video.parse))
        transform->parser = av_parser_init(transform->decoder->id);
    transform->codec = context;
    return TRUE;
}

static BOOL transform_queue_data(struct wg_transform *transform, const BYTE *data, int size,
        INT64 pts, INT64 dts, INT64 duration, BOOL key)
{
    AVPacket *packet;

    if (!(packet = av_packet_alloc()))
        return FALSE;
    if (av_new_packet(packet, size) < 0)
    {
        av_packet_free(&packet);
        return FALSE;
    }
    memcpy(packet->data, data, size);
    packet->pts = pts;
    packet->dts = dts;
    packet->duration = duration;
    if (key)
        packet->flags |= AV_PKT_FLAG_KEY;
    if (!queue_push(&transform->queue, packet))
    {
        av_packet_free(&packet);
        return FALSE;
    }
    return TRUE;
}

/* Splits input data into whole frames; data NULL flushes the last frame. */
static void transform_parse(struct wg_transform *transform, const BYTE *data, int size, INT64 pts)
{
    BOOL flush = !data;

    do
    {
        uint8_t *frame = NULL;
        int frame_size = 0, used;

        used = av_parser_parse2(transform->parser, transform->codec, &frame, &frame_size,
                data, size, pts, AV_NOPTS_VALUE, 0);
        if (used < 0)
            break;
        if (data)
        {
            data += used;
            size -= used;
        }
        if (frame_size)
            transform_queue_data(transform, frame, frame_size, transform->parser->pts, transform->parser->dts,
                    0, transform->parser->key_frame == 1 || transform->kind == KIND_DECODE_AUDIO);
        if (!used && !frame_size)
            break;
    } while (!flush && size > 0);
}

static NTSTATUS wg_transform_push_data(void *args)
{
    struct wg_transform_push_data_params *params = args;
    struct wg_transform *transform = get_transform(params->transform);
    struct wg_sample *sample = params->sample;
    const BYTE *data = (const BYTE *)(ULONG_PTR)sample->data;
    INT64 pts = (sample->flags & WG_SAMPLE_FLAG_HAS_PTS) ? sample->pts : AV_NOPTS_VALUE;
    INT64 duration = (sample->flags & WG_SAMPLE_FLAG_HAS_DURATION) ? (INT64)sample->duration : 0;
    NTSTATUS status = STATUS_SUCCESS;

    pthread_mutex_lock(&transform->mutex);

    if (transform->draining || transform->queue.count >= transform->attrs.input_queue_length + 1)
    {
        params->result = MF_E_NOTACCEPTING;
        goto done;
    }

    if (transform->kind == KIND_DECODE_AUDIO || transform->kind == KIND_DECODE_VIDEO)
    {
        if (!transform_open_codec(transform))
        {
            status = STATUS_UNSUCCESSFUL;
            goto done;
        }
        if (transform->parser)
        {
            if (sample->size)
                transform_parse(transform, data, sample->size, pts);
            goto pushed;
        }
    }

    if (sample->size && !transform_queue_data(transform, data, sample->size, pts, AV_NOPTS_VALUE, duration,
            (sample->flags & WG_SAMPLE_FLAG_SYNC_POINT) || transform->kind != KIND_DECODE_VIDEO))
    {
        status = STATUS_NO_MEMORY;
        goto done;
    }

pushed:
    if (sample->flags & WG_SAMPLE_FLAG_DISCONTINUITY)
        transform->discontinuity = TRUE;
    transform->input_count++;
    params->result = S_OK;

done:
    pthread_mutex_unlock(&transform->mutex);
    return status;
}

static BOOL transform_raw_frame(struct wg_transform *transform, AVPacket *packet)
{
    AVFrame *frame = transform->frame;
    unsigned int i;

    av_frame_unref(frame);
    if (transform->kind == KIND_RAW_AUDIO)
    {
        const struct audio_desc *desc = &transform->in_audio;
        unsigned int block = desc->sample_bytes * desc->channels;
        BYTE *samples = packet->data;

        if (!block || !(frame->nb_samples = packet->size / block))
            return FALSE;
        if (desc->s24)
        {
            size_t count = (size_t)frame->nb_samples * desc->channels;
            INT32 *dst;

            if (!grow_buffer(&transform->raw_buffer, &transform->raw_capacity, count * 4))
                return FALSE;
            dst = (INT32 *)transform->raw_buffer;
            for (i = 0; i < count; ++i)
                dst[i] = (INT32)((UINT32)packet->data[i * 3] << 8 | (UINT32)packet->data[i * 3 + 1] << 16
                        | (UINT32)packet->data[i * 3 + 2] << 24);
            samples = transform->raw_buffer;
        }
        frame->format = desc->sample_format;
        frame->sample_rate = desc->rate;
        set_channel_layout(&frame->ch_layout, desc->channels, desc->channel_mask);
        frame->data[0] = samples;
        frame->linesize[0] = frame->nb_samples * desc->channels * av_get_bytes_per_sample(desc->sample_format);
        frame->extended_data = frame->data;
    }
    else
    {
        const struct video_desc *desc = &transform->in_video;
        BOOL nv12_stride2 = desc->raw == WG_VIDEO_FORMAT_NV12 && (desc->width & 3) && (desc->width & 3) != 3
                && desc->pic_width == desc->width && desc->pic_height == desc->height;
        struct video_layout layout;

        if (!video_layout_init(&layout, desc->raw, desc->width, desc->height, nv12_stride2))
            return FALSE;
        if ((unsigned int)packet->size < layout.size)
        {
            LOG("transform %p: %u byte frame for a %u byte picture", transform, packet->size, layout.size);
            return FALSE;
        }
        frame->format = video_format_to_av(desc->raw);
        frame->width = desc->pic_width;
        frame->height = desc->pic_height;
        for (i = 0; i < layout.planes; ++i)
        {
            frame->data[i] = packet->data + layout.offset[i];
            frame->linesize[i] = layout.stride[i];
            if (desc->flip)
            {
                frame->data[i] += (size_t)layout.stride[i] * (layout.rows[i] - 1);
                frame->linesize[i] = -frame->linesize[i];
            }
        }
        if (desc->raw == WG_VIDEO_FORMAT_YV12)
        {
            uint8_t *plane = frame->data[1];
            int stride = frame->linesize[1];
            frame->data[1] = frame->data[2];
            frame->linesize[1] = frame->linesize[2];
            frame->data[2] = plane;
            frame->linesize[2] = stride;
        }
        frame->extended_data = frame->data;
        frame->flags |= AV_FRAME_FLAG_KEY;
        frame->duration = packet->duration;
    }
    frame->pts = packet->pts;
    return TRUE;
}

/* 0: transform->frame holds a frame; 1: more input needed. */
static int transform_next_frame(struct wg_transform *transform)
{
    AVPacket *packet;
    int ret;

    if (transform->have_frame)
        return 0;

    if (transform->kind == KIND_RAW_AUDIO || transform->kind == KIND_RAW_VIDEO)
    {
        for (;;)
        {
            av_packet_free(&transform->raw_packet);
            if (!(packet = queue_pop(&transform->queue)))
            {
                transform->draining = FALSE;
                return 1;
            }
            transform->raw_packet = packet;
            if (transform_raw_frame(transform, packet))
            {
                transform->have_frame = TRUE;
                return 0;
            }
        }
    }

    if (!transform->codec)
    {
        transform->draining = FALSE;
        return 1;
    }

    for (;;)
    {
        ret = avcodec_receive_frame(transform->codec, transform->frame);
        if (!ret)
        {
            transform->have_frame = TRUE;
            return 0;
        }
        if (ret == AVERROR_EOF)
        {
            avcodec_flush_buffers(transform->codec);
            transform->eof_sent = FALSE;
            transform->draining = FALSE;
            return 1;
        }
        if (ret != AVERROR(EAGAIN))
        {
            LOG("transform %p: decoding failed: %s", transform, av_err2str(ret));
            if (transform->eof_sent)
            {
                avcodec_flush_buffers(transform->codec);
                transform->eof_sent = FALSE;
                transform->draining = FALSE;
                return 1;
            }
        }

        if ((packet = queue_pop(&transform->queue)))
        {
            ret = avcodec_send_packet(transform->codec, packet);
            if (ret == AVERROR(EAGAIN) && queue_push_front(&transform->queue, packet))
                continue;
            if (ret < 0)
                LOG("transform %p: decoder refused %d bytes: %s", transform, packet->size, av_err2str(ret));
            av_packet_free(&packet);
            continue;
        }

        if (!transform->draining)
            return 1;
        if (transform->parser && !transform->eof_sent)
        {
            transform_parse(transform, NULL, 0, AV_NOPTS_VALUE);
            if (transform->queue.count)
                continue;
        }
        if (transform->eof_sent)
        {
            transform->draining = FALSE;
            return 1;
        }
        avcodec_send_packet(transform->codec, NULL);
        transform->eof_sent = TRUE;
    }
}

static void transform_frame_done(struct wg_transform *transform)
{
    av_frame_unref(transform->frame);
    av_packet_free(&transform->raw_packet);
    transform->have_frame = FALSE;
}

/* A decoder's picture size changed: report it as the new output type. */
static BOOL transform_video_format_changed(struct wg_transform *transform, const AVFrame *frame)
{
    unsigned int align = transform->attrs.output_plane_align + 1;
    unsigned int width = ALIGN_UP((unsigned int)frame->width, align), height = ALIGN_UP((unsigned int)frame->height, align);
    MFVIDEOFORMAT *format = (MFVIDEOFORMAT *)transform->output_format;

    if (format->videoInfo.dwWidth == width && format->videoInfo.dwHeight == height
            && transform->out_video.pic_width == (unsigned int)frame->width
            && transform->out_video.pic_height == (unsigned int)frame->height)
        return FALSE;

    format->videoInfo.dwWidth = width;
    format->videoInfo.dwHeight = height;
    memset(&format->videoInfo.MinimumDisplayAperture, 0, sizeof(format->videoInfo.MinimumDisplayAperture));
    if (width != (unsigned int)frame->width || height != (unsigned int)frame->height)
    {
        format->videoInfo.MinimumDisplayAperture.Area.cx = frame->width;
        format->videoInfo.MinimumDisplayAperture.Area.cy = frame->height;
    }
    if (frame->sample_aspect_ratio.num > 0 && frame->sample_aspect_ratio.den > 0)
    {
        format->videoInfo.PixelAspectRatio.Numerator = frame->sample_aspect_ratio.num;
        format->videoInfo.PixelAspectRatio.Denominator = frame->sample_aspect_ratio.den;
    }
    transform_update_video_output(transform);
    transform_describe(transform);
    LOG("transform %p: new picture %dx%d, output %s", transform, frame->width, frame->height, transform->name);
    return TRUE;
}

static NTSTATUS transform_read_video(struct wg_transform *transform, struct wg_sample *sample, HRESULT *result)
{
    const struct video_desc *out = &transform->out_video;
    BYTE *data = (BYTE *)(ULONG_PTR)sample->data;
    AVFrame *frame;
    INT64 pts, duration;
    BOOL nv12_stride2;
    NTSTATUS status;
    UINT32 size;

    if (transform_next_frame(transform))
    {
        sample->size = 0;
        *result = MF_E_TRANSFORM_NEED_MORE_INPUT;
        return STATUS_SUCCESS;
    }
    frame = transform->frame;

    if (transform->kind == KIND_DECODE_VIDEO
            && (frame->width != transform->dec_width || frame->height != transform->dec_height))
    {
        transform->dec_width = frame->width;
        transform->dec_height = frame->height;
        if (transform->attrs.allow_format_change && transform_video_format_changed(transform, frame))
        {
            sample->size = 0;
            *result = MF_E_TRANSFORM_STREAM_CHANGE;
            return STATUS_SUCCESS;
        }
    }

    nv12_stride2 = !transform->attrs.output_plane_align && out->raw == WG_VIDEO_FORMAT_NV12
            && (out->width & 3) && (out->width & 3) != 3 && out->pic_width == out->width && out->pic_height == out->height;
    status = write_video_frame(&transform->scaler, frame, out->raw, out->width, out->height,
            out->pic_width, out->pic_height, out->flip, nv12_stride2, data, sample->max_size, &size);
    if (status)
    {
        LOG("transform %p: cannot write a %dx%d %s picture into %u bytes (%u needed), dropped", transform,
                frame->width, frame->height, av_get_pix_fmt_name(frame->format), sample->max_size, size);
        transform_frame_done(transform);
        sample->size = 0;
        return status;
    }

    sample->flags = 0;
    pts = frame->pts != AV_NOPTS_VALUE ? frame->pts : frame->best_effort_timestamp;
    if (pts != AV_NOPTS_VALUE)
    {
        sample->pts = pts;
        sample->flags |= WG_SAMPLE_FLAG_HAS_PTS;
        if (transform->attrs.preserve_timestamps)
            sample->flags |= WG_SAMPLE_FLAG_PRESERVE_TIMESTAMPS;
    }
    duration = frame->duration;
    if (duration <= 0 && transform->in_video.fps.num > 0 && transform->in_video.fps.den > 0)
        duration = av_rescale(10000000, transform->in_video.fps.den, transform->in_video.fps.num);
    if (duration > 0)
    {
        sample->duration = duration;
        sample->flags |= WG_SAMPLE_FLAG_HAS_DURATION;
    }
    if (frame->flags & AV_FRAME_FLAG_KEY)
        sample->flags |= WG_SAMPLE_FLAG_SYNC_POINT;
    if (transform->discontinuity)
    {
        sample->flags |= WG_SAMPLE_FLAG_DISCONTINUITY;
        transform->discontinuity = FALSE;
    }
    sample->size = size;
    if (!transform->output_count++)
        LOG("transform %p: first picture %dx%d %s, pts %lld", transform, frame->width, frame->height,
                av_get_pix_fmt_name(frame->format), (long long)(pts == AV_NOPTS_VALUE ? -1 : pts));
    transform_frame_done(transform);
    *result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS transform_read_audio(struct wg_transform *transform, struct wg_sample *sample, HRESULT *result)
{
    const struct audio_out *out = &transform->out_audio;
    BYTE *data = (BYTE *)(ULONG_PTR)sample->data;
    UINT32 size;
    INT64 pts;

    while (transform->audio_pos >= transform->audio_size)
    {
        int count;

        transform->audio_pos = transform->audio_size = 0;
        if (transform_next_frame(transform))
        {
            sample->size = 0;
            *result = MF_E_TRANSFORM_NEED_MORE_INPUT;
            return STATUS_SUCCESS;
        }
        count = convert_audio(&transform->conv, out, transform->frame, &transform->audio, &transform->audio_capacity);
        if (count > 0)
        {
            pts = transform->frame->pts != AV_NOPTS_VALUE ? transform->frame->pts : transform->frame->best_effort_timestamp;
            transform->audio_pts = pts != AV_NOPTS_VALUE ? pts : transform->next_pts;
            transform->audio_size = (size_t)count * out->block_align;
        }
        transform_frame_done(transform);
    }

    size = MEDIA_MIN(transform->audio_size - transform->audio_pos, sample->max_size / out->block_align * out->block_align);
    if (!size)
    {
        sample->size = 0;
        return STATUS_BUFFER_TOO_SMALL;
    }
    memcpy(data, transform->audio + transform->audio_pos, size);

    sample->flags = WG_SAMPLE_FLAG_SYNC_POINT | WG_SAMPLE_FLAG_HAS_DURATION;
    sample->duration = av_rescale(size / out->block_align, 10000000, out->rate);
    if (transform->audio_pts != AV_NOPTS_VALUE)
    {
        sample->pts = transform->audio_pts + av_rescale(transform->audio_pos / out->block_align, 10000000, out->rate);
        sample->flags |= WG_SAMPLE_FLAG_HAS_PTS;
        if (transform->attrs.preserve_timestamps)
            sample->flags |= WG_SAMPLE_FLAG_PRESERVE_TIMESTAMPS;
        transform->next_pts = sample->pts + sample->duration;
    }
    if (transform->discontinuity)
    {
        sample->flags |= WG_SAMPLE_FLAG_DISCONTINUITY;
        transform->discontinuity = FALSE;
    }
    transform->audio_pos += size;
    if (transform->audio_pos < transform->audio_size)
        sample->flags |= WG_SAMPLE_FLAG_INCOMPLETE;
    sample->size = size;
    if (!transform->output_count++)
        LOG("transform %p: first audio, %u bytes", transform, size);
    *result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS wg_transform_read_data(void *args)
{
    struct wg_transform_read_data_params *params = args;
    struct wg_transform *transform = get_transform(params->transform);
    NTSTATUS status;

    pthread_mutex_lock(&transform->mutex);
    if (transform->kind == KIND_DECODE_AUDIO || transform->kind == KIND_RAW_AUDIO)
        status = transform_read_audio(transform, params->sample, &params->result);
    else
        status = transform_read_video(transform, params->sample, &params->result);
    pthread_mutex_unlock(&transform->mutex);
    return status;
}

static NTSTATUS wg_transform_get_output_type(void *args)
{
    struct wg_transform_get_output_type_params *params = args;
    struct wg_transform *transform = get_transform(params->transform);
    NTSTATUS status = STATUS_SUCCESS;

    pthread_mutex_lock(&transform->mutex);
    params->media_type.major = (transform->kind == KIND_DECODE_AUDIO || transform->kind == KIND_RAW_AUDIO)
            ? major_audio : major_video;
    if (params->media_type.format_size < transform->output_format_size || !params->media_type.u.format)
        status = STATUS_BUFFER_TOO_SMALL;
    else
        memcpy(params->media_type.u.format, transform->output_format, transform->output_format_size);
    params->media_type.format_size = transform->output_format_size;
    pthread_mutex_unlock(&transform->mutex);
    return status;
}

static NTSTATUS wg_transform_set_output_type(void *args)
{
    struct wg_transform_set_output_type_params *params = args;
    struct wg_transform *transform = get_transform(params->transform);
    BYTE *format, *old_format;
    UINT32 old_size;
    BOOL audio, ok;

    if (!(format = copy_format(params->media_type.u.format, params->media_type.format_size)))
        return STATUS_NO_MEMORY;

    pthread_mutex_lock(&transform->mutex);
    audio = transform->kind == KIND_DECODE_AUDIO || transform->kind == KIND_RAW_AUDIO;
    if (!guid_equal(&params->media_type.major, audio ? &major_audio : &major_video))
    {
        pthread_mutex_unlock(&transform->mutex);
        free(format);
        return STATUS_NOT_SUPPORTED;
    }
    old_format = transform->output_format;
    old_size = transform->output_format_size;
    transform->output_format = format;
    transform->output_format_size = params->media_type.format_size;
    ok = audio ? transform_update_audio_output(transform) : transform_update_video_output(transform);
    if (!ok)
    {
        transform->output_format = old_format;
        transform->output_format_size = old_size;
        if (audio)
            transform_update_audio_output(transform);
        pthread_mutex_unlock(&transform->mutex);
        free(format);
        return STATUS_NOT_SUPPORTED;
    }
    free(old_format);
    if (audio)
        transform->audio_pos = transform->audio_size = 0;
    transform_describe(transform);
    LOG("transform %p: output now %s", transform, transform->name);
    pthread_mutex_unlock(&transform->mutex);
    return STATUS_SUCCESS;
}

static NTSTATUS wg_transform_get_status(void *args)
{
    struct wg_transform_get_status_params *params = args;
    struct wg_transform *transform = get_transform(params->transform);

    pthread_mutex_lock(&transform->mutex);
    params->accepts_input = !transform->draining && transform->queue.count < transform->attrs.input_queue_length + 1;
    pthread_mutex_unlock(&transform->mutex);
    return STATUS_SUCCESS;
}

static NTSTATUS wg_transform_drain(void *args)
{
    struct wg_transform *transform = get_transform(*(wg_transform_t *)args);

    pthread_mutex_lock(&transform->mutex);
    transform->draining = TRUE;
    pthread_mutex_unlock(&transform->mutex);
    return STATUS_SUCCESS;
}

static NTSTATUS wg_transform_flush(void *args)
{
    struct wg_transform *transform = get_transform(*(wg_transform_t *)args);

    pthread_mutex_lock(&transform->mutex);
    queue_clear(&transform->queue);
    transform_frame_done(transform);
    transform->audio_pos = transform->audio_size = 0;
    if (transform->codec)
        avcodec_flush_buffers(transform->codec);
    if (transform->parser)
    {
        av_parser_close(transform->parser);
        transform->parser = av_parser_init(transform->decoder->id);
    }
    audio_conv_reset(&transform->conv);
    transform->eof_sent = FALSE;
    transform->draining = FALSE;
    transform->discontinuity = TRUE;
    transform->next_pts = AV_NOPTS_VALUE;
    pthread_mutex_unlock(&transform->mutex);
    return STATUS_SUCCESS;
}

static NTSTATUS wg_transform_notify_qos(void *args)
{
    return STATUS_SUCCESS;
}

/*
 * wg_parser: a container's streams, read through the PE side's byte stream (read requests
 * answered by its read thread), demuxed by libavformat in the threads asking for buffers.
 */

struct wg_parser_stream;

struct wg_parser
{
    pthread_mutex_t mutex;       /* demuxing, decoding, streams */
    pthread_mutex_t read_mutex;  /* the read request */
    pthread_cond_t read_cond, read_done_cond;
    struct
    {
        UINT64 offset;
        UINT32 size;
        BYTE *data;
        int result;
        BOOL done;
    } read_request;
    BOOL sink_connected;
    BOOL output_compressed;

    UINT64 file_size, position;
    AVIOContext *io;
    AVFormatContext *format;
    INT64 start_time;
    BOOL eof;

    struct wg_parser_stream **streams;
    unsigned int stream_count;
    struct wg_parser_stream **by_index;
    unsigned int index_count;

    INT64 stop_time;
    BOOL has_stop;
};

struct wg_parser_stream
{
    struct wg_parser *parser;
    unsigned int number;
    AVStream *st;
    BOOL decode;
    struct wg_format codec_format, current_format, desired_format;
    BOOL enabled, eos;
    struct packet_queue queue;

    AVCodecContext *codec;
    BOOL codec_failed, eof_sent;
    AVFrame *frame;
    struct scaler scaler;
    struct audio_conv conv;
    struct audio_out out_audio;

    BYTE *buffer;
    size_t buffer_capacity;
    BOOL has_buffer;
    struct wg_parser_buffer info;
    /* (v01.57) the buffer is a decoded picture not written out yet: it is when its reader takes it, straight into the
     * reader's memory (it went by way of this buffer: 3 MiB more to copy for each 1080p picture) */
    BOOL picture_held;
    AVFrame *picture;
    wg_video_format picture_format;
    unsigned int picture_width, picture_height;
    BOOL picture_flip;

    UINT64 duration;
    char *tags[WG_PARSER_TAG_COUNT];
    BOOL discontinuity, dropping;
    INT64 seek_target, next_pts;
    UINT64 buffers;
};

static struct wg_parser *get_parser(wg_parser_t handle)
{
    return (struct wg_parser *)(ULONG_PTR)handle;
}

static struct wg_parser_stream *get_stream(wg_parser_stream_t handle)
{
    return (struct wg_parser_stream *)(ULONG_PTR)handle;
}

static int parser_io_read(void *opaque, uint8_t *buffer, int size)
{
    struct wg_parser *parser = opaque;
    int ret;

    if (parser->position >= parser->file_size)
        return AVERROR_EOF;
    if ((UINT64)size > parser->file_size - parser->position)
        size = parser->file_size - parser->position;

    pthread_mutex_lock(&parser->read_mutex);
    if (!parser->sink_connected)
    {
        pthread_mutex_unlock(&parser->read_mutex);
        return AVERROR_EXIT;
    }
    parser->read_request.offset = parser->position;
    parser->read_request.size = size;
    parser->read_request.data = buffer;
    parser->read_request.result = 0;
    parser->read_request.done = FALSE;
    pthread_cond_broadcast(&parser->read_cond);
    while (!parser->read_request.done && parser->sink_connected)
        pthread_cond_wait(&parser->read_done_cond, &parser->read_mutex);
    if (!parser->read_request.done)
    {
        parser->read_request.size = 0;
        parser->read_request.data = NULL;
        pthread_mutex_unlock(&parser->read_mutex);
        return AVERROR_EXIT;
    }
    ret = parser->read_request.result;
    parser->read_request.data = NULL;
    pthread_mutex_unlock(&parser->read_mutex);

    if (ret > 0)
        parser->position += ret;
    return ret;
}

static int64_t parser_io_seek(void *opaque, int64_t offset, int whence)
{
    struct wg_parser *parser = opaque;
    INT64 position;

    switch (whence & ~AVSEEK_FORCE)
    {
    case AVSEEK_SIZE:
        return parser->file_size;
    case SEEK_SET:
        position = offset;
        break;
    case SEEK_CUR:
        position = parser->position + offset;
        break;
    case SEEK_END:
        position = parser->file_size + offset;
        break;
    default:
        return AVERROR(EINVAL);
    }
    if (position < 0)
        return AVERROR(EINVAL);
    parser->position = position;
    return position;
}

static NTSTATUS wg_parser_get_next_read_offset(void *args)
{
    struct wg_parser_get_next_read_offset_params *params = args;
    struct wg_parser *parser = get_parser(params->parser);

    pthread_mutex_lock(&parser->read_mutex);
    while (parser->sink_connected && !parser->read_request.size)
        pthread_cond_wait(&parser->read_cond, &parser->read_mutex);
    if (!parser->sink_connected)
    {
        pthread_mutex_unlock(&parser->read_mutex);
        return VFW_E_WRONG_STATE;
    }
    params->offset = parser->read_request.offset;
    params->size = parser->read_request.size;
    pthread_mutex_unlock(&parser->read_mutex);
    return S_OK;
}

static NTSTATUS wg_parser_push_data(void *args)
{
    const struct wg_parser_push_data_params *params = args;
    struct wg_parser *parser = get_parser(params->parser);

    pthread_mutex_lock(&parser->read_mutex);
    if (parser->read_request.size && !parser->read_request.done && parser->read_request.data)
    {
        if (!params->data)
            parser->read_request.result = AVERROR(EIO);
        else if (!params->size)
            parser->read_request.result = AVERROR_EOF;
        else
        {
            UINT32 size = MEDIA_MIN(params->size, parser->read_request.size);
            memcpy(parser->read_request.data, params->data, size);
            parser->read_request.result = size;
        }
        parser->read_request.done = TRUE;
        parser->read_request.size = 0;
        pthread_cond_broadcast(&parser->read_done_cond);
    }
    pthread_mutex_unlock(&parser->read_mutex);
    return S_OK;
}

static INT64 stream_time(const struct wg_parser_stream *stream, INT64 timestamp)
{
    if (timestamp == AV_NOPTS_VALUE)
        return AV_NOPTS_VALUE;
    return av_rescale_q(timestamp, stream->st->time_base, time_100ns) - stream->parser->start_time;
}

static void copy_codec_data(unsigned char *dst, uint32_t *len, const AVCodecParameters *par)
{
    *len = 0;
    if (par->extradata && par->extradata_size > 0 && par->extradata_size <= 64)
    {
        memcpy(dst, par->extradata, par->extradata_size);
        *len = par->extradata_size;
    }
}

static void video_fps(const AVStream *st, uint32_t *fps_n, uint32_t *fps_d)
{
    AVRational fps = st->avg_frame_rate;

    if (fps.num <= 0 || fps.den <= 0)
        fps = st->r_frame_rate;
    if (fps.num > 0 && fps.den > 0 && fps.num / fps.den < 1000)
    {
        *fps_n = fps.num;
        *fps_d = fps.den;
    }
    else
    {
        *fps_n = 0;
        *fps_d = 1;
    }
}

/* the stream's format before decoding, where wg_format can describe it */
static BOOL compressed_format(const AVStream *st, struct wg_format *format)
{
    const AVCodecParameters *par = st->codecpar;
    wg_audio_format raw = WG_AUDIO_FORMAT_UNKNOWN;
    unsigned int bytes = 0;

    memset(format, 0, sizeof(*format));
    switch (par->codec_id)
    {
    case AV_CODEC_ID_MP1:
    case AV_CODEC_ID_MP2:
    case AV_CODEC_ID_MP3:
        format->major_type = WG_MAJOR_TYPE_AUDIO_MPEG1;
        format->u.audio.layer = par->codec_id == AV_CODEC_ID_MP1 ? 1 : par->codec_id == AV_CODEC_ID_MP2 ? 2 : 3;
        format->u.audio.channels = par->ch_layout.nb_channels;
        format->u.audio.rate = par->sample_rate;
        return TRUE;

    case AV_CODEC_ID_AAC:
        format->major_type = WG_MAJOR_TYPE_AUDIO_MPEG4;
        format->u.audio.channels = par->ch_layout.nb_channels;
        format->u.audio.channel_mask = channel_layout_mask(&par->ch_layout);
        format->u.audio.rate = par->sample_rate;
        format->u.audio.payload_type = par->extradata_size ? 0 : 1;
        copy_codec_data(format->u.audio.codec_data, &format->u.audio.codec_data_len, par);
        return TRUE;

    case AV_CODEC_ID_WMAV1:
    case AV_CODEC_ID_WMAV2:
    case AV_CODEC_ID_WMAPRO:
        format->major_type = WG_MAJOR_TYPE_AUDIO_WMA;
        format->u.audio.version = par->codec_id == AV_CODEC_ID_WMAV1 ? 1 : par->codec_id == AV_CODEC_ID_WMAV2 ? 2 : 3;
        format->u.audio.channels = par->ch_layout.nb_channels;
        format->u.audio.rate = par->sample_rate;
        format->u.audio.bitrate = par->bit_rate;
        format->u.audio.depth = par->bits_per_coded_sample ? par->bits_per_coded_sample : 16;
        format->u.audio.block_align = par->block_align;
        copy_codec_data(format->u.audio.codec_data, &format->u.audio.codec_data_len, par);
        return TRUE;

    case AV_CODEC_ID_PCM_U8: raw = WG_AUDIO_FORMAT_U8; bytes = 1; break;
    case AV_CODEC_ID_PCM_S16LE: raw = WG_AUDIO_FORMAT_S16LE; bytes = 2; break;
    case AV_CODEC_ID_PCM_S24LE: raw = WG_AUDIO_FORMAT_S24LE; bytes = 3; break;
    case AV_CODEC_ID_PCM_S32LE: raw = WG_AUDIO_FORMAT_S32LE; bytes = 4; break;
    case AV_CODEC_ID_PCM_F32LE: raw = WG_AUDIO_FORMAT_F32LE; bytes = 4; break;
    case AV_CODEC_ID_PCM_F64LE: raw = WG_AUDIO_FORMAT_F64LE; bytes = 8; break;

    case AV_CODEC_ID_H264:
        format->major_type = WG_MAJOR_TYPE_VIDEO_H264;
        format->u.video.width = par->width;
        format->u.video.height = par->height;
        video_fps(st, &format->u.video.fps_n, &format->u.video.fps_d);
        format->u.video.profile = par->profile > 0 ? par->profile : 0;
        format->u.video.level = par->level > 0 ? par->level : 0;
        copy_codec_data(format->u.video.codec_data, &format->u.video.codec_data_len, par);
        return TRUE;

    case AV_CODEC_ID_WMV1:
    case AV_CODEC_ID_WMV2:
    case AV_CODEC_ID_WMV3:
    case AV_CODEC_ID_VC1:
        format->major_type = WG_MAJOR_TYPE_VIDEO_WMV;
        if (par->codec_id == AV_CODEC_ID_WMV1) format->u.video.format = WG_VIDEO_FORMAT_WMV1;
        else if (par->codec_id == AV_CODEC_ID_WMV2) format->u.video.format = WG_VIDEO_FORMAT_WMV2;
        else if (par->codec_id == AV_CODEC_ID_WMV3) format->u.video.format = WG_VIDEO_FORMAT_WMV3;
        else if (par->codec_tag == FCC('W','M','V','A')) format->u.video.format = WG_VIDEO_FORMAT_WMVA;
        else format->u.video.format = WG_VIDEO_FORMAT_WVC1;
        format->u.video.width = par->width;
        format->u.video.height = par->height;
        video_fps(st, &format->u.video.fps_n, &format->u.video.fps_d);
        copy_codec_data(format->u.video.codec_data, &format->u.video.codec_data_len, par);
        return TRUE;

    case AV_CODEC_ID_MPEG1VIDEO:
        format->major_type = WG_MAJOR_TYPE_VIDEO_MPEG1;
        format->u.video.width = par->width;
        format->u.video.height = par->height;
        video_fps(st, &format->u.video.fps_n, &format->u.video.fps_d);
        return TRUE;

    case AV_CODEC_ID_CINEPAK:
        format->major_type = WG_MAJOR_TYPE_VIDEO_CINEPAK;
        format->u.video.width = par->width;
        format->u.video.height = par->height;
        video_fps(st, &format->u.video.fps_n, &format->u.video.fps_d);
        return TRUE;

    case AV_CODEC_ID_INDEO5:
        format->major_type = WG_MAJOR_TYPE_VIDEO_INDEO;
        format->u.video.width = par->width;
        format->u.video.height = par->height;
        format->u.video.version = 5;
        video_fps(st, &format->u.video.fps_n, &format->u.video.fps_d);
        return TRUE;

    default:
        return FALSE;
    }

    format->major_type = WG_MAJOR_TYPE_AUDIO;
    format->u.audio.format = raw;
    format->u.audio.channels = par->ch_layout.nb_channels;
    format->u.audio.channel_mask = channel_layout_mask(&par->ch_layout);
    format->u.audio.rate = par->sample_rate;
    format->u.audio.depth = bytes * 8;
    format->u.audio.block_align = bytes * format->u.audio.channels;
    format->u.audio.bitrate = format->u.audio.block_align * format->u.audio.rate * 8;
    return TRUE;
}

/* Formats the PE consumers take compressed, with their own decoders downstream. Everything
 * else is decoded here, also for the DirectShow splitters that would pass it on compressed. */
static BOOL codec_passthrough(enum AVCodecID codec)
{
    switch (codec)
    {
    case AV_CODEC_ID_MP1:
    case AV_CODEC_ID_MP2:
    case AV_CODEC_ID_MP3:
    case AV_CODEC_ID_WMAV1:
    case AV_CODEC_ID_WMAV2:
    case AV_CODEC_ID_WMAPRO:
    case AV_CODEC_ID_PCM_U8:
    case AV_CODEC_ID_PCM_S16LE:
    case AV_CODEC_ID_PCM_S24LE:
    case AV_CODEC_ID_PCM_S32LE:
    case AV_CODEC_ID_PCM_F32LE:
    case AV_CODEC_ID_PCM_F64LE:
    case AV_CODEC_ID_WMV1:
    case AV_CODEC_ID_WMV2:
    case AV_CODEC_ID_WMV3:
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_CINEPAK:
    case AV_CODEC_ID_INDEO5:
        return TRUE;
    default:
        return FALSE;
    }
}

/* the stream's natural decoded format */
static void decoded_format(const AVStream *st, struct wg_format *format)
{
    const AVCodecParameters *par = st->codecpar;

    memset(format, 0, sizeof(*format));
    if (par->codec_type == AVMEDIA_TYPE_VIDEO)
    {
        format->major_type = WG_MAJOR_TYPE_VIDEO;
        switch (par->format)
        {
        case AV_PIX_FMT_NV12: format->u.video.format = WG_VIDEO_FORMAT_NV12; break;
        case AV_PIX_FMT_YUYV422: format->u.video.format = WG_VIDEO_FORMAT_YUY2; break;
        case AV_PIX_FMT_UYVY422: format->u.video.format = WG_VIDEO_FORMAT_UYVY; break;
        case AV_PIX_FMT_BGRA: format->u.video.format = WG_VIDEO_FORMAT_BGRA; break;
        case AV_PIX_FMT_BGR0: format->u.video.format = WG_VIDEO_FORMAT_BGRx; break;
        case AV_PIX_FMT_BGR24: format->u.video.format = WG_VIDEO_FORMAT_BGR; break;
        case AV_PIX_FMT_RGBA: format->u.video.format = WG_VIDEO_FORMAT_RGBA; break;
        default: format->u.video.format = WG_VIDEO_FORMAT_I420; break;
        }
        format->u.video.width = par->width;
        format->u.video.height = par->height;
        video_fps(st, &format->u.video.fps_n, &format->u.video.fps_d);
    }
    else
    {
        unsigned int bytes;

        format->major_type = WG_MAJOR_TYPE_AUDIO;
        switch (av_get_packed_sample_fmt(par->format))
        {
        case AV_SAMPLE_FMT_U8: format->u.audio.format = WG_AUDIO_FORMAT_U8; bytes = 1; break;
        case AV_SAMPLE_FMT_S16: format->u.audio.format = WG_AUDIO_FORMAT_S16LE; bytes = 2; break;
        case AV_SAMPLE_FMT_S32: format->u.audio.format = WG_AUDIO_FORMAT_S32LE; bytes = 4; break;
        case AV_SAMPLE_FMT_DBL: format->u.audio.format = WG_AUDIO_FORMAT_F64LE; bytes = 8; break;
        default: format->u.audio.format = WG_AUDIO_FORMAT_F32LE; bytes = 4; break;
        }
        format->u.audio.channels = par->ch_layout.nb_channels ? par->ch_layout.nb_channels : 2;
        format->u.audio.channel_mask = channel_layout_mask(&par->ch_layout);
        format->u.audio.rate = par->sample_rate ? par->sample_rate : 48000;
        format->u.audio.depth = bytes * 8;
        format->u.audio.block_align = bytes * format->u.audio.channels;
        format->u.audio.bitrate = format->u.audio.block_align * format->u.audio.rate * 8;
    }
}

/* the buffer is done with */
static void stream_drop_buffer(struct wg_parser_stream *stream)
{
    stream->has_buffer = FALSE;
    if (stream->picture_held)
        av_frame_unref(stream->picture);
    stream->picture_held = FALSE;
}

static NTSTATUS stream_write_picture(struct wg_parser_stream *stream, BYTE *dst, size_t capacity)
{
    UINT32 size;

    return write_video_frame(&stream->scaler, stream->picture, stream->picture_format, stream->picture_width,
            stream->picture_height, stream->picture_width, stream->picture_height, stream->picture_flip, FALSE,
            dst, MEDIA_MIN(capacity, (size_t)UINT_MAX), &size);
}

static void stream_reset(struct wg_parser_stream *stream)
{
    queue_clear(&stream->queue);
    stream_drop_buffer(stream);
    stream->eos = FALSE;
    stream->eof_sent = FALSE;
    if (stream->codec)
        avcodec_flush_buffers(stream->codec);
    audio_conv_reset(&stream->conv);
    stream->discontinuity = TRUE;
    stream->next_pts = AV_NOPTS_VALUE;
}

static void stream_free(struct wg_parser_stream *stream)
{
    unsigned int i;

    queue_clear(&stream->queue);
    avcodec_free_context(&stream->codec);
    av_frame_free(&stream->frame);
    av_frame_free(&stream->picture);
    scaler_free(&stream->scaler);
    audio_conv_reset(&stream->conv);
    av_channel_layout_uninit(&stream->out_audio.layout);
    free(stream->buffer);
    for (i = 0; i < ARRAY_SIZE(stream->tags); ++i)
        free(stream->tags[i]);
    free(stream);
}

static void parser_close(struct wg_parser *parser)
{
    unsigned int i;

    for (i = 0; i < parser->stream_count; ++i)
        stream_free(parser->streams[i]);
    free(parser->streams);
    free(parser->by_index);
    parser->streams = NULL;
    parser->by_index = NULL;
    parser->stream_count = parser->index_count = 0;
    if (parser->format)
        avformat_close_input(&parser->format);
    if (parser->io)
    {
        av_freep(&parser->io->buffer);
        avio_context_free(&parser->io);
    }
}

static BOOL stream_open_codec(struct wg_parser_stream *stream)
{
    const AVCodec *decoder;
    AVCodecContext *context;
    int ret;

    if (stream->codec)
        return TRUE;
    if (stream->codec_failed)
        return FALSE;
    stream->codec_failed = TRUE;
    if (!(decoder = avcodec_find_decoder(stream->st->codecpar->codec_id))
            || !(context = avcodec_alloc_context3(decoder)))
        return FALSE;
    if ((ret = avcodec_parameters_to_context(context, stream->st->codecpar)) < 0)
        goto fail;
    context->pkt_timebase = stream->st->time_base;
    if (context->codec_type == AVMEDIA_TYPE_VIDEO)
    {
        context->thread_count = VIDEO_THREADS;
        context->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    }
    if ((ret = avcodec_open2(context, decoder, NULL)) < 0)
        goto fail;
    stream->codec = context;
    stream->codec_failed = FALSE;
    return TRUE;

fail:
    LOG("parser %p: stream %u: cannot open the %s decoder: %s", stream->parser, stream->number,
            decoder->name, av_err2str(ret));
    avcodec_free_context(&context);
    return FALSE;
}

static AVPacket *stream_next_packet(struct wg_parser_stream *stream)
{
    struct wg_parser *parser = stream->parser;
    AVPacket *packet;
    int ret;

    while (!stream->queue.head)
    {
        struct wg_parser_stream *owner;

        if (parser->eof || !parser->format)
            return NULL;
        if (!(packet = av_packet_alloc()))
            return NULL;
        if ((ret = av_read_frame(parser->format, packet)) < 0)
        {
            if (ret != AVERROR_EOF && ret != AVERROR_EXIT)
                LOG("parser %p: read failed: %s", parser, av_err2str(ret));
            av_packet_free(&packet);
            parser->eof = TRUE;
            return NULL;
        }
        owner = (unsigned int)packet->stream_index < parser->index_count ? parser->by_index[packet->stream_index] : NULL;
        if (!owner || !owner->enabled || !queue_push(&owner->queue, packet))
        {
            av_packet_free(&packet);
            continue;
        }
        while (owner != stream && owner->queue.bytes > STREAM_QUEUE_LIMIT && owner->queue.count > 1)
        {
            AVPacket *old = queue_pop(&owner->queue);
            av_packet_free(&old);
            owner->discontinuity = TRUE;
        }
    }
    return queue_pop(&stream->queue);
}

static void stream_set_buffer(struct wg_parser_stream *stream, INT64 pts, INT64 duration, BOOL delta, UINT32 size)
{
    struct wg_parser_buffer *info = &stream->info;

    memset(info, 0, sizeof(*info));
    if (pts != AV_NOPTS_VALUE)
    {
        info->pts = pts < 0 ? 0 : pts;
        info->has_pts = 1;
        if (duration > 0)
            stream->next_pts = pts + duration;
    }
    if (duration > 0)
    {
        info->duration = duration;
        info->has_duration = 1;
    }
    info->discontinuity = stream->discontinuity;
    info->delta = delta;
    info->size = size;
    info->stream = stream->number;
    stream->discontinuity = FALSE;
    stream->has_buffer = TRUE;
    if (!stream->buffers++)
        LOG("parser %p: stream %u: first buffer, %u bytes, pts %lld", stream->parser, stream->number,
                size, (long long)(pts == AV_NOPTS_VALUE ? -1 : pts));
}

/* 1: buffer ready; 0: dropped; -1: end of stream */
static int stream_packet_to_buffer(struct wg_parser_stream *stream, AVPacket *packet)
{
    struct wg_parser *parser = stream->parser;
    INT64 pts = stream_time(stream, packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts);
    INT64 duration = packet->duration > 0 ? av_rescale_q(packet->duration, stream->st->time_base, time_100ns) : 0;

    if (parser->has_stop && pts != AV_NOPTS_VALUE && pts >= parser->stop_time)
        return -1;
    if (!grow_buffer(&stream->buffer, &stream->buffer_capacity, packet->size))
        return 0;
    memcpy(stream->buffer, packet->data, packet->size);
    stream_set_buffer(stream, pts, duration, stream->st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO
            && !(packet->flags & AV_PKT_FLAG_KEY), packet->size);
    return 1;
}

/* (v01.57) Settings > Videos' pictures copied less (WINEPS4_MEDIA_DIRECT=0, dlls/mfplat/buffer.c too: as before) */
static BOOL pictures_direct(void)
{
    static int on = -1;
    const char *setting;

    if (on < 0)
        on = !(setting = getenv("WINEPS4_MEDIA_DIRECT")) || strcmp(setting, "0");
    return on;
}

static int stream_frame_to_buffer(struct wg_parser_stream *stream)
{
    struct wg_parser *parser = stream->parser;
    const struct wg_format *want = stream->desired_format.major_type ? &stream->desired_format : &stream->current_format;
    AVFrame *frame = stream->frame;
    INT64 pts = stream_time(stream, frame->best_effort_timestamp), duration = 0;
    UINT32 size;

    if (stream->st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
    {
        wg_video_format format = want->major_type == WG_MAJOR_TYPE_VIDEO && want->u.video.format
                ? want->u.video.format : WG_VIDEO_FORMAT_I420;
        unsigned int width = want->major_type == WG_MAJOR_TYPE_VIDEO && want->u.video.width
                ? abs(want->u.video.width) : frame->width;
        unsigned int height = want->major_type == WG_MAJOR_TYPE_VIDEO && want->u.video.height
                ? abs(want->u.video.height) : frame->height;
        BOOL flip = want->major_type == WG_MAJOR_TYPE_VIDEO && want->u.video.height < 0;
        struct video_layout layout;

        if (frame->duration > 0)
            duration = av_rescale_q(frame->duration, stream->st->time_base, time_100ns);
        else if (stream->current_format.u.video.fps_n)
            duration = av_rescale(10000000, stream->current_format.u.video.fps_d, stream->current_format.u.video.fps_n);
        if (stream->dropping && pts != AV_NOPTS_VALUE && pts + duration <= stream->seek_target)
            return 0;
        stream->dropping = FALSE;
        if (parser->has_stop && pts != AV_NOPTS_VALUE && pts >= parser->stop_time)
            return -1;

        if (!video_layout_init(&layout, format, width, height, FALSE))
            return 0;
        /* (v01.57: a picture swscale can convert is kept as decoded until it is asked for) */
        if (pictures_direct() && (stream->picture || (stream->picture = av_frame_alloc()))
                && video_format_to_av(format) != AV_PIX_FMT_NONE && sws_isSupportedInput(frame->format) && sws_isSupportedOutput(video_format_to_av(format)))
        {
            av_frame_unref(stream->picture);
            av_frame_move_ref(stream->picture, frame);
            stream->picture_held = TRUE;
            stream->picture_format = format;
            stream->picture_width = width;
            stream->picture_height = height;
            stream->picture_flip = flip;
            stream_set_buffer(stream, pts, duration, !(stream->picture->flags & AV_FRAME_FLAG_KEY), layout.size);
            return 1;
        }
        if (!grow_buffer(&stream->buffer, &stream->buffer_capacity, layout.size))
            return 0;
        if (write_video_frame(&stream->scaler, frame, format, width, height, width, height, flip, FALSE,
                stream->buffer, stream->buffer_capacity, &size))
            return 0;
        stream_set_buffer(stream, pts, duration, !(frame->flags & AV_FRAME_FLAG_KEY), size);
        return 1;
    }
    else
    {
        enum AVSampleFormat sample_format = AV_SAMPLE_FMT_FLT;
        unsigned int bytes = 4, channels, rate;
        BOOL s24 = FALSE;
        UINT32 mask;
        int count;

        if (!(want->major_type == WG_MAJOR_TYPE_AUDIO && wg_audio_to_av(want->u.audio.format, &sample_format, &bytes, &s24)))
        {
            want = &stream->current_format;
            wg_audio_to_av(want->u.audio.format, &sample_format, &bytes, &s24);
        }
        channels = want->u.audio.channels ? want->u.audio.channels : frame->ch_layout.nb_channels;
        rate = want->u.audio.rate ? want->u.audio.rate : frame->sample_rate;
        mask = want->u.audio.channel_mask;
        if (!audio_out_init(&stream->out_audio, sample_format, bytes, s24, channels, rate, mask))
            return 0;
        if ((count = convert_audio(&stream->conv, &stream->out_audio, frame, &stream->buffer, &stream->buffer_capacity)) <= 0)
            return 0;
        size = count * stream->out_audio.block_align;
        duration = av_rescale(count, 10000000, rate);
        if (pts == AV_NOPTS_VALUE)
            pts = stream->next_pts;
        if (stream->dropping && pts != AV_NOPTS_VALUE && pts + duration <= stream->seek_target)
            return 0;
        stream->dropping = FALSE;
        if (parser->has_stop && pts != AV_NOPTS_VALUE && pts >= parser->stop_time)
            return -1;
        stream_set_buffer(stream, pts, duration, FALSE, size);
        return 1;
    }
}

/* TRUE: the stream has a buffer; FALSE: end of stream. */
static BOOL stream_fill(struct wg_parser_stream *stream)
{
    AVPacket *packet;
    int ret;

    if (!stream->enabled)
        return FALSE;
    if (stream->has_buffer)
        return TRUE;
    if (stream->eos)
        return FALSE;

    for (;;)
    {
        if (!stream->decode)
        {
            if (!(packet = stream_next_packet(stream)))
                break;
            ret = stream_packet_to_buffer(stream, packet);
            av_packet_free(&packet);
            if (ret > 0)
                return TRUE;
            if (ret < 0)
                break;
            continue;
        }

        if (!stream_open_codec(stream))
            break;
        ret = avcodec_receive_frame(stream->codec, stream->frame);
        if (!ret)
        {
            ret = stream_frame_to_buffer(stream);
            av_frame_unref(stream->frame);
            if (ret > 0)
                return TRUE;
            if (ret < 0)
                break;
            continue;
        }
        if (ret == AVERROR_EOF)
            break;
        if (ret != AVERROR(EAGAIN))
            LOG("parser %p: stream %u: decoding failed: %s", stream->parser, stream->number, av_err2str(ret));
        if (stream->eof_sent)
            break;

        if ((packet = stream_next_packet(stream)))
        {
            if ((ret = avcodec_send_packet(stream->codec, packet)) < 0 && ret != AVERROR(EAGAIN))
                LOG("parser %p: stream %u: decoder refused %d bytes: %s", stream->parser, stream->number,
                        packet->size, av_err2str(ret));
            av_packet_free(&packet);
            continue;
        }
        avcodec_send_packet(stream->codec, NULL);
        stream->eof_sent = TRUE;
    }

    stream->eos = TRUE;
    LOG("parser %p: stream %u: end, %llu buffers", stream->parser, stream->number, (unsigned long long)stream->buffers);
    return FALSE;
}

static NTSTATUS wg_parser_create(void *args)
{
    struct wg_parser_create_params *params = args;
    struct wg_parser *parser;

    if (!media_enabled())
        return STATUS_NOT_SUPPORTED;
    if (!(parser = calloc(1, sizeof(*parser))))
        return E_OUTOFMEMORY;
    pthread_mutex_init(&parser->mutex, NULL);
    pthread_mutex_init(&parser->read_mutex, NULL);
    pthread_cond_init(&parser->read_cond, NULL);
    pthread_cond_init(&parser->read_done_cond, NULL);
    parser->output_compressed = params->output_compressed;
    params->parser = (wg_parser_t)(ULONG_PTR)parser;
    return S_OK;
}

static NTSTATUS wg_parser_destroy(void *args)
{
    struct wg_parser *parser = get_parser(*(wg_parser_t *)args);

    pthread_mutex_lock(&parser->mutex);
    parser_close(parser);
    pthread_mutex_unlock(&parser->mutex);
    pthread_mutex_destroy(&parser->mutex);
    pthread_mutex_destroy(&parser->read_mutex);
    pthread_cond_destroy(&parser->read_cond);
    pthread_cond_destroy(&parser->read_done_cond);
    free(parser);
    return S_OK;
}

static void uri_to_hint(const WCHAR *uri, char *hint, size_t size)
{
    const WCHAR *name = uri;
    size_t len = 0;

    *hint = 0;
    if (!uri)
        return;
    for (; *uri; ++uri)
        if (*uri == '/' || *uri == '\\' || *uri == ':')
            name = uri + 1;
    for (; *name && len + 1 < size; ++name)
        hint[len++] = *name < 0x80 ? (char)*name : '_';
    hint[len] = 0;
}

static char *dup_tag(AVDictionary *metadata, const char *key)
{
    const AVDictionaryEntry *entry = av_dict_get(metadata, key, NULL, 0);
    return entry && entry->value && *entry->value ? strdup(entry->value) : NULL;
}

static NTSTATUS wg_parser_connect(void *args)
{
    const struct wg_parser_connect_params *params = args;
    struct wg_parser *parser = get_parser(params->parser);
    AVFormatContext *format;
    BYTE *io_buffer = NULL;
    char hint[128];
    unsigned int i;
    int ret;

    uri_to_hint(params->uri, hint, sizeof(hint));

    pthread_mutex_lock(&parser->mutex);
    parser->file_size = params->file_size;
    parser->position = 0;
    parser->eof = FALSE;
    parser->has_stop = FALSE;
    pthread_mutex_lock(&parser->read_mutex);
    parser->sink_connected = TRUE;
    pthread_mutex_unlock(&parser->read_mutex);

    if (!(io_buffer = av_malloc(PARSER_IO_SIZE))
            || !(parser->io = avio_alloc_context(io_buffer, PARSER_IO_SIZE, 0, parser, parser_io_read, NULL, parser_io_seek)))
    {
        av_free(io_buffer);
        goto fail;
    }
    if (!(parser->format = avformat_alloc_context()))
        goto fail;
    parser->format->pb = parser->io;
    if ((ret = avformat_open_input(&parser->format, hint, NULL, NULL)) < 0)
    {
        LOG("parser %p: cannot open '%s' (%llu bytes): %s", parser, hint, (unsigned long long)parser->file_size,
                av_err2str(ret));
        goto fail;
    }
    format = parser->format;
    if ((ret = avformat_find_stream_info(format, NULL)) < 0)
        LOG("parser %p: no stream info: %s", parser, av_err2str(ret));
    parser->start_time = format->start_time != AV_NOPTS_VALUE && format->start_time > 0
            ? av_rescale(format->start_time, 10000000, AV_TIME_BASE) : 0;

    if (!(parser->streams = calloc(format->nb_streams, sizeof(*parser->streams)))
            || !(parser->by_index = calloc(format->nb_streams, sizeof(*parser->by_index))))
        goto fail;
    parser->index_count = format->nb_streams;

    LOG("parser %p: '%s', %s, %.2f s, %u streams%s", parser, hint, format->iformat->name,
            format->duration != AV_NOPTS_VALUE ? format->duration / (double)AV_TIME_BASE : 0.0,
            format->nb_streams, parser->output_compressed ? ", compressed output" : "");

    for (i = 0; i < format->nb_streams; ++i)
    {
        AVStream *st = format->streams[i];
        const AVCodecParameters *par = st->codecpar;
        struct wg_parser_stream *stream;
        BOOL has_compressed;

        st->discard = AVDISCARD_ALL;
        if ((par->codec_type != AVMEDIA_TYPE_VIDEO && par->codec_type != AVMEDIA_TYPE_AUDIO)
                || (st->disposition & AV_DISPOSITION_ATTACHED_PIC))
            continue;
        if (!(stream = calloc(1, sizeof(*stream))) || !(stream->frame = av_frame_alloc()))
        {
            free(stream);
            goto fail;
        }
        stream->parser = parser;
        stream->st = st;
        stream->number = parser->stream_count;
        stream->discontinuity = TRUE;
        stream->next_pts = AV_NOPTS_VALUE;

        has_compressed = compressed_format(st, &stream->codec_format);
        if (parser->output_compressed && has_compressed && codec_passthrough(par->codec_id))
        {
            stream->current_format = stream->codec_format;
        }
        else if (avcodec_find_decoder(par->codec_id))
        {
            stream->decode = TRUE;
            decoded_format(st, &stream->current_format);
            if (!has_compressed)
                stream->codec_format = stream->current_format;
        }
        else
        {
            LOG("parser %p: stream %u: %s, no decoder, skipped", parser, i, avcodec_get_name(par->codec_id));
            stream_free(stream);
            continue;
        }

        if (st->duration != AV_NOPTS_VALUE && st->duration > 0)
            stream->duration = av_rescale_q(st->duration, st->time_base, time_100ns);
        else if (format->duration != AV_NOPTS_VALUE && format->duration > 0)
            stream->duration = av_rescale(format->duration, 10000000, AV_TIME_BASE);
        stream->tags[WG_PARSER_TAG_LANGUAGE] = dup_tag(st->metadata, "language");
        stream->tags[WG_PARSER_TAG_NAME] = dup_tag(st->metadata, "title");

        if (par->codec_type == AVMEDIA_TYPE_VIDEO)
            LOG("parser %p: stream %u: video %s %dx%d %u/%u fps -> %s", parser, stream->number,
                    avcodec_get_name(par->codec_id), par->width, par->height, stream->current_format.u.video.fps_n,
                    stream->current_format.u.video.fps_d, stream->decode
                    ? video_format_name(stream->current_format.u.video.format) : "compressed");
        else
            LOG("parser %p: stream %u: audio %s %d Hz %d ch -> %s", parser, stream->number,
                    avcodec_get_name(par->codec_id), par->sample_rate, par->ch_layout.nb_channels,
                    stream->decode ? "decoded" : "compressed");

        parser->streams[parser->stream_count++] = stream;
        parser->by_index[i] = stream;
    }

    if (!parser->stream_count)
    {
        LOG("parser %p: nothing playable", parser);
        goto fail;
    }

    pthread_mutex_unlock(&parser->mutex);
    return S_OK;

fail:
    parser_close(parser);
    pthread_mutex_lock(&parser->read_mutex);
    parser->sink_connected = FALSE;
    pthread_cond_broadcast(&parser->read_cond);
    pthread_mutex_unlock(&parser->read_mutex);
    pthread_mutex_unlock(&parser->mutex);
    return E_FAIL;
}

static NTSTATUS wg_parser_disconnect(void *args)
{
    struct wg_parser *parser = get_parser(*(wg_parser_t *)args);

    pthread_mutex_lock(&parser->read_mutex);
    parser->sink_connected = FALSE;
    pthread_cond_broadcast(&parser->read_cond);
    pthread_cond_broadcast(&parser->read_done_cond);
    pthread_mutex_unlock(&parser->read_mutex);

    pthread_mutex_lock(&parser->mutex);
    parser_close(parser);
    pthread_mutex_unlock(&parser->mutex);
    return S_OK;
}

static NTSTATUS wg_parser_get_stream_count(void *args)
{
    struct wg_parser_get_stream_count_params *params = args;

    params->count = get_parser(params->parser)->stream_count;
    return S_OK;
}

static NTSTATUS wg_parser_get_stream(void *args)
{
    struct wg_parser_get_stream_params *params = args;
    struct wg_parser *parser = get_parser(params->parser);

    params->stream = params->index < parser->stream_count ? (wg_parser_stream_t)(ULONG_PTR)parser->streams[params->index] : 0;
    return S_OK;
}

static NTSTATUS wg_parser_stream_get_current_format(void *args)
{
    const struct wg_parser_stream_get_current_format_params *params = args;

    *params->format = get_stream(params->stream)->current_format;
    return S_OK;
}

static NTSTATUS wg_parser_stream_get_codec_format(void *args)
{
    struct wg_parser_stream_get_codec_format_params *params = args;

    *params->format = get_stream(params->stream)->codec_format;
    return S_OK;
}

static NTSTATUS wg_parser_stream_enable(void *args)
{
    const struct wg_parser_stream_enable_params *params = args;
    struct wg_parser_stream *stream = get_stream(params->stream);
    struct wg_parser *parser = stream->parser;

    pthread_mutex_lock(&parser->mutex);
    stream->desired_format = *params->format;
    if (!stream->decode && (stream->desired_format.major_type == WG_MAJOR_TYPE_VIDEO
            || (stream->desired_format.major_type == WG_MAJOR_TYPE_AUDIO
            && stream->current_format.major_type != WG_MAJOR_TYPE_AUDIO))
            && avcodec_find_decoder(stream->st->codecpar->codec_id))
        stream->decode = TRUE;
    stream->enabled = TRUE;
    stream->st->discard = AVDISCARD_DEFAULT;
    if (stream->desired_format.major_type == WG_MAJOR_TYPE_VIDEO)
        LOG("parser %p: stream %u: enabled, %s %dx%d", parser, stream->number,
                video_format_name(stream->desired_format.u.video.format), stream->desired_format.u.video.width,
                stream->desired_format.u.video.height);
    else if (stream->desired_format.major_type == WG_MAJOR_TYPE_AUDIO)
        LOG("parser %p: stream %u: enabled, audio format %u, %u Hz %u ch", parser, stream->number,
                stream->desired_format.u.audio.format, stream->desired_format.u.audio.rate,
                stream->desired_format.u.audio.channels);
    else
        LOG("parser %p: stream %u: enabled, format type %u", parser, stream->number, stream->desired_format.major_type);
    pthread_mutex_unlock(&parser->mutex);
    return S_OK;
}

static NTSTATUS wg_parser_stream_disable(void *args)
{
    struct wg_parser_stream *stream = get_stream(*(wg_parser_stream_t *)args);
    struct wg_parser *parser = stream->parser;

    pthread_mutex_lock(&parser->mutex);
    stream->enabled = FALSE;
    stream_drop_buffer(stream);
    queue_clear(&stream->queue);
    stream->st->discard = AVDISCARD_ALL;
    pthread_mutex_unlock(&parser->mutex);
    return S_OK;
}

static NTSTATUS wg_parser_stream_get_buffer(void *args)
{
    const struct wg_parser_stream_get_buffer_params *params = args;
    struct wg_parser *parser = get_parser(params->parser);
    struct wg_parser_stream *stream = get_stream(params->stream), *chosen = NULL;
    unsigned int i;

    pthread_mutex_lock(&parser->mutex);
    if (stream)
    {
        if (stream_fill(stream))
            chosen = stream;
    }
    else
    {
        /* the earliest buffer by PTS, as wg_parser.c */
        for (i = 0; i < parser->stream_count; ++i)
        {
            struct wg_parser_stream *candidate = parser->streams[i];

            if (!stream_fill(candidate))
                continue;
            if (!chosen || (candidate->info.has_pts && (!chosen->info.has_pts || candidate->info.pts < chosen->info.pts)))
                chosen = candidate;
        }
    }
    if (!chosen)
    {
        pthread_mutex_unlock(&parser->mutex);
        return S_FALSE;
    }
    *params->buffer = chosen->info;
    pthread_mutex_unlock(&parser->mutex);
    return S_OK;
}

static NTSTATUS wg_parser_stream_copy_buffer(void *args)
{
    const struct wg_parser_stream_copy_buffer_params *params = args;
    struct wg_parser_stream *stream = get_stream(params->stream);
    struct wg_parser *parser = stream->parser;

    pthread_mutex_lock(&parser->mutex);
    if (!stream->has_buffer || params->offset > stream->info.size || params->size > stream->info.size - params->offset)
    {
        pthread_mutex_unlock(&parser->mutex);
        return VFW_E_WRONG_STATE;
    }
    if (stream->picture_held)
    {
        NTSTATUS status;

        if (!params->offset && params->size == stream->info.size)  /* all of it, as it is asked for mostly */
        {
            status = stream_write_picture(stream, params->data, params->size);
            pthread_mutex_unlock(&parser->mutex);
            return status ? E_FAIL : S_OK;
        }
        if (!grow_buffer(&stream->buffer, &stream->buffer_capacity, stream->info.size)
                || stream_write_picture(stream, stream->buffer, stream->buffer_capacity))
        {
            pthread_mutex_unlock(&parser->mutex);
            return E_FAIL;
        }
        av_frame_unref(stream->picture);
        stream->picture_held = FALSE;
    }
    memcpy(params->data, stream->buffer + params->offset, params->size);
    pthread_mutex_unlock(&parser->mutex);
    return S_OK;
}

static NTSTATUS wg_parser_stream_release_buffer(void *args)
{
    struct wg_parser_stream *stream = get_stream(*(wg_parser_stream_t *)args);
    struct wg_parser *parser = stream->parser;

    pthread_mutex_lock(&parser->mutex);
    stream_drop_buffer(stream);
    pthread_mutex_unlock(&parser->mutex);
    return S_OK;
}

static NTSTATUS wg_parser_stream_notify_qos(void *args)
{
    return S_OK;
}

static NTSTATUS wg_parser_stream_get_duration(void *args)
{
    struct wg_parser_stream_get_duration_params *params = args;

    params->duration = get_stream(params->stream)->duration;
    return S_OK;
}

static NTSTATUS wg_parser_stream_get_tag(void *args)
{
    struct wg_parser_stream_get_tag_params *params = args;
    struct wg_parser_stream *stream = get_stream(params->stream);
    UINT32 len;

    if (params->tag >= WG_PARSER_TAG_COUNT)
        return STATUS_INVALID_PARAMETER;
    if (!stream->tags[params->tag])
        return STATUS_NOT_FOUND;
    if ((len = strlen(stream->tags[params->tag]) + 1) > *params->size)
    {
        *params->size = len;
        return STATUS_BUFFER_TOO_SMALL;
    }
    memcpy(params->buffer, stream->tags[params->tag], len);
    return STATUS_SUCCESS;
}

static NTSTATUS wg_parser_stream_seek(void *args)
{
    const struct wg_parser_stream_seek_params *params = args;
    struct wg_parser_stream *stream = get_stream(params->stream);
    struct wg_parser *parser = stream->parser;
    DWORD start_flags = params->start_flags, stop_flags = params->stop_flags;
    unsigned int i;

    pthread_mutex_lock(&parser->mutex);
    if (!parser->format)
    {
        pthread_mutex_unlock(&parser->mutex);
        return S_OK;
    }

    if ((start_flags & AM_SEEKING_PositioningBitsMask) != AM_SEEKING_NoPositioning)
    {
        INT64 target = params->start_pos;
        INT64 timestamp = av_rescale(target + parser->start_time, AV_TIME_BASE, 10000000);
        int ret;

        if ((ret = avformat_seek_file(parser->format, -1, INT64_MIN, timestamp, timestamp, 0)) < 0
                && (ret = av_seek_frame(parser->format, -1, timestamp, AVSEEK_FLAG_BACKWARD)) < 0
                && !target)
            ret = av_seek_frame(parser->format, -1, 0, AVSEEK_FLAG_BYTE);
        LOG("parser %p: seek to %.3f s%s", parser, target / 1e7, ret < 0 ? " failed" : "");
        parser->eof = FALSE;
        for (i = 0; i < parser->stream_count; ++i)
        {
            struct wg_parser_stream *other = parser->streams[i];

            stream_reset(other);
            other->seek_target = target;
            other->dropping = other->decode && target > 0 && !(start_flags & AM_SEEKING_SeekToKeyFrame);
        }
    }

    if ((stop_flags & AM_SEEKING_PositioningBitsMask) != AM_SEEKING_NoPositioning)
    {
        parser->has_stop = params->stop_pos && params->stop_pos < stream->duration;
        parser->stop_time = params->stop_pos;
    }

    pthread_mutex_unlock(&parser->mutex);
    return S_OK;
}

static NTSTATUS wg_init_gstreamer(void *args)
{
    static LONG told;

    if (!media_enabled())
    {
        /* (the PE side asks again each time, once per process is enough) */
        if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "wineps4: media: off (WINEPS4_MEDIA=0)\n");
        return STATUS_NOT_SUPPORTED;
    }
    LOG("FFmpeg %s (avformat %u, avcodec %u)", av_version_info(), avformat_version() >> 16, avcodec_version() >> 16);
    return STATUS_SUCCESS;
}

#else  /* HAVE_FFMPEG */

#define NO_FFMPEG(name) static NTSTATUS name(void *args) { return STATUS_NOT_SUPPORTED; }
NO_FFMPEG(wg_init_gstreamer)
NO_FFMPEG(wg_parser_create)
NO_FFMPEG(wg_parser_destroy)
NO_FFMPEG(wg_parser_connect)
NO_FFMPEG(wg_parser_disconnect)
NO_FFMPEG(wg_parser_get_next_read_offset)
NO_FFMPEG(wg_parser_push_data)
NO_FFMPEG(wg_parser_get_stream_count)
NO_FFMPEG(wg_parser_get_stream)
NO_FFMPEG(wg_parser_stream_get_current_format)
NO_FFMPEG(wg_parser_stream_get_codec_format)
NO_FFMPEG(wg_parser_stream_enable)
NO_FFMPEG(wg_parser_stream_disable)
NO_FFMPEG(wg_parser_stream_get_buffer)
NO_FFMPEG(wg_parser_stream_copy_buffer)
NO_FFMPEG(wg_parser_stream_release_buffer)
NO_FFMPEG(wg_parser_stream_notify_qos)
NO_FFMPEG(wg_parser_stream_get_duration)
NO_FFMPEG(wg_parser_stream_get_tag)
NO_FFMPEG(wg_parser_stream_seek)
NO_FFMPEG(wg_transform_create)
NO_FFMPEG(wg_transform_destroy)
NO_FFMPEG(wg_transform_get_output_type)
NO_FFMPEG(wg_transform_set_output_type)
NO_FFMPEG(wg_transform_push_data)
NO_FFMPEG(wg_transform_read_data)
NO_FFMPEG(wg_transform_get_status)
NO_FFMPEG(wg_transform_drain)
NO_FFMPEG(wg_transform_flush)
NO_FFMPEG(wg_transform_notify_qos)

#endif  /* HAVE_FFMPEG */

const unixlib_entry_t __wine_unix_call_funcs[] =
{
#define X(name) [unix_ ## name] = name
    X(wg_init_gstreamer),

    X(wg_parser_create),
    X(wg_parser_destroy),

    X(wg_parser_connect),
    X(wg_parser_disconnect),

    X(wg_parser_get_next_read_offset),
    X(wg_parser_push_data),

    X(wg_parser_get_stream_count),
    X(wg_parser_get_stream),

    X(wg_parser_stream_get_current_format),
    X(wg_parser_stream_get_codec_format),
    X(wg_parser_stream_enable),
    X(wg_parser_stream_disable),

    X(wg_parser_stream_get_buffer),
    X(wg_parser_stream_copy_buffer),
    X(wg_parser_stream_release_buffer),
    X(wg_parser_stream_notify_qos),

    X(wg_parser_stream_get_duration),
    X(wg_parser_stream_get_tag),
    X(wg_parser_stream_seek),

    X(wg_transform_create),
    X(wg_transform_destroy),
    X(wg_transform_get_output_type),
    X(wg_transform_set_output_type),

    X(wg_transform_push_data),
    X(wg_transform_read_data),
    X(wg_transform_get_status),
    X(wg_transform_drain),
    X(wg_transform_flush),
    X(wg_transform_notify_qos),

    X(wg_muxer_create),
    X(wg_muxer_destroy),
    X(wg_muxer_add_stream),
    X(wg_muxer_start),
    X(wg_muxer_push_sample),
    X(wg_muxer_read_data),
    X(wg_muxer_finalize),
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == unix_wg_funcs_count);

#ifdef _WIN64

typedef ULONG PTR32;

struct wg_media_type32
{
    GUID major;
    UINT32 format_size;
    PTR32 format;
};

static NTSTATUS wow64_wg_parser_connect(void *args)
{
    struct
    {
        wg_parser_t parser;
        PTR32 uri;
        UINT64 file_size;
    } *params32 = args;
    struct wg_parser_connect_params params =
    {
        .parser = params32->parser,
        .uri = ULongToPtr(params32->uri),
        .file_size = params32->file_size,
    };

    return wg_parser_connect(&params);
}

static NTSTATUS wow64_wg_parser_push_data(void *args)
{
    struct
    {
        wg_parser_t parser;
        PTR32 data;
        UINT32 size;
    } *params32 = args;
    struct wg_parser_push_data_params params =
    {
        .parser = params32->parser,
        .data = ULongToPtr(params32->data),
        .size = params32->size,
    };

    return wg_parser_push_data(&params);
}

static NTSTATUS wow64_wg_parser_stream_get_current_format(void *args)
{
    struct
    {
        wg_parser_stream_t stream;
        PTR32 format;
    } *params32 = args;
    struct wg_parser_stream_get_current_format_params params =
    {
        .stream = params32->stream,
        .format = ULongToPtr(params32->format),
    };

    return wg_parser_stream_get_current_format(&params);
}

static NTSTATUS wow64_wg_parser_stream_get_codec_format(void *args)
{
    struct
    {
        wg_parser_stream_t stream;
        PTR32 format;
    } *params32 = args;
    struct wg_parser_stream_get_codec_format_params params =
    {
        .stream = params32->stream,
        .format = ULongToPtr(params32->format),
    };

    return wg_parser_stream_get_codec_format(&params);
}

static NTSTATUS wow64_wg_parser_stream_enable(void *args)
{
    struct
    {
        wg_parser_stream_t stream;
        PTR32 format;
    } *params32 = args;
    struct wg_parser_stream_enable_params params =
    {
        .stream = params32->stream,
        .format = ULongToPtr(params32->format),
    };

    return wg_parser_stream_enable(&params);
}

static NTSTATUS wow64_wg_parser_stream_get_buffer(void *args)
{
    struct
    {
        wg_parser_t parser;
        wg_parser_stream_t stream;
        PTR32 buffer;
    } *params32 = args;
    struct wg_parser_stream_get_buffer_params params =
    {
        .parser = params32->parser,
        .stream = params32->stream,
        .buffer = ULongToPtr(params32->buffer),
    };

    return wg_parser_stream_get_buffer(&params);
}

static NTSTATUS wow64_wg_parser_stream_copy_buffer(void *args)
{
    struct
    {
        wg_parser_stream_t stream;
        PTR32 data;
        UINT32 offset;
        UINT32 size;
    } *params32 = args;
    struct wg_parser_stream_copy_buffer_params params =
    {
        .stream = params32->stream,
        .data = ULongToPtr(params32->data),
        .offset = params32->offset,
        .size = params32->size,
    };

    return wg_parser_stream_copy_buffer(&params);
}

static NTSTATUS wow64_wg_parser_stream_get_tag(void *args)
{
    struct
    {
        wg_parser_stream_t stream;
        wg_parser_tag tag;
        PTR32 buffer;
        PTR32 size;
    } *params32 = args;
    struct wg_parser_stream_get_tag_params params =
    {
        .stream = params32->stream,
        .tag = params32->tag,
        .buffer = ULongToPtr(params32->buffer),
        .size = ULongToPtr(params32->size),
    };

    return wg_parser_stream_get_tag(&params);
}

static NTSTATUS wow64_wg_transform_create(void *args)
{
    struct
    {
        wg_transform_t transform;
        struct wg_media_type32 input_type;
        struct wg_media_type32 output_type;
        struct wg_transform_attrs attrs;
    } *params32 = args;
    struct wg_transform_create_params params =
    {
        .input_type =
        {
            .major = params32->input_type.major,
            .format_size = params32->input_type.format_size,
            .u.format = ULongToPtr(params32->input_type.format),
        },
        .output_type =
        {
            .major = params32->output_type.major,
            .format_size = params32->output_type.format_size,
            .u.format = ULongToPtr(params32->output_type.format),
        },
        .attrs = params32->attrs,
    };
    NTSTATUS ret;

    ret = wg_transform_create(&params);
    params32->transform = params.transform;
    return ret;
}

static NTSTATUS wow64_wg_transform_get_output_type(void *args)
{
    struct
    {
        wg_transform_t transform;
        struct wg_media_type32 media_type;
    } *params32 = args;
    struct wg_transform_get_output_type_params params =
    {
        .transform = params32->transform,
        .media_type =
        {
            .major = params32->media_type.major,
            .format_size = params32->media_type.format_size,
            .u.format = ULongToPtr(params32->media_type.format),
        },
    };
    NTSTATUS status;

    status = wg_transform_get_output_type(&params);
    params32->media_type.major = params.media_type.major;
    params32->media_type.format_size = params.media_type.format_size;
    return status;
}

static NTSTATUS wow64_wg_transform_set_output_type(void *args)
{
    struct
    {
        wg_transform_t transform;
        struct wg_media_type32 media_type;
    } *params32 = args;
    struct wg_transform_set_output_type_params params =
    {
        .transform = params32->transform,
        .media_type =
        {
            .major = params32->media_type.major,
            .format_size = params32->media_type.format_size,
            .u.format = ULongToPtr(params32->media_type.format),
        },
    };

    return wg_transform_set_output_type(&params);
}

static NTSTATUS wow64_wg_transform_push_data(void *args)
{
    struct
    {
        wg_transform_t transform;
        PTR32 sample;
        HRESULT result;
    } *params32 = args;
    struct wg_transform_push_data_params params =
    {
        .transform = params32->transform,
        .sample = ULongToPtr(params32->sample),
    };
    NTSTATUS ret;

    ret = wg_transform_push_data(&params);
    params32->result = params.result;
    return ret;
}

static NTSTATUS wow64_wg_transform_read_data(void *args)
{
    struct
    {
        wg_transform_t transform;
        PTR32 sample;
        HRESULT result;
    } *params32 = args;
    struct wg_transform_read_data_params params =
    {
        .transform = params32->transform,
        .sample = ULongToPtr(params32->sample),
    };
    NTSTATUS ret;

    ret = wg_transform_read_data(&params);
    params32->result = params.result;
    return ret;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
#define X64(name) [unix_ ## name] = wow64_ ## name
    X(wg_init_gstreamer),

    X(wg_parser_create),
    X(wg_parser_destroy),

    X64(wg_parser_connect),
    X(wg_parser_disconnect),

    X(wg_parser_get_next_read_offset),
    X64(wg_parser_push_data),

    X(wg_parser_get_stream_count),
    X(wg_parser_get_stream),

    X64(wg_parser_stream_get_current_format),
    X64(wg_parser_stream_get_codec_format),
    X64(wg_parser_stream_enable),
    X(wg_parser_stream_disable),

    X64(wg_parser_stream_get_buffer),
    X64(wg_parser_stream_copy_buffer),
    X(wg_parser_stream_release_buffer),
    X(wg_parser_stream_notify_qos),

    X(wg_parser_stream_get_duration),
    X64(wg_parser_stream_get_tag),
    X(wg_parser_stream_seek),

    X64(wg_transform_create),
    X(wg_transform_destroy),
    X64(wg_transform_get_output_type),
    X64(wg_transform_set_output_type),

    X64(wg_transform_push_data),
    X64(wg_transform_read_data),
    X(wg_transform_get_status),
    X(wg_transform_drain),
    X(wg_transform_flush),
    X(wg_transform_notify_qos),

    /* (no muxer: the stubs take no parameters) */
    X(wg_muxer_create),
    X(wg_muxer_destroy),
    X(wg_muxer_add_stream),
    X(wg_muxer_start),
    X(wg_muxer_push_sample),
    X(wg_muxer_read_data),
    X(wg_muxer_finalize),
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_wg_funcs_count);

#endif  /* _WIN64 */
