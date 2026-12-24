/*
 * GLTF.cpp
 *
 *  The glTF 2.0 reader declared in GLTF.hpp.
 *
 *  It is built in four layers, each of which only knows about the layer below:
 *
 *      1. a JSON reader   - glTF is JSON, and the project carries no JSON
 *                           library, so the `.gltf` a test writes by hand and
 *                           the one Blender exports are both read by the few
 *                           hundred lines below rather than by a dependency
 *                           nothing else in the engine needs.
 *      2. the byte sources - a `.glb`'s JSON and binary chunks, the `.bin`
 *                           files and `data:` URIs a `.gltf` names, and the
 *                           `bufferView` / `accessor` windows cut out of them.
 *      3. the scene graph  - nodes, their TRS or matrix transforms, and the
 *                           meshes hung under them, baked into model space.
 *      4. materials        - base colour factors, and the PNG or JPEG bytes of
 *                           every picture a material asks for, decoded through
 *                           FFmpeg like any other picture in the engine.
 *
 *  Where the format offers a choice this engine cannot draw, the reader takes
 *  the branch it can and says so in the log: a sparse accessor, a Draco
 *  compressed mesh, an index type it does not know or a primitive mode that is
 *  not triangles all get a line naming the file and the member that asked for
 *  it, because a model that silently lost its busiest mesh is the kind of
 *  failure a screenshot cannot tell apart from a camera in the wrong place.
 *
 *  Created on: 2026-11-15
 *      Author: AClarkson
 */

#include "GLTF.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "FFCache.hpp"
#include "Util.hpp"

namespace PGSS {
namespace GLTF {

/* ======================================================================== */
/* 1. JSON                                                                  */
/* ======================================================================== */

namespace {

/* A parsed glTF document.
 *
 * Objects keep their members in file order in a vector of pairs instead of a
 * map: a model's JSON is small, the lookup pattern is "one key out of the node
 * I am already looking at", and a table that keeps the order the file had is a
 * table whose index N still means the Nth member of the file - which is exactly
 * what "mesh 2" means in glTF. */
struct JsonValue {
    enum Kind {
        KIND_NULL, KIND_BOOL, KIND_NUMBER, KIND_STRING, KIND_ARRAY, KIND_OBJECT
    };

    Kind kind = KIND_NULL;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<JsonValue> array;                        // KIND_ARRAY
    std::vector<std::pair<std::string, JsonValue> > members;   // KIND_OBJECT

    bool isBool() const { return kind == KIND_BOOL; }
    bool isNumber() const { return kind == KIND_NUMBER; }
    bool isString() const { return kind == KIND_STRING; }
    bool isArray() const { return kind == KIND_ARRAY; }
    bool isObject() const { return kind == KIND_OBJECT; }

    /* The member named `key`, or nullptr. */
    const JsonValue *find(const char *key) const {
        if (kind != KIND_OBJECT) {
            return nullptr;
        }
        for (size_t i = 0; i < members.size(); ++i) {
            if (members[i].first == key) {
                return &members[i].second;
            }
        }
        return nullptr;
    }

    /* A member a file leaves out is not the same as one that says zero, and the
     * loader has to be able to tell: glTF defines an absent baseColorFactor as
     * white, while a written 0.0 is black.  Hence "or" accessors everywhere. */
    double numberOr(double fallback) const { return kind == KIND_NUMBER ? number : fallback; }
    bool boolOr(bool fallback) const { return kind == KIND_BOOL ? boolean : fallback; }
    int intOr(int fallback) const {
        return kind == KIND_NUMBER ? static_cast<int>(number) : fallback;
    }
    const std::string &stringOr(const std::string &fallback) const {
        return kind == KIND_STRING ? string : fallback;
    }
};

/* Recursive descent reader, strict about what JSON is: no trailing commas, no
 * comments, no bare NaN or Infinity (a document that writes one of those is not
 * JSON, and reading it as a number is how a broken export turns into a model
 * with a vertex nobody can find). */
class JsonReader {
public:
    /* Nesting is capped so that a file from a tool that does not care - or from
     * somebody poking at it with a text editor - cannot run out the stack. */
    static const int MAX_DEPTH = 128;
    /* A `.glb`'s JSON chunk of a few megabytes still has to load, but a document
     * with hundreds of millions of members is not a model, it is a mistake. */
    static const size_t MAX_VALUES = 8000000;

    JsonReader(const char *begin, const char *finish)
        : start(begin), cursor(begin), end(finish), valuesLeft(MAX_VALUES) {}

    bool read(JsonValue &out) {
        skipSpace();
        return readValue(out, 0);
    }

    /* Where the last read stopped, for the "it is not JSON, it stops at byte N"
     * message. */
    size_t position() const { return static_cast<size_t>(cursor - start); }

private:
    const char *start = nullptr;
    const char *cursor;
    const char *end;
    size_t valuesLeft;

    void skipSpace() {
        while (cursor < end && (*cursor == ' ' || *cursor == '\t' || *cursor == '\n'
                || *cursor == '\r')) {
            ++cursor;
        }
    }

    bool readValue(JsonValue &out, int depth) {
        if (depth > MAX_DEPTH || valuesLeft == 0 || cursor >= end) {
            return false;
        }
        --valuesLeft;
        switch (*cursor) {
        case '{': return readObject(out, depth);
        case '[': return readArray(out, depth);
        case '"':
            out.kind = JsonValue::KIND_STRING;
            return readString(out.string);
        case 't': case 'f': return readBool(out);
        case 'n':
            if (matchWord("null")) {
                out.kind = JsonValue::KIND_NULL;
                return true;
            }
            return false;
        default: return readNumber(out);
        }
    }

    bool matchWord(const char *word) {
        size_t length = std::strlen(word);
        if (static_cast<size_t>(end - cursor) < length
                || std::strncmp(cursor, word, length) != 0) {
            return false;
        }
        cursor += length;
        return true;
    }

    bool readBool(JsonValue &out) {
        if (matchWord("true")) {
            out.kind = JsonValue::KIND_BOOL;
            out.boolean = true;
            return true;
        }
        if (matchWord("false")) {
            out.kind = JsonValue::KIND_BOOL;
            out.boolean = false;
            return true;
        }
        return false;
    }

    bool readObject(JsonValue &out, int depth) {
        out.kind = JsonValue::KIND_OBJECT;
        ++cursor;                                   // the '{'
        skipSpace();
        if (cursor < end && *cursor == '}') {
            ++cursor;
            return true;
        }
        for (;;) {
            skipSpace();
            if (cursor >= end || *cursor != '"') {
                return false;
            }
            std::string key;
            if (!readString(key)) {
                return false;
            }
            skipSpace();
            if (cursor >= end || *cursor != ':') {
                return false;
            }
            ++cursor;
            skipSpace();                            // whitespace between ':' and its value is legal
            JsonValue value;
            if (!readValue(value, depth + 1)) {
                return false;
            }
            out.members.push_back(std::make_pair(key, std::move(value)));
            skipSpace();
            if (cursor < end && *cursor == ',') {
                ++cursor;
                continue;
            }
            if (cursor < end && *cursor == '}') {
                ++cursor;
                return true;
            }
            return false;
        }
    }

    bool readArray(JsonValue &out, int depth) {
        out.kind = JsonValue::KIND_ARRAY;
        ++cursor;                                   // the '['
        skipSpace();
        if (cursor < end && *cursor == ']') {
            ++cursor;
            return true;
        }
        for (;;) {
            skipSpace();                            // and between array elements, here too
            JsonValue value;
            if (!readValue(value, depth + 1)) {
                return false;
            }
            out.array.push_back(std::move(value));
            skipSpace();
            if (cursor < end && *cursor == ',') {
                ++cursor;
                continue;
            }
            if (cursor < end && *cursor == ']') {
                ++cursor;
                return true;
            }
            return false;
        }
    }

    /* A string, with the escapes glTF allows unescaped ("  \  /  \b \f \n \r \t
     * and \uXXXX, a surrogate pair for anything above the Basic Multilingual
     * Plane).  The result is handed on as UTF-8, because that is what the rest
     * of the engine speaks and what its file names are. */
    bool readString(std::string &out) {
        ++cursor;                                   // the opening '"'
        out.clear();
        while (cursor < end) {
            char c = *cursor++;
            if (c == '"') {
                return true;
            }
            if (c != '\\') {
                if (static_cast<unsigned char>(c) < 0x20) {
                    return false;                   // a raw control character
                }
                out += c;
                continue;
            }
            if (cursor >= end) {
                return false;
            }
            switch (*cursor++) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned int code = 0;
                if (!readHex4(code)) {
                    return false;
                }
                if (code >= 0xD800 && code <= 0xDBFF) {
                    /* A high surrogate has to be followed by a low one; half a
                     * pair is not a character and must not become U+FFFD by
                     * accident. */
                    if (end - cursor < 6 || cursor[0] != '\\' || cursor[1] != 'u') {
                        return false;
                    }
                    cursor += 2;
                    unsigned int low = 0;
                    if (!readHex4(low) || low < 0xDC00 || low > 0xDFFF) {
                        return false;
                    }
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                } else if (code >= 0xDC00 && code <= 0xDFFF) {
                    return false;                   // a low surrogate on its own
                }
                appendUtf8(out, code);
                break;
            }
            default: return false;
            }
        }
        return false;                               // string ran off the end
    }

    bool readHex4(unsigned int &code) {
        code = 0;
        for (int i = 0; i < 4; ++i) {
            if (cursor >= end) {
                return false;
            }
            char c = *cursor++;
            unsigned int digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<unsigned int>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<unsigned int>(c - 'a') + 10;
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<unsigned int>(c - 'A') + 10;
            } else {
                return false;
            }
            code = (code << 4) | digit;
        }
        return true;
    }

