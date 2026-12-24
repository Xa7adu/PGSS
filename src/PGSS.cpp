/*
 * PGSS.cpp  --  the "PGSS" extension module that game scripts import.
 *
 *  Created on: 2016-11-09
 *      Author: AClarkson
 *
 *  Everything the module exposes is addressed by an integer id (see
 *  src/PGSSEnums.h), so the module needs only a handful of entry points and a
 *  new sprite or device attribute never requires a new C function: the ids are
 *  appended to the enum in PGSSEnums.h and the script layer (scripts/PGSSLinker.py)
 *  hands them straight through.
 *
 *  Sprites are referenced by an integer handle, never by a C++ pointer.  The
 *  engine owns every sprite, and a script that kept a raw pointer around would
 *  happily dereference one the engine had already destroyed (for example after
 *  PClearSprite()).
 *
 *  The frame loop lives in PStart(): once per frame it pumps the window events,
 *  calls the script's main() and then has the engine prepare and submit the
 *  frame that the script just set up.  When an exception escapes main() the
 *  loop freezes instead of ending: the screen goes black, the traceback is
 *  shown in the window, and the window stays on it until it is closed.
 */

#include <Python.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>

#include "PGSSEnums.h"
#include "PGSS.h"

#include "ALAudio.hpp"
#include "FTCache.hpp"
#include "Movie.hpp"
#include "Util.hpp"
#include "VKGraphics.hpp"

using namespace PGSS;

