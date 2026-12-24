/*
 * ALAudio.cpp
 *
 *  OpenAL output: background music, sound effects and the streamed soundtrack
 *  of a movie.
 *
 *  Changes compared with the first version of this file:
 *    - the device is opened by Open() instead of the constructor, so that the
 *      engine can start without touching the sound system (--no-audio) and so
 *      that a machine without an audio device is reported instead of crashing
 *      later on, when the first function used the null context;
 *    - decoded audio arrives as plain 16 bit PCM plus a sample rate from
 *      FFLoader.  The old code smuggled the samples out of FFmpeg through a
 *      callback that created the OpenAL buffers inside the decoder loop and
 *      hardcoded 44.1 kHz stereo, which broke every other file;
 *    - PlaySE() never called alSourcePlay(), so sound effects were queued to
 *      the source but stayed silent;
 *    - a second, streamed source was added for movie audio.
 *
 *  Created on: 2016-10-30
 *      Author: AClarkson
 */

#include <AL/al.h>
#include <AL/alc.h>

#include <cstring>
#include <deque>
#include <vector>

#include "ALAudio.hpp"
#include "FFCache.hpp"
#include "Util.hpp"

namespace PGSS {

/* OpenAL buffers of this size: big enough to keep the queue filled, small
 * enough for the refill logic of the movie soundtrack. */
static const size_t AL_BUFFER_BYTES = 65536;

ALCtrl::_ALItem::_ALItem()
    : sourceId(0), bufferIds(), fileName(), sampleRate(0), channels(0) {}

ALCtrl &ALCtrl::GetInstance() {
    static ALCtrl instance;  /* created on first use, destroyed at exit */
    return instance;
}

ALCtrl::ALCtrl()
    : device(nullptr), context(nullptr), bgmItem(), seItems(), streamItem(),
      streamActive(false), streamPlayedFrames(0), streamVolume(1.0f),
      bgmVolume(1.0f), seVolume(1.0f), globalVolume(1.0f) {}

int ALCtrl::Open(bool enabled) {
    if (context != nullptr) {
        return PG_ERR_OK;  /* already up */
    }
    if (!enabled) {
        Util::Log(1, "audio disabled by request");
        return PG_ERR_OK;
    }

    device = alcOpenDevice(nullptr);
    if (device == nullptr) {
        Util::Log(1, "no audio output device available, running silent");
        return PG_ERR_OK;
    }
    context = alcCreateContext(device, nullptr);
    if (context == nullptr || !alcMakeContextCurrent(context)) {
        Util::Log(1, "cannot create an OpenAL context, running silent");
        if (context != nullptr) {
            alcDestroyContext(context);
        }
        alcCloseDevice(device);
        context = nullptr;
        device = nullptr;
        return PG_ERR_CANNOT_INIT_AL;
    }

    /* Everything is played at the listener position: the engine does not
     * spatialise sound. */
    alListenerfv(AL_POSITION, zeros);
    alListenerfv(AL_VELOCITY, zeros);
    alListenerfv(AL_ORIENTATION, zeros);
    alListenerf(AL_GAIN, globalVolume);

    InitItem(bgmItem, true);
    Util::Log(1, "audio device: %s", alcGetString(device, ALC_DEVICE_SPECIFIER));
    return PG_ERR_OK;
}

void ALCtrl::Close() {
    if (context == nullptr) {
        return;
    }
    ClearSE();
    DelItem(bgmItem);
    StreamReset();
    if (streamItem.sourceId != 0) {
        alDeleteSources(1, &streamItem.sourceId);
        streamItem.sourceId = 0;
    }
    alcMakeContextCurrent(nullptr);
    alcDestroyContext(context);
    if (device != nullptr) {
        alcCloseDevice(device);
    }
    context = nullptr;
    device = nullptr;
}

void ALCtrl::InitItem(ALItem &s, bool looping) {
    unsigned int sourceId = 0;
    alGenSources(1, &sourceId);
    alSourcef(sourceId, AL_PITCH, 1.0f);
    alSourcef(sourceId, AL_GAIN, 1.0f);
    alSourcefv(sourceId, AL_POSITION, zeros);
    alSourcefv(sourceId, AL_VELOCITY, zeros);
    alSourcei(sourceId, AL_LOOPING, looping ? AL_TRUE : AL_FALSE);
    s.sourceId = sourceId;
    s.bufferIds.clear();
    s.fileName.clear();
    s.sampleRate = s.channels = 0;
}

/* Pick the sample format OpenAL expects for the given channel count. */
static ALenum sampleFormat(int channels) {
    return channels >= 2 ? AL_FORMAT_STEREO16 : AL_FORMAT_MONO16;
}

/* Buffers attached to a source.  A buffer OpenAL is done with stays attached -
 * and stays counted here - until the application unqueues it, which is what
 * DrainStreamBuffers() does. */
static int queuedCount(unsigned int sourceId) {
    int queued = 0;
    alGetSourcei(sourceId, AL_BUFFERS_QUEUED, &queued);
    return queued;
}

int ALCtrl::AppendBuffers(ALItem &s, const unsigned char *pcm, size_t bytes) {
    if (context == nullptr || s.sourceId == 0 || pcm == nullptr || bytes == 0) {
        return PG_ERR_INVALID_ARG;
    }
    if (s.sampleRate <= 0 || s.channels <= 0) {
        return PG_ERR_INVALID_ARG;
    }

    size_t frameBytes = static_cast<size_t>(s.channels) * 2;
    ALenum format = sampleFormat(s.channels);
    size_t chunk = AL_BUFFER_BYTES - (AL_BUFFER_BYTES % frameBytes);

    for (size_t offset = 0; offset < bytes; offset += chunk) {
        size_t size = bytes - offset < chunk ? bytes - offset : chunk;
        unsigned int bufferId = 0;
        alGenBuffers(1, &bufferId);
        if (bufferId == 0) {
            return PG_ERR_OUT_OF_MEMORY;
        }
        alBufferData(bufferId, format, pcm + offset, static_cast<ALsizei>(size),
                     static_cast<ALsizei>(s.sampleRate));
        ALenum error = alGetError();
        if (error != AL_NO_ERROR) {
            Util::Log(0, "alBufferData failed for buffer %u, code %d", bufferId, error);
            alDeleteBuffers(1, &bufferId);
            return PG_ERR_OUT_OF_MEMORY;
        }
        s.bufferIds.push_back(bufferId);
        alSourceQueueBuffers(s.sourceId, 1, &bufferId);
    }
    return PG_ERR_OK;
}

void ALCtrl::UnrefItem(ALItem &s) {
    if (context == nullptr || s.sourceId == 0) {
        s.bufferIds.clear();
        return;
    }
    if (!s.bufferIds.empty()) {
        alSourceStop(s.sourceId);
        /* A stopped source still has its buffers attached: unqueue everything
         * before deleting them. */
        int queued = 0;
        alGetSourcei(s.sourceId, AL_BUFFERS_QUEUED, &queued);
        while (queued-- > 0) {
            unsigned int bufferId = 0;
            alSourceUnqueueBuffers(s.sourceId, 1, &bufferId);
            if (bufferId != 0) {
                alDeleteBuffers(1, &bufferId);
            }
        }
        s.bufferIds.clear();
    }
    s.fileName.clear();
}

void ALCtrl::DelItem(ALItem &s) {
    UnrefItem(s);
    if (context != nullptr && s.sourceId != 0) {
        alDeleteSources(1, &s.sourceId);
    }
    s.sourceId = 0;
}

/* ------------------------------------------------------------------------ */
/* background music                                                         */
/* ------------------------------------------------------------------------ */
int ALCtrl::PlayBGM(const char *fileName) {
    if (context == nullptr) {
        return PG_ERR_OK;  /* silent: nothing to do */
    }
    if (fileName == nullptr || *fileName == '\0') {
        UnrefItem(bgmItem);
        return PG_ERR_OK;
    }

    AudioData audio;
    int error = FFLoader::GetInstance().LoadAudioData(fileName, audio);
    if (error != PG_ERR_OK) {
        Util::Log(0, "cannot decode \"%s\" for playback", fileName);
        UnrefItem(bgmItem);
        return error;
    }

    alSourceStop(bgmItem.sourceId);
    UnrefItem(bgmItem);
    bgmItem.sampleRate = audio.sampleRate;
    bgmItem.channels = audio.channels;
    /* The file arrives as pieces of at most PG_MAX_AUDIO_FRAME_SIZE bytes;
     * queue every one of them, in order.  A looping source loops its whole
     * buffer queue, so the song loops complete. */
    for (const std::vector<unsigned char> &piece : audio.pieces) {
        if (AppendBuffers(bgmItem, piece.data(), piece.size()) != PG_ERR_OK) {
            UnrefItem(bgmItem);
            return PG_ERR_OUT_OF_MEMORY;
        }
    }
    bgmItem.fileName = fileName;
    alSourcef(bgmItem.sourceId, AL_GAIN, bgmVolume);
    /* A looping source loops its whole buffer queue. */
    alSourcei(bgmItem.sourceId, AL_LOOPING, AL_TRUE);
    alSourcePlay(bgmItem.sourceId);
    return PG_ERR_OK;
}

int ALCtrl::GetBGMState() const {
    if (context == nullptr || bgmItem.sourceId == 0 || bgmItem.fileName.empty()) {
        return PG_PLAYSTAT_STOPPED;
    }
    int state = AL_INITIAL;
    alGetSourcei(bgmItem.sourceId, AL_SOURCE_STATE, &state);
    switch (state) {
    case AL_PLAYING:
        return PG_PLAYSTAT_PLAYING;
    case AL_PAUSED:
        return PG_PLAYSTAT_PAUSED;
    default:
        return PG_PLAYSTAT_STOPPED;
    }
}

void ALCtrl::SetBGMState(int type) {
    if (context == nullptr || bgmItem.sourceId == 0 || bgmItem.fileName.empty()) {
        return;
    }
    switch (type) {
    case PG_PLAYSTAT_PLAYING:
        alSourcePlay(bgmItem.sourceId);
        break;
    case PG_PLAYSTAT_PAUSED:
        alSourcePause(bgmItem.sourceId);
        break;
    case PG_PLAYSTAT_STOPPED:
        alSourceStop(bgmItem.sourceId);
        break;
    default:
        break;
    }
}

float ALCtrl::GetBGMVolume() const { return bgmVolume; }

void ALCtrl::SetBGMVolume(float volume) {
    bgmVolume = volume;
    if (context != nullptr && bgmItem.sourceId != 0) {
        alSourcef(bgmItem.sourceId, AL_GAIN, volume);
    }
}

/* ------------------------------------------------------------------------ */
/* sound effects                                                            */
/* ------------------------------------------------------------------------ */
float ALCtrl::GetSEVolume() const { return seVolume; }

void ALCtrl::SetSEVolume(float volume) {
    seVolume = volume;
    if (context == nullptr) {
        return;
    }
    for (ALItem &item : seItems) {
        if (item.sourceId != 0) {
            alSourcef(item.sourceId, AL_GAIN, volume);
        }
    }
}

int ALCtrl::PlaySE(const char *fileName, float volume) {
    if (context == nullptr || fileName == nullptr || *fileName == '\0') {
        return PG_ERR_OK;
    }
    AudioData audio;
    int error = FFLoader::GetInstance().LoadAudioData(fileName, audio);
    if (error != PG_ERR_OK) {
        Util::Log(0, "cannot decode \"%s\" for playback", fileName);
        return error;
    }

    ALItem item;
    InitItem(item, false);  /* one shot */
    item.sampleRate = audio.sampleRate;
    item.channels = audio.channels;
    for (const std::vector<unsigned char> &piece : audio.pieces) {
        if (AppendBuffers(item, piece.data(), piece.size()) != PG_ERR_OK) {
            DelItem(item);
            return PG_ERR_OUT_OF_MEMORY;
        }
    }
    item.fileName = fileName;
    alSourcef(item.sourceId, AL_GAIN, volume < 0.0f ? seVolume : volume);
    /* The original forgot this: the buffers were queued but the source never
     * started, so a sound effect stayed inaudible. */
    alSourcePlay(item.sourceId);
    seItems.push_back(item);
    return PG_ERR_OK;
}

void ALCtrl::UpdateSE() {
    if (context == nullptr) {
        return;
    }
    size_t write = 0;
    for (size_t read = 0; read < seItems.size(); read++) {
        int state = AL_INITIAL;
        alGetSourcei(seItems[read].sourceId, AL_SOURCE_STATE, &state);
        if (state == AL_PLAYING || state == AL_PAUSED) {
            if (write != read) {
                seItems[write] = seItems[read];
            }
            write++;
        } else {
            DelItem(seItems[read]);
        }
    }
    seItems.resize(write);
}

void ALCtrl::ClearSE() {
    if (context == nullptr) {
        seItems.clear();
        return;
    }
    for (ALItem &item : seItems) {
        DelItem(item);
    }
    seItems.clear();
}

/* ------------------------------------------------------------------------ */
/* global volume                                                            */
/* ------------------------------------------------------------------------ */
float ALCtrl::GetGlobalVolume() const {
    if (context == nullptr) {
        return globalVolume;
    }
    ALfloat value = 1.0f;
    alGetListenerf(AL_GAIN, &value);
    return value;
}

void ALCtrl::SetGlobalVolume(float volume) {
    globalVolume = volume;
    if (context != nullptr) {
        alListenerf(AL_GAIN, volume);
    }
}

/* ------------------------------------------------------------------------ */
/* streamed movie soundtrack                                                */
/* ------------------------------------------------------------------------ */
int ALCtrl::StreamOpen(int sampleRate, int channels) {
    if (context == nullptr) {
        return PG_ERR_OK;
    }
    if (streamItem.sourceId == 0) {
        InitItem(streamItem, false);  /* never looped: the caller feeds it */
        streamBufferFrames.clear();
        streamPlayedFrames = 0;
    } else {
        StreamReset();
    }
    streamItem.sampleRate = sampleRate;
    streamItem.channels = channels > 0 ? channels : 2;
    alSourcef(streamItem.sourceId, AL_GAIN, streamVolume);
    streamActive = true;
    return PG_ERR_OK;
}

void ALCtrl::StreamReset() {
    if (context == nullptr || streamItem.sourceId == 0) {
        return;
    }
    double unheard = queuedSeconds();
    int dropped = queuedCount(streamItem.sourceId);
    alSourceStop(streamItem.sourceId);
    UnrefItem(streamItem);
    streamBufferFrames.clear();
    streamPlayedFrames = 0;
    streamActive = false;
    if (unheard > 0.0) {
        Util::Log(2, "stream reset: %d queued buffers holding %.3f s of samples that "
                  "had not been heard yet were thrown away", dropped, unheard);
    }
}

int ALCtrl::StreamSubmit(const unsigned char *pcm, size_t bytes) {
    if (context == nullptr || streamItem.sourceId == 0 || !streamActive) {
        return PG_ERR_OK;
    }
    DrainStreamBuffers();

    size_t frameBytes = static_cast<size_t>(streamItem.channels) * 2;
    if (pcm == nullptr || bytes < frameBytes) {
        return PG_ERR_OK;
    }
    unsigned int bufferId = 0;
    alGenBuffers(1, &bufferId);
    if (bufferId == 0) {
        return PG_ERR_OUT_OF_MEMORY;
    }
    alBufferData(bufferId, sampleFormat(streamItem.channels), pcm,
                 static_cast<ALsizei>(bytes), static_cast<ALsizei>(streamItem.sampleRate));
    if (alGetError() != AL_NO_ERROR) {
        alDeleteBuffers(1, &bufferId);
        return PG_ERR_OUT_OF_MEMORY;
    }
    streamItem.bufferIds.push_back(bufferId);
    streamBufferFrames.push_back(bytes / frameBytes);
    alSourceQueueBuffers(streamItem.sourceId, 1, &bufferId);

    /* A source that ran out of buffers - or that was played while its queue was
     * empty, which OpenAL answers by stopping it again at once - has to be
     * started again after the refill.  Which of the two it was matters: a source
     * that has never been played (AL_INITIAL) is only now getting its first
     * samples, while one that OpenAL left stopped (AL_STOPPED) ran dry while the
     * game was still playing, and that is an audible dropout the caller wants to
     * see in the log. */
    int state = AL_INITIAL;
    alGetSourcei(streamItem.sourceId, AL_SOURCE_STATE, &state);
    if (state != AL_PLAYING && state != AL_PAUSED) {
        alSourcePlay(streamItem.sourceId);
        if (state == AL_STOPPED) {
            Util::Log(1, "the stream queue ran dry: %d buffers queued, %.3f s of "
                      "samples ahead of the position being played, %.3f s had been "
                      "heard", queuedCount(streamItem.sourceId), queuedSeconds(),
                      StreamPosition());
        } else {
            Util::Log(2, "the refill started the source (%s): %d buffers queued, "
                      "%.3f s of samples ahead of the position being played",
                      state == AL_PAUSED ? "resumed" : "for the first time",
                      queuedCount(streamItem.sourceId), queuedSeconds());
        }
    }
    return PG_ERR_OK;
}

/* Seconds of queued samples that the playback position has not reached yet.
 * The lengths of the buffers still attached are known because StreamSubmit()
 * wrote them down, and the front of that list is the buffer being played, so
 * what is left of it plus everything behind it is the lead. */
double ALCtrl::queuedSeconds() const {
    if (context == nullptr || streamItem.sourceId == 0 || streamItem.sampleRate <= 0) {
        return 0.0;
    }
    unsigned long long queuedFrames = 0;
    for (unsigned long long frames : streamBufferFrames) {
        queuedFrames += frames;
    }
    int offset = 0;
    alGetSourcei(streamItem.sourceId, AL_SAMPLE_OFFSET, &offset);
    if (queuedFrames <= static_cast<unsigned long long>(offset)) {
        return 0.0;
    }
    return static_cast<double>(queuedFrames - offset) / streamItem.sampleRate;
}

double ALCtrl::StreamLeadSeconds() {
    if (context == nullptr || streamItem.sourceId == 0 || !streamActive) {
        return 0.0;
    }
    /* A buffer OpenAL has finished with is still attached, and still counted by
     * queuedSeconds(), until it is unqueued - so take those out first or the
     * lead comes out too long and the queue is refilled too late. */
    DrainStreamBuffers();
    return queuedSeconds();
}

bool ALCtrl::StreamIsPlaying() const {
    if (context == nullptr || streamItem.sourceId == 0) {
        return false;
    }
    int state = AL_INITIAL;
    alGetSourcei(streamItem.sourceId, AL_SOURCE_STATE, &state);
    return state == AL_PLAYING;
}

void ALCtrl::StreamPause() {
    if (context != nullptr && streamItem.sourceId != 0) {
        alSourcePause(streamItem.sourceId);
        Util::Log(2, "stream paused: %d buffers stay queued, %.3f s of samples have "
                  "been played", queuedCount(streamItem.sourceId), StreamPosition());
    }
}

void ALCtrl::StreamResume() {
    if (context != nullptr && streamItem.sourceId != 0 && streamActive) {
        /* Playing a source whose queue is empty stops it again right away (that
         * is what the OpenAL spec says and what OpenAL Soft does), and the first
         * StreamSubmit after that starts it again.  Saying which of the two
         * happened is what tells a caller that this resume is not audible yet. */
        alSourcePlay(streamItem.sourceId);
        Util::Log(2, "stream resumed from %.3f s of samples played: %s", StreamPosition(),
                  StreamIsPlaying() ? "the queue holds sound, so it is playing"
                                    : "the queue is empty, so the refill starts it");
    }
}

void ALCtrl::StreamSetVolume(float volume) {
    streamVolume = volume;
    if (context != nullptr && streamItem.sourceId != 0) {
        alSourcef(streamItem.sourceId, AL_GAIN, volume);
    }
}

double ALCtrl::StreamPosition() {
    if (context == nullptr || streamItem.sourceId == 0 || streamItem.sampleRate <= 0) {
        return 0.0;
    }
    DrainStreamBuffers();
    int offset = 0;
    alGetSourcei(streamItem.sourceId, AL_SAMPLE_OFFSET, &offset);
    return (static_cast<double>(streamPlayedFrames) + offset) / streamItem.sampleRate;
}

/* Unqueue every buffer OpenAL is done with and add its length to the played
 * frame counter, which is what StreamPosition() reports. */
void ALCtrl::DrainStreamBuffers() {
    if (context == nullptr || streamItem.sourceId == 0) {
        return;
    }
    int processed = 0;
    alGetSourcei(streamItem.sourceId, AL_BUFFERS_PROCESSED, &processed);
    while (processed-- > 0) {
        unsigned int bufferId = 0;
        alSourceUnqueueBuffers(streamItem.sourceId, 1, &bufferId);
        if (bufferId == 0) {
            break;
        }
        /* find the matching length: buffers are queued and played in order, so
         * the front of the queue is the front of the record list */
        if (!streamBufferFrames.empty()) {
            streamPlayedFrames += streamBufferFrames.front();
            streamBufferFrames.pop_front();
        }
        /* drop it from the bookkeeping list as well */
        for (size_t i = 0; i < streamItem.bufferIds.size(); i++) {
            if (streamItem.bufferIds[i] == bufferId) {
                streamItem.bufferIds.erase(streamItem.bufferIds.begin() + i);
                break;
            }
        }
        alDeleteBuffers(1, &bufferId);
    }
}

ALCtrl::~ALCtrl() {
    Close();
}

} // namespace PGSS
