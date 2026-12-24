/*
 * Movie.hpp
 *
 *  Created on: 2026-11-08
 *      Author: AClarkson
 *
 *  The movie device of the engine: a video file that is decoded on the fly and
 *  pushed into the texture of one attached sprite, while its audio track is fed
 *  into the streaming output of the sound engine.
 *
 *  There is exactly one Movie object, owned by VKGraphics, and the engine calls
 *  Update() once per rendered frame, which is what drives the whole playback.
 *
 *  Pacing: when the file has an audio track, the position of the audio stream is
 *  the master clock (that is what keeps lipsync), otherwise the wall clock since
 *  Play() is used.  A decoded frame waits until the master clock reaches its PTS,
 *  so a clip keeps its own frame rate no matter how fast the engine renders, and
 *  frames that are already overdue (after a slow decode or a seek) are pulled and
 *  dropped without ever reaching the sprite.
 */

#ifndef SRC_MOVIE_HPP_
#define SRC_MOVIE_HPP_

#include <string>

#include "FFCache.hpp"
#include "PGSSEnums.h"

namespace PGSS {

class SpriteBase;
class VKGraphics;

class Movie {
public:
	explicit Movie(VKGraphics *owner);
	~Movie();

	/* Opens a file (anything FFmpeg can demux).  The sprite keeps showing the
	 * last frame after playback stopped, and is blanked when the movie stops. */
	int SetName(const char *path);
	std::pair<const char *, int> GetName() const;

	/* Handle of the sprite that receives the decoded frames (see
	 * VKGraphics::ReplaceSpriteTexture). */
	int SetSprite(int handle);
	int GetSprite() const { return spriteHandle; }

	/* PG_PLAYSTAT_PLAYING / _PAUSED / _STOPPED */
	int SetStatus(int status);
	int GetStatus() const { return status; }

	int SetSeconds(double seconds);
	double GetSeconds() const;
	double GetDuration() const;

	/* 0..1 */
	int SetVolume(float volume);
	float GetVolume() const { return volume; }

	/* Called by the engine once per frame; decodes, paces and feeds audio. */
	void Update();

private:
	/* Starts/stops the OpenAL streaming side channel for the movie audio. */
	int OpenAudioStream();
	void CloseAudioStream();
	/* Push decoded samples until the audio queue stays ahead of the clock. */
	void FeedAudio();
	/* Where the playback currently is, according to the master clock. */
	double MasterPosition() const;
	/* Jump the clocks so that the next frame shown is at `seconds`. */
	void SetClock(double seconds);

	/* ---- state ---------------------------------------------------------- */
	VKGraphics *engine;
	FFStream stream;
	std::string fileName;
	int spriteHandle = 0;
	int status = PG_PLAYSTAT_STOPPED;
	float volume = 1.0f;
	double duration = 0.0;
	/* Frame rate, used to pace files that have no audio track. */
	double frameRate = 0.0;
	bool loop = true;             // restart when the file ends

	/* Media position the next decoded video frame has to reach. */
	double targetPosition = 0.0;
	/* Wall clock and media position when playback (re)started. */
	double playStartWall = 0.0;
	double playBaseMedia = 0.0;
	/* Media position of the first sample of the current OpenAL stream. */
	double audioBaseMedia = 0.0;
	bool audioStreamed = false;   // OpenAL stream open for this file
	bool audioStarted = false;    // OpenAL stream has been resumed at least once

	/* A decoder always runs ahead of the clock, so the frame that comes out of it
	 * has to wait here until the master clock reaches its PTS.  Uploading
	 * whatever arrives as it arrives instead plays a file at (engine frames per
	 * second) rather than at its own frame rate: a 25 fps clip shown by a 60 fps
	 * engine would run 2.4 times too fast and reach the end after 10 rendered
	 * frames. */
	Bitmap heldFrame;             // decoded, not due yet
	double heldPts = 0.0;
	bool heldValid = false;       // is there a frame waiting above?
};

} /* namespace PGSS */

#endif /* SRC_MOVIE_HPP_ */