extern "C" {

/* The script's main() and its argument tuple, kept between frames. */
PyObject *mainFunc = nullptr;
PyObject *mainArg = nullptr;
/* Non-zero once the script returned an exit code or raised an exception; the
 * frame loop in PStart() stops and PGSSPlayer returns it to the OS. */
int scriptExitCode = 0;
/* Set once an exception has escaped main(): the frame loop stops calling the
 * script and keeps presenting the error screen until the window is closed. */
bool scriptErrored = false;

/* ------------------------------------------------------------------------ */
/* Helpers                                                                    */
/* ------------------------------------------------------------------------ */

static VKGraphics &Engine() {
    return VKGraphics::GetInstance();
}

/* Look a sprite handle up.  On failure a Python exception is raised (so that a
 * typo or a use-after-clear shows up in the script instead of being silently
 * ignored) and nullptr is returned. */
static SpriteBase *ResolveSprite(int handle) {
    SpriteBase *sprite = Engine().FindSprite(handle);
    if (sprite == nullptr) {
        PyErr_Format(PyExc_LookupError, "no sprite with handle %d", handle);
    }
    return sprite;
}

static Movie *ResolveMovie() {
    Movie *movie = Engine().GetMovie();
    if (movie == nullptr) {
        PyErr_SetString(PyExc_RuntimeError, "the movie device is not available");
    }
    return movie;
}

/* UTF-8 text out of a (pointer, length) pair as the engine returns it from its
 * GetStrInt accessors.  "replace" means an undecodable byte becomes U+FFD
 * instead of turning into a UnicodeDecodeError deep inside the engine. */
static PyObject *TextFromPyText(const char *data, Py_ssize_t length) {
    return PyUnicode_DecodeUTF8(data, length, "replace");
}

/* ------------------------------------------------------------------------ */
/* Sprites                                                                    */
/* ------------------------------------------------------------------------ */

/* PGenSprite(is3d = 0) -> handle
 *   is3d = 1 : a Sprite3D, a billboard (or a glTF model) in the 3D world.
 *   is3d = 0 : a Sprite2D, drawn by the orthographic pipeline; it has no say
 *              in the matter - placing an object in the 3D world is what
 *              Sprite3D is for.
 */
PyObject *PGenSprite(PyObject *self, PyObject *args) {
    (void)self;
    int is3D = 0;
    if (!PyArg_ParseTuple(args, "|i", &is3D)) {
        return nullptr;
    }
    SpriteBase *sprite = Engine().GenSprite(is3D != 0);
    if (sprite == nullptr) {
        PyErr_SetString(PyExc_RuntimeError, "the engine is not running");
        return nullptr;
    }
    return PyLong_FromLong(sprite->GetHandle());
}

PyObject *PDelSprite(PyObject *self, PyObject *args) {
    (void)self;
    int handle = 0;
    if (!PyArg_ParseTuple(args, "i", &handle)) {
        return nullptr;
    }
    /* A sprite that is already gone is not an error: __del__ in the script layer
     * runs during garbage collection, when the engine may have cleared the scene
     * (or been shut down) already. */
    Engine().DelSprite(handle);
    return Py_NewRef(Py_None);
}

PyObject *PClearSprite(PyObject *self, PyObject *args) {
    (void)self;
    (void)args;
    Engine().ClearSprite();
    return Py_NewRef(Py_None);
}

PyObject *PGetSpritef(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1, handle = 0;
    if (!PyArg_ParseTuple(args, "ii", &id, &handle)) {
        return nullptr;
    }
    SpriteBase *sprite = ResolveSprite(handle);
    if (sprite == nullptr) {
        return nullptr;
    }
    return PyFloat_FromDouble(sprite->GetFloat(id));
}

PyObject *PGetSpritei(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1, handle = 0;
    if (!PyArg_ParseTuple(args, "ii", &id, &handle)) {
        return nullptr;
    }
    SpriteBase *sprite = ResolveSprite(handle);
    if (sprite == nullptr) {
        return nullptr;
    }
    return PyLong_FromLong(sprite->GetInt(id));
}

PyObject *PGetSprites(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1, handle = 0;
    if (!PyArg_ParseTuple(args, "ii", &id, &handle)) {
        return nullptr;
    }
    SpriteBase *sprite = ResolveSprite(handle);
    if (sprite == nullptr) {
        return nullptr;
    }
    std::pair<const char *, int> value = sprite->GetStrInt(id);
    return TextFromPyText(value.first, value.second);
}

PyObject *PSetSpritef(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1, handle = 0;
    /* "d", not "f": the C argument of "f" is a float *, and writing a float into
     * a double slot leaves the double as a subnormal near zero (77.0 came back as
     * 0.0), which silently made every sprite coordinate read as 0. */
    double value = 0.0;
    if (!PyArg_ParseTuple(args, "iid", &id, &handle, &value)) {
        return nullptr;
    }
    SpriteBase *sprite = ResolveSprite(handle);
    if (sprite == nullptr) {
        return nullptr;
    }
    sprite->SetFloat(id, static_cast<float>(value));
    return Py_NewRef(Py_None);
}

PyObject *PSetSpritei(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1, handle = 0, value = 0;
    if (!PyArg_ParseTuple(args, "iii", &id, &handle, &value)) {
        return nullptr;
    }
    SpriteBase *sprite = ResolveSprite(handle);
    if (sprite == nullptr) {
        return nullptr;
    }
    sprite->SetInt(id, value);
    return Py_NewRef(Py_None);
}

/* PSetSprites(id, handle, value, is_text = -1)
 *   PG_SPRITE_BITMAP: `value` is either a picture file name or - when is_text is
 *   non-zero - the text to draw with the current font.  is_text = -1 (the
 *   default, and what PGSSLinker passes) keeps the sprite's current IsText flag,
 *   which is how PGSS 1.1 scripts work. */
PyObject *PSetSprites(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1, handle = 0, isText = -1;
    PyObject *rawValue = nullptr;
    if (!PyArg_ParseTuple(args, "iiO|i", &id, &handle, &rawValue, &isText)) {
        return nullptr;
    }
    SpriteBase *sprite = ResolveSprite(handle);
    if (sprite == nullptr) {
        return nullptr;
    }
    Py_ssize_t length = 0;
    const char *text = nullptr;
    if (PyUnicode_Check(rawValue)) {
        text = PyUnicode_AsUTF8AndSize(rawValue, &length);
        if (text == nullptr) {
            return nullptr;   // PyUnicode_AsUTF8AndSize raised
        }
    } else if (PyBytes_Check(rawValue)) {
        text = PyBytes_AS_STRING(rawValue);
        length = static_cast<Py_ssize_t>(PyBytes_GET_SIZE(rawValue));
    } else {
        PyErr_SetString(PyExc_TypeError, "expected a string");
        return nullptr;
    }
    if (isText < 0) {
        isText = sprite->GetInt(PG_SPRITE_ISTEXT);
    }
    sprite->SetStrInt(id, std::make_pair(text, isText != 0 ? 1 : 0));
    return Py_NewRef(Py_None);
}

/* ------------------------------------------------------------------------ */
/* Devices: the services that are not attached to a sprite                    */
/* ------------------------------------------------------------------------ */

PyObject *PGetDevices(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1;
    if (!PyArg_ParseTuple(args, "i", &id)) {
        return nullptr;
    }
    VKGraphics &engine = Engine();
    std::string text;
    switch (id) {
    case PG_GRAPHICS_FONT:
        text = FTCache::GetInstance().GetCurrentFontName();
        break;
    case PG_AUDIO_BGM_NAME:
        text = ALCtrl::GetInstance().GetBGMName();
        break;
    case PG_GRAPHICS_VIDEO_NAME: {
        Movie *movie = engine.GetMovie();
        if (movie != nullptr) {
            std::pair<const char *, int> name = movie->GetName();
            return TextFromPyText(name.first, name.second);
        }
        break;
    }
    case PG_DISPLAY_TITLE:
        text = engine.Options().title;
        break;
    default:
        engine.ReportUnknownId("device string", id);
        break;
    }
    return TextFromPyText(text.data(), static_cast<int>(text.size()));
}

PyObject *PGetDevicef(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1;
    if (!PyArg_ParseTuple(args, "i", &id)) {
        return nullptr;
    }
    VKGraphics &engine = Engine();
    switch (id) {
    case PG_GRAPHICS_BRIGHTNESS:
        return PyFloat_FromDouble(engine.GetGlobalBrightness());
    case PG_GRAPHICS_VIDEO_TIME:
        return engine.GetMovie() != nullptr
                ? PyFloat_FromDouble(engine.GetMovie()->GetSeconds())
                : PyFloat_FromDouble(0.0);
    case PG_GRAPHICS_VIDEO_DURATION:
        return engine.GetMovie() != nullptr
                ? PyFloat_FromDouble(engine.GetMovie()->GetDuration())
                : PyFloat_FromDouble(0.0);
    case PG_GRAPHICS_VIDEO_VOLUME:
        return engine.GetMovie() != nullptr
                ? PyFloat_FromDouble(engine.GetMovie()->GetVolume())
                : PyFloat_FromDouble(0.0);
    case PG_AUDIO_BGM_VOLUME:
        return PyFloat_FromDouble(ALCtrl::GetInstance().GetBGMVolume());
    case PG_AUDIO_SE_VOLUME:
        return PyFloat_FromDouble(ALCtrl::GetInstance().GetSEVolume());
    case PG_DISPLAY_FPS:
        return PyFloat_FromDouble(engine.GetFPS());
    case PG_DISPLAY_POINTER_X:
        return PyFloat_FromDouble(engine.GetPointerX());
    case PG_DISPLAY_POINTER_Y:
        return PyFloat_FromDouble(engine.GetPointerY());
    case PG_DISPLAY_TIME:
        return PyFloat_FromDouble(engine.GetTime());
    /* The camera (ids PG_GRAPHICS_CAMERA_X .. FAR) is read here as a float. */
    case PG_GRAPHICS_CAMERA_X:
    case PG_GRAPHICS_CAMERA_Y:
    case PG_GRAPHICS_CAMERA_Z:
    case PG_GRAPHICS_CAMERA_YAW:
    case PG_GRAPHICS_CAMERA_PITCH:
    case PG_GRAPHICS_CAMERA_FOV:
    case PG_GRAPHICS_CAMERA_NEAR:
    case PG_GRAPHICS_CAMERA_FAR:
        return PyFloat_FromDouble(engine.GetCameraFloat(id));
    default:
        engine.ReportUnknownId("device float", id);
        return PyFloat_FromDouble(0.0);
    }
}

PyObject *PGetDevicei(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1;
    int key = 0;
    if (!PyArg_ParseTuple(args, "i|i", &id, &key)) {
        return nullptr;
    }
    VKGraphics &engine = Engine();
    switch (id) {
    case PG_AUDIO_BGM_STAT:
        return PyLong_FromLong(ALCtrl::GetInstance().GetBGMState());
    case PG_INPUT_TRIGGER:
        return PyLong_FromLong(engine.GetKeyTrigger(key));
    case PG_INPUT_PRESS:
        return PyLong_FromLong(engine.GetKeyPress(key));
    case PG_GRAPHICS_VIDEO_STAT:
        return engine.GetMovie() != nullptr
                ? PyLong_FromLong(engine.GetMovie()->GetStatus())
                : PyLong_FromLong(PG_PLAYSTAT_STOPPED);
    case PG_GRAPHICS_VIDEO_SPRITE:
        return engine.GetMovie() != nullptr
                ? PyLong_FromLong(engine.GetMovie()->GetSprite())
                : PyLong_FromLong(0);
    case PG_GRAPHICS_FONT_SIZE:
        return PyLong_FromLong(FTCache::GetInstance().GetFontSize());
    case PG_DISPLAY_WIDTH:
        return PyLong_FromLong(engine.Width());
    case PG_DISPLAY_HEIGHT:
        return PyLong_FromLong(engine.Height());
    case PG_DISPLAY_FRAME:
        return PyLong_FromLong(static_cast<long>(engine.GetFrameCount()));
    case PG_DISPLAY_CLOSE:
        return PyLong_FromLong((engine.WindowCloseRequested() || engine.QuitRequested()) ? 1 : 0);
    /* Reading the camera as an integer truncates, exactly as it did in PGSS 1.1. */
    case PG_GRAPHICS_CAMERA_X:
    case PG_GRAPHICS_CAMERA_Y:
    case PG_GRAPHICS_CAMERA_Z:
    case PG_GRAPHICS_CAMERA_YAW:
    case PG_GRAPHICS_CAMERA_PITCH:
    case PG_GRAPHICS_CAMERA_FOV:
    case PG_GRAPHICS_CAMERA_NEAR:
    case PG_GRAPHICS_CAMERA_FAR:
        return PyLong_FromLong(engine.GetCameraValue(id));
    default:
        engine.ReportUnknownId("device int", id);
        return PyLong_FromLong(0);
    }
}

/* PSetDevices(id, value, extra = 0): the string valued devices.
 * PG_GRAPHICS_FONT takes the font size in `extra` (16 when it is left out). */
PyObject *PSetDevices(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1;
    int extra = 0;
    PyObject *rawValue = nullptr;
    if (!PyArg_ParseTuple(args, "iO|i", &id, &rawValue, &extra)) {
        return nullptr;
    }
    const char *value = nullptr;
    if (PyUnicode_Check(rawValue)) {
        value = PyUnicode_AsUTF8(rawValue);
    } else if (PyBytes_Check(rawValue)) {
        value = PyBytes_AS_STRING(rawValue);
    } else {
        const char *typeName = Py_TYPE(rawValue)->tp_name ? Py_TYPE(rawValue)->tp_name : "?";
        PyErr_Format(PyExc_TypeError, "expected a string, got %.60s", typeName);
        return nullptr;
    }
    if (value == nullptr) {
        return nullptr;   // the conversion raised
    }

    VKGraphics &engine = Engine();
    switch (id) {
    case PG_GRAPHICS_FONT:
        FTCache::GetInstance().LoadFont(value, extra > 0 ? extra : 16);
        break;
    case PG_AUDIO_BGM_NAME:
        ALCtrl::GetInstance().PlayBGM(value);
        break;
    case PG_AUDIO_SE_ADD:
        ALCtrl::GetInstance().PlaySE(value);
        break;
    case PG_GRAPHICS_VIDEO_NAME: {
        Movie *movie = ResolveMovie();
        if (movie == nullptr) {
            return nullptr;
        }
        movie->SetName(value);
        break;
    }
    case PG_DISPLAY_TITLE:
        engine.SetWindowTitle(value);
        break;
    default:
        engine.ReportUnknownId("device string", id);
        break;
    }
    return Py_NewRef(Py_None);
}

PyObject *PSetDevicef(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1;
    /* "d": see PSetSpritef - "f" would write a float into this double slot. */
    double value = 0.0;
    if (!PyArg_ParseTuple(args, "id", &id, &value)) {
        return nullptr;
    }
    VKGraphics &engine = Engine();
    const float number = static_cast<float>(value);
    switch (id) {
    case PG_GRAPHICS_BRIGHTNESS:
        engine.SetGlobalBrightness(number);
        break;
    case PG_GRAPHICS_VIDEO_TIME:
        if (engine.GetMovie() != nullptr) {
            engine.GetMovie()->SetSeconds(value);
        }
        break;
    case PG_GRAPHICS_VIDEO_VOLUME:
        if (engine.GetMovie() != nullptr) {
            engine.GetMovie()->SetVolume(number);
        }
        break;
    case PG_AUDIO_BGM_VOLUME:
        ALCtrl::GetInstance().SetBGMVolume(number);
        break;
    case PG_AUDIO_SE_VOLUME:
        ALCtrl::GetInstance().SetSEVolume(number);
        break;
    case PG_GRAPHICS_CAMERA_X:
    case PG_GRAPHICS_CAMERA_Y:
    case PG_GRAPHICS_CAMERA_Z:
    case PG_GRAPHICS_CAMERA_YAW:
    case PG_GRAPHICS_CAMERA_PITCH:
    case PG_GRAPHICS_CAMERA_FOV:
    case PG_GRAPHICS_CAMERA_NEAR:
    case PG_GRAPHICS_CAMERA_FAR:
        engine.SetCameraValue(id, number);
        break;
    default:
        engine.ReportUnknownId("device float", id);
        break;
    }
    return Py_NewRef(Py_None);
}

/* PSetDevicei(id, value): PG_INPUT_* are read only, everything else that takes
 * an integer is written here (window close request, movie sprite/status, ...). */
PyObject *PSetDevicei(PyObject *self, PyObject *args) {
    (void)self;
    int id = -1, value = 0;
    if (!PyArg_ParseTuple(args, "ii", &id, &value)) {
        return nullptr;
    }
    VKGraphics &engine = Engine();
    switch (id) {
    case PG_AUDIO_BGM_STAT:
        ALCtrl::GetInstance().SetBGMState(value);
        break;
    case PG_GRAPHICS_VIDEO_STAT:
        if (engine.GetMovie() != nullptr) {
            engine.GetMovie()->SetStatus(value);
        }
        break;
    case PG_GRAPHICS_VIDEO_SPRITE:
        if (engine.GetMovie() != nullptr) {
            engine.GetMovie()->SetSprite(value);
        }
        break;
    case PG_GRAPHICS_FONT_SIZE:
        FTCache::GetInstance().SetFontSize(value > 0 ? value : 16);
        break;
    case PG_DISPLAY_CLOSE:
        if (value != 0) {
            engine.RequestQuit();
        }
        break;
    case PG_GRAPHICS_CAMERA_X:
    case PG_GRAPHICS_CAMERA_Y:
    case PG_GRAPHICS_CAMERA_Z:
    case PG_GRAPHICS_CAMERA_YAW:
    case PG_GRAPHICS_CAMERA_PITCH:
    case PG_GRAPHICS_CAMERA_FOV:
    case PG_GRAPHICS_CAMERA_NEAR:
    case PG_GRAPHICS_CAMERA_FAR:
        engine.SetCameraValue(id, static_cast<float>(value));
        break;
    default:
        engine.ReportUnknownId("device int", id);
        break;
    }
    return Py_NewRef(Py_None);
}

/* ------------------------------------------------------------------------ */
/* Module bookkeeping                                                         */
/* ------------------------------------------------------------------------ */

static struct PyMethodDef pim[] = {
    { "PGetSprites",  PGetSprites,  METH_VARARGS, "GetStrInt(id, handle) -> string attribute of a sprite" },
    { "PGetSpritef",  PGetSpritef,  METH_VARARGS, "GetFloat(id, handle)" },
    { "PGetSpritei",  PGetSpritei,  METH_VARARGS, "GetInt(id, handle)" },
    { "PSetSprites",  PSetSprites,  METH_VARARGS, "SetStrInt(id, handle, value, is_text)" },
    { "PSetSpritef",  PSetSpritef,  METH_VARARGS, "SetFloat(id, handle, value)" },
    { "PSetSpritei",  PSetSpritei,  METH_VARARGS, "SetInt(id, handle, value)" },
    { "PGetDevices",  PGetDevices,  METH_VARARGS, "GetStrInt(id) -> string attribute of a device" },
    { "PGetDevicef",  PGetDevicef,  METH_VARARGS, "GetFloat(id)" },
    { "PGetDevicei",  PGetDevicei,  METH_VARARGS, "GetInt(id [, key])" },
    { "PSetDevices",  PSetDevices,  METH_VARARGS, "SetStrInt(id, value [, extra])" },
    { "PSetDevicef",  PSetDevicef,  METH_VARARGS, "SetFloat(id, value)" },
    { "PSetDevicei",  PSetDevicei,  METH_VARARGS, "SetInt(id, value)" },
    { "PGenSprite",   PGenSprite,   METH_VARARGS, "GenSprite(is3d) -> sprite handle" },
    { "PDelSprite",   PDelSprite,   METH_VARARGS, "DelSprite(handle)" },
    { "PClearSprite", PClearSprite, METH_VARARGS, "delete every sprite" },
    { "PGetTime",     PGetTime,     METH_VARARGS, "seconds since the engine was started" },
    { "PQuit",        PQuit,        METH_VARARGS, "ask the frame loop to stop" },
    { "PResolvePath", PResolvePath, METH_VARARGS, "ResolvePath(path) -> the file the engine would open" },
    { nullptr, nullptr, 0, nullptr }
};

/* Seconds since the engine was started, and a polite way for a script to end the
 * game (the scene layer normally just returns from main()). */
PyObject *PGetTime(PyObject *self, PyObject *args) {
    (void)self;
    (void)args;
    return PyFloat_FromDouble(Engine().GetTime());
}

PyObject *PQuit(PyObject *self, PyObject *args) {
    (void)self;
    int code = 0;
    if (!PyArg_ParseTuple(args, "|i", &code)) {
        return nullptr;
    }
    scriptExitCode = code;
    Engine().RequestQuit();
    return Py_NewRef(Py_None);
}

/* ------------------------------------------------------------------------ */
/* Paths                                                                      */
/* ------------------------------------------------------------------------ */

/* PResolvePath(relative) -> string
 *   The file the engine's own loaders would open for `relative`: the first of
 *   the player's search roots (src/Util.cpp) that holds it, with every path
 *   component matched ignoring letter case - so "resource/rzysong.ttf" answers
 *   ".../resource/rzysong.TTF".  Handing the job to Util::ResolvePath, the very
 *   function the bitmap, font, movie and glTF loaders go through, is the point:
 *   a script that asks what will be opened gets the answer the engine acts on,
 *   and the two can never drift apart into different path rules.
 *   Nothing matched gives `relative` back unchanged, exactly as in C++ - the
 *   engine quotes what was asked for, so a script tells a miss apart by
 *   comparing what came back with what it passed in.
 */
PyObject *PResolvePath(PyObject *self, PyObject *args) {
    (void)self;
    const char *relative = nullptr;
    if (!PyArg_ParseTuple(args, "s", &relative)) {
        return nullptr;
    }
    const std::string resolved = Util::ResolvePath(relative);
    return TextFromPyText(resolved.data(), static_cast<Py_ssize_t>(resolved.size()));
}

/* Integer constants so that a script can say PGSS.BLEND_ADD instead of 1. */
static void ExportConstants(PyObject *module) {
    static const struct { const char *name; long value; } constants[] = {
        { "ERR_OK", PG_ERR_OK },
        { "ERR_BAD_FILE", PG_ERR_BAD_FILE },
        { "ERR_NO_OBJECT", PG_ERR_NO_OBJECT },
        { "BLEND_REGULAR", PG_BLEND_REGULAR },
        { "BLEND_ADD", PG_BLEND_ADD },
        { "BLEND_SUBTRACT", PG_BLEND_SUBTRACT },
        { "CHANNEL_RED", PG_CHANNEL_RED },
        { "CHANNEL_GREEN", PG_CHANNEL_GREEN },
        { "CHANNEL_BLUE", PG_CHANNEL_BLUE },
        { "CHANNEL_ALPHA", PG_CHANNEL_ALPHA },
        { "PLAYSTAT_PLAYING", PG_PLAYSTAT_PLAYING },
        { "PLAYSTAT_PAUSED", PG_PLAYSTAT_PAUSED },
        { "PLAYSTAT_STOPPED", PG_PLAYSTAT_STOPPED },
        { "SPRITE_X", PG_SPRITE_X },
        { "SPRITE_Y", PG_SPRITE_Y },
        { "SPRITE_Z", PG_SPRITE_Z },
        { "SPRITE_OX", PG_SPRITE_OX },
        { "SPRITE_OY", PG_SPRITE_OY },
        { "SPRITE_OW", PG_SPRITE_OW },
        { "SPRITE_OH", PG_SPRITE_OH },
        { "SPRITE_ZOOMX", PG_SPRITE_ZOOMX },
        { "SPRITE_ZOOMY", PG_SPRITE_ZOOMY },
        { "SPRITE_BLEND", PG_SPRITE_BLEND },
        { "SPRITE_HUE", PG_SPRITE_HUE },
        { "SPRITE_OPACITY", PG_SPRITE_OPACITY },
        { "SPRITE_BITMAP", PG_SPRITE_BITMAP },
        { "SPRITE_ISTEXT", PG_SPRITE_ISTEXT },
        { "SPRITE_ISORTHO", PG_SPRITE_ISORTHO },
        { "SPRITE_HORIZROTATE", PG_SPRITE_HORIZROTATE },
        { "SPRITE_VERTROTATE", PG_SPRITE_VERTROTATE },
        { "SPRITE_ZOOMZ", PG_SPRITE_ZOOMZ },
        { "SPRITE_DEPTHSCALER", PG_SPRITE_DEPTHSCALER },
        { "SPRITE_BRIGHTSHIFT", PG_SPRITE_BRIGHTSHIFT },
        { "SPRITE_TEXWIDTH", PG_SPRITE_TEXWIDTH },
        { "SPRITE_TEXHEIGHT", PG_SPRITE_TEXHEIGHT },
        { "SPRITE_HANDLE", PG_SPRITE_HANDLE },
        { "SPRITE_MODELWIDTH", PG_SPRITE_MODELWIDTH },
        { "SPRITE_MODELHEIGHT", PG_SPRITE_MODELHEIGHT },
        { "SPRITE_MODELDEPTH", PG_SPRITE_MODELDEPTH },
        { "SPRITE_MODELTRIANGLES", PG_SPRITE_MODELTRIANGLES },
        { "SPRITE_FACE", PG_SPRITE_FACE },
        { "FACE_AUTO", PG_FACE_AUTO },
        { "FACE_CAMERA", PG_FACE_CAMERA },
        { "FACE_WORLD", PG_FACE_WORLD },
        { "GRAPHICS_BRIGHTNESS", PG_GRAPHICS_BRIGHTNESS },
        { "GRAPHICS_FONT", PG_GRAPHICS_FONT },
        { "GRAPHICS_FONT_SIZE", PG_GRAPHICS_FONT_SIZE },
        { "AUDIO_BGM_NAME", PG_AUDIO_BGM_NAME },
        { "AUDIO_BGM_STAT", PG_AUDIO_BGM_STAT },
        { "AUDIO_SE_ADD", PG_AUDIO_SE_ADD },
        { "AUDIO_BGM_VOLUME", PG_AUDIO_BGM_VOLUME },
        { "AUDIO_SE_VOLUME", PG_AUDIO_SE_VOLUME },
        { "INPUT_TRIGGER", PG_INPUT_TRIGGER },
        { "INPUT_PRESS", PG_INPUT_PRESS },
        { "GRAPHICS_VIDEO_NAME", PG_GRAPHICS_VIDEO_NAME },
        { "GRAPHICS_VIDEO_STAT", PG_GRAPHICS_VIDEO_STAT },
        { "GRAPHICS_VIDEO_TIME", PG_GRAPHICS_VIDEO_TIME },
        { "GRAPHICS_VIDEO_SPRITE", PG_GRAPHICS_VIDEO_SPRITE },
        { "GRAPHICS_VIDEO_VOLUME", PG_GRAPHICS_VIDEO_VOLUME },
        { "GRAPHICS_VIDEO_DURATION", PG_GRAPHICS_VIDEO_DURATION },
        { "GRAPHICS_CAMERA_X", PG_GRAPHICS_CAMERA_X },
        { "GRAPHICS_CAMERA_Y", PG_GRAPHICS_CAMERA_Y },
        { "GRAPHICS_CAMERA_Z", PG_GRAPHICS_CAMERA_Z },
        { "GRAPHICS_CAMERA_YAW", PG_GRAPHICS_CAMERA_YAW },
        { "GRAPHICS_CAMERA_PITCH", PG_GRAPHICS_CAMERA_PITCH },
        { "GRAPHICS_CAMERA_FOV", PG_GRAPHICS_CAMERA_FOV },
        { "GRAPHICS_CAMERA_NEAR", PG_GRAPHICS_CAMERA_NEAR },
        { "GRAPHICS_CAMERA_FAR", PG_GRAPHICS_CAMERA_FAR },
        { "DISPLAY_WIDTH", PG_DISPLAY_WIDTH },
        { "DISPLAY_HEIGHT", PG_DISPLAY_HEIGHT },
        { "DISPLAY_FPS", PG_DISPLAY_FPS },
        { "DISPLAY_TITLE", PG_DISPLAY_TITLE },
        { "DISPLAY_CLOSE", PG_DISPLAY_CLOSE },
        { "DISPLAY_POINTER_X", PG_DISPLAY_POINTER_X },
        { "DISPLAY_POINTER_Y", PG_DISPLAY_POINTER_Y },
        { "DISPLAY_TIME", PG_DISPLAY_TIME },
        { "DISPLAY_FRAME", PG_DISPLAY_FRAME },
    };
    for (const auto &entry : constants) {
        PyObject *value = PyLong_FromLong(entry.value);
        if (value == nullptr) {
            continue;
        }
        PyModule_AddObject(module, entry.name, value);   // steals the reference
    }
}

PyObject *PyInit_PGSS(void) {
    static struct PyModuleDef PGSSModule = {
        PyModuleDef_HEAD_INIT,
        "PGSS",   /* name of module */
        "PGSS engine core functions: sprites, sound, movies and the window. "
        "Every attribute is addressed by an id from PGSSEnums.h.",
        -1,       /* the module keeps its state in the engine singletons */
        pim       /* PyModuleDef wants a non-const method table */
    };
    PyObject *module = PyModule_Create(&PGSSModule);
    if (module == nullptr) {
        return nullptr;
    }
    ExportConstants(module);
    return module;
}

/* ------------------------------------------------------------------------ */
/* The error screen                                                           */
/* ------------------------------------------------------------------------ */

/* When a Python error escapes the script the game does not simply print a
 * traceback on the terminal and exit: the screen goes black, the traceback is
 * drawn in the window, and the window stays frozen on it until it is closed
 * (PGSSPlayer then returns the exit code).  This section is the machinery
 * behind that.  It uses nothing beyond the C++ standard library and the
 * interpreter that is already embedded in the process.
 *
 * The message itself is shown as a text sprite: the engine already renders
 * multi-line UTF-8 text through FreeType (FTCache::LoadTextBitmap), so the
 * error is handed to it like any other text picture. */

/* One line of source text, for the traceback's "the code that failed" line.
 * Empty when the file or the line cannot be read. */
static std::string ReadSourceLine(const std::string &filename, int lineno) {
    if (filename.empty() || lineno <= 0) {
        return std::string();
    }
    std::ifstream file(filename);
    if (!file.is_open()) {
        return std::string();
    }
    std::string line;
    for (int i = 1; i <= lineno; ++i) {
        if (!std::getline(file, line)) {
            return std::string();
        }
        if (i == lineno) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return line;
        }
    }
    return std::string();
}

