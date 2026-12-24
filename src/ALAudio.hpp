/*
 * ALAudio.hpp
 *
 *  OpenAL audio controller: background music (looped, from memory), one shot
 *  sound effects and a streaming source that carries the sound track of a
 *  movie.  Everything is routed through one device / context pair.
 *
 *  Sound is optional.  A machine without any audio output must not stop the
 *  engine, so Open() reports whether a device could be opened and every other
 *  entry point quietly does nothing when that is not the case (IsReady()).
 *
 *  Assets are decoded by FFLoader into 16 bit PCM before they reach this class;
 *  OpenAL only ever sees interleaved samples plus a sample rate, which keeps
 *  the FFmpeg dependency out of this file.
 *
 *  Created on: 2026-04-17
 *      Author: AClarkson
 */

#ifndef ALAUDIO_HPP_
#define ALAUDIO_HPP_

#include <deque>
#include <string>
#include <vector>

#include "PGSSEnums.h"

class ALCdevice;
class ALCcontext;

namespace PGSS {

/* Background music and a movie soundtrack are played from a queue of buffers.
 * The queue is kept around in this struct so that the buffers can be released
 * in one go. */
class ALCtrl {
private:
    typedef struct _ALItem {
        unsigned int sourceId;
        std::vector<unsigned int> bufferIds;
        std::string fileName;
        int sampleRate;      /* needed again when the buffers are refilled */
        int channels;
        _ALItem();
    } ALItem;

    constexpr static float zeros[6] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };

    ALCdevice *device;
    ALCcontext *context;
    ALItem bgmItem;
    std::vector<ALItem> seItems;

    /* Streaming (movie audio): samples of the buffers that already left the
     * queue, used to report the playback position. */
    ALItem streamItem;
    bool streamActive;
    unsigned long long streamPlayedFrames;
    float streamVolume;
    /* OpenAL does not report the length of the buffers that already left the
     * queue, so the engine remembers it: one entry per queued buffer. */
    std::deque<unsigned long long> streamBufferFrames;

    float bgmVolume;
    float seVolume;
    float globalVolume;

    ALCtrl();
    void InitItem(ALItem &s, bool looping);
    void UnrefItem(ALItem &s);      /* stop, unqueue and delete its buffers */
    void DelItem(ALItem &s);        /* UnrefItem plus delete the source */
    /* Turn PCM into buffers and attach them to the source. */
    int AppendBuffers(ALItem &s, const unsigned char *pcm, size_t bytes);
    /* Remove the buffers the movie soundtrack source is done with and add
     * their length to streamPlayedFrames. */
    void DrainStreamBuffers();
    /* Seconds of the attached buffers that the position being played has not
     * reached yet - the part of the queue that is still to be heard.  It counts
     * buffers OpenAL is *done* with too, so a caller that wants the true lead
     * has to drain them first, which is what StreamLeadSeconds() does. */
    double queuedSeconds() const;
    /* true while the source is actually running (AL_PLAYING).  A queue that ran
     * out of buffers, or a source played while it was empty, leaves the source
     * stopped, and StreamSubmit() has to start it again after the refill. */
    bool StreamIsPlaying() const;

public:
    /* singleton implementation */
    ALCtrl(const ALCtrl &) = delete;
    ALCtrl &operator=(const ALCtrl &) = delete;
    static ALCtrl &GetInstance();

    /* Open the default output device when `enabled`.  Returns PG_ERR_OK even
     * when `enabled` is false or no device exists: audio is then simply
     * silent.  PG_ERR_CANNOT_INIT_AL is only reported for a hard failure. */
    int Open(bool enabled);
    void Close();
    bool IsEnabled() const { return context != nullptr; }   /* a device is open */

    /* global (listener) volume, 0.0 .. 1.0 */
    float GetGlobalVolume() const;
    void SetGlobalVolume(float volume);

    /* background music, played in a loop */
    const std::string &GetBGMName() const { return bgmItem.fileName; }
    int PlayBGM(const char *fileName);   /* "" or nullptr stops the music */
    int GetBGMState() const;             /* PG_PLAYSTAT_* */
    void SetBGMState(int type);
    float GetBGMVolume() const;
    void SetBGMVolume(float volume);

    /* one shot sound effects.  `volume` < 0 selects the current SE volume.
     * Finished effects are reaped by UpdateSE(), which the engine calls once
     * per rendered frame. */
    float GetSEVolume() const;
    void SetSEVolume(float volume);
    int PlaySE(const char *fileName, float volume = -1.0f);
    void UpdateSE();
    void ClearSE();

    /* ---- streaming source for the sound track of a movie ---- */
    /* Allocates a non looping source.  Returns PG_ERR_OK on success. */
    int StreamOpen(int sampleRate, int channels);
    bool IsStreamOpen() const { return streamItem.sourceId != 0; }
    /* Queue one chunk of PCM (interleaved 16 bit, `streamItem.channels`). */
    int StreamSubmit(const unsigned char *pcm, size_t bytes);
    /* Seconds of queued samples the position being heard has not reached yet -
     * how much sound is in hand before the queue runs dry.  This call reaps the
     * buffers OpenAL is done with, so it is not const.  The caller refills when
     * it drops below what it wants to stay ahead by; a queue that holds more
     * than that, or holds nothing because the stream is closed, answers 0. */
    double StreamLeadSeconds();
    void StreamPause();
    void StreamResume();
    /* Stop and throw away everything that is queued (used on seek and stop). */
    void StreamReset();
    void StreamSetVolume(float volume);
    float GetStreamVolume() const { return streamVolume; }
    /* Seconds of audio that have already been played (this call reaps
     * finished buffers, so it is not const). */
    double StreamPosition();

    virtual ~ALCtrl();
};

} // namespace PGSS
#endif /* ALAUDIO_HPP_ */
