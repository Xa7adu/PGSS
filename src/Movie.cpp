/*
 * Movie.cpp  --  see Movie.hpp for the playback and pacing design.
 *
 *  Created on: 2026-11-08
 *      Author: AClarkson
 */

#include "Movie.hpp"

#include "ALAudio.hpp"
#include "Util.hpp"
#include "VKGraphics.hpp"

namespace PGSS {

/* How far ahead of the master clock the OpenAL queue is kept, in seconds. */
static const double AUDIO_LEAD_SECONDS = 0.25;
/* A single frame step never decodes more than this many frames, so that a seek
 * to a far away position does not stall the frame for seconds. */
static const int MAX_FRAMES_PER_STEP = 8;

Movie::Movie(VKGraphics *owner) : engine(owner) {}

Movie::~Movie() {
    CloseAudioStream();
    stream.Close();
}

int Movie::SetName(const char *path) {
    std::string wanted = path ? path : "";
    if (wanted == fileName && stream.IsOpen()) {
        return PG_ERR_OK;  // already showing this file
    }

    CloseAudioStream();
    stream.Close();
    fileName = wanted;
    status = PG_PLAYSTAT_STOPPED;
    heldValid = false;
    targetPosition = playBaseMedia = audioBaseMedia = 0.0;

    if (fileName.empty()) {
        duration = frameRate = 0.0;
        return PG_ERR_OK;
    }
    int rc = stream.Open(fileName);
    if (rc != PG_ERR_OK) {
        fileName.clear();
        return rc;
    }
    duration = stream.Duration();
    frameRate = stream.FrameRate();
    Util::Log(2, "movie: opened '%s' (%dx%d, %.3f fps, %.3f s, audio=%s)", fileName.c_str(),
              stream.Width(), stream.Height(), frameRate, duration,
              stream.HasAudio() ? "yes" : "no");
    return PG_ERR_OK;
}

std::pair<const char *, int> Movie::GetName() const {
    return std::make_pair(fileName.c_str(), static_cast<int>(fileName.size()));
}

int Movie::SetSprite(int handle) {
    spriteHandle = handle;
    return PG_ERR_OK;
}

int Movie::OpenAudioStream() {
    ALCtrl &audio = ALCtrl::GetInstance();
    if (!stream.IsOpen() || !stream.HasAudio() || !audio.IsEnabled()) {
        audioStreamed = false;
        return PG_ERR_OK;  // silent playback paced by the wall clock
    }
    audio.StreamOpen(stream.AudioSampleRate(), stream.AudioChannels());
    audio.StreamSetVolume(volume);
    audioStreamed = true;
    audioStarted = false;
    return PG_ERR_OK;
}

void Movie::CloseAudioStream() {
    if (audioStreamed) {
        ALCtrl::GetInstance().StreamReset();
    }
    audioStreamed = false;
    audioStarted = false;
}

void Movie::SetClock(double seconds) {
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    playStartWall = engine ? engine->GetTime() : 0.0;
    playBaseMedia = seconds;
    audioBaseMedia = seconds;
    targetPosition = seconds;
}

double Movie::MasterPosition() const {
    double position;
    if (status == PG_PLAYSTAT_PAUSED) {
        position = targetPosition;  // frozen while paused
    } else if (audioStreamed && audioStarted) {
        /* The audio hardware is the clock: this is what keeps the sound and the
         * picture together even when decoding takes a variable amount of time. */
        position = audioBaseMedia + ALCtrl::GetInstance().StreamPosition();
    } else {
        position = playBaseMedia + ((engine ? engine->GetTime() : 0.0) - playStartWall);
    }
    if (duration > 0.0 && position > duration) {
        position = duration;  // no point in running past the end of the stream
    }
    return position;
}

double Movie::GetSeconds() const {
    if (!stream.IsOpen()) {
        return 0.0;
    }
    return MasterPosition();
}

double Movie::GetDuration() const {
    return duration;
}

int Movie::SetSeconds(double seconds) {
    if (!stream.IsOpen()) {
        return PG_ERR_NO_OBJECT;
    }
    if (duration > 0.0 && seconds > duration) {
        seconds = duration;
    }
    if (stream.Seek(seconds) != PG_ERR_OK) {
        return PG_ERR_BAD_FILE;
    }
    heldValid = false;   // the frame queued before the seek is on the wrong side of the new position
    SetClock(seconds);
    if (status == PG_PLAYSTAT_PLAYING && audioStreamed) {
        /* The queued samples belong to the position we just left. */
        OpenAudioStream();
        ALCtrl::GetInstance().StreamResume();
        audioStarted = ALCtrl::GetInstance().IsEnabled();
    }
    return PG_ERR_OK;
}

int Movie::SetVolume(float volume) {
    if (volume < 0.0f) {
        volume = 0.0f;
    }
    if (volume > 1.0f) {
        volume = 1.0f;
    }
    this->volume = volume;
    ALCtrl::GetInstance().StreamSetVolume(volume);
    return PG_ERR_OK;
}

int Movie::SetStatus(int newStatus) {
    if (newStatus == status) {
        return PG_ERR_OK;
    }

    switch (newStatus) {
    case PG_PLAYSTAT_PLAYING: {
        /* Check the stream before touching `status`: a caller whose file never
         * opened (a bad name, a missing codec) must not be told the movie is
         * playing, because GetSeconds()/GetStatus() are what a script uses to
         * decide whether the intro video is there. */
        if (!stream.IsOpen()) {
            return PG_ERR_NO_OBJECT;
        }
        double from = (status == PG_PLAYSTAT_PAUSED) ? targetPosition : 0.0;
        if (status == PG_PLAYSTAT_STOPPED) {
            /* Restart from the beginning unless the user seeked first. */
            from = targetPosition;
        }
        status = PG_PLAYSTAT_PLAYING;
        SetClock(from);
        OpenAudioStream();
        if (audioStreamed) {
            ALCtrl::GetInstance().StreamResume();
            audioStarted = true;
        }
        break;
    }
    case PG_PLAYSTAT_PAUSED:
        status = PG_PLAYSTAT_PAUSED;
        targetPosition = MasterPosition();  // freeze before the stream is paused
        if (audioStreamed) {
            ALCtrl::GetInstance().StreamPause();
        }
        break;
    case PG_PLAYSTAT_STOPPED:
        status = PG_PLAYSTAT_STOPPED;
        targetPosition = 0.0;
        if (audioStreamed) {
            CloseAudioStream();
        }
        if (stream.IsOpen()) {
            stream.Seek(0.0);
        }
        heldValid = false;
        /* The sprite is cleared so that a stopped movie does not keep showing
         * the last frame like a still picture. */
        if (engine != nullptr) {
            SpriteBase *sprite = engine->FindSprite(spriteHandle);
            if (sprite != nullptr) {
                Bitmap blank;
                engine->ReplaceSpriteTexture(sprite, blank);
            }
        }
        break;
    default:
        return PG_ERR_INVALID_ARG;
    }
    return PG_ERR_OK;
}

void Movie::FeedAudio() {
    if (!audioStreamed || !stream.IsOpen()) {
        return;
    }
    ALCtrl &audio = ALCtrl::GetInstance();
    double ahead = targetPosition + AUDIO_LEAD_SECONDS;
    /* One call to ReadAudioFrame invalidates the previous buffer, so every
     * chunk is handed to OpenAL before the next one is requested.
     *
     * What is refilled is measured in *seconds of sound*, not in buffers: one
     * call here hands over a chunk of a fixed byte size, so "three buffers are
     * not enough" says nothing about how long the queue will keep playing - the
     * queue ran dry while the source was still alight, and the sound stuttered
     * because the next chunk arrived after the last sample had been heard. */
    while (audio.StreamLeadSeconds() < AUDIO_LEAD_SECONDS) {
        const unsigned char *pcm = nullptr;
        int length = 0;
        double pts = 0.0;
        int rc = stream.ReadAudioFrame(&pcm, &length, &pts);
        if (rc != PG_ERR_OK || pcm == nullptr || length <= 0) {
            break;  // nothing more ready right now; try again next frame
        }
        /* Whole 16 bit stereo frames only. */
        length &= ~3;
        if (length > 0) {
            audio.StreamSubmit(pcm, static_cast<size_t>(length));
        }
        if (pts > ahead) {
            break;
        }
    }
}

void Movie::Update() {
    if (status != PG_PLAYSTAT_PLAYING || !stream.IsOpen() || engine == nullptr) {
        return;
    }

    FeedAudio();
    double master = MasterPosition();
    targetPosition = master;

    SpriteBase *sprite = engine->FindSprite(spriteHandle);
    if (spriteHandle != 0 && sprite == nullptr) {
        spriteHandle = 0;  // the sprite was deleted; keep decoding silently
    }

    /* Presentation is paced by the PTS of the frames, not by the number of
     * rendered frames: `heldFrame` is the frame that was decoded but is not due
     * yet, and the loop below pulls the next one only once the clock has passed
     * the held one.  A frame is therefore shown for as long as its own timing
     * says - 25 fps content at 60 rendered frames per second shows every fourth
     * frame roughly, and a clip keeps its real length instead of being burned at
     * the engine's frame rate.
     *
     * When the clock is far ahead (a slow decode, a seek, a stalled frame), the
     * frames that are already overdue are pulled and dropped without ever being
     * uploaded: only the newest one that is due is given to the sprite, so
     * catching up costs decodes, not GPU work. */
    Bitmap show;
    bool haveShow = false;
    bool eof = false;
    int pulled = 0;               // frames taken out of the decoder this frame

    while (pulled < MAX_FRAMES_PER_STEP) {
        if (!heldValid) {
            Bitmap frame;
            double pts = 0.0;
            if (stream.ReadVideoFrame(frame, &pts) != PG_ERR_OK) {
                eof = true;       // the decoder has nothing left
                break;
            }
            ++pulled;
            heldFrame = frame;
            heldPts = pts;
            heldValid = true;
        }

        if (heldPts > master) {
            break;               // the held frame is the next one to show
        }

        /* It is due: it becomes the picture to upload, and the frame behind it
         * (if any) takes its place in the held slot on the next round. */
        show = heldFrame;
        haveShow = true;
        heldValid = false;
    }

    /* The last frame that was due is the picture this frame shows.  Upload it
     * before dealing with the end of the file, or the final frame of the clip -
     * which is exactly the frame whose read told us the file had ended - would
     * never reach the sprite. */
    if (haveShow && sprite != nullptr) {
        engine->ReplaceSpriteTexture(sprite, show);
    }

    if (eof) {
        /* End of the file: loop or stop. */
        if (loop && duration > 0.0) {
            stream.Seek(0.0);
            SetClock(0.0);
            heldValid = false;
            if (audioStreamed) {
                OpenAudioStream();
                ALCtrl::GetInstance().StreamResume();
                audioStarted = true;
            }
        } else {
            SetStatus(PG_PLAYSTAT_STOPPED);
        }
        heldValid = false;
        return;
    }
}

} /* namespace PGSS */