/* The current Python exception as text, in the shape the terminal used to
 * print it: through the standard library's traceback module when it can be
 * imported, and by hand when it cannot.  Empty when no exception is set. */
static std::string FormatCurrentException() {
    PyObject *ptype = nullptr;
    PyObject *pvalue = nullptr;
    PyObject *ptb = nullptr;
    PyErr_Fetch(&ptype, &pvalue, &ptb);           // clears the error indicator
    PyErr_NormalizeException(&ptype, &pvalue, &ptb);
    if (ptype == nullptr && pvalue == nullptr && ptb == nullptr) {
        return std::string();                     // nothing to report
    }

    std::string out;

    /* The preferred path: traceback.format_exception() renders chained
     * exceptions, source lines and all exactly as print_exception() does. */
    PyObject *module = PyImport_ImportModule("traceback");
    if (module != nullptr) {
        PyObject *fn = PyObject_GetAttrString(module, "format_exception");
        Py_DECREF(module);
        if (fn != nullptr) {
            PyObject *args = PyTuple_New(3);
            /* A NULL slot is not the same as None: format_exception() expects
             * objects, and a NULL pointer where an argument belongs crashes
             * the argument binding.  An exception fetched from the error
             * indicator can have a NULL type, value or traceback (a bare
             * C-API failure carries no traceback), so every slot gets an
             * object, None standing in for what is missing. */
            PyObject *typeArg = ptype != nullptr ? ptype : Py_None;
            PyObject *valueArg = pvalue != nullptr ? pvalue : Py_None;
            PyObject *tbArg = ptb != nullptr ? ptb : Py_None;
            Py_INCREF(typeArg);
            PyTuple_SET_ITEM(args, 0, typeArg);
            Py_INCREF(valueArg);
            PyTuple_SET_ITEM(args, 1, valueArg);
            Py_INCREF(tbArg);
            PyTuple_SET_ITEM(args, 2, tbArg);
            PyObject *lines = PyObject_CallObject(fn, args);
            Py_DECREF(args);
            Py_DECREF(fn);
            if (lines != nullptr && PyList_Check(lines)) {
                const Py_ssize_t count = PyList_GET_SIZE(lines);
                for (Py_ssize_t i = 0; i < count; ++i) {
                    PyObject *item = PyList_GET_ITEM(lines, i);
                    if (!PyUnicode_Check(item)) {
                        continue;
                    }
                    const char *utf8 = PyUnicode_AsUTF8(item);
                    if (utf8 != nullptr) {
                        out += utf8;
                    }
                }
            }
            Py_XDECREF(lines);
            if (PyErr_Occurred()) {
                PyErr_Clear();
            }
        } else {
            PyErr_Clear();
        }
    } else {
        PyErr_Clear();
    }

    if (!out.empty()) {
        Py_XDECREF(ptype);
        Py_XDECREF(pvalue);
        Py_XDECREF(ptb);
        return out;
    }

    /* The manual path: rebuild the traceback by hand - the frames outermost
     * first, then the exception's own type and message. */
    out += "Traceback (most recent call last):\n";
    for (PyObject *cur = ptb; cur != nullptr; ) {
        PyTracebackObject *tb = reinterpret_cast<PyTracebackObject *>(cur);
        PyObject *frame = tb->tb_frame != nullptr
                ? reinterpret_cast<PyObject *>(tb->tb_frame) : nullptr;
        PyObject *code = frame != nullptr ? PyObject_GetAttrString(frame, "f_code")
                                          : nullptr;
        PyObject *filename = code != nullptr
                ? PyObject_GetAttrString(code, "co_filename") : nullptr;
        PyObject *funcname = code != nullptr
                ? PyObject_GetAttrString(code, "co_name") : nullptr;
        const char *fileUtf8 = (filename != nullptr && PyUnicode_Check(filename))
                ? PyUnicode_AsUTF8(filename) : nullptr;
        const char *funcUtf8 = (funcname != nullptr && PyUnicode_Check(funcname))
                ? PyUnicode_AsUTF8(funcname) : nullptr;
        char frameLine[1024];
        std::snprintf(frameLine, sizeof(frameLine),
                      "  File \"%s\", line %d, in %s\n",
                      fileUtf8 != nullptr ? fileUtf8 : "<unknown>",
                      tb->tb_lineno,
                      funcUtf8 != nullptr ? funcUtf8 : "?");
        out += frameLine;
        if (fileUtf8 != nullptr) {
            const std::string source = ReadSourceLine(fileUtf8, tb->tb_lineno);
            if (!source.empty()) {
                out += "    ";
                out += source;
                out += "\n";
            }
        }
        Py_XDECREF(code);
        Py_XDECREF(filename);
        Py_XDECREF(funcname);
        if (PyErr_Occurred()) {
            PyErr_Clear();
        }
        cur = reinterpret_cast<PyObject *>(tb->tb_next);
    }

    /* The exception itself, as "TypeName: message". */
    std::string typeName;
    if (pvalue != nullptr) {
        PyObject *cls = PyObject_GetAttrString(pvalue, "__class__");
        if (cls != nullptr) {
            PyObject *name = PyObject_GetAttrString(cls, "__name__");
            Py_DECREF(cls);
            if (name != nullptr) {
                if (PyUnicode_Check(name)) {
                    const char *utf8 = PyUnicode_AsUTF8(name);
                    if (utf8 != nullptr) {
                        typeName = utf8;
                    }
                }
                Py_DECREF(name);
            }
            if (PyErr_Occurred()) {
                PyErr_Clear();
            }
        } else {
            PyErr_Clear();
        }
    }
    if (typeName.empty() && ptype != nullptr) {
        const char *tpName = Py_TYPE(ptype)->tp_name;   // e.g. "builtins.ValueError"
        const char *dot = std::strrchr(tpName, '.');
        typeName = dot != nullptr ? dot + 1 : tpName;
    }
    if (typeName.empty()) {
        typeName = "Exception";
    }
    out += typeName;
    if (pvalue != nullptr) {
        PyObject *str = PyObject_Str(pvalue);
        if (str != nullptr && PyUnicode_Check(str)) {
            const char *utf8 = PyUnicode_AsUTF8(str);
            if (utf8 != nullptr && utf8[0] != '\0') {
                out += ": ";
                out += utf8;
            }
        }
        Py_XDECREF(str);
        if (PyErr_Occurred()) {
            PyErr_Clear();
        }
    }
    out += "\n";

    Py_XDECREF(ptype);
    Py_XDECREF(pvalue);
    Py_XDECREF(ptb);
    return out;
}

