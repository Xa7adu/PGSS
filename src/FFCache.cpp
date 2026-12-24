/*
 * FFCache.cpp
 *
 *  Media decoding with FFmpeg.
 *
 *  The original version was written against FFmpeg 3.x and used three calls
 *  that no longer exist (av_init_packet, av_get_default_channel_layout and the
 *  five argument swr_alloc_set_opts).  It also opened codecs without ever
 *  copying the stream parameters into the codec context, which left decoders
 *  without geometry, sample rate or channel layout.  This rewrite targets the
 *  libav* 61 / swscale 8 / swresample 5 API (FFmpeg 7.x) and adds the
 *  streaming reader the engine needs for movies.
 *
 *  Created on: 2016-10-31
 *      Author: AClarkson
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>

#include "FFCache.hpp"
#include "Util.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace PGSS {

/* How many bytes of PCM ReadAudioFrame hands out at once, so that the caller
 * can queue one OpenAL buffer per call. */
static const size_t AUDIO_CHUNK_BYTES = 32768;
/* 16 bit samples, two channels */
static const int AUDIO_BYTES_PER_SAMPLE_FRAME = 4;

/* Guard against a decoder that keeps answering "feed me" and "drain me" at
 * the same time: rather than spinning forever, give up. */
static const int MAX_STUTTER_RETRIES = 16;

/* How many packets of one stream may wait in its queue while the *other*
 * reader is at the demuxer.  A reader that is alive takes its packets as soon
 * as it needs them, so a queue this long means the other stream is not being
 * read at all (a sound effect decoded from a file that also has pictures) - and
 * the packets are then dropped, oldest first, so what stays queued is still one
 * unbroken run of the stream instead of a mix of the beginning and the end. */
static const size_t MAX_QUEUED_PACKETS = 512;

/* ------------------------------------------------------------------------ */
/* small helpers                                                            */
/* ------------------------------------------------------------------------ */

/* Presentation time stamp of a decoded frame in seconds.  Decoded frames carry
 * the time stamp of the packet they came from (best_effort_timestamp) in the
 * time base stored in the codec context, which openDecoder() sets to the
 * stream time base. */
static double frameSeconds(const AVFrame *frame, const AVStream *stream) {
    int64_t pts = frame->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) {
        pts = frame->pts;
    }
    if (pts == AV_NOPTS_VALUE || stream == nullptr) {
        return -1.0;
    }
    return static_cast<double>(pts) * av_q2d(stream->time_base);
}

/* Open the decoder of `stream`, copying its parameters into the context. */
static AVCodecContext *openDecoder(AVStream *stream) {
    const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (codec == nullptr) {
        Util::Log(1, "no decoder for codec id %d", static_cast<int>(stream->codecpar->codec_id));
        return nullptr;
    }
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (ctx == nullptr) {
        return nullptr;
    }
    /* Without this copy the decoder knows neither the frame size, nor the
     * sample rate, nor the channel layout of the stream. */
    if (avcodec_parameters_to_context(ctx, stream->codecpar) < 0) {
        avcodec_free_context(&ctx);
        return nullptr;
    }
    ctx->pkt_timebase = stream->time_base;  /* time base of decoded frames */
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        return nullptr;
    }
    return ctx;
}

/* ------------------------------------------------------------------------ */
/* FFStream                                                                 */
/* ------------------------------------------------------------------------ */
struct FFStreamImpl {
    AVFormatContext *format = nullptr;

    /* ---- custom IO (see OpenBytes) ---------------------------------------
     * A container opened over a block of memory instead of a file reads
     * through this AVIOContext: avio pulls bytes from `bytes` via memRead /
     * memSeek below instead of from an open file.  `format->flags` carries
     * AVFMT_FLAG_CUSTOM_IO, which tells avformat_close_input() to leave
     * `avio` alone; Close() closes it after the format is gone.
     * `pos` is the read position avio has reached; the caller's block is
     * never written and stays owned by the caller. */
    AVIOContext *avio = nullptr;
    const unsigned char *bytes = nullptr;
    size_t size = 0;
    size_t pos = 0;

    AVStream *videoStream = nullptr;
    AVCodecContext *videoCtx = nullptr;
    AVStream *audioStream = nullptr;
    AVCodecContext *audioCtx = nullptr;
    SwrContext *swrCtx = nullptr;          /* sample format / channel layout conversion */
    AVFrame *frame = nullptr;              /* scratch frame for decoder output */

    /* picture rescaling */
    SwsContext *swsCtx = nullptr;
    int swsWidth = 0;
    int swsHeight = 0;
    int swsSrcFormat = AV_PIX_FMT_NONE;
    unsigned char *rgbaBuffer = nullptr;   /* swscale destination */
    int rgbaLinesize = 0;                  /* 32 byte aligned, as swscale likes it */

