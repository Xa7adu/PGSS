/*
 * Util.hpp
 *
 *  Small helpers shared by the engine, the media loaders and the player:
 *    - locating resources (shaders, fonts, pictures, game scripts) relative
 *      to the executable instead of the current working directory,
 *    - case insensitive path resolution (the shipped assets are named
 *      "rzysong.TTF" while the scripts ask for "rzysong.ttf"),
 *    - reading a whole file,
 *    - writing an RGBA image out as a PNG (used for screenshots).
 *
 *  Created on: 2026-11-08
 *      Author: AClarkson
 */

#ifndef UTIL_HPP_
#define UTIL_HPP_

#include <string>
#include <vector>

namespace PGSS {
namespace Util {

/* Verbosity level for the engine diagnostics: 0 = errors only,
 * 1 = default (init + shutdown summary), 2 = every noteworthy step. */
extern int verbosity;

/* printf-style logging that honours `verbosity`. */
void Log(int level, const char *fmt, ...);

/* Directory of the running executable ("" when /proc/self/exe is unusable). */
std::string ExecutableDir();

/* Register a directory that relative asset/script paths are resolved
 * against.  The player calls this once at start-up with the project root,
 * the executable directory and the current directory. */
void AddSearchRoot(const std::string &dir);
const std::vector<std::string> &SearchRoots();

/* Case insensitive join of `relative` (which may itself contain directories)
 * onto `root`.  Returns "" when the path cannot be resolved. */
std::string JoinResolved(const std::string &root, const std::string &relative);

/* Full path of an asset: the first search root that contains `relative`
 * (component by component, ignoring letter case).  When nothing matches the
 * input is returned unchanged so that error messages quote what was asked
 * for. */
std::string ResolvePath(const std::string &relative);

/* true when `path` names an existing file. */
bool FileExists(const std::string &path);

/* Read a whole binary file; returns an empty vector when it cannot be read.
 * `quiet` suppresses the diagnostic. */
std::vector<char> ReadFile(const std::string &path, bool quiet = false);

/* Write an RGBA8 image (w*h*4 bytes, row major, no padding) as a PNG file.
 * Parent directories must already exist. */
bool WritePNG(const std::string &path, int width, int height, const unsigned char *rgba);

/* Lower-case copy of `s` (ASCII only, used for the case insensitive lookup
 * and for comparing file name extensions). */
std::string ToLower(const std::string &s);

/* File extension of `path` in lower case, without the dot ("" when none). */
std::string FileExtension(const std::string &path);

} // namespace Util
} // namespace PGSS
#endif /* UTIL_HPP_ */