/* The error screen is drawn as a text sprite, and text sprites need a font.
 * A script that fails before loading one - or one that never loads one - would
 * otherwise leave the window with nothing to show, so find any font on the
 * machine.  A font the script already loaded is kept as it is. */
static void EnsureErrorFont() {
    FTCache &fonts = FTCache::GetInstance();
    if (!fonts.GetCurrentFontName().empty()) {
        return;
    }
    static const char *const candidates[] = {
#if defined(_WIN32)
        "C:/Windows/Fonts/arial.ttf",
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/consola.ttf",
        "C:/Windows/Fonts/calibri.ttf",
#else
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
#endif
        /* Last resort: the font that ships inside this project. */
        "resource/rzysong.ttf",
    };
    for (const char *path : candidates) {
        std::string resolved = Util::ResolvePath(path);
        if (!Util::FileExists(resolved)) {
            continue;
        }
        if (fonts.LoadFont(resolved.c_str(), 20) == PG_ERR_OK) {
            Util::Log(1, "error screen: drawing the message with '%s' at size 20",
                      fonts.GetCurrentFontName().c_str());
            return;
        }
    }
    Util::Log(1, "error screen: no font could be loaded; the message may not be visible");
}

/* Black out the window and draw the exception in it, then leave it there.
 * `context` is an optional line describing a failure that happened before the
 * script could run (PGSSPlayer passes one for a script it could not import);
 * it is shown above the traceback. */
