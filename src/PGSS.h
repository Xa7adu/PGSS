/*
 * PGSS.h
 *
 *  Created on: 2017-07-28
 *      Author: AClarkson
 *
 *  Public interface of the PGSS extension module (src/PGSS.cpp).
 *
 *  The module exposes only four kinds of entry point per object type -
 *  GetFloat / GetInt / GetStrInt and SetFloat / SetInt / SetStrInt - plus the
 *  sprite registry calls, because every attribute of a sprite or of a device is
 *  addressed by an integer id from src/PGSSEnums.h.  scripts/PGSSLinker.py turns
 *  those into the properties a game script actually uses.
 *
 *  PStart() is what PGSSPlayer calls once the script has been imported: it runs
 *  the frame loop (window events -> script main() -> engine frame) and returns
 *  when the game is over; PExitCode() is the value the script asked for.
 */

#ifndef PGSS_H_
#define PGSS_H_

#ifdef __cplusplus
#include <Python.h>
extern "C" {
#else
#include <Python.h>
#endif

PyObject* PyInit_PGSS(void);
void PStart(int argc, char **argv, PyObject *pFunc, PyObject *pArgs);
void PMain(void);
void PExit(void);
/* The exit code the script returned (0 while it is still running happily). */
int  PExitCode(void);
/* Show the current Python exception (plus an optional context line) in the
 * window and freeze it there until the window is closed.  PGSSPlayer calls
 * this for the failures that happen before the script's main() exists. */
void PErrorScreen(const char *context);

// Public PGSS functions
PyObject *PGetSprites(PyObject *self, PyObject *args);
PyObject *PGetSpritef(PyObject *self, PyObject *args);
PyObject *PGetSpritei(PyObject *self, PyObject *args);
PyObject *PSetSprites(PyObject *self, PyObject *args);
PyObject *PSetSpritef(PyObject *self, PyObject *args);
PyObject *PSetSpritei(PyObject *self, PyObject *args);
PyObject *PGetDevices(PyObject *self, PyObject *args);
PyObject *PGetDevicef(PyObject *self, PyObject *args);
PyObject *PGetDevicei(PyObject *self, PyObject *args);
PyObject *PSetDevices(PyObject *self, PyObject *args);
PyObject *PSetDevicef(PyObject *self, PyObject *args);
PyObject *PSetDevicei(PyObject *self, PyObject *args);
PyObject *PGenSprite(PyObject *self, PyObject *args);
PyObject *PDelSprite(PyObject *self, PyObject *args);
PyObject *PClearSprite(PyObject *self, PyObject *args);
PyObject *PGetTime(PyObject *self, PyObject *args);
PyObject *PQuit(PyObject *self, PyObject *args);
/* The full path the engine's own loaders would open for an asset name
 * (Util::ResolvePath, src/Util.hpp): search roots, letter case and all. */
PyObject *PResolvePath(PyObject *self, PyObject *args);

#ifdef __cplusplus
}
#endif
#endif /* PGSS_H_ */