    /* ---- demuxing -------------------------------------------------------
     * One packet queue per stream.  A container holds the two streams
     * interleaved in the *one* position av_read_frame() reads from, and the
     * video and the audio reader take turns at that position, so a packet that
     * belongs to the stream that is not being read right now is not waste: it
     * is that stream's next input, and it has to be parked here, in the order
     * the container gave it.  Throwing it away is how a movie with a sound
     * track lost every picture: keeping the soundtrack ahead of the picture
     * reads the packets that hold those pictures past.  A packet handed to the
     * wrong decoder is worse than a dropped one, which is why there is one
     * queue per stream and not one "pending packet" shared by both. */
    enum StreamRole { ROLE_VIDEO = 0, ROLE_AUDIO = 1, ROLE_COUNT = 2 };
    std::deque<AVPacket *> packetQueue[ROLE_COUNT];
    /* The stream index each queue's packets carry, so a packet read from the
     * demuxer can be recognised instead of guessed at. */
    int videoStreamIndex = -1;
    int audioStreamIndex = -1;
    /* av_read_frame() has answered "no more packets" for this file.  It is a
     * property of the container, not of a stream: both readers see the same
     * end, and each of them then drains the queue it still holds. */
    bool demuxEof = false;
    /* Packets thrown away because a reader fell this far behind (see
     * stashPacket); counted so that Close() can report them. */
    unsigned long long droppedPackets[ROLE_COUNT] = { 0, 0 };
    AVPacket *scratch = nullptr;           /* the packet av_read_frame writes into */

    /* draining bookkeeping: "this decoder has been sent the flush packet" */
    bool videoFlushed = false;
    bool audioFlushed = false;
    bool swrDrained = false;

    /* resampled audio waiting to be handed out (interleaved S16, stereo) */
    std::vector<unsigned char> audioOut;
    double audioPts = -1.0;                /* time stamp of the audio above */
    double position = -1.0;                /* seconds of the last video frame */
};

/* Free every packet waiting in one stream's queue. */
static void clearPacketQueue(std::deque<AVPacket *> &queue) {
    for (AVPacket *packet : queue) {
        av_packet_free(&packet);
    }
    queue.clear();
}

/* Park a packet just read from the demuxer in the queue of the stream it
 * belongs to, oldest first, so that its decoder gets them in container order.
 * A queue that has reached its cap means the reader of that stream is not
 * reading at all (a sound effect decoded from a file that also has pictures),
 * and then the oldest packet goes: what stays queued is still one unbroken run
 * of the stream instead of its first 512 packets. */
static void stashPacket(FFStreamImpl *d, int role, AVPacket *packet) {
    static const char *const roleName[FFStreamImpl::ROLE_COUNT] = { "video", "audio" };
    std::deque<AVPacket *> &queue = d->packetQueue[role];
    if (queue.size() >= MAX_QUEUED_PACKETS) {
        AVPacket *oldest = queue.front();
        queue.pop_front();
        av_packet_free(&oldest);
        if (d->droppedPackets[role] == 0) {
            Util::Log(1, "the %s stream is not being read: dropping its packets, "
                      "oldest first, past %zu of them", roleName[role], MAX_QUEUED_PACKETS);
        }
        ++d->droppedPackets[role];
    }
    AVPacket *copy = av_packet_alloc();
    if (copy == nullptr) {
        return;  /* the packet is simply lost; the stream skips a frame */
    }
    av_packet_move_ref(copy, packet);   /* 'packet' comes back empty */
    queue.push_back(copy);
}

FFStream::FFStream() : impl(new FFStreamImpl()) {}

FFStream::~FFStream() {
    Close();
}

void FFStream::Close() {
    if (!impl) {
        return;
    }
    FFStreamImpl *d = impl.get();
    for (int role = 0; role < FFStreamImpl::ROLE_COUNT; ++role) {
        clearPacketQueue(d->packetQueue[role]);
        if (d->droppedPackets[role] > 0) {
            Util::Log(2, "media closed: %llu %s packets were dropped because that "
                      "stream was never read", d->droppedPackets[role],
                      role == FFStreamImpl::ROLE_VIDEO ? "video" : "audio");
            d->droppedPackets[role] = 0;
        }
    }
    if (d->scratch) {
        av_packet_free(&d->scratch);
    }
    if (d->frame) {
        av_frame_free(&d->frame);
    }
    if (d->swsCtx) {
        sws_freeContext(d->swsCtx);
        d->swsCtx = nullptr;
    }
    if (d->rgbaBuffer) {
        av_free(d->rgbaBuffer);
        d->rgbaBuffer = nullptr;
    }
    if (d->swrCtx) {
        swr_free(&d->swrCtx);
    }
    if (d->videoCtx) {
        avcodec_free_context(&d->videoCtx);
    }
    if (d->audioCtx) {
        avcodec_free_context(&d->audioCtx);
    }
    if (d->format) {
        avformat_close_input(&d->format);
    }
    /* A custom IO reader is ours to close (AVFMT_FLAG_CUSTOM_IO told avformat
     * to leave it alone); it goes after the format, its last user. Closed by
     * hand rather than through avio_close(): a context from avio_alloc_context()
     * owns exactly two av_malloc'd blocks, its buffer and itself, and freeing
     * them directly sidesteps the option-table teardown avio_close() performs on
     * contexts avformat allocated for itself. */
    if (d->avio) {
        av_free(d->avio->buffer);
        av_free(d->avio);
        d->avio = nullptr;
    }
    d->bytes = nullptr;
    d->size = d->pos = 0;
    d->videoStream = d->audioStream = nullptr;
    d->videoStreamIndex = d->audioStreamIndex = -1;
    d->demuxEof = false;
    d->audioOut.clear();
    d->swrDrained = d->videoFlushed = d->audioFlushed = false;
    d->position = -1.0;
    d->audioPts = -1.0;
}