    static void appendUtf8(std::string &out, unsigned int code) {
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | (code >> 6));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | (code >> 12));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (code >> 18));
            out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }

    /* A number, read by hand instead of with strtod.
     *
     * Not using the C library here has two reasons.  The first is locale: the
     * embedded interpreter sets the process's locale from the environment, and
     * on a desktop whose locale uses ',' as the decimal separator strtod would
     * read the "1.5" of a glTF file as the whole number 1 followed by junk -
     * a bug that only ever shows up on somebody else's machine.  The second is
     * that this reader has to know where a number *ends*, and doing the
     * arithmetic here means it knows that for free.
     *
     * The digits are collected as an integer and scaled by one power of ten per
     * step, so the result is within a rounding step of the value the file meant
     * (dividing by ten once per digit would leak a step per digit, and nobody
     * needs that in a vertex position). */
    bool readNumber(JsonValue &out) {
        const char *begin = cursor;
        bool negative = false;
        if (cursor < end && (*cursor == '-' || *cursor == '+')) {
            negative = *cursor == '-';
            ++cursor;
        }
        unsigned long long mantissa = 0;
        int digits = 0;
        while (cursor < end && *cursor >= '0' && *cursor <= '9') {
            if (digits < 19) {                      // 2^64 is 20 digits; stop first
                mantissa = mantissa * 10ULL + static_cast<unsigned long long>(*cursor - '0');
                ++digits;
            }
            ++cursor;
        }
        if (digits == 0) {
            cursor = begin;
            return false;
        }
        int exponent = 0;
        if (cursor < end && *cursor == '.') {
            ++cursor;
            int fractionDigits = 0;
            while (cursor < end && *cursor >= '0' && *cursor <= '9') {
                if (digits < 19) {
                    mantissa = mantissa * 10ULL + static_cast<unsigned long long>(*cursor - '0');
                    ++digits;
                }
                ++fractionDigits;
                ++cursor;
            }
            if (fractionDigits == 0) {
                cursor = begin;                     // "1." alone is not a number
                return false;
            }
            exponent -= fractionDigits;
        }
        if (cursor < end && (*cursor == 'e' || *cursor == 'E')) {
            const char *mark = cursor;
            ++cursor;
            bool exponentNegative = false;
            if (cursor < end && (*cursor == '-' || *cursor == '+')) {
                exponentNegative = *cursor == '-';
                ++cursor;
            }
            int exponentValue = 0;
            int exponentDigits = 0;
            while (cursor < end && *cursor >= '0' && *cursor <= '9') {
                if (exponentValue < 100000) {
                    exponentValue = exponentValue * 10 + (*cursor - '0');
                }
                ++exponentDigits;
                ++cursor;
            }
            if (exponentDigits == 0) {
                /* "1e" with no digits behind it: the number ended before the e,
                 * and the e belongs to whatever word comes next. */
                cursor = mark;
                return true;
            }
            exponent += exponentNegative ? -exponentValue : exponentValue;
        }

        double value = static_cast<double>(mantissa);
        /* 10^22 is the biggest power of ten a double holds exactly, so scaling
         * in steps of at most 22 keeps every step exact. */
        while (exponent > 0) {
            int step = exponent > 22 ? 22 : exponent;
            value *= powerOfTen(step);
            exponent -= step;
        }
        while (exponent < 0) {
            int step = exponent < -22 ? -22 : exponent;
            value /= powerOfTen(-step);
            exponent -= step;
        }
        out.kind = JsonValue::KIND_NUMBER;
        out.number = negative ? -value : value;
        return true;
    }

    static double powerOfTen(int n) {
        static const double table[23] = {
            1.0, 10.0, 100.0, 1000.0, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12,
            1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
        };
        return (n >= 0 && n <= 22) ? table[n] : std::pow(10.0, static_cast<double>(n));
    }
};

/* Fills out with the floats of a JSON array of exactly `wanted` numbers.
 * false, and out unchanged, when it is not one. */
bool readFloatArray(const JsonValue &value, float *out, int wanted) {
    if (!value.isArray() || static_cast<int>(value.array.size()) != wanted) {
        return false;
    }
    for (int i = 0; i < wanted; ++i) {
        if (!value.array[i].isNumber()) {
            return false;
        }
        out[i] = static_cast<float>(value.array[i].number);
    }
    return true;
}

/* A member that has to be an index into one of the document's tables.
 *
 * A file whose own numbering has gone wrong - "mesh 7" in a file with six
 * meshes - is the commonest way for a model to come out half drawn, and it is
 * the kind of error that leaves no trace at all if the reader just clamps or
 * ignores the index.  Every table access comes through here so that the log can
 * name the member, the number it held and the size of the table it indexes. */
int memberIndex(const JsonValue &object, const char *key, int tableSize, const char *what,
                int fallback = -1) {
    const JsonValue *value = object.find(key);
    if (value == nullptr) {
        return fallback;
    }
    if (!value->isNumber()) {
        Util::Log(0, "glTF: \"%s\" has to name a %s, but is not a number", key, what);
        return -1;
    }
    int index = value->intOr(-1);
    if (index < 0 || index >= tableSize) {
        Util::Log(0, "glTF: \"%s\" names %d, which is not one of the %d %s in this file",
                  key, index, tableSize, what);
        return -1;
    }
    return index;
}

/* A glTF reference that is a plain integer, not a wrapper object with an
 * "index" member.  The specification writes the mesh of a node and the material
 * of a primitive this way: a node's "mesh" and a primitive's "material" are the
 * number itself.  Feeding those to memberIndex() would look for an "index"
 * member inside a number, find none, and drop the whole mesh — or the material —
 * without a word, which is how a valid glb turns into an empty model here.
 * memberIndex() stays for the wrapped references (a textureinfo does hold an
 * "index" member); this covers the bare ones. */
int directIndex(const JsonValue &value, int tableSize, const char *what) {
    if (!value.isNumber()) {
        Util::Log(0, "glTF: a reference to a %s has to be a number, but is not", what);
        return -1;
    }
    int index = value.intOr(-1);
    if (index < 0 || index >= tableSize) {
        Util::Log(0, "glTF: a reference names %d, which is not one of the %d %s in this file",
                  index, tableSize, what);
        return -1;
    }
    return index;
}

/* Percent decoding: the `uri` of a buffer or an image is a URI and not a path,
 * so a picture named "my atlas.png" is written "my%20atlas.png". */
std::string decodePercent(const std::string &text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%' || i + 2 >= text.size()) {
            out += text[i];
            continue;
        }
        unsigned int code = 0;
        bool ok = true;
        for (int shift = 1; shift <= 2; ++shift) {
            char c = text[i + shift];
            unsigned int digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<unsigned int>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<unsigned int>(c - 'a') + 10;
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<unsigned int>(c - 'A') + 10;
            } else {
                ok = false;
                break;
            }
            code = (code << 4) | digit;
        }
        if (!ok) {
            out += text[i];
            continue;
        }
        i += 2;
        out += static_cast<char>(code);
    }
    return out;
}

const char BASE64_ALPHABET[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Base64 decoding of a `data:` URI payload.  Padding and line breaks are
 * tolerated; a character outside the alphabet ends the payload, which is what
 * the format's own decoders do. */
bool base64Decode(const std::string &text, std::vector<unsigned char> &out) {
    out.clear();
    out.reserve(text.size() * 3 / 4 + 3);
    int bits = 0;
    unsigned int accumulator = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') {
            continue;
        }
        if (c == '=') {
            break;
        }
        const char *found = std::strchr(BASE64_ALPHABET, c);
        if (found == nullptr) {
            return !out.empty();
        }
        accumulator = (accumulator << 6) | static_cast<unsigned int>(found - BASE64_ALPHABET);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((accumulator >> bits) & 0xFF));
        }
    }
    return true;
}

/* ======================================================================== */
/* 2. Byte sources: chunks, buffers, buffer views, accessors                */
/* ======================================================================== */

/* glTF's componentType values: the type of one number inside an accessor. */
enum ComponentType {
    COMPONENT_BYTE = 5120,
    COMPONENT_UNSIGNED_BYTE = 5121,
    COMPONENT_SHORT = 5122,
    COMPONENT_UNSIGNED_SHORT = 5123,
    COMPONENT_UNSIGNED_INT = 5124,
    COMPONENT_FLOAT = 5126
};

/* How many components one element of an accessor has.  Anything other than
 * these four (MAT2/3/4 and friends, which only appear for joint matrices, and
 * this engine has no joints) is a type this reader does not know. */
int componentCount(const std::string &type) {
    if (type == "SCALAR") return 1;
    if (type == "VEC2") return 2;
    if (type == "VEC3") return 3;
    if (type == "VEC4") return 4;
    return 0;
}

int componentSize(int componentType) {
    switch (componentType) {
    case COMPONENT_BYTE: case COMPONENT_UNSIGNED_BYTE: return 1;
    case COMPONENT_SHORT: case COMPONENT_UNSIGNED_SHORT: return 2;
    case COMPONENT_UNSIGNED_INT: case COMPONENT_FLOAT: return 4;
    default: return 0;
    }
}

/* One blob of bytes: the binary chunk of a `.glb`, a `.bin` a `.gltf` names, the
 * payload of a `data:` URI, or - in the case of the chunk itself, which the
 * buffer entries point at rather than copy - somebody else's memory. */
struct ByteSource {
    std::vector<unsigned char> bytes;
    const unsigned char *data = nullptr;
    size_t size = 0;

    void setOwn(std::vector<unsigned char> &&moved) {
        bytes = std::move(moved);
        data = bytes.empty() ? nullptr : bytes.data();
        size = bytes.size();
    }
    /* Points at memory somebody else owns, which has to outlive this.  Only the
     * `.glb` binary chunk - a member of the same Document - is referred to this
     * way. */
    void setBorrowed(const unsigned char *at, size_t length) {
        bytes.clear();
        data = at;
        size = length;
    }
};

/* One entry of the file's "buffers" table: the JSON member it came from, and
 * the bytes it turned out to mean. */
struct BufferEntry {
    const JsonValue *value = nullptr;
    ByteSource source;
};

struct BufferViewInfo {
    int buffer = -1;                    // index into Document::buffers, -1 = unusable
    size_t byteOffset = 0;
    size_t byteLength = 0;
    size_t byteStride = 0;              // 0 = tightly packed
};