static void ShowErrorScreen(const char *context) {
    VKGraphics &engine = Engine();

    std::string message;
    if (context != nullptr && context[0] != '\0') {
        message = context;
        message += "\n";
    }
    message += FormatCurrentException();
    if (message.empty()) {
        message = "The game script stopped with an error.";
    }

    /* Everything the game was drawing goes; the clear colour is black, so the
     * screen is black and the message is the only thing left to show. */
    engine.ClearSprite();

    /* Freeze what is still moving on its own: a movie and the background music
     * keep playing without the script, and a frozen window with sound still
     * running is not frozen. */
    if (Movie *movie = engine.GetMovie()) {
        movie->SetStatus(PG_PLAYSTAT_STOPPED);
    }
    if (ALCtrl::GetInstance().GetBGMState() != PG_PLAYSTAT_STOPPED) {
        ALCtrl::GetInstance().SetBGMState(PG_PLAYSTAT_STOPPED);
    }

    EnsureErrorFont();
    FTCache &fonts = FTCache::GetInstance();
    /* White on the black screen, whatever colour the game's own text was
     * wearing: this message has to be readable, and the game is not drawing
     * anymore. */
    fonts.SetFontColor(255, 255, 255);
    /* Text wraps at the font cache's line width; make that the window's width
     * so that no line runs off the edge. */
    fonts.SetMaxWidth(std::max(64, engine.Width() - 32));

    Sprite2D *sprite = engine.GenSprite2D();
    if (sprite == nullptr) {
        std::fputs(message.c_str(), stderr);
        return;
    }
    sprite->LoadBitmap(message.c_str(), /*is_text=*/true);

    const float margin = 16.0f;
    sprite->SetFloat(PG_SPRITE_X, margin);
    sprite->SetFloat(PG_SPRITE_Y, margin);

    /* Shrink the message until all of it fits the window. */
    const int texW = sprite->GetInt(PG_SPRITE_TEXWIDTH);
    const int texH = sprite->GetInt(PG_SPRITE_TEXHEIGHT);
    if (texW > 0 && texH > 0) {
        const float availW = static_cast<float>(std::max(1, engine.Width() - 32));
        const float availH = static_cast<float>(std::max(1, engine.Height() - 32));
        const float zoom = std::min(availW / static_cast<float>(texW),
                                    availH / static_cast<float>(texH));
        if (zoom < 1.0f) {
            sprite->SetFloat(PG_SPRITE_ZOOMX, zoom);
            sprite->SetFloat(PG_SPRITE_ZOOMY, zoom);
        }
        Util::Log(1, "error screen: showing the exception in the window%s",
                  zoom < 1.0f ? " (shrunk to fit)" : "");
    } else {
        /* No font could render the text, so the window would stay black and
         * empty: at least leave the message on the terminal. */
        std::fputs(message.c_str(), stderr);
        Util::Log(1, "error screen: no font could render the message; "
                     "it went to the terminal instead");
    }
}