bool FFStream::IsOpen() const {
    return impl && impl->format != nullptr;
}

/* Build the audio conversion context: any input layout / sample format becomes
 * interleaved 16 bit stereo at the native sample rate, so that no resampling
 * artifacts are introduced. */
static int buildSwr(FFStreamImpl *d) {
    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, 2);
    AVChannelLayout inLayout = d->audioCtx->ch_layout;
    int ret = swr_alloc_set_opts2(&d->swrCtx,
                                  &outLayout, AV_SAMPLE_FMT_S16, d->audioCtx->sample_rate,
                                  &inLayout, d->audioCtx->sample_fmt, d->audioCtx->sample_rate,
                                  0, nullptr);
    av_channel_layout_uninit(&outLayout);
    if (ret < 0 || d->swrCtx == nullptr) {
        return PG_ERR_UNKNOWN_FORMAT;
    }
    if (swr_init(d->swrCtx) < 0) {
        swr_free(&d->swrCtx);
        return PG_ERR_UNKNOWN_FORMAT;
    }
    return PG_ERR_OK;
}

/* avio read callback for OpenBytes: copy the next bytes out of the caller's
 * block, advancing `pos`; EOF (not an error) once the block is exhausted. */
static int memRead(void *opaque, uint8_t *buf, int bufSize) {
    FFStreamImpl *d = static_cast<FFStreamImpl *>(opaque);
    if (d->pos >= d->size) {
        return AVERROR_EOF;
    }
    const size_t remaining = d->size - d->pos;
    const size_t n = remaining < static_cast<size_t>(bufSize) ? remaining
                                                              : static_cast<size_t>(bufSize);
    std::memcpy(buf, d->bytes + d->pos, n);
    d->pos += n;
    return static_cast<int>(n);
}

/* avio seek callback for the same: the block is fixed and fully known, so
 * seeking is exact.  AVSEEK_SIZE asks for the size of the "file"; AVSEEK_FORCE
 * only tells avio that a real file descriptor would have needed no lseek, so
 * its bit is dropped here. */
static int64_t memSeek(void *opaque, int64_t offset, int whence) {
    FFStreamImpl *d = static_cast<FFStreamImpl *>(opaque);
    if (whence == AVSEEK_SIZE) {
        return static_cast<int64_t>(d->size);
    }
    int64_t base;
    switch (whence & ~AVSEEK_FORCE) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = static_cast<int64_t>(d->pos); break;
    case SEEK_END: base = static_cast<int64_t>(d->size); break;
    default: return -1;
    }
    const int64_t target = base + offset;
    if (target < 0) {
        return -1;
    }
    d->pos = static_cast<size_t>(target);
    return target;
}

/* Everything an Open() does once the container is up and stream_info has been
 * collected, shared with OpenBytes(): find and open the best video stream,
 * then the best audio stream (optional: a movie with no sound is fine), and
 * allocate the packet / frame scratch every read needs.
 *
 * Neither path is closed here - the caller already owns `d` and calls Close()
 * on failure.  `label` only appears in the log lines. */