struct AccessorInfo {
    int bufferView = -1;                // -1 = unusable (already reported)
    int componentType = COMPONENT_FLOAT;
    size_t count = 0;
    int components = 1;
    size_t byteOffset = 0;
    bool normalized = false;
};

/* The whole document with its tables indexed the way the file indexes them:
 * element N is the Nth member of the JSON array of that name, because that is
 * what an index into "meshes" or "accessors" means in glTF.  A member this
 * reader could not make sense of keeps its slot with a marker (a view or
 * accessor whose buffer link is -1) so that every later index still means the
 * entry it meant in the file. */
struct Document {
    std::string path;                   // the name the script asked for
    std::string directory;              // its directory, for relative URIs
    JsonValue root;
    ByteSource binaryChunk;             // a `.glb`'s BIN chunk
    std::vector<BufferEntry> buffers;
    std::vector<BufferViewInfo> bufferViews;
    std::vector<AccessorInfo> accessors;
    std::vector<const JsonValue *> meshes;
    std::vector<const JsonValue *> materials;
    std::vector<const JsonValue *> textures;
    std::vector<const JsonValue *> images;
    std::vector<const JsonValue *> nodes;

    /* The bytes a buffer view cuts out of its buffer, and how many of them there
     * really are (which may be fewer than byteLength claims when the file and
     * the bytes disagree). */
    const unsigned char *viewBytes(const BufferViewInfo &view, size_t *available) const {
        if (view.buffer < 0 || view.buffer >= static_cast<int>(buffers.size())) {
            return nullptr;
        }
        const ByteSource &source = buffers[static_cast<size_t>(view.buffer)].source;
        if (view.byteOffset > source.size) {
            return nullptr;
        }
        *available = source.size - view.byteOffset;
        return source.data + view.byteOffset;
    }
};

/* Splits a `.glb` into its JSON text and its binary chunk.
 *
 * A `.glb` is a header (magic, version, total size) followed by chunks, each of
 * which is a 4 byte length, a 4 byte type and a body padded to a multiple of 4
 * - spaces for JSON, NULs for the binary chunk.  The padding is not part of the
 * payload, so it comes off; the total size from the header is what bounds the
 * walk, because a chunk that claims a length running past the end of the file
 * would otherwise make the reader look at memory that is not there. */
bool readGlb(const std::vector<char> &raw, std::string &jsonText, ByteSource &binary) {
    if (raw.size() < 12 || std::memcmp(raw.data(), "glTF", 4) != 0) {
        return false;
    }
    uint32_t version = 0;
    uint32_t declaredSize = 0;
    std::memcpy(&version, raw.data() + 4, 4);
    std::memcpy(&declaredSize, raw.data() + 8, 4);
    if (version != 2) {
        Util::Log(0, "glTF: this .glb is version %u; the engine reads glTF 2.0 files", version);
        return false;
    }
    size_t total = declaredSize;
    if (total > raw.size()) {
        Util::Log(0, "glTF: this .glb says it is %u bytes but only %zu are here",
                  declaredSize, raw.size());
        total = raw.size();
    }

    size_t offset = 12;
    bool haveJson = false;
    while (offset + 8 <= total) {
        uint32_t chunkLength = 0;
        uint32_t chunkType = 0;
        std::memcpy(&chunkLength, raw.data() + offset, 4);
        std::memcpy(&chunkType, raw.data() + offset + 4, 4);
        offset += 8;
        if (chunkLength > total - offset) {
            Util::Log(0, "glTF: a .glb chunk of %u bytes does not fit in the %zu bytes left at %zu",
                      chunkLength, total - offset, offset);
            return false;
        }
        const char *body = raw.data() + offset;
        if (chunkType == 0x4E4F534A) {               // "JSON"
            size_t length = chunkLength;
            while (length > 0 && (body[length - 1] == ' ' || body[length - 1] == '\0')) {
                --length;
            }
            jsonText.assign(body, length);
            haveJson = true;
        } else if (chunkType == 0x004E4942) {       // "BIN\0"
            const unsigned char *first =
                    reinterpret_cast<const unsigned char *>(body);
            std::vector<unsigned char> bytes(first, first + chunkLength);
            binary.setOwn(std::move(bytes));
        } else {
            Util::Log(1, "glTF: skipping the .glb chunk '%c%c%c%c' (%u bytes)",
                      static_cast<int>((chunkType >> 0) & 0xFF),
                      static_cast<int>((chunkType >> 8) & 0xFF),
                      static_cast<int>((chunkType >> 16) & 0xFF),
                      static_cast<int>((chunkType >> 24) & 0xFF), chunkLength);
        }
        offset += chunkLength;
    }
    return haveJson;
}

/* One buffer's bytes: the `.glb`'s own binary chunk when the buffer names no
 * uri (that is what a buffer with no uri means in a `.glb`), a `data:` URI, or a
 * file beside the `.gltf` that names it. */
bool loadBuffer(Document &document, size_t index) {
    BufferEntry &entry = document.buffers[index];
    const JsonValue &buffer = *entry.value;
    const JsonValue *uriValue = buffer.find("uri");
    if (uriValue == nullptr || !uriValue->isString()) {
        /* No uri: the caller has already pointed this entry at the binary
         * chunk, or there is no chunk and the entry stays empty. */
        return true;
    }

    const std::string uri = decodePercent(uriValue->string);
    std::vector<unsigned char> bytes;
    if (uri.compare(0, 5, "data:") == 0) {
        /* "data:application/octet-stream;base64,AAAA...": the payload is behind
         * the first comma, and only the base64 form is something a buffer is
         * ever written in. */
        size_t comma = uri.find(',');
        if (comma == std::string::npos
                || uri.substr(5, comma - 5).find("base64") == std::string::npos) {
            Util::Log(0, "glTF: buffer %d is a data: URI that is not base64 encoded before its "
                         "first comma", static_cast<int>(index));
            return false;
        }
        if (!base64Decode(uri.substr(comma + 1), bytes)) {
            Util::Log(0, "glTF: buffer %d has a data: URI whose payload does not decode",
                      static_cast<int>(index));
            return false;
        }
    } else {
        /* A relative file name, looked for beside the file that named it first:
         * that is where an export put it.  Failing that it goes through the
         * engine's search roots like every other asset name. */
        std::string path = Util::JoinResolved(document.directory, uri);
        if (!Util::FileExists(path)) {
            path = Util::ResolvePath(uri);
        }
        if (!Util::FileExists(path)) {
            Util::Log(0, "glTF: buffer %d names \"%s\", which is not beside \"%s\"",
                      static_cast<int>(index), uri.c_str(), document.path.c_str());
            return false;
        }
        std::vector<char> file = Util::ReadFile(path, true);
        if (file.empty()) {
            Util::Log(0, "glTF: buffer %d names \"%s\", which could not be read",
                      static_cast<int>(index), path.c_str());
            return false;
        }
        bytes.assign(file.begin(), file.end());
    }

    /* byteLength is what the JSON promises.  When the bytes and the promise
     * disagree - a half copied export - the shorter of the two is what is read,
     * and the promised length is what the buffer is grown to so that a view that
     * asks for the promised range lands on zeros rather than on whatever used to
     * be in that memory. */
    const JsonValue *lengthValue = buffer.find("byteLength");
    if (lengthValue != nullptr && lengthValue->isNumber() && lengthValue->number >= 0) {
        size_t promised = static_cast<size_t>(lengthValue->number);
        if (promised > bytes.size()) {
            Util::Log(0, "glTF: buffer %d promises %zu bytes but \"%s\" holds %zu",
                      static_cast<int>(index), promised, uri.c_str(), bytes.size());
        }
        bytes.resize(promised);
    }
    entry.source.setOwn(std::move(bytes));
    return true;
}

/* An accessor as a run of floats: whatever the file really stored (byte, short,
 * unsigned, float) comes out as float, because every number this loader needs is
 * either a position, a texture coordinate or an index, and all three end up as
 * float or uint32 anyway.
 *
 * `normalized` is the format's way of packing 0..1 texture coordinates into a
 * byte or a short, and it is honoured rather than ignored: an unnormalised
 * texture coordinate read out of a signed byte is a number around 127, and the
 * mesh carrying it samples a picture a hundred times outside itself, which in a
 * screenshot looks exactly like "the texture is wrong" and is nothing of the
 * kind. */
