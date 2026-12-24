/*
 * PGSSEnums.h
 *
 *  Numeric ids shared by the C++ engine, the embedded CPython module (PGSS)
 *  and the game scripts (scripts/PGSSLinker.py).
 *
 *  Every public property of a sprite or of a "device" (a global service such
 *  as the BGM player or the camera) is addressed by one of these ids, so the
 *  Python side only ever needs three entry points per object type:
 *      GetFloat / GetInt / GetStrInt   and   SetFloat / SetInt / SetStrInt.
 *
 *  IMPORTANT: ids must stay numerically compatible with saved scripts.  New
 *  attributes are therefore appended at the end, never renumbered.  Ids 0..12
 *  (sprites) and 0..6 (devices) are inherited from PGSS 1.1.
 *
 *  Created on: 2017-07-28
 *      Author: AClarkson
 */

#ifndef PGSSENUM_H_
#define PGSSENUM_H_

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------ */
/* Sprite attributes                                                        */
/* ------------------------------------------------------------------------ */
/* "float" / "int" below denotes which of the four accessor functions accepts
 * the id:  SetFloat/GetFloat, SetInt/GetInt, SetStrInt/GetStrInt.
 *
 * Sprite coordinate systems (see VKGraphics.hpp for the full description):
 *   - orthographic (2D) sprites: (x, y) is the TOP-LEFT corner in window
 *     pixels, x grows right, y grows down, z is only a sort key.
 *   - 3D world sprites: (x, y, z) is the BOTTOM-CENTER of the object in world
 *     units (1 texel = PG_SPRITE3D_UNIT world units).
 */
enum PGSpriteID {
	PG_SPRITE_X = 0,         // float
	PG_SPRITE_Y = 1,         // float
	PG_SPRITE_Z = 2,         // float
	/* Source rectangle inside the texture, in texels.  A side left at 0 follows
	 * the texture: OX alone shows the rest of that row, OW alone shows that many
	 * columns from the left edge, and all four at 0 show the whole picture.  What
	 * these ids answer is the rectangle being shown, already clamped inside the
	 * texture, which is not necessarily the number a script wrote.  A Sprite3D
	 * billboard has no rectangle of its own: it answers 0, 0, texWidth, texHeight
	 * and refuses to have one set. */
	PG_SPRITE_OX = 3,        // int   : source rectangle, in texels
	PG_SPRITE_OY = 4,        // int
	PG_SPRITE_OW = 5,        // int
	PG_SPRITE_OH = 6,        // int
	PG_SPRITE_ZOOMX = 7,     // float : drawn size = ow * ZoomX (negative mirrors)
	PG_SPRITE_ZOOMY = 8,     // float
	PG_SPRITE_BLEND = 9,     // int   : PGBlendTypeID
	PG_SPRITE_HUE = 10,      // float : hue rotation in radians
	PG_SPRITE_OPACITY = 11,  // float : 0.0 (invisible) .. 1.0 (opaque)
	PG_SPRITE_BITMAP = 12,   // string + int (int != 0 -> the string is text)

	/* --- PGSS 2.0 additions (do not renumber the ids above) --- */
	PG_SPRITE_ISTEXT = 13,       // int   : 1 when TEXTURE holds text rendered by FreeType
	PG_SPRITE_ISORTHO = 14,      // int   : read-only. 1 = orthographic pipeline, 0 = 3D world
	PG_SPRITE_HORIZROTATE = 15,  // float : radians, spin around the world up axis (3D only)
	PG_SPRITE_VERTROTATE = 16,   // float : radians, tilt around the sprite's horizontal axis
	PG_SPRITE_ZOOMZ = 17,        // float : depth nudge along the view axis (3D only)
	PG_SPRITE_DEPTHSCALER = 18,  // float : extra size multiplier, 1.0 = untouched (3D only)
	PG_SPRITE_BRIGHTSHIFT = 19,  // float : per-sprite brightness, -1.0 .. 1.0
	PG_SPRITE_TEXWIDTH = 20,     // int   : read-only, texture width in pixels
	PG_SPRITE_TEXHEIGHT = 21,    // int   : read-only, texture height in pixels
	PG_SPRITE_HANDLE = 22,       // int   : read-only, the integer handle of this sprite