/* Show the current Python exception in the window and freeze it there until
 * the window is closed.  PGSSPlayer calls this for the failures that happen
 * before the script's main() exists - a script that cannot be imported, or one
 * without a callable main() - where the error used to go to the terminal and
 * the program used to simply exit. */
void PErrorScreen(const char *context) {
    ShowErrorScreen(context);
    VKGraphics &engine = Engine();
    Util::Log(2, "error screen: frozen loop started");
    while (true) {
        engine.PumpEvents();
        if (engine.ShouldQuit()) {
            break;
        }
        if (!engine.NewFrame()) {
            break;
        }
        engine.SubmitFrame();
    }
    Util::Log(2, "error screen: frozen loop ended");
}

/* ------------------------------------------------------------------------ */
/* The frame loop                                                             */
/* ------------------------------------------------------------------------ */

void PStart(int argc, char **argv, PyObject *pFunc, PyObject *pArgs) {
    (void)argc;
    (void)argv;
    mainFunc = pFunc;
    mainArg = pArgs;
    scriptExitCode = 0;
    scriptErrored = false;

    VKGraphics &engine = Engine();
    Util::Log(2, "script: frame loop started");
    while (true) {
        Util::Log(3, "frame: pumping events");
        engine.PumpEvents();                 // window events, throttled to options.fpsLimit
        if (engine.ShouldQuit()) {
            break;                           // closed, RequestQuit() or the frame limit
        }
        if (!scriptErrored) {
            Util::Log(3, "frame: calling main()");
            PMain();                         // let the script set up the next frame
            if (scriptExitCode != 0 && !scriptErrored) {
                break;                       // the script asked to stop with this code
            }
            /* If PMain() froze the game on an exception, the frame prepared
             * below is the first one that shows the error screen. */
        } else {
            /* Frozen on an exception: the script is not called again, and the
             * error screen stays up until the window is closed (or the frame
             * limit ends the run). */
            Util::Log(3, "frame: frozen on the error screen");
        }
        Util::Log(3, "frame: NewFrame()");
        if (!engine.NewFrame()) {
            /* The last frame: NewFrame waits for a window that has no image to
             * give (an iconified window pauses the game rather than ending it), so
             * getting false back means the window is gone or a Vulkan call could
             * not be recovered from.  Shutdown() still writes a screenshot that was
             * asked for and not yet read. */
            break;
        }
        Util::Log(3, "frame: SubmitFrame()");
        engine.SubmitFrame();
        Util::Log(3, "frame: presented");
    }
    Util::Log(2, "script: frame loop ended");
}