bool decodeAccessorFloats(const Document &document, int accessorIndex, std::vector<float> &out) {
    const AccessorInfo &accessor = document.accessors[static_cast<size_t>(accessorIndex)];
    if (accessor.bufferView < 0
            || accessor.bufferView >= static_cast<int>(document.bufferViews.size())) {
        Util::Log(0, "glTF: accessor %d has no buffer view it can read", accessorIndex);
        return false;
    }
    const BufferViewInfo &view = document.bufferViews[static_cast<size_t>(accessor.bufferView)];
    size_t available = 0;
    const unsigned char *base = document.viewBytes(view, &available);
    if (base == nullptr) {
        Util::Log(0, "glTF: accessor %d reads a buffer view that points nowhere", accessorIndex);
        return false;
    }

    const int size = componentSize(accessor.componentType);
    if (size == 0) {
        Util::Log(0, "glTF: accessor %d has componentType %d, which is not one of the six this "
                     "loader knows", accessorIndex, accessor.componentType);
        return false;
    }
    const size_t components = static_cast<size_t>(accessor.components);
    const size_t elementSize = static_cast<size_t>(size) * components;
    const size_t stride = view.byteStride != 0 ? view.byteStride : elementSize;
    /* The last element has to fit, counted from the accessor's own offset and
     * stepping by the stride - which is also what catches a byteStride smaller
     * than the element it is supposed to carry, a file contradicting itself. */
    const size_t needed = accessor.byteOffset + (accessor.count - 1) * stride + elementSize;
    if (accessor.count == 0 || needed > view.byteLength || needed > available) {
        Util::Log(0, "glTF: accessor %d needs %zu bytes at offset %zu of a buffer view that has "
                     "%zu", accessorIndex, needed > accessor.byteOffset ? needed - accessor.byteOffset : 0,
                  accessor.byteOffset, view.byteLength);
        return false;
    }

    out.assign(accessor.count * components, 0.0f);
    for (size_t element = 0; element < accessor.count; ++element) {
        const unsigned char *at = base + accessor.byteOffset + element * stride;
        for (size_t component = 0; component < components; ++component) {
            const unsigned char *value = at + component * static_cast<size_t>(size);
            float number = 0.0f;
            switch (accessor.componentType) {
            case COMPONENT_FLOAT: {
                float raw;
                std::memcpy(&raw, value, 4);
                number = raw;
                break;
            }
            case COMPONENT_BYTE:
                number = static_cast<float>(static_cast<signed char>(*value));
                break;
            case COMPONENT_UNSIGNED_BYTE:
                number = static_cast<float>(*value);
                break;
            case COMPONENT_SHORT: {
                signed short raw;
                std::memcpy(&raw, value, 2);
                number = static_cast<float>(raw);
                break;
            }
            case COMPONENT_UNSIGNED_SHORT: {
                unsigned short raw;
                std::memcpy(&raw, value, 2);
                number = static_cast<float>(raw);
                break;
            }
            case COMPONENT_UNSIGNED_INT: {
                unsigned int raw;
                std::memcpy(&raw, value, 4);
                number = static_cast<float>(raw);
                break;
            }
            default:
                break;
            }
            if (accessor.componentType != COMPONENT_FLOAT && accessor.normalized) {
                /* "normalized" means the integer is a fixed point number in
                 * [0, 1] or [-1, 1]; these are the format's own divisors.  A
                 * signed byte's range is -127..127 rather than -128..127, and
                 * the format says -1 maps to the most negative value, which is
                 * what the max() below puts right. */
                switch (accessor.componentType) {
                case COMPONENT_BYTE:
                    number = std::max(number / 127.0f, -1.0f);
                    break;
                case COMPONENT_UNSIGNED_BYTE:  number /= 255.0f; break;
                case COMPONENT_SHORT:          number = std::max(number / 32767.0f, -1.0f); break;
                case COMPONENT_UNSIGNED_SHORT: number /= 65535.0f; break;
                case COMPONENT_UNSIGNED_INT:   number /= 4294967295.0f; break;
                default: break;
                }
            }
            out[element * components + component] = number;
        }
    }
    return true;
}

/* An index accessor: whole numbers, any of the five integer types. */
bool decodeAccessorIndices(const Document &document, int accessorIndex,
                           std::vector<uint32_t> &out) {
    const AccessorInfo &accessor = document.accessors[static_cast<size_t>(accessorIndex)];
    if (accessor.components != 1) {
        Util::Log(0, "glTF: accessor %d holds %d components per element, but an index accessor "
                     "holds one", accessorIndex, accessor.components);
        return false;
    }
    if (accessor.componentType == COMPONENT_FLOAT) {
        Util::Log(0, "glTF: accessor %d holds floats, and an index that is a float is not an "
                     "index", accessorIndex);
        return false;
    }
    std::vector<float> raw;
    if (!decodeAccessorFloats(document, accessorIndex, raw)) {
        return false;
    }
    out.resize(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        /* An index accessor is never normalised - an index meaning 0.5 is not an
         * index - so what was just read is already the whole number. */
        out[i] = static_cast<uint32_t>(raw[i]);
    }
    return true;
}

/* ======================================================================== */
/* 3. Nodes and their transforms                                            */
/* ======================================================================== */

/* The local matrix of one node: its "matrix" member when it has one, and
 * otherwise the translation / rotation / scale the format calls TRS.
 *
 * A glTF matrix is column major, and so is a glm::mat4 (glm keeps four columns
 * and multiplies a vector from the left), so the sixteen numbers are the four
 * columns in order and nothing has to be transposed.  Getting this wrong is the
 * classic glTF bug - a model that comes out mirrored, or lying on its side, or
 * both - so the TRS branch below builds the very same shape out of its parts,
 * which is what makes a file that spells one transform both ways come out the
 * same in tests/test_model3d.py. */