	/* --- PGSS 2.2 additions, appended at the end: a Sprite3D can now show a
	 * glTF model, and these describe the object it really is.  For a billboard
	 * they answer the picture it shows: TexWidth / TexHeight / 0 / two triangles
	 * of one quad.  For a model they answer the loaded scene measured in the
	 * same texel units - the bounding box extent divided by PG_SPRITE3D_UNIT -
	 * so the script formula ModelWidth * ZoomX * PG_SPRITE3D_UNIT that gives a
	 * billboard's world width gives a model's world width unchanged. --- */
	PG_SPRITE_MODELWIDTH = 23,      // float, read-only : bounding box width
	PG_SPRITE_MODELHEIGHT = 24,     // float, read-only : bounding box height
	PG_SPRITE_MODELDEPTH = 25,      // float, read-only : bounding box depth (0 for a billboard)
	PG_SPRITE_MODELTRIANGLES = 26,  // int  , read-only : triangles drawn (2 for one quad)

	/* --- PGSS 2.3 addition, appended at the end: which way a Sprite3D faces.
	 * It used to be fixed per mode - a picture was always a camera-facing
	 * billboard, a glTF model always stood fixed in the world.  This id lets
	 * either mode be pinned either way.  It is a Sprite3D attribute; a Sprite2D
	 * is drawn orthographically and has no say in the matter. --- */
	PG_SPRITE_FACE = 27          // int : PGFaceTypeID.  Read answers the way the
	                             //       sprite really turns (CAMERA or WORLD);
	                             //       write also accepts FACE_AUTO, which hands
	                             //       the choice back to the sprite's mode
};

/* Which way a 3D sprite orients itself.  A billboard turns to face the viewer;
 * a fixed object keeps the orientation its own coordinates describe. */
enum PGFaceTypeID {
	PG_FACE_AUTO = 0,    // follow the mode: a picture faces the camera, a model
	                     // stays fixed in the world (what PGSS 2.2 did, always)
	PG_FACE_CAMERA = 1,  // turn to face the viewer, in either mode
	PG_FACE_WORLD = 2    // fixed in the world, in either mode
};

/* ------------------------------------------------------------------------ */
/* Devices: global services addressed by id                                 */
/* ------------------------------------------------------------------------ */
enum PGDeviceID {
	PG_GRAPHICS_BRIGHTNESS = 0,  // float : global screen brightness, 0.0 .. 1.0
	PG_GRAPHICS_FONT = 1,        // string (+ optional int size, default 16)

	PG_AUDIO_BGM_NAME = 2,       // string : background music file ("" stops it)
	PG_AUDIO_BGM_STAT = 3,       // int    : PG_PLAYSTAT_*
	PG_AUDIO_SE_ADD = 4,         // string, write-only: play a sound effect once

	PG_INPUT_TRIGGER = 5,        // int, read-only. takes a key id -> press count since last read
	PG_INPUT_PRESS = 6,          // int, read-only. takes a key id -> 1 while held

	/* --- PGSS 2.0 additions --- */
	/* Movies are decoded on demand and each decoded frame is written into the
	 * texture of the sprite stored in PG_GRAPHICS_VIDEO_SPRITE. */
	PG_GRAPHICS_VIDEO_NAME = 7,    // string : play this movie ("" stops)
	PG_GRAPHICS_VIDEO_STAT = 8,    // int    : PG_PLAYSTAT_* (write seeks/pauses)
	PG_GRAPHICS_VIDEO_TIME = 9,    // float  : current/ wanted playback position in seconds
	PG_GRAPHICS_VIDEO_SPRITE = 10, // int    : sprite handle receiving the frames
	PG_GRAPHICS_VIDEO_VOLUME = 11, // float  : movie audio volume, 0.0 .. 1.0

	/* The 3D world camera (right-handed, -Z forward, +Y up, zero yaw looks
	 * down -Z; positive yaw turns right, positive pitch looks up). */
	PG_GRAPHICS_CAMERA_X = 12,     // float
	PG_GRAPHICS_CAMERA_Y = 13,     // float
	PG_GRAPHICS_CAMERA_Z = 14,     // float
	PG_GRAPHICS_CAMERA_YAW = 15,   // float : radians
	PG_GRAPHICS_CAMERA_PITCH = 16, // float : radians
	PG_GRAPHICS_CAMERA_FOV = 17,   // float : vertical field of view, radians
	PG_GRAPHICS_CAMERA_NEAR = 18,  // float
	PG_GRAPHICS_CAMERA_FAR = 19,   // float

	PG_AUDIO_BGM_VOLUME = 20,      // float : 0.0 .. 1.0
	PG_AUDIO_SE_VOLUME = 21,       // float : 0.0 .. 1.0

