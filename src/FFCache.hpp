/*
 * FFCache.hpp
 *
 *  Media decoding on top of FFmpeg.
 *
 *  Two different jobs are needed by the engine and both live here:
 *
 *    FFLoader  - "give me the whole asset at once": the first video frame of
 *                a picture file as an RGBA bitmap (textures, still images),
 *                or the complete audio of a file as 16 bit PCM samples, split
 *                into pieces of at most PG_MAX_AUDIO_FRAME_SIZE bytes each
 *                (the background music and the sound effects are played from
 *                memory, so that they can loop without seeking).
 *
 *    FFStream  - "give me the next frame of this container": a movie file is
 *                opened once and decoded on demand, one video frame per
 *                ReadVideoFrame() call and one packet of interleaved 16 bit
 *                stereo PCM per ReadAudioFrame() call.  This is what the Movie
 *                class uses; a 3 minute clip must not be decoded into memory
 *                up front.
 *
 *  The whole implementation lives in FFCache.cpp; the FFmpeg types never
 *  reach the rest of the engine (FFStream keeps them behind a private
 *  implementation pointer), so changing FFmpeg versions does not force the
 *  other translation units to be recompiled.
 *
 *  Created on: 2016-10-31
 *      Author: AClarkson
 */

#ifndef FFCACHE_HPP_
#define FFCACHE_HPP_

#include <memory>
#include <string>
#include <vector>

#include "Bitmap.hpp"
#include "PGSSEnums.h"

namespace PGSS {

/* Decoded audio: interleaved signed 16 bit samples.  A file comes back as a
 * list of pieces, each at most PG_MAX_AUDIO_FRAME_SIZE bytes (the last one
 * may be shorter), in the order the file holds them - a song of any length is
 * returned complete, nothing is truncated.  The sample rate and the number
 * of channels are those of the source stream; FFLoader only normalises the
 * *sample format* (any input becomes S16) and the channel layout (mono or
 * stereo out, more channels are down mixed to stereo). */
struct AudioData {
    std::vector<std::vector<unsigned char>> pieces;   /* PCM pieces, file order */
    int sampleRate = 0;
    int channels = 0;

    int sampleSize() const { return channels * 2; }        /* bytes per frame */
    size_t byteCount() const {
        size_t total = 0;
        for (const std::vector<unsigned char> &piece : pieces) {
            total += piece.size();
        }
        return total;
    }
    size_t frameCount() const {
        return sampleSize() ? byteCount() / static_cast<size_t>(sampleSize()) : 0;
    }
    double duration() const {
        return (sampleRate > 0 && sampleSize() > 0)
                ? static_cast<double>(frameCount()) / sampleRate : 0.0;
    }
    void clear() { pieces.clear(); sampleRate = channels = 0; }
};

/* ------------------------------------------------------------------------ */
/* One shot loaders                                                         */
/* ------------------------------------------------------------------------ */
class FFLoader {
private:
    FFLoader();

public:
    FFLoader(const FFLoader &) = delete;
    FFLoader &operator=(const FFLoader &) = delete;
    static FFLoader &GetInstance();

    /* PG_FILE_* for the extension, PG_FILE_MOVIE for every other container
     * that FFmpeg can open (the caller uses it to decide whether a file should
     * be treated as a still picture, as a movie or as a font). */
    int DetectFileType(const std::string &path) const;

    /* First decodable video frame of `path` written into `data` as RGBA. */
    int LoadPicData(const std::string &path, Bitmap &data) const;

    /* The same for a picture that is not a file: the bytes of a PNG or a JPEG
     * inside a glTF model, or any other container held in memory, decoded
     * through a container opened over the buffer instead of over a path.
     * `size` is how many bytes `bytes` holds. */
    int LoadPicBytes(const void *bytes, size_t size, Bitmap &data) const;

    /* Complete audio of `path`. */
    int LoadAudioData(const std::string &path, AudioData &data) const;

    ~FFLoader();
};

/* ------------------------------------------------------------------------ */
/* On demand (streaming) reader                                             */
/* ------------------------------------------------------------------------ */
struct FFStreamImpl;  /* opaque, defined in FFCache.cpp */

class FFStream {
private:
    std::unique_ptr<FFStreamImpl> impl;

public:
    FFStream();
    ~FFStream();

    /* Not copyable: it owns decoders and file handles. */
    FFStream(const FFStream &) = delete;
    FFStream &operator=(const FFStream &) = delete;

    /* Open the container and prepare its best video stream (and its best
     * audio stream when one exists).  Returns PG_ERR_OK, PG_ERR_BAD_FILE or
     * PG_ERR_UNKNOWN_FORMAT. */
    int Open(const std::string &path);

    /* The same container, opened over a block of memory instead of a file:
     * the PNG or JPEG bytes a glTF model carries inside itself.  The bytes
     * are read, never written, and must stay readable until Close(). */
    int OpenBytes(const void *bytes, size_t size);

    void Close();
    bool IsOpen() const;

    /* stream description */
    int Width() const;
    int Height() const;
    double Duration() const;     /* seconds, 0.0 when the container hides it */
    double FrameRate() const;    /* frames per second, 0.0 when unknown */
    bool HasAudio() const;
    int AudioSampleRate() const; /* rate of the samples returned by ReadAudioFrame */
    int AudioChannels() const;   /* always 2 once the stream is open */

    /* Decode the next video frame into `data` (RGBA).  *ptsOut, when asked
     * for, receives the presentation time stamp in seconds.
     * Returns PG_ERR_OK on success and PG_ERR_NO_OBJECT at the end of the
     * stream; any other value is a decoding error. */
    int ReadVideoFrame(Bitmap &data, double *ptsOut = nullptr);

    /* Decode until at least one frame of audio is available.  *pcmOut points
     * at an internal buffer of *lenOut interleaved S16 samples (2 channels),
     * valid until the next call.  Returns PG_ERR_OK, PG_ERR_NO_OBJECT at the
     * end of the audio stream, or another error code. */
    int ReadAudioFrame(const unsigned char **pcmOut, int *lenOut, double *ptsOut = nullptr);

    /* Jump to `seconds` (best effort: key frames only). */
    int Seek(double seconds);

    /* Presentation position of the last returned frame, in seconds. */
    double Position() const;
};

} // namespace PGSS

#endif /* FFCACHE_HPP_ */