glm::mat4 nodeMatrix(const JsonValue &node) {
    const JsonValue *matrixValue = node.find("matrix");
    if (matrixValue != nullptr && matrixValue->isArray() && matrixValue->array.size() == 16) {
        float values[16];
        if (readFloatArray(*matrixValue, values, 16)) {
            return glm::mat4(glm::vec4(values[0], values[1], values[2], values[3]),
                             glm::vec4(values[4], values[5], values[6], values[7]),
                             glm::vec4(values[8], values[9], values[10], values[11]),
                             glm::vec4(values[12], values[13], values[14], values[15]));
        }
        Util::Log(1, "glTF: a node's matrix is not sixteen numbers; its translation, rotation "
                     "and scale are used instead");
    }

    float translation[3] = { 0.0f, 0.0f, 0.0f };
    float scale[3] = { 1.0f, 1.0f, 1.0f };
    float quaternion[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    bool haveRotation = false;

    const JsonValue *translationValue = node.find("translation");
    if (translationValue != nullptr && !readFloatArray(*translationValue, translation, 3)) {
        Util::Log(1, "glTF: a node's translation is not three numbers; it is read as 0 0 0");
    }
    const JsonValue *scaleValue = node.find("scale");
    if (scaleValue != nullptr && !readFloatArray(*scaleValue, scale, 3)) {
        Util::Log(1, "glTF: a node's scale is not three numbers; it is read as 1 1 1");
    }
    const JsonValue *rotationValue = node.find("rotation");
    if (rotationValue != nullptr) {
        if (readFloatArray(*rotationValue, quaternion, 4)) {
            haveRotation = true;
        } else {
            Util::Log(1, "glTF: a node's rotation is not four numbers; the node is not rotated");
        }
    }

    glm::mat4 result = glm::mat4(1.0f);
    result = glm::translate(result, glm::vec3(translation[0], translation[1], translation[2]));
    if (haveRotation) {
        /* glTF writes a quaternion as x, y, z, w, which is glm's own layout.
         *
         * A quaternion a tool forgot to normalise rotates *and* scales, which is
         * not what the node asked for, so it is normalised here.  A zero length
         * one normalises to itself (glm does not divide by zero), and the matrix
         * of a zero quaternion is a zero matrix: a node that writes rotation
         * 0 0 0 0 then loses its mesh rather than inventing a scale nobody
         * named. */
        glm::quat rotation(quaternion[3], quaternion[0], quaternion[1], quaternion[2]);
        result = result * glm::mat4_cast(glm::normalize(rotation));
    }
    result = glm::scale(result, glm::vec3(scale[0], scale[1], scale[2]));
    return result;
}

/* ======================================================================== */
/* 4. Corners, deduplicated                                                 */
/* ======================================================================== */

/* The exact identity of one corner: the five floats that describe it, compared
 * as the bit patterns that hold them.
 *
 * A glTF mesh is a list of corners plus a list of indices, and a cube repeats
 * every corner three times - one for each of the three faces that meet at it,
 * because those three faces want three different texture coordinates.  Dropping
 * the repeats matters far more for a model than it ever did for a billboard: a
 * model is drawn every frame it is on screen, its vertices are rewritten on the
 * CPU every time the camera moves, and a mesh that repeats each corner three
 * times costs three times the vertices to copy for no extra triangles.
 *
 * The key is compared as integers rather than as floats on purpose.  Float
 * equality is the wrong question here (two coordinates that differ by one unit
 * in the last place are not equal to `==` and should not be merged), and a hash
 * alone is the wrong answer too, because an unlucky collision would merge two
 * corners that are genuinely different and silently move a triangle.  So the
 * bits are the key, the hash only picks the bucket, and equality is exact. */
struct CornerKey {
    unsigned int bits[5];

    bool operator==(const CornerKey &other) const {
        for (int i = 0; i < 5; ++i) {
            if (bits[i] != other.bits[i]) {
                return false;
            }
        }
        return true;
    }
};

unsigned int bitsOf(float value) {
    unsigned int raw = 0;
    std::memcpy(&raw, &value, 4);
    return raw;
}

CornerKey cornerKey(const glm::vec3 &position, const glm::vec2 &texCoord) {
    CornerKey key = { { bitsOf(position.x), bitsOf(position.y), bitsOf(position.z),
                        bitsOf(texCoord.x), bitsOf(texCoord.y) } };
    return key;
}

/* FNV-1a over the five words.  NaN is not a hazard here because the key is
 * compared as integers: two corners with the same NaN bit pattern merge, and two
 * different NaN patterns stay apart, which is the best any of this can do about
 * a position that is not a number (the GPU clips such a triangle away). */
struct CornerKeyHash {
    size_t operator()(const CornerKey &key) const {
        size_t hash = 1469598103934665603ULL;
        for (int i = 0; i < 5; ++i) {
            hash ^= static_cast<size_t>(key.bits[i]);
            hash *= 1099511628211ULL;
        }
        return hash;
    }
};

/* ======================================================================== */
/* Loader state                                                             */
/* ======================================================================== */

/* Reads one material and says which picture it wants; defined below with the
 * other material code, and needed by Loader::materialSlot first. */
void readMaterial(const Document &document, int index, Material &out, int &imageIndex);

/* Everything the walk needs that is not the document itself: the model being
 * filled in, and the two translation tables that keep duplicates out of it.
 *
 * A glTF file numbers its materials and its images once, for the whole file.
 * The model a sprite draws carries only the materials it actually uses and only
 * the pictures those materials ask for, each exactly once, so the walk needs to
 * remember which file index became which model slot.  Those two maps are the
 * whole of that bookkeeping. */
struct Loader {
    Document &document;
    Model &model;
    std::map<int, int> materialSlots;     // file material index -> Model::materials slot
    std::map<int, int> imageSlots;        // file image index   -> Model::textures slot
    std::vector<int> materialImage;       // Model::materials slot -> file image index, -1 = none
    std::vector<char> materialUsed;       // Model::materials slot -> some part points at it

    Loader(Document &doc, Model &out) : document(doc), model(out) {}

    /* The Model::materials entry for one file material, adding it the first
     * time a primitive asks for it.  Two primitives that name the same material
     * get the same slot, which is what lets the engine draw them with one
     * texture and one group of indices instead of one draw per primitive. */
    int materialSlot(int fileMaterial) {
        std::map<int, int>::const_iterator found = materialSlots.find(fileMaterial);
        if (found != materialSlots.end()) {
            return found->second;
        }
        Material material;
        int imageIndex = -1;
        readMaterial(document, fileMaterial, material, imageIndex);
        int slot = static_cast<int>(model.materials.size());
        model.materials.push_back(material);
        materialSlots.insert(std::make_pair(fileMaterial, slot));
        materialImage.push_back(imageIndex);
        materialUsed.push_back(0);
        return slot;
    }

    void markUsed(int slot) {
        if (slot >= 0 && slot < static_cast<int>(materialUsed.size())) {
            materialUsed[static_cast<size_t>(slot)] = 1;
        }
    }
};

/* Reads one material and says which picture it wants (the image index of its
 * base colour texture, or -1 for "this material is a plain colour"). */
void readMaterial(const Document &document, int index, Material &out, int &imageIndex) {
    const JsonValue &material = *document.materials[static_cast<size_t>(index)];
    imageIndex = -1;
    out = Material();

    const JsonValue *name = material.find("name");
    if (name != nullptr && name->isString()) {
        out.name = name->string;
    }
    out.doubleSided = material.find("doubleSided") != nullptr
            && material.find("doubleSided")->boolOr(false);
    const JsonValue *alphaMode = material.find("alphaMode");
    out.transparent = alphaMode != nullptr && alphaMode->isString()
            && alphaMode->string == "BLEND";
    if (alphaMode != nullptr && alphaMode->isString() && alphaMode->string == "MASK") {
        /* A masked material throws the texels below a cutoff away instead of
         * blending them.  The engine's blend states have no discard in them, so
         * the cutoff becomes "however transparent that texel was is how much of
         * what is behind shows through", which is right for a hard-edged alpha
         * (every texel is either fully there or fully gone) and softer than the
         * file asked for elsewhere.  The material's name is printed because a
         * leaf whose holes come out grey rather than transparent is otherwise a
         * thing only the material could have explained. */
        Util::Log(1, "glTF: material %d (\"%s\") uses alphaMode MASK; it is drawn blended, "
                     "because the engine has no discard", index, out.name.c_str());
    }

    const JsonValue *pbr = material.find("pbrMetallicRoughness");
    if (pbr == nullptr || !pbr->isObject()) {
        return;
    }

    const JsonValue *factor = pbr->find("baseColorFactor");
    if (factor != nullptr) {
        float values[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        if (readFloatArray(*factor, values, 4)) {
            /* The factor is multiplied into the picture when the texture is
             * built, so a number outside 0..1 a tool wrote has to be brought
             * into the range the engine can hold: a factor of 2.0 is a brightness
             * the engine expresses nowhere, and silently wrapping it to zero
             * would turn a bright material black. */
            for (int i = 0; i < 4; ++i) {
                out.baseColorFactor[i] = std::min(1.0f, std::max(0.0f, values[i]));
            }
        } else {
            Util::Log(1, "glTF: material %d has a baseColorFactor that is not four numbers; it "
                         "is read as white", index);
        }
    }

    const JsonValue *texture = pbr->find("baseColorTexture");
    if (texture == nullptr || !texture->isObject()) {
        return;
    }
    int textureIndex = memberIndex(*texture, "index",
                                  static_cast<int>(document.textures.size()), "textures");
    if (textureIndex < 0) {
        Util::Log(1, "glTF: material %d names a base colour texture that cannot be resolved; "
                     "it is drawn in its base colour", index);
        return;
    }
    int sourceIndex = memberIndex(*document.textures[static_cast<size_t>(textureIndex)], "source",
                                 static_cast<int>(document.images.size()), "images");
    if (sourceIndex < 0) {
        Util::Log(1, "glTF: texture %d has no image to read; material %d is drawn in its base "
                     "colour", textureIndex, index);
        return;
    }
    imageIndex = sourceIndex;

    /* What the engine cannot do is named once, and only when a file asks for it.
     * A model that wants metallic reflections is drawn flat here, and the log is
     * where that becomes visible without anybody having to argue about a
     * screenshot. */
    const JsonValue *metallic = pbr->find("metallicFactor");
    const JsonValue *roughness = pbr->find("roughnessFactor");
    bool wantsShading = (metallic != nullptr && metallic->isNumber() && metallic->number > 0.0)
        || (roughness != nullptr && roughness->isNumber() && roughness->number > 0.0);
    if (wantsShading) {
        Util::Log(2, "glTF: material %d (\"%s\") asks for metallic / roughness shading; this "
                     "engine lights nothing, so it is drawn from its picture and its base "
                     "colour", index, out.name.c_str());
    }
}

/* ======================================================================== */
/* Mesh primitives                                                          */
/* ======================================================================== */

/* One primitive of one mesh, under one node matrix: its accessors decoded, its
 * corners moved into model space, its triangles put in order, and its repeated
 * corners dropped.  buildCornerRun below does the last of those and is declared
 * here because it is the tail call of this function. */
bool buildCornerRun(const std::vector<float> &positions, const std::vector<float> &texCoords,
                    bool haveTexCoords, const std::vector<uint32_t> &order,
                    const glm::mat4 &nodeToWorld, int meshIndex, Part &part);

bool buildPrimitive(Loader &loader, const JsonValue &primitive, int meshIndex,
                    const glm::mat4 &nodeToWorld, Part &part) {
    Document &document = loader.document;

    const JsonValue *attributes = primitive.find("attributes");
    if (attributes == nullptr || !attributes->isObject()) {
        Util::Log(0, "glTF: mesh %d has a primitive with no attributes", meshIndex);
        return false;
    }

    /* Without POSITION there is nowhere to put the triangles, and no way for the
     * file to say where they should have been. */
    const JsonValue *positionValue = attributes->find("POSITION");
    if (positionValue == nullptr) {
        Util::Log(1, "glTF: mesh %d has a primitive with no POSITION; it draws nothing", meshIndex);
        return true;
    }
    /* A glTF 2.0 primitive's `attributes` maps each semantic straight to the
     * accessor that holds it, and `indices` is an accessor index too - plain
     * numbers, not wrapper objects with an "accessor" member (that shape is
     * glTF 1.x, and a 1.x file would fail the version check earlier). */
    int positionIndex = directIndex(*positionValue,
                                   static_cast<int>(document.accessors.size()), "accessors");
    if (positionIndex < 0) {
        return false;
    }
    if (document.accessors[static_cast<size_t>(positionIndex)].components != 3) {
        Util::Log(0, "glTF: the POSITION of mesh %d is not a VEC3 accessor", meshIndex);
        return false;
    }
    std::vector<float> positions;
    if (!decodeAccessorFloats(document, positionIndex, positions)) {
        return false;
    }
    const size_t cornerCount = document.accessors[static_cast<size_t>(positionIndex)].count;

    /* Texture coordinates are optional.  A mesh without TEXCOORD_0 is drawn from
     * one point of its material's picture, which is what a mesh painted with a
     * flat colour is asking for and what every other renderer does for it too. */
    std::vector<float> texCoords;
    bool haveTexCoords = false;
    const JsonValue *texCoordValue = attributes->find("TEXCOORD_0");
    if (texCoordValue != nullptr) {
        int texCoordIndex = directIndex(*texCoordValue,
                                       static_cast<int>(document.accessors.size()), "accessors");
        if (texCoordIndex < 0) {
            return false;
        }
        if (document.accessors[static_cast<size_t>(texCoordIndex)].components != 2) {
            Util::Log(0, "glTF: the TEXCOORD_0 of mesh %d is not a VEC2 accessor", meshIndex);
            return false;
        }
        if (!decodeAccessorFloats(document, texCoordIndex, texCoords)) {
            return false;
        }
        if (texCoords.size() < cornerCount * 2) {
            Util::Log(0, "glTF: the TEXCOORD_0 of mesh %d holds %zu corners but its POSITION "
                         "holds %zu", meshIndex, texCoords.size() / 2, cornerCount);
            return false;
        }
        haveTexCoords = true;
    }

    /* NORMAL and TANGENT are read past rather than decoded: see Corner in
     * GLTF.hpp.  Their accessors are still resolved, because a file that names
     * one it cannot read is a file somebody exported wrong, and saying so is
     * worth more than the two bytes per corner nobody will look at. */
    const char *skipped[2] = { "NORMAL", "TANGENT" };
    for (int s = 0; s < 2; ++s) {
        const JsonValue *attribute = attributes->find(skipped[s]);
        if (attribute == nullptr) {
            continue;
        }
        if (directIndex(*attribute,
                        static_cast<int>(document.accessors.size()), "accessors") < 0) {
            Util::Log(1, "glTF: mesh %d names a %s accessor that cannot be resolved; nothing here "
                         "uses it, so the mesh is drawn anyway", meshIndex, skipped[s]);
        }
    }

    /* A primitive with no indices draws one triangle per three corners, in the
     * order the corners are listed. */
    std::vector<uint32_t> sourceIndices;
    const JsonValue *indicesValue = primitive.find("indices");
    if (indicesValue != nullptr) {
        int indicesIndex = directIndex(*indicesValue,
                                      static_cast<int>(document.accessors.size()), "accessors");
        if (indicesIndex < 0) {
            return false;
        }
        if (!decodeAccessorIndices(document, indicesIndex, sourceIndices)) {
            return false;
        }
    } else {
        sourceIndices.resize(cornerCount);
        for (size_t i = 0; i < cornerCount; ++i) {
            sourceIndices[i] = static_cast<uint32_t>(i);
        }
    }

    const JsonValue *modeValue = primitive.find("mode");
    const int mode = modeValue != nullptr ? modeValue->intOr(4) : 4;
    std::vector<uint32_t> order;                    // corner indexes, triangle by triangle
    if (mode == 4) {                                /* TRIANGLES */
        order = sourceIndices;
        if (order.size() % 3 != 0) {
            /* A fragment of a triangle at the end is not a triangle.  Dropping
             * it is right, and saying so is what keeps "the last triangle of the
             * mesh is gone" from being a thing only a vertex counter would ever
             * notice. */
            Util::Log(1, "glTF: mesh %d has %zu indices, which is not a whole number of "
                         "triangles; the last %zu are dropped", meshIndex, order.size(),
                     order.size() % 3);
            order.resize(order.size() - (order.size() % 3));
        }
    } else if (mode == 5) {                         /* TRIANGLE_STRIP */
        if (sourceIndices.size() >= 3) {
            order.reserve((sourceIndices.size() - 2) * 3);
            for (size_t i = 1; i + 1 < sourceIndices.size(); ++i) {
                order.push_back(sourceIndices[i - 1]);
                order.push_back(sourceIndices[i]);
                order.push_back(sourceIndices[i + 1]);
            }
        }
    } else if (mode == 6) {                         /* TRIANGLE_FAN */
        if (sourceIndices.size() >= 3) {
            order.reserve((sourceIndices.size() - 2) * 3);
            for (size_t i = 1; i + 1 < sourceIndices.size(); ++i) {
                order.push_back(sourceIndices[0]);
                order.push_back(sourceIndices[i]);
                order.push_back(sourceIndices[i + 1]);
            }
        }
    } else {
        Util::Log(0, "glTF: mesh %d uses primitive mode %d, which this engine cannot draw (it "
                     "draws 4 = TRIANGLES, 5 = TRIANGLE_STRIP and 6 = TRIANGLE_FAN)",
                 meshIndex, mode);
        return false;
    }
    if (order.size() < 3) {
        return true;                                // nothing to draw, and nothing wrong to report
    }

    return buildCornerRun(positions, texCoords, haveTexCoords, order, nodeToWorld, meshIndex, part);
}

/* The corner run, which is what the code above hands it: every index of the run
 * looked up in the accessor data, moved into model space, and dropped if this
 * part already holds a corner with the very same position and the very same
 * texture coordinate. */
bool buildCornerRun(const std::vector<float> &positions, const std::vector<float> &texCoords,
                    bool haveTexCoords, const std::vector<uint32_t> &order,
                    const glm::mat4 &nodeToWorld, int meshIndex, Part &part) {
    part.corners.reserve(order.size());
    part.indices.reserve(order.size());

    std::unordered_map<CornerKey, uint32_t, CornerKeyHash> seen;
    seen.reserve(order.size() * 2);

    for (size_t i = 0; i < order.size(); ++i) {
        const uint32_t sourceIndex = order[i];
        if (static_cast<size_t>(sourceIndex) * 3 + 2 >= positions.size()) {
            Util::Log(0, "glTF: mesh %d asks for corner %u of a POSITION accessor that holds %zu",
                      meshIndex, sourceIndex, positions.size() / 3);
            return false;
        }
        const float *at = positions.data() + static_cast<size_t>(sourceIndex) * 3;
        const glm::vec4 placed = nodeToWorld * glm::vec4(at[0], at[1], at[2], 1.0f);
        /* A node matrix whose bottom row is not 0 0 0 1 would want a perspective
         * divide, and a vertex that a projection moved on the CPU is not what
         * this engine feeds its pipeline: the corner is taken as it comes, and
         * the w that was thrown away is reported once per file rather than
         * guessed at. */
        const glm::vec3 world(placed.x, placed.y, placed.z);
        glm::vec2 texCoord(0.0f, 0.0f);
        if (haveTexCoords) {
            texCoord.x = texCoords[static_cast<size_t>(sourceIndex) * 2];
            texCoord.y = texCoords[static_cast<size_t>(sourceIndex) * 2 + 1];
        }

        const CornerKey key = cornerKey(world, texCoord);
        std::unordered_map<CornerKey, uint32_t, CornerKeyHash>::const_iterator found =
                seen.find(key);
        uint32_t cornerIndex;
        if (found != seen.end()) {
            cornerIndex = found->second;
        } else {
            cornerIndex = static_cast<uint32_t>(part.corners.size());
            Corner corner;
            corner.position = world;
            corner.texCoord = texCoord;
            part.corners.push_back(corner);
            seen.insert(std::make_pair(key, cornerIndex));
        }
        part.indices.push_back(cornerIndex);
    }
    return true;
}

/* ======================================================================== */
/* Walking the scene                                                        */
/* ======================================================================== */

/* In glTF a node may hang under several parents, and the same node under two
 * parents is the same mesh drawn twice in two places.  That is legal - it is how
 * a forest or a row of identical props is exported - so it is honoured, and
 * capped, because a chain of shared parents doubles the instance count at every
 * level and a thousand levels deep is a million meshes nobody asked for. */
static const int MAX_NODE_DEPTH = 64;
static const size_t MAX_NODE_INSTANCES = 4096;

struct WalkState {
    Loader &loader;
    size_t instances;
    bool reportedOverflow;

    explicit WalkState(Loader &stateLoader)
        : loader(stateLoader), instances(0), reportedOverflow(false) {}
};

void walkNode(WalkState &state, int nodeIndex, const glm::mat4 &parentMatrix, int depth,
              std::vector<int> &path);

void walkNode(WalkState &state, int nodeIndex, const glm::mat4 &parentMatrix, int depth,
              std::vector<int> &path) {
    Document &document = state.loader.document;
    Model &model = state.loader.model;

    if (depth > MAX_NODE_DEPTH) {
        Util::Log(0, "glTF: the node tree of \"%s\" is deeper than %d levels; the rest of it is "
                     "not drawn", document.path.c_str(), MAX_NODE_DEPTH);
        return;
    }
    if (state.instances >= MAX_NODE_INSTANCES) {
        if (!state.reportedOverflow) {
            Util::Log(0, "glTF: \"%s\" instantiates more than %zu nodes; the rest is not drawn",
                      document.path.c_str(), MAX_NODE_INSTANCES);
            state.reportedOverflow = true;
        }
        return;
    }
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == nodeIndex) {
            Util::Log(0, "glTF: node %d is its own ancestor in \"%s\"; that loop is not walked",
                      nodeIndex, document.path.c_str());
            return;
        }
    }
    path.push_back(nodeIndex);
    ++state.instances;

    const JsonValue &node = *document.nodes[static_cast<size_t>(nodeIndex)];
    const glm::mat4 world = parentMatrix * nodeMatrix(node);

    const JsonValue *meshValue = node.find("mesh");
    if (meshValue != nullptr) {
        int meshIndex = directIndex(*meshValue,
                                    static_cast<int>(document.meshes.size()), "mesh");
        if (meshIndex >= 0) {
            const JsonValue &mesh = *document.meshes[static_cast<size_t>(meshIndex)];
            const JsonValue *meshName = mesh.find("name");
            const std::string meshLabel = meshName != nullptr && meshName->isString()
                    ? meshName->string : "";
            const JsonValue *primitives = mesh.find("primitives");
            if (primitives != nullptr && primitives->isArray()) {
                for (size_t p = 0; p < primitives->array.size(); ++p) {
                    const JsonValue &primitive = primitives->array[p];
                    if (!primitive.isObject()) {
                        continue;
                    }
                    Part part;
                    part.name = meshLabel;
                    const JsonValue *partName = primitive.find("name");
                    if (partName != nullptr && partName->isString()) {
                        part.name = partName->string;
                    }
                    part.material = -1;
                    /* The file's own material index, held here rather than in the
                     * part: it only means something while the document is being
                     * read, and Part is what the engine gets handed afterwards. */
                    int fileMaterial = -1;
                    const JsonValue *materialValue = primitive.find("material");
                    if (materialValue != nullptr) {
                        fileMaterial = directIndex(*materialValue,
                                                   static_cast<int>(document.materials.size()),
                                                   "material");
                        if (fileMaterial < 0) {
                            continue;   // already reported by memberIndex
                        }
                    }
                    if (!buildPrimitive(state.loader, primitive, meshIndex, world, part)) {
                        continue;
                    }
                    if (part.corners.empty() || part.indices.empty()) {
                        continue;
                    }
                    if (fileMaterial >= 0) {
                        part.material = state.loader.materialSlot(fileMaterial);
                        state.loader.markUsed(part.material);
                    }
                    model.addPart(std::move(part));
                }
            }
        }
    }

    const JsonValue *children = node.find("children");
    if (children != nullptr && children->isArray()) {
        for (size_t i = 0; i < children->array.size(); ++i) {
            if (!children->array[i].isNumber()) {
                continue;
            }
            int childIndex = children->array[i].intOr(-1);
            if (childIndex < 0 || childIndex >= static_cast<int>(document.nodes.size())) {
                Util::Log(0, "glTF: node %d names child %d, which is not one of the %d nodes of "
                             "\"%s\"", nodeIndex, childIndex,
                         static_cast<int>(document.nodes.size()), document.path.c_str());
                continue;
            }
            walkNode(state, childIndex, world, depth + 1, path);
        }
    }
    path.pop_back();
}