	PG_DISPLAY_WIDTH = 22,         // int  , read-only : window/framebuffer width in pixels
	PG_DISPLAY_HEIGHT = 23,       // int  , read-only
	PG_DISPLAY_FPS = 24,          // float, read-only : frames per second averaged by the engine
	PG_DISPLAY_TITLE = 25,        // string, write-only: window title
	PG_DISPLAY_CLOSE = 26,        // int : read = 1 when the user asked to close the window;
	                              //       write 1 to ask the engine to close
	PG_DISPLAY_POINTER_X = 27,    // float, read-only : cursor x in frame buffer pixels
	PG_DISPLAY_POINTER_Y = 28,    // float, read-only : cursor y in frame buffer pixels

	/* --- PGSS 2.1 additions, appended at the end: every id above keeps the
	 * meaning it was given in PGSS 2.0, so scripts written for 2.0 still work. --- */
	PG_GRAPHICS_VIDEO_DURATION = 29, // float, read-only : length of the movie in seconds
	PG_GRAPHICS_FONT_SIZE = 30,      // int   : point size used when drawing text
	PG_DISPLAY_TIME = 31,            // float, read-only : seconds since start-up
	PG_DISPLAY_FRAME = 32            // int   , read-only : frames rendered so far
};

/* ------------------------------------------------------------------------ */
/* Errors: 0 means success, everything else is a failure                    */
/* ------------------------------------------------------------------------ */
enum PGErrorID {
	PG_ERR_OK = 0,
	PG_ERR_CANNOT_INIT_GL = 1,
	PG_ERR_CANNOT_INIT_AL = 2,
	PG_ERR_CANNOT_INIT_FF = 3,
	PG_ERR_CANNOT_INIT_FT = 4,
	PG_ERR_OUT_OF_MEMORY = 5,
	PG_ERR_BAD_FILE = 6,
	PG_ERR_UNKNOWN_FORMAT = 7,
	PG_ERR_INVALID_ARG = 8,
	PG_ERR_RENDER_FAIL = 9,
	PG_ERR_NO_OBJECT = 10          // unknown sprite handle / movie not loaded
};

enum PGColorChannelID {
	PG_CHANNEL_RED = 0,
	PG_CHANNEL_GREEN = 1,
	PG_CHANNEL_BLUE = 2,
	PG_CHANNEL_ALPHA = 3
};

enum PGBlendTypeID {
	PG_BLEND_REGULAR = 0,   // srcAlpha over dst
	PG_BLEND_ADD = 1,       // dst + src * srcAlpha     (glow)
	PG_BLEND_SUBTRACT = 2   // dst - src * srcAlpha     (shading)
};

enum PGFileTypeID {
	PG_FILE_UNKNOWN = 0,
	PG_FILE_BMP = 1,
	PG_FILE_JPEG = 2,
	PG_FILE_PNG = 3,
	PG_FILE_WAV = 4,
	PG_FILE_MP3 = 5,
	PG_FILE_OGG = 6,
	PG_FILE_TTF = 7,          // font files are read by FreeType, not by FFmpeg
	PG_FILE_MOVIE = 8         // anything FFmpeg can demux and that has a video stream
};

/* How long a frame stays on screen / how the next frame is fetched. */
enum PGFrameModeID {
	PG_FRAME_ONCE = 0,        // one shot (sound effects, still pictures)
	PG_FRAME_LOOP = 1         // restart from the beginning when the stream ends
};

enum PGSettings {
	PG_PLAYSTAT_PLAYING = 0,
	PG_PLAYSTAT_PAUSED = 1,
	PG_PLAYSTAT_STOPPED = 2,

	PG_WINDOW_WIDTH = 800,
	PG_WINDOW_HEIGHT = 600,
	PG_MAX_FRAMES_IN_FLIGHT = 2,
	PG_MAX_AUDIO_FRAME_SIZE = 7056000, // one piece of decoded audio: 40s of 44.1kHz 16*2 bit PCM

	FT_IMG_INIT_WIDTH = 400,
	FT_IMG_UPPER_MARGIN = 8,
	FT_IMG_LOWER_MARGIN = 8
};

/* ------------------------------------------------------------------------ */
/* Tuning constants that a C enum cannot express (floating point)            */
/* ------------------------------------------------------------------------ */

/* 3D sprites are sized from their texture: one texel of a bitmap becomes
 * PG_SPRITE3D_UNIT world units, so a 100x100 texture is 1 unit wide. */
#define PG_SPRITE3D_UNIT 0.01f

/* Default camera: the default view looks down -Z from 8 units away, which
 * makes an "800x600 pixel" arrangement of 3D sprites roughly fill the
 * window. */
#define PG_CAMERA_FOV_DEFAULT 0.6435f   /* about 36.9 degrees */
#define PG_CAMERA_NEAR_DEFAULT 0.1f
#define PG_CAMERA_FAR_DEFAULT 1000.0f


#ifdef __cplusplus
}
#endif
#endif /* PGSSENUM_H_ */