void PMain() {
    if (mainFunc == nullptr) {
        return;
    }
    PyObject *value = PyObject_CallObject(mainFunc, mainArg);
    if (value == nullptr) {
        /* An exception escaped main().  The game does not end with a traceback
         * on the terminal: the screen goes black, the traceback is shown in the
         * window, and the window is frozen on it.  scriptErrored keeps PStart()
         * from calling main() again; PGSSPlayer returns the exit code when the
         * window is finally closed. */
        ShowErrorScreen(nullptr);
        scriptErrored = true;
        scriptExitCode = 1;
        return;
    }
    int rc = 0;
    if (value != Py_None) {
        if (PyLong_Check(value)) {
            long status = PyLong_AsLong(value);
            if (status == -1 && PyErr_Occurred()) {
                PyErr_Clear();
                status = 1;
            }
            rc = static_cast<int>(status);
        } else if (PyObject_IsTrue(value) == 1) {
            rc = 1;   // returning True also stops the game (PGSS 1.1 behaviour)
        }
    }
    Py_DECREF(value);
    if (rc != 0) {
        scriptExitCode = rc;
    }
}

int PExitCode(void) {
    return scriptExitCode;
}

void PExit(void) {
    Util::Log(2, "script: PExit() from atexit");
    mainFunc = nullptr;
    mainArg = nullptr;
    Engine().ClearSprite();
    Util::Log(2, "script: PExit() done");
}

} // extern "C"