/* ======================================================================== */
/* Pictures                                                                 */
/* ======================================================================== */

bool decodeImageBytes(const unsigned char *bytes, size_t size, const char *describe, Bitmap &out) {
    if (bytes == nullptr || size == 0) {
        Util::Log(1, "glTF: the picture %s holds no bytes; its material is drawn in its base "
                     "colour", describe);
        return false;
    }
    if (FFLoader::GetInstance().LoadPicBytes(bytes, size, out) != PG_ERR_OK) {
        Util::Log(1, "glTF: this engine cannot decode the picture %s; its material is drawn in "
                     "its base colour", describe);
        return false;
    }
    return !out.IsEmpty();
}

bool decodeImageFromUri(const std::string &uri, const Document &document, Bitmap &out) {
    std::string name = decodePercent(uri);
    if (name.compare(0, 5, "data:") == 0) {
        size_t comma = name.find(',');
        /* The base64 marker belongs in the media type, before the comma.  The
         * three argument find above was written as if its third argument bounded
         * the search, when it is the length of what is searched for: asking for
         * "the media type's worth of characters of 'base64'" reads past the end of
         * the six letter marker, so every picture given as a data: URI was
         * refused, base64 or not. */
        size_t marker = name.find("base64", 5);
        if (comma == std::string::npos || marker == std::string::npos || marker >= comma) {
            Util::Log(1, "glTF: the picture \"%s\" is a data: URI that is not base64 after its "
                         "first comma", uri.c_str());
            return false;
        }
        std::vector<unsigned char> bytes;
        if (!base64Decode(name.substr(comma + 1), bytes)) {
            Util::Log(1, "glTF: the picture \"%s\" does not decode as base64", uri.c_str());
            return false;
        }
        return decodeImageBytes(bytes.data(), bytes.size(), "inside the model file", out);
    }

    /* A picture beside the model is the shape a .gltf export takes, and it is
     * also the shape a test writes by hand: look beside the file that named it
     * first, and only then through the engine's search roots. */
    std::string path = Util::JoinResolved(document.directory, name);
    if (!Util::FileExists(path)) {
        path = Util::ResolvePath(name);
    }
    if (!Util::FileExists(path)) {
        Util::Log(1, "glTF: the picture \"%s\" named by \"%s\" is nowhere the engine can find; "
                     "its material is drawn in its base colour", name.c_str(),
                 document.path.c_str());
        return false;
    }
    if (FFLoader::GetInstance().LoadPicData(path, out) != PG_ERR_OK) {
        Util::Log(1, "glTF: \"%s\" could not be decoded as a picture; its material is drawn in "
                     "its base colour", path.c_str());
        return false;
    }
    return !out.IsEmpty();
}

