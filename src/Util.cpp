/*
 * Util.cpp
 *  Implementation of the small helpers declared in Util.hpp.
 *
 *  Created on: 2026-11-08
 *      Author: AClarkson
 */

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <setjmp.h>
#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <unistd.h>
#endif

#include <png.h>

#include "Util.hpp"

namespace PGSS {
namespace Util {

int verbosity = 1;

void Log(int level, const char *fmt, ...) {
    if (level > verbosity) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    std::fputs("[pgss] ", stderr);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}

std::string ExecutableDir() {
    char buffer[4096];
#if defined(_WIN32)
    DWORD len = ::GetModuleFileNameA(NULL, buffer, sizeof(buffer) - 1);
    if (len == 0 || len >= sizeof(buffer) - 1) {
        return std::string();
    }
#else
    ssize_t len = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len <= 0) {
        return std::string();
    }
#endif
    buffer[len] = '\0';
    std::filesystem::path exe(buffer);
    return exe.parent_path().string();
}

static std::vector<std::string> gRoots;

void AddSearchRoot(const std::string &dir) {
    if (dir.empty()) {
        return;
    }
    std::error_code ec;
    /* lexically_normal() only rewrites the text of the path, it never touches
     * the file system, so a not yet existing directory is fine. */
    std::string absolute = std::filesystem::absolute(dir, ec).lexically_normal().string();
    if (absolute.empty() || !std::filesystem::is_directory(absolute, ec)) {
        return;
    }
    if (std::find(gRoots.begin(), gRoots.end(), absolute) == gRoots.end()) {
        gRoots.push_back(absolute);
    }
}

const std::vector<std::string> &SearchRoots() {
    return gRoots;
}

std::string ToLower(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string FileExtension(const std::string &path) {
    std::string name = path;
    size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) {
        name = name.substr(slash + 1);
    }
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) {
        return std::string();
    }
    return ToLower(name.substr(dot + 1));
}

/* Split on '/' (Windows separators are accepted too) and drop empty pieces,
 * "." and the leading empty component of an absolute path. */
static std::vector<std::string> SplitPath(const std::string &path) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) {
            end = path.size();
        }
        std::string piece = path.substr(start, end - start);
        if (!piece.empty() && piece != ".") {
            parts.push_back(piece);
        }
        start = end + 1;
    }
    return parts;
}

/* Walk `components` starting at `root`, preferring an exact match and falling
 * back to a case insensitive directory scan for every single component. */
static bool ResolveFrom(const std::filesystem::path &root,
                        const std::vector<std::string> &components,
                        std::filesystem::path &out) {
    std::error_code ec;
    std::filesystem::path current = root;
    for (const std::string &component : components) {
        if (component == "..") {
            current = current.parent_path();
            continue;
        }
        std::filesystem::path exact = current / component;
        if (std::filesystem::exists(exact, ec)) {
            current = exact;
            continue;
        }
        /* Nothing with that exact spelling: look for the same name written
         * with different letters (resource/rzysong.ttf -> rzysong.TTF). */
        std::string wanted = ToLower(component);
        bool found = false;
        if (std::filesystem::is_directory(current, ec)) {
            for (const auto &entry : std::filesystem::directory_iterator(current, ec)) {
                if (ToLower(entry.path().filename().string()) == wanted) {
                    current = entry.path();
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            return false;
        }
    }
    out = current;
    return !out.empty();
}

std::string JoinResolved(const std::string &root, const std::string &relative) {
    std::string normalised = relative;
    std::replace(normalised.begin(), normalised.end(), '\\', '/');
    std::vector<std::string> components = SplitPath(normalised);
    if (components.empty()) {
        return std::string();
    }
    std::filesystem::path resolved;
    if (!ResolveFrom(std::filesystem::path(root), components, resolved)) {
        return std::string();
    }
    return resolved.string();
}

std::string ResolvePath(const std::string &relative) {
    if (relative.empty()) {
        return relative;
    }
    std::string normalised = relative;
    std::replace(normalised.begin(), normalised.end(), '\\', '/');

    /* An absolute path only has to be re-resolved to fix its letter case. */
    if (!normalised.empty() && normalised[0] == '/') {
        std::filesystem::path resolved;
        std::vector<std::string> components = SplitPath(normalised);
        if (ResolveFrom(std::filesystem::path("/"), components, resolved)
                && std::filesystem::exists(resolved)) {
            return resolved.string();
        }
        return relative;
    }

    for (const std::string &root : gRoots) {
        std::string candidate = JoinResolved(root, normalised);
        if (!candidate.empty() && std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    /* The working directory is always a candidate, too: scripts run with the
     * project folder as their CWD, and a plain relative path such as
     * "resource/rzysong.ttf" still needs its letter case repaired there. */
    std::string candidate = JoinResolved(".", normalised);
    if (!candidate.empty() && std::filesystem::exists(candidate)) {
        return candidate;
    }
    return relative;
}

bool FileExists(const std::string &path) {
    std::error_code ec;
    return !path.empty() && std::filesystem::exists(path, ec);
}

std::vector<char> ReadFile(const std::string &path, bool quiet) {
    std::ifstream file(path, std::ios::ate | std::ios::binary);
    if (!file.is_open()) {
        if (!quiet) {
            Log(0, "cannot open \"%s\"", path.c_str());
        }
        return std::vector<char>();
    }
    std::streamsize size = static_cast<std::streamsize>(file.tellg());
    std::vector<char> buffer(size > 0 ? static_cast<size_t>(size) : 0);
    if (size > 0) {
        file.seekg(0, std::ios::beg);
        file.read(buffer.data(), size);
    }
    return buffer;
}

/* ------------------------------------------------------------------------ */
/* PNG writing (libpng)                                                     */
/* ------------------------------------------------------------------------ */
bool WritePNG(const std::string &path, int width, int height, const unsigned char *rgba) {
    if (width <= 0 || height <= 0 || rgba == nullptr) {
        return false;
    }

    FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        Log(0, "cannot create \"%s\"", path.c_str());
        return false;
    }

    /* libpng reports problems through setjmp/longjmp. */
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (png == nullptr) {
        std::fclose(file);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (info == nullptr) {
        png_destroy_write_struct(&png, nullptr);
        std::fclose(file);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::fclose(file);
        Log(0, "libpng failed to write \"%s\"", path.c_str());
        return false;
    }

    png_init_io(png, file);
    /* Store the filter byte of every row as "none": screenshots are compared
     * pixel wise, and a fixed filter makes the output byte reproducible. */
    png_set_filter(png, 0, PNG_NO_FILTERS);
    png_set_compression_level(png, 6);

    png_color_8 sig_bit;
    sig_bit.red = 8;
    sig_bit.green = 8;
    sig_bit.blue = 8;
    sig_bit.alpha = 8;
    png_set_sBIT(png, info, &sig_bit);

    png_set_IHDR(png, info, static_cast<png_uint_32>(width), static_cast<png_uint_32>(height),
                 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    /* Feed the rows one by one so that no temporary row pointer array is
     * needed for big images. */
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    std::vector<png_bytep> rows;
    rows.reserve(8);
    const int rowsPerChunk = 8;
    for (int y = 0; y < height; y += rowsPerChunk) {
        rows.clear();
        int count = std::min(rowsPerChunk, height - y);
        for (int r = 0; r < count; r++) {
            rows.push_back(const_cast<png_bytep>(rgba + static_cast<size_t>(y + r) * rowBytes));
        }
        png_write_rows(png, rows.data(), static_cast<unsigned int>(count));
    }

    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    std::fclose(file);
    return true;
}

} // namespace Util
} // namespace PGSS