static int prepareStreams(FFStreamImpl *d, const char *label) {
    /* The video stream is the interesting one; audio is optional. */
    const AVCodec *codec = nullptr;
    int index = av_find_best_stream(d->format, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (index >= 0) {
        d->videoStream = d->format->streams[index];
        d->videoCtx = openDecoder(d->videoStream);
        if (d->videoCtx == nullptr) {
            d->videoStream = nullptr;
        } else {
            d->videoStreamIndex = index;
        }
    }
    codec = nullptr;
    index = av_find_best_stream(d->format, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (index >= 0) {
        d->audioStream = d->format->streams[index];
        d->audioCtx = openDecoder(d->audioStream);
        if (d->audioCtx == nullptr
                || buildSwr(d) != PG_ERR_OK) {
            if (d->audioCtx) {
                avcodec_free_context(&d->audioCtx);
            }
            d->audioStream = nullptr;
        } else {
            d->audioStreamIndex = index;
        }
    }

    if (d->videoStream == nullptr && d->audioStream == nullptr) {
        Util::Log(0, "no decodable stream in \"%s\"", label);
        return PG_ERR_UNKNOWN_FORMAT;
    }

    d->scratch = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (d->scratch == nullptr || d->frame == nullptr) {
        return PG_ERR_OUT_OF_MEMORY;
    }
    d->position = 0.0;
    return PG_ERR_OK;
}

int FFStream::Open(const std::string &requested) {
    Close();

    /* Files on disk are named "rzysong.TTF" / "0-8-0.MP3" while the scripts ask
     * for the lower case spelling, so paths go through the resolver. */
    std::string path = Util::ResolvePath(requested);
    if (!Util::FileExists(path)) {
        Util::Log(0, "cannot open media \"%s\"", requested.c_str());
        return PG_ERR_BAD_FILE;
    }

    FFStreamImpl *d = impl.get();
    int ret = avformat_open_input(&d->format, path.c_str(), nullptr, nullptr);
    if (ret < 0 || d->format == nullptr) {
        Util::Log(0, "avformat_open_input failed for \"%s\"", path.c_str());
        Close();
        return PG_ERR_BAD_FILE;
    }
    if (avformat_find_stream_info(d->format, nullptr) < 0) {
        Util::Log(0, "avformat_find_stream_info failed for \"%s\"", path.c_str());
        Close();
        return PG_ERR_BAD_FILE;
    }

    const int prepared = prepareStreams(d, path.c_str());
    if (prepared != PG_ERR_OK) {
        Close();
        return prepared;
    }

    Util::Log(2, "opened media \"%s\" (%dx%d video, audio %s)", path.c_str(),
              Width(), Height(), HasAudio() ? "yes" : "no");
    return PG_ERR_OK;
}

int FFStream::OpenBytes(const void *bytes, size_t size) {
    Close();
    if (bytes == nullptr || size == 0) {
        Util::Log(0, "OpenBytes: empty buffer");
        return PG_ERR_INVALID_ARG;
    }

    FFStreamImpl *d = impl.get();
    d->bytes = static_cast<const unsigned char *>(bytes);
    d->size = size;
    d->pos = 0;

    /* The reader FFmpeg needs: its own buffer (freed by av_free() in Close(),
     * together with the AVIOContext right after it) fed by
     * memRead from the caller's block, which is only pointed at, never owned
     * or written. */
    static const int ioBufferSize = 4096;
    unsigned char *ioBuffer = static_cast<unsigned char *>(av_malloc(ioBufferSize));
    if (ioBuffer == nullptr) {
        Close();
        return PG_ERR_OUT_OF_MEMORY;
    }
    d->avio = avio_alloc_context(ioBuffer, ioBufferSize, 0, d, memRead, nullptr,
                                 memSeek);
    if (d->avio == nullptr) {
        /* avio_alloc_context() did not take the buffer back on failure. */
        av_free(ioBuffer);
        Close();
        return PG_ERR_OUT_OF_MEMORY;
    }

    AVFormatContext *format = avformat_alloc_context();
    if (format == nullptr) {
        Close();
        return PG_ERR_OUT_OF_MEMORY;
    }
    format->pb = d->avio;
    /* Without this flag avformat would try to avio_close() the reader we
     * handed it - and the flag is also what makes avformat_open_input() leave
     * `pb` alone on its error paths. */
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    d->format = format;

    /* No file name to probe: the demuxer is picked from the bytes themselves. */
    int ret = avformat_open_input(&d->format, nullptr, nullptr, nullptr);
    if (ret < 0 || d->format == nullptr) {
        Util::Log(0, "avformat_open_input failed for a %zu byte memory block", size);
        Close();
        return PG_ERR_BAD_FILE;
    }
    if (avformat_find_stream_info(d->format, nullptr) < 0) {
        Util::Log(0, "avformat_find_stream_info failed for a %zu byte memory block", size);
        Close();
        return PG_ERR_BAD_FILE;
    }

    const int prepared = prepareStreams(d, "picture inside a buffer");
    if (prepared != PG_ERR_OK) {
        Close();
        return prepared;
    }

    Util::Log(2, "opened media from %zu bytes (%dx%d video, audio %s)", size,
              Width(), Height(), HasAudio() ? "yes" : "no");
    return PG_ERR_OK;
}

int FFStream::Width() const {
    return (impl && impl->videoCtx) ? impl->videoCtx->width : 0;
}

int FFStream::Height() const {
    return (impl && impl->videoCtx) ? impl->videoCtx->height : 0;
}

double FFStream::Duration() const {
    if (!impl || !impl->format) {
        return 0.0;
    }
    if (impl->format->duration != AV_NOPTS_VALUE && impl->format->duration > 0) {
        return static_cast<double>(impl->format->duration) / AV_TIME_BASE;
    }
    if (impl->videoStream && impl->videoStream->duration != AV_NOPTS_VALUE) {
        return static_cast<double>(impl->videoStream->duration)
               * av_q2d(impl->videoStream->time_base);
    }
    return 0.0;
}

double FFStream::FrameRate() const {
    if (!impl || !impl->videoStream) {
        return 0.0;
    }
    return av_q2d(av_guess_frame_rate(impl->format, impl->videoStream, nullptr));
}

bool FFStream::HasAudio() const {
    return impl && impl->audioStream != nullptr;
}

int FFStream::AudioSampleRate() const {
    return (impl && impl->audioCtx) ? impl->audioCtx->sample_rate : 0;
}

int FFStream::AudioChannels() const {
    return (impl && impl->audioCtx) ? 2 : 0;
}

double FFStream::Position() const {
    return impl ? impl->position : 0.0;
}

/* Walk the demuxer forward until this stream's queue has something in it.
 *
 * Packets of the *other* stream are met on the way, and they are not waste: the
 * demuxer has one position and every container interleaves, so a packet that is
 * not wanted here is that stream's next input and goes into its queue.  A
 * packet of a stream the engine never opened (subtitles, data) is the only one
 * that may be dropped, because nothing in this engine would ever read it. */
static int pullPackets(FFStreamImpl *d, int mine, int other) {
    const int mineIndex = (mine == FFStreamImpl::ROLE_VIDEO) ? d->videoStreamIndex
                                                             : d->audioStreamIndex;
    const int otherIndex = (other == FFStreamImpl::ROLE_VIDEO) ? d->videoStreamIndex
                                                               : d->audioStreamIndex;
    while (d->packetQueue[mine].empty() && !d->demuxEof) {
        av_packet_unref(d->scratch);
        int ret = av_read_frame(d->format, d->scratch);
        if (ret < 0) {
            if (ret != AVERROR_EOF) {
                Util::Log(1, "av_read_frame stopped with %d", ret);
            }
            d->demuxEof = true;   /* the end of the file, for both readers */
            break;
        }
        if (d->scratch->stream_index == mineIndex) {
            AVPacket *copy = av_packet_alloc();
            if (copy == nullptr) {
                return PG_ERR_OUT_OF_MEMORY;
            }
            av_packet_move_ref(copy, d->scratch);   /* 'scratch' comes back empty */
            d->packetQueue[mine].push_back(copy);
            break;
        }
        if (otherIndex >= 0 && d->scratch->stream_index == otherIndex) {
            stashPacket(d, other, d->scratch);
            continue;
        }
        av_packet_unref(d->scratch);
    }
    return d->packetQueue[mine].empty() ? PG_ERR_NO_OBJECT : PG_ERR_OK;
}

/* Give the decoder something to work on: the next packet *of its own stream*
 * (which may mean walking the demuxer and parking the packets met on the way in
 * the queue of the stream they belong to), or - once the file has ended and this
 * stream's queue is empty - the flush packet, exactly once.  Returns
 *    1  input was provided (or the decoder was flushed),
 *    0  the decoder refused the packet, drain it first,
 *   PG_ERR_NO_OBJECT  nothing is left to feed,
 *   any other negative value  an error. */
static int feedDecoder(FFStreamImpl *d, int mine, int other, AVCodecContext *ctx,
                       bool &flushed) {
    if (d->packetQueue[mine].empty()) {
        int pulled = pullPackets(d, mine, other);
        if (pulled < 0 && pulled != PG_ERR_NO_OBJECT) {
            return pulled;
        }
        if (d->packetQueue[mine].empty()) {
            if (flushed) {
                return PG_ERR_NO_OBJECT;
            }
            flushed = true;
            avcodec_send_packet(ctx, nullptr);  /* drain the decoder */
            return 1;
        }
    }
    AVPacket *packet = d->packetQueue[mine].front();
    int ret = avcodec_send_packet(ctx, packet);
    if (ret == 0) {
        d->packetQueue[mine].pop_front();
        av_packet_free(&packet);
        return 1;
    }
    if (ret == AVERROR(EAGAIN)) {
        /* The decoder is full: the packet stays at the front of the queue, and
         * the very same packet is offered again after the caller drains it. */
        return 0;
    }
    d->packetQueue[mine].pop_front();
    av_packet_free(&packet);
    if (ret == AVERROR_INVALIDDATA) {
        av_log(nullptr, AV_LOG_WARNING, "skipping damaged packet\n");
        return 1;
    }
    return ret < 0 ? ret : PG_ERR_BAD_FILE;
}

int FFStream::ReadVideoFrame(Bitmap &data, double *ptsOut) {
    FFStreamImpl *d = impl.get();
    if (!d->format || d->videoCtx == nullptr) {
        return PG_ERR_UNKNOWN_FORMAT;
    }

    int stutters = 0;
    for (;;) {
        int ret = avcodec_receive_frame(d->videoCtx, d->frame);
        if (ret == 0) {
            break;
        }
        if (ret == AVERROR_EOF) {
            return PG_ERR_NO_OBJECT;
        }
        if (ret != AVERROR(EAGAIN)) {
            Util::Log(0, "video decode error %d", ret);
            return PG_ERR_BAD_FILE;
        }
        int fed = feedDecoder(d, FFStreamImpl::ROLE_VIDEO, FFStreamImpl::ROLE_AUDIO,
                              d->videoCtx, d->videoFlushed);
        if (fed == PG_ERR_NO_OBJECT) {
            return PG_ERR_NO_OBJECT;
        }
        if (fed < 0) {
            Util::Log(0, "video feed error %d", fed);
            return PG_ERR_BAD_FILE;
        }
        if (fed == 0 && ++stutters > MAX_STUTTER_RETRIES) {
            Util::Log(0, "video decoder made no progress");
            return PG_ERR_BAD_FILE;
        }
    }

    AVFrame *frame = d->frame;
    int width = frame->width;
    int height = frame->height;
    if (width <= 0 || height <= 0) {
        return PG_ERR_BAD_FILE;
    }

    /* (Re)create the rescaling context when the incoming picture differs from
     * the previous one; movies change geometry at key frames and stills are
     * decoded in their native pixel format (PAL8 for an indexed PNG). */
    if (d->swsCtx == nullptr || width != d->swsWidth || height != d->swsHeight
            || frame->format != d->swsSrcFormat) {
        if (d->swsCtx) {
            sws_freeContext(d->swsCtx);
            d->swsCtx = nullptr;
        }
        d->swsCtx = sws_getContext(width, height, static_cast<AVPixelFormat>(frame->format),
                                   width, height, AV_PIX_FMT_RGBA, SWS_BILINEAR,
                                   nullptr, nullptr, nullptr);
        if (d->swsCtx == nullptr) {
            Util::Log(0, "sws_getContext failed for %dx%d format %d", width, height, frame->format);
            return PG_ERR_UNKNOWN_FORMAT;
        }
        int linesize = (width * 4 + 31) & ~31;
        av_free(d->rgbaBuffer);
        d->rgbaBuffer = static_cast<unsigned char *>(
                av_malloc(static_cast<size_t>(linesize) * static_cast<size_t>(height)));
        if (d->rgbaBuffer == nullptr) {
            sws_freeContext(d->swsCtx);
            d->swsCtx = nullptr;
            return PG_ERR_OUT_OF_MEMORY;
        }
        d->rgbaLinesize = linesize;
        d->swsWidth = width;
        d->swsHeight = height;
        d->swsSrcFormat = frame->format;
    }

    if (int err = data.Resize(static_cast<size_t>(width), static_cast<size_t>(height));
            err != PG_ERR_OK) {
        return err;
    }

    /* For PAL8 pictures swscale picks the palette up from srcData[1]. */
    const uint8_t *srcData[AV_NUM_DATA_POINTERS] = {};
    int srcLinesize[AV_NUM_DATA_POINTERS] = {};
    for (int i = 0; i < AV_NUM_DATA_POINTERS; i++) {
        srcData[i] = frame->data[i];
        srcLinesize[i] = frame->linesize[i];
    }
    uint8_t *dstData[AV_NUM_DATA_POINTERS] = {d->rgbaBuffer, nullptr, nullptr, nullptr};
    int dstLinesize[AV_NUM_DATA_POINTERS] = {d->rgbaLinesize, 0, 0, 0};
    sws_scale(d->swsCtx, srcData, srcLinesize, 0, height, dstData, dstLinesize);

    int err = data.Paste(0, 0, static_cast<size_t>(width), static_cast<size_t>(height),
                         reinterpret_cast<const char *>(d->rgbaBuffer),
                         static_cast<size_t>(d->rgbaLinesize));

    double seconds = frameSeconds(frame, d->videoStream);
    if (seconds >= 0.0) {
        d->position = seconds;
    }
    if (ptsOut != nullptr) {
        *ptsOut = seconds;
    }
    return err;
}

/* Push one decoded audio frame (or, with frame == nullptr, the tail that is
 * still inside the resampler) into the staging buffer. */
static void appendResampled(FFStreamImpl *d, AVFrame *frame) {
    int inSamples = frame ? frame->nb_samples : 0;
    int inRate = d->audioCtx->sample_rate;
    int outRate = inRate;  /* buildSwr keeps the native rate */
    int64_t pending = swr_get_delay(d->swrCtx, inRate);
    int capacity = static_cast<int>(
            av_rescale_rnd(pending + inSamples, outRate, inRate, AV_ROUND_UP)) + 256;

    size_t base = d->audioOut.size();
    d->audioOut.resize(base + static_cast<size_t>(capacity) * AUDIO_BYTES_PER_SAMPLE_FRAME);
    uint8_t *outPointer = d->audioOut.data() + base;

    const uint8_t *inData[AV_NUM_DATA_POINTERS] = {};
    if (frame != nullptr) {
        for (int i = 0; i < AV_NUM_DATA_POINTERS; i++) {
            inData[i] = frame->data[i];
        }
    }
    int converted = swr_convert(d->swrCtx, &outPointer, capacity,
                                inSamples > 0 ? inData : nullptr, inSamples);
    if (converted < 0) {
        d->audioOut.resize(base);
        return;
    }
    d->audioOut.resize(base + static_cast<size_t>(converted) * AUDIO_BYTES_PER_SAMPLE_FRAME);
    if (frame != nullptr && d->audioPts < 0.0) {
        d->audioPts = frameSeconds(frame, d->audioStream);
    }
}

int FFStream::ReadAudioFrame(const unsigned char **pcmOut, int *lenOut, double *ptsOut) {
    FFStreamImpl *d = impl.get();
    if (!d->format || d->audioCtx == nullptr || d->swrCtx == nullptr) {
        return PG_ERR_UNKNOWN_FORMAT;
    }

    bool finished = false;
    int stutters = 0;
    for (;;) {
        finished = d->audioFlushed && d->swrDrained;
        if (!d->audioOut.empty()
                && (finished || d->audioOut.size() >= AUDIO_CHUNK_BYTES)) {
            *pcmOut = d->audioOut.data();
            *lenOut = static_cast<int>(d->audioOut.size());
            d->audioOut.clear();
            if (ptsOut != nullptr) {
                *ptsOut = d->audioPts;
            }
            d->audioPts = -1.0;
            return PG_ERR_OK;
        }

        int ret = avcodec_receive_frame(d->audioCtx, d->frame);
        if (ret == 0) {
            appendResampled(d, d->frame);
            continue;
        }
        if (ret == AVERROR_EOF || (ret == AVERROR(EAGAIN) && d->audioFlushed)) {
            /* Decoder done: flush the resampler once, then the stream is over. */
            if (!d->swrDrained) {
                d->swrDrained = true;
                appendResampled(d, nullptr);
                continue;
            }
            return d->audioOut.empty() ? PG_ERR_NO_OBJECT : PG_ERR_OK;
        }
        if (ret != AVERROR(EAGAIN)) {
            Util::Log(0, "audio decode error %d", ret);
            return PG_ERR_BAD_FILE;
        }

        int fed = feedDecoder(d, FFStreamImpl::ROLE_AUDIO, FFStreamImpl::ROLE_VIDEO,
                              d->audioCtx, d->audioFlushed);
        if (fed == PG_ERR_NO_OBJECT) {
            if (!d->swrDrained) {
                d->swrDrained = true;
                appendResampled(d, nullptr);
                continue;
            }
            return d->audioOut.empty() ? PG_ERR_NO_OBJECT : PG_ERR_OK;
        }
        if (fed < 0) {
            Util::Log(0, "audio feed error %d", fed);
            return PG_ERR_BAD_FILE;
        }
        if (fed == 0 && ++stutters > MAX_STUTTER_RETRIES) {
            Util::Log(0, "audio decoder made no progress");
            return PG_ERR_BAD_FILE;
        }
    }
}

int FFStream::Seek(double seconds) {
    FFStreamImpl *d = impl.get();
    if (!d->format) {
        return PG_ERR_NO_OBJECT;
    }
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    /* -1 as stream index means "AV_TIME_BASE units, seek all streams" and
     * BACKWARD lands on the key frame before the wanted position. */
    if (av_seek_frame(d->format, -1, static_cast<int64_t>(seconds * AV_TIME_BASE),
                      AVSEEK_FLAG_BACKWARD) < 0) {
        return PG_ERR_BAD_FILE;
    }
    /* Everything the demuxer produced before the jump belongs to the position we
     * just left: both queues are emptied and the "the file is over" flag is
     * taken back, because after a seek there is a file to read again. */
    for (int role = 0; role < FFStreamImpl::ROLE_COUNT; ++role) {
        clearPacketQueue(d->packetQueue[role]);
    }
    d->demuxEof = false;
    if (d->videoCtx) {
        avcodec_flush_buffers(d->videoCtx);
        d->videoFlushed = false;
    }
    if (d->audioCtx) {
        avcodec_flush_buffers(d->audioCtx);
        d->audioFlushed = false;
        d->swrDrained = false;
        d->audioOut.clear();
        d->audioPts = -1.0;
        /* A resampler cannot be rewound: start it from scratch. */
        swr_free(&d->swrCtx);
        if (buildSwr(d) != PG_ERR_OK) {
            d->audioStream = nullptr;
            avcodec_free_context(&d->audioCtx);
        }
    }
    d->position = seconds;
    return PG_ERR_OK;
}

/* ------------------------------------------------------------------------ */
/* FFLoader                                                                 */
/* ------------------------------------------------------------------------ */
FFLoader::FFLoader() {
    avformat_network_init();
}

FFLoader::~FFLoader() {
    avformat_network_deinit();
}

FFLoader &FFLoader::GetInstance() {
    static FFLoader instance;  /* created on first use, destroyed at exit */
    return instance;
}

int FFLoader::DetectFileType(const std::string &path) const {
    std::string extension = Util::FileExtension(path);
    if (extension == "bmp") return PG_FILE_BMP;
    if (extension == "jpg" || extension == "jpeg") return PG_FILE_JPEG;
    if (extension == "png") return PG_FILE_PNG;
    if (extension == "wav") return PG_FILE_WAV;
    if (extension == "mp3") return PG_FILE_MP3;
    if (extension == "ogg" || extension == "oga") return PG_FILE_OGG;
    if (extension == "ttf" || extension == "otf") return PG_FILE_TTF;

    /* Unusual suffix: let FFmpeg probe the file itself. */
    AVFormatContext *probe = nullptr;
    if (avformat_open_input(&probe, Util::ResolvePath(path).c_str(), nullptr, nullptr) < 0
            || probe == nullptr) {
        return PG_FILE_UNKNOWN;
    }
    int type = PG_FILE_UNKNOWN;
    if (avformat_find_stream_info(probe, nullptr) >= 0) {
        const AVCodec *codec = nullptr;
        if (av_find_best_stream(probe, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0) >= 0) {
            type = PG_FILE_MOVIE;
        } else {
            codec = nullptr;
            if (av_find_best_stream(probe, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0) >= 0) {
                type = PG_FILE_MP3;  /* an unknown audio container is treated like one */
            }
        }
    }
    avformat_close_input(&probe);
    return type;
}

int FFLoader::LoadPicData(const std::string &path, Bitmap &data) const {
    FFStream stream;
    int err = stream.Open(path);
    if (err != PG_ERR_OK) {
        return err;
    }
    if (stream.Width() == 0 || stream.Height() == 0) {
        return PG_ERR_UNKNOWN_FORMAT;
    }
    return stream.ReadVideoFrame(data);
}

int FFLoader::LoadPicBytes(const void *bytes, size_t size, Bitmap &data) const {
    FFStream stream;
    int err = stream.OpenBytes(bytes, size);
    if (err != PG_ERR_OK) {
        return err;
    }
    if (stream.Width() == 0 || stream.Height() == 0) {
        return PG_ERR_UNKNOWN_FORMAT;
    }
    return stream.ReadVideoFrame(data);
}

int FFLoader::LoadAudioData(const std::string &path, AudioData &data) const {
    FFStream stream;
    int err = stream.Open(path);
    if (err != PG_ERR_OK) {
        data.clear();
        return err;
    }
    if (!stream.HasAudio()) {
        data.clear();
        return PG_ERR_UNKNOWN_FORMAT;
    }

    data.clear();
    data.channels = stream.AudioChannels();
    data.sampleRate = stream.AudioSampleRate();
    if (data.channels <= 0 || data.sampleRate <= 0) {
        data.clear();
        return PG_ERR_UNKNOWN_FORMAT;
    }

    /* The whole file, cut into pieces of at most PG_MAX_AUDIO_FRAME_SIZE
     * bytes: a song that runs for minutes comes back complete, in the order
     * the file holds it, and nothing is truncated.  ReadAudioFrame hands out
     * AUDIO_CHUNK_BYTES at a time, so a piece ends on one of those chunk
     * boundaries and can overshoot the cap by less than one chunk; the last
     * piece is whatever is left of the file. */
    std::vector<unsigned char> piece;
    const unsigned char *pcm = nullptr;
    int length = 0;
    for (;;) {
        err = stream.ReadAudioFrame(&pcm, &length);
        if (err == PG_ERR_NO_OBJECT) {
            break;
        }
        if (err != PG_ERR_OK) {
            data.clear();
            return err;
        }
        piece.insert(piece.end(), pcm, pcm + length);
        if (piece.size() >= static_cast<size_t>(PG_MAX_AUDIO_FRAME_SIZE)) {
            data.pieces.push_back(std::move(piece));
            piece.clear();   /* the moved-from vector keeps its capacity */
        }
    }
    if (!piece.empty()) {
        data.pieces.push_back(std::move(piece));
    }
    if (data.pieces.empty()) {
        data.clear();
        return PG_ERR_BAD_FILE;
    }
    Util::Log(2, "decoded \"%s\": %.1f s of %d Hz %d ch audio in %zu pieces",
              path.c_str(), data.duration(), data.sampleRate, data.channels,
              data.pieces.size());
    return PG_ERR_OK;
}

} // namespace PGSS