/* Decodes the picture of every material a part actually uses, once per image no
 * matter how many materials ask for it.
 *
 * A picture that cannot be decoded does not fail the model: the material keeps
 * its base colour factor and loses its texture, which is what every viewer does
 * for a missing picture and what lets a model with one texture missing still
 * show its shape. */
void decodeModelTextures(Loader &loader) {
    Document &document = loader.document;
    Model &model = loader.model;

    for (size_t slot = 0; slot < model.materials.size(); ++slot) {
        if (!loader.materialUsed[slot] || model.materials[slot].texture >= 0) {
            continue;
        }
        int imageIndex = loader.materialImage[slot];
        if (imageIndex < 0) {
            continue;                                   // a plain coloured material
        }
        std::map<int, int>::const_iterator done = loader.imageSlots.find(imageIndex);
        if (done != loader.imageSlots.end()) {
            model.materials[slot].texture = done->second;
            continue;
        }

        const JsonValue &image = *document.images[static_cast<size_t>(imageIndex)];
        Bitmap bitmap;
        bool decoded = false;
        const JsonValue *bufferViewValue = image.find("bufferView");
        const JsonValue *uriValue = image.find("uri");
        if (bufferViewValue != nullptr && bufferViewValue->isNumber()) {
            int viewIndex = bufferViewValue->intOr(-1);
            if (viewIndex < 0 || viewIndex >= static_cast<int>(document.bufferViews.size())
                    || document.bufferViews[static_cast<size_t>(viewIndex)].buffer < 0) {
                Util::Log(1, "glTF: image %d names buffer view %d, which is not readable; its "
                             "material is drawn in its base colour", imageIndex, viewIndex);
            } else {
                const BufferViewInfo &view = document.bufferViews[static_cast<size_t>(viewIndex)];
                const ByteSource &source =
                        document.buffers[static_cast<size_t>(view.buffer)].source;
                decoded = decodeImageBytes(source.data + view.byteOffset, view.byteLength,
                                           "embedded in the model", bitmap);
            }
        } else if (uriValue != nullptr && uriValue->isString()) {
            decoded = decodeImageFromUri(uriValue->string, document, bitmap);
        } else {
            Util::Log(1, "glTF: image %d has neither a buffer view nor a uri; its material is "
                         "drawn in its base colour", imageIndex);
        }

        int textureSlot = -1;
        if (decoded) {
            textureSlot = static_cast<int>(model.textures.size());
            model.textures.push_back(std::move(bitmap));
        }
        loader.imageSlots.insert(std::make_pair(imageIndex, textureSlot));
        model.materials[slot].texture = textureSlot;
    }
}

/* ======================================================================== */
/* Reading the document                                                     */
/* ======================================================================== */

/* Gathers the members of a JSON array into a vector of pointers in the order the
 * file lists them, so that "mesh 2" means "the third member of meshes". */
void collectTable(const JsonValue &root, const char *key,
                  std::vector<const JsonValue *> &out) {
    const JsonValue *table = root.find(key);
    if (table == nullptr || !table->isArray()) {
        return;
    }
    for (size_t i = 0; i < table->array.size(); ++i) {
        out.push_back(&table->array[i]);
    }
}

bool readBufferView(const JsonValue &view, BufferViewInfo &out, int index) {
    out.buffer = view.find("buffer") != nullptr ? view.find("buffer")->intOr(-1) : -1;
    if (out.buffer < 0) {
        Util::Log(0, "glTF: buffer view %d names no buffer", index);
        return false;
    }
    const JsonValue *length = view.find("byteLength");
    if (length == nullptr || !length->isNumber() || length->number < 0) {
        Util::Log(0, "glTF: buffer view %d has no byteLength", index);
        return false;
    }
    out.byteLength = static_cast<size_t>(length->number);
    const JsonValue *offset = view.find("byteOffset");
    out.byteOffset = offset != nullptr && offset->isNumber() && offset->number >= 0
            ? static_cast<size_t>(offset->number) : 0;
    const JsonValue *stride = view.find("byteStride");
    out.byteStride = stride != nullptr && stride->isNumber() && stride->number >= 0
            ? static_cast<size_t>(stride->number) : 0;
    return true;
}

bool readAccessor(const JsonValue &accessor, AccessorInfo &out, int index) {
    const JsonValue *view = accessor.find("bufferView");
    out.bufferView = view != nullptr ? view->intOr(-1) : -1;
    const JsonValue *component = accessor.find("componentType");
    out.componentType = component != nullptr ? component->intOr(COMPONENT_FLOAT) : COMPONENT_FLOAT;
    const JsonValue *type = accessor.find("type");
    if (type == nullptr || !type->isString()) {
        Util::Log(0, "glTF: accessor %d has no type", index);
        return false;
    }
    out.components = componentCount(type->string);
    if (out.components == 0) {
        Util::Log(0, "glTF: accessor %d has type \"%s\", which is not SCALAR, VEC2, VEC3 or VEC4",
                  index, type->string.c_str());
        return false;
    }
    if (componentSize(out.componentType) == 0) {
        Util::Log(0, "glTF: accessor %d has componentType %d, which is not one of the six this "
                     "loader knows", index, out.componentType);
        return false;
    }
    const JsonValue *count = accessor.find("count");
    if (count == nullptr || !count->isNumber() || count->number <= 0) {
        Util::Log(0, "glTF: accessor %d has no count", index);
        return false;
    }
    out.count = static_cast<size_t>(count->number);
    const JsonValue *offset = accessor.find("byteOffset");
    out.byteOffset = offset != nullptr && offset->isNumber() && offset->number >= 0
            ? static_cast<size_t>(offset->number) : 0;
    const JsonValue *normalized = accessor.find("normalized");
    out.normalized = normalized != nullptr && normalized->boolOr(false);

    /* A sparse accessor keeps its real values in a second, index/value pair of
     * accessors.  Reading only its buffer view would draw the mesh as if the
     * patched corners had whatever the buffer held before they were patched,
     * which is a mesh with the wrong corners and no hint that anything is wrong,
     * so it is refused by name instead. */
    if (accessor.find("sparse") != nullptr) {
        Util::Log(0, "glTF: accessor %d is sparse, and this loader does not patch sparse "
                     "accessors; the model is refused rather than drawn with the wrong corners",
                 index);
        return false;
    }
    return true;
}

/* The walk of the tables and the scene, split out of LoadModel so that every
 * error path returns one kind of value from one place. */
int readDocument(Document &document, Model &model);

} // namespace

/* ======================================================================== */
/* Model                                                                    */
/* ======================================================================== */

void Model::clear() {
    parts.clear();
    materials.clear();
    textures.clear();
    boundsMin = boundsMax = glm::vec3(0.0f, 0.0f, 0.0f);
    triangleCount = cornerCount = 0;
    name.clear();
}

/* Adding a part is the only way geometry gets into a Model, because that is what
 * keeps the running totals - the box a sprite stands the model on, and the
 * vertex and triangle counts the read only attributes answer - from drifting
 * away from the geometry the engine actually draws. */
void Model::addPart(Part &&part) {
    if (part.corners.empty() || part.indices.empty()) {
        return;
    }
    const bool firstCorners = cornerCount == 0;
    for (size_t i = 0; i < part.corners.size(); ++i) {
        const glm::vec3 &at = part.corners[i].position;
        if (firstCorners && i == 0) {
            boundsMin = at;
            boundsMax = at;
            continue;
        }
        boundsMin.x = std::min(boundsMin.x, at.x);
        boundsMin.y = std::min(boundsMin.y, at.y);
        boundsMin.z = std::min(boundsMin.z, at.z);
        boundsMax.x = std::max(boundsMax.x, at.x);
        boundsMax.y = std::max(boundsMax.y, at.y);
        boundsMax.z = std::max(boundsMax.z, at.z);
    }
    cornerCount += static_cast<uint32_t>(part.corners.size());
    triangleCount += static_cast<uint32_t>(part.indices.size() / 3);
    parts.push_back(std::move(part));
}

/* ======================================================================== */
/* The document                                                             */
/* ======================================================================== */

namespace {

int readDocument(Document &document, Model &model) {
    const JsonValue &root = document.root;
    if (!root.isObject()) {
        Util::Log(0, "glTF: \"%s\" is not a JSON object, so it is not a model",
                  document.path.c_str());
        return PG_ERR_BAD_FILE;
    }

    const JsonValue *asset = root.find("asset");
    if (asset == nullptr || !asset->isObject()) {
        Util::Log(0, "glTF: \"%s\" has no \"asset\" member, so it is not a glTF file",
                  document.path.c_str());
        return PG_ERR_BAD_FILE;
    }
    const JsonValue *version = asset->find("version");
    std::string versionText = version != nullptr ? version->stringOr("(none)") : "(none)";
    if (versionText.compare(0, 2, "2.") != 0) {
        Util::Log(0, "glTF: \"%s\" is glTF version \"%s\"; the engine reads 2.0 files",
                  document.path.c_str(), versionText.c_str());
        return PG_ERR_UNKNOWN_FORMAT;
    }

    /* A *required* extension is a promise about the geometry that a reader has
     * to keep: a file that says "KHR_draco_mesh_compression is required" is
     * saying that its meshes cannot be read without unpacking them first, so
     * drawing the attributes that are not there would draw nothing and call that
     * a model.  `extensionsUsed` on its own only says that some members exist
     * that a reader may pass over - which is what every material extension in
     * every glTF file is - so those are ignored without a word. */
    const JsonValue *required = root.find("extensionsRequired");
    if (required != nullptr && required->isArray() && !required->array.empty()) {
        std::string names;
        for (size_t i = 0; i < required->array.size(); ++i) {
            if (!names.empty()) {
                names += ", ";
            }
            names += required->array[i].stringOr("?");
        }
        Util::Log(0, "glTF: \"%s\" requires %s, which this loader does not implement; the file is "
                     "refused rather than drawn without whatever that extension adds",
                  document.path.c_str(), names.c_str());
        return PG_ERR_UNKNOWN_FORMAT;
    }

    /* ---- the tables, in the file's own order ---------------------------- */
    collectTable(root, "meshes", document.meshes);
    collectTable(root, "materials", document.materials);
    collectTable(root, "textures", document.textures);
    collectTable(root, "images", document.images);
    collectTable(root, "nodes", document.nodes);

    const JsonValue *bufferViews = root.find("bufferViews");
    if (bufferViews != nullptr && bufferViews->isArray()) {
        for (size_t i = 0; i < bufferViews->array.size(); ++i) {
            BufferViewInfo view;
            if (!readBufferView(bufferViews->array[i], view, static_cast<int>(i))) {
                view.buffer = -1;         // keeps its slot, and marks itself unusable
            }
            document.bufferViews.push_back(view);
        }
    }
    const JsonValue *accessors = root.find("accessors");
    if (accessors != nullptr && accessors->isArray()) {
        for (size_t i = 0; i < accessors->array.size(); ++i) {
            AccessorInfo accessor;
            if (!readAccessor(accessors->array[i], accessor, static_cast<int>(i))) {
                accessor.bufferView = -1;
                accessor.count = 0;
            }
            document.accessors.push_back(accessor);
        }
    }

    /* ---- the buffers ----------------------------------------------------- */
    const JsonValue *buffers = root.find("buffers");
    if (buffers != nullptr && buffers->isArray()) {
        for (size_t i = 0; i < buffers->array.size(); ++i) {
            BufferEntry entry;
            entry.value = &buffers->array[i];
            document.buffers.push_back(entry);
        }
    }
    for (size_t i = 0; i < document.buffers.size(); ++i) {
        /* A buffer of a `.glb` with no uri *is* the binary chunk, so loading it
         * means pointing at the chunk rather than reading a file. */
        const JsonValue &buffer = *document.buffers[i].value;
        const JsonValue *uri = buffer.find("uri");
        if ((uri == nullptr || !uri->isString()) && document.binaryChunk.size > 0) {
            document.buffers[i].source.setBorrowed(document.binaryChunk.data,
                                                   document.binaryChunk.size);
            continue;
        }
        if (!loadBuffer(document, i)) {
            return PG_ERR_BAD_FILE;
        }
    }
    /* Views that run past the bytes their buffer really holds are marked here,
     * once, rather than being found again on every accessor that reads them. */
    for (size_t i = 0; i < document.bufferViews.size(); ++i) {
        const BufferViewInfo &view = document.bufferViews[i];
        if (view.buffer < 0 || view.buffer >= static_cast<int>(document.buffers.size())) {
            continue;                                       // already reported
        }
        const ByteSource &source = document.buffers[static_cast<size_t>(view.buffer)].source;
        if (view.byteOffset > source.size
                || view.byteLength > source.size - view.byteOffset) {
            Util::Log(0, "glTF: buffer view %d wants %zu bytes at %zu of buffer %d, which holds "
                         "%zu", static_cast<int>(i), view.byteLength, view.byteOffset, view.buffer,
                     source.size);
            document.bufferViews[i].buffer = -1;
        }
    }

    Loader loader(document, model);
    WalkState state(loader);
    glm::mat4 identity(1.0f);
    std::vector<int> path;
    bool walkedSomething = false;

    const JsonValue *sceneValue = root.find("scene");
    const JsonValue *scenes = root.find("scenes");
    if (sceneValue != nullptr && sceneValue->isNumber() && scenes != nullptr && scenes->isArray()) {
        int sceneIndex = sceneValue->intOr(-1);
        if (sceneIndex < 0 || sceneIndex >= static_cast<int>(scenes->array.size())) {
            Util::Log(0, "glTF: \"%s\" names scene %d, which is not one of its %d scenes",
                      document.path.c_str(), sceneIndex, static_cast<int>(scenes->array.size()));
        } else {
            const JsonValue *roots = scenes->array[static_cast<size_t>(sceneIndex)].find("nodes");
            if (roots != nullptr && roots->isArray()) {
                for (size_t i = 0; i < roots->array.size(); ++i) {
                    int nodeIndex = roots->array[i].intOr(-1);
                    if (nodeIndex < 0 || nodeIndex >= static_cast<int>(document.nodes.size())) {
                        Util::Log(0, "glTF: the scene of \"%s\" names node %d, which is not one of "
                                     "its %d nodes", document.path.c_str(), nodeIndex,
                                 static_cast<int>(document.nodes.size()));
                        continue;
                    }
                    walkedSomething = true;
                    walkNode(state, nodeIndex, identity, 0, path);
                }
            }
        }
    }
    if (!walkedSomething && scenes == nullptr && !document.nodes.empty()) {
        /* No scenes in the file at all: glTF says every node that is nobody's
         * child is a root, which is what a hand written file - and every export
         * that skips the scene wrapper - produces. */
        std::vector<char> isChild(document.nodes.size(), 0);
        for (size_t i = 0; i < document.nodes.size(); ++i) {
            const JsonValue *children = document.nodes[i]->find("children");
            if (children == nullptr || !children->isArray()) {
                continue;
            }
            for (size_t c = 0; c < children->array.size(); ++c) {
                int child = children->array[c].intOr(-1);
                if (child >= 0 && child < static_cast<int>(isChild.size())) {
                    isChild[static_cast<size_t>(child)] = 1;
                }
            }
        }
        for (size_t i = 0; i < document.nodes.size(); ++i) {
            if (!isChild[i]) {
                walkedSomething = true;
                walkNode(state, static_cast<int>(i), identity, 0, path);
            }
        }
    }

    decodeModelTextures(loader);
    return PG_ERR_OK;
}

} // namespace

/* ======================================================================== */
/* Public entry points                                                      */
/* ======================================================================== */

bool IsModelPath(const std::string &path) {
    std::string extension = Util::FileExtension(path);
    return extension == "glb" || extension == "gltf";
}

int LoadModel(const std::string &path, Model &model) {
    model.clear();
    if (path.empty()) {
        return PG_ERR_INVALID_ARG;
    }

    std::string resolved = Util::ResolvePath(path);
    if (!Util::FileExists(resolved)) {
        Util::Log(1, "glTF: \"%s\" is not a file the engine can find", path.c_str());
        return PG_ERR_BAD_FILE;
    }
    std::vector<char> raw = Util::ReadFile(resolved);
    if (raw.empty()) {
        Util::Log(1, "glTF: \"%s\" could not be read", path.c_str());
        return PG_ERR_BAD_FILE;
    }

    Document document;
    document.path = path;
    size_t slash = resolved.find_last_of("/\\");
    document.directory = slash == std::string::npos ? "" : resolved.substr(0, slash);

    /* A `.glb` is recognised by its magic rather than by its suffix, because the
     * suffix is what a user typed and the magic is what the bytes are: naming a
     * binary container ".gltf" is a mistake, and a reader that trusted the name
     * would feed the binary chunk to the JSON parser and report a JSON error for
     * a file that is not JSON at all. */
    std::string jsonText;
    if (raw.size() >= 12 && std::memcmp(raw.data(), "glTF", 4) == 0) {
        if (!readGlb(raw, jsonText, document.binaryChunk)) {
            Util::Log(1, "glTF: \"%s\" starts like a .glb but has no JSON chunk in it",
                      path.c_str());
            return PG_ERR_BAD_FILE;
        }
    } else {
        jsonText.assign(raw.begin(), raw.end());
    }

    JsonReader reader(jsonText.c_str(), jsonText.c_str() + jsonText.size());
    if (!reader.read(document.root)) {
        Util::Log(1, "glTF: \"%s\" is not JSON (the reader stops at byte %d of %zu)", path.c_str(),
                  static_cast<int>(reader.position()), jsonText.size());
        return PG_ERR_BAD_FILE;
    }

    /* The name a sprite reports back is the file name with its directory and its
     * suffix off, because "resource/NoelCap.glb" is the question and "NoelCap"
     * is the answer a script wants. */
    std::string name = path;
    size_t lastSlash = name.find_last_of("/\\");
    if (lastSlash != std::string::npos) {
        name = name.substr(lastSlash + 1);
    }
    size_t dot = name.find_last_of('.');
    model.name = dot != std::string::npos ? name.substr(0, dot) : name;

    return readDocument(document, model);
}

} // namespace GLTF
} // namespace PGSS
