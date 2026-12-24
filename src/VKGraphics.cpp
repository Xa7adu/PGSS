/*
 * VKGraphics.cpp  --  the Vulkan backend of the PGSS engine.
 *
 *  Created on: 2016-10-30
 *      Author: AClarkson
 *
 *  The file is organised top down:
 *    1. Camera, Vertex and the two sprite classes (the CPU side of the engine)
 *    2. VKGraphics life cycle: window, instance, device, swapchain
 *    3. render resources: the two pipeline families, buffers, textures
 *    4. the per frame work: NewFrame() prepares CPU data and descriptors,
 *       SubmitFrame() records / submits / presents one frame
 *    5. device services (camera, brightness, input, screenshots)
 *
 *  Two invariants worth repeating, because everything else follows from them:
 *
 *    - A sprite belongs to exactly one pipeline family, fixed by the class it
 *      is created from (every Sprite2D is orthographic, every Sprite3D is 3D).
 *      The command buffer draws the whole 3D family first and the whole
 *      orthographic family last, inside one render pass, and the orthographic
 *      pipelines have depth testing *and* depth writing disabled.  An
 *      orthographic sprite therefore always lands on top of the 3D world,
 *      wherever the camera happens to be.
 *
 *    - All per sprite data (placement, size, colour shifts, texture) is baked
 *      into the four vertices of that sprite plus its descriptor set.  Nothing
 *      sprite specific is pushed or bound per draw, so one pipeline layout and
 *      one vertex buffer work for the whole scene and a sprite is drawn with a
 *      single indexed draw call that reuses the global index buffer.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>
#include <thread>

#include "VKGraphics.hpp"

#include "ALAudio.hpp"
#include "Bitmap.hpp"
#include "FFCache.hpp"
#include "FTCache.hpp"
#include "GLTF.hpp"
#include "Movie.hpp"
#include "Util.hpp"

namespace PGSS {

namespace {

/* How many pipeline objects exist: 2 families * 3 blend modes. */
const int BLEND_MODE_COUNT = 3;

/* Blend state of the three modes, indexed by PGBlendTypeID.  "subtract" uses
 * the reverse subtract colour operation, which needs a fixed function blend
 * state (a fragment shader cannot read the pixel that is already there). */
struct BlendState {
    vk::BlendFactor srcColor;
    vk::BlendFactor dstColor;
    vk::BlendOp     colorOp;
};

const BlendState blendStates[BLEND_MODE_COUNT] = {
    /* PG_BLEND_REGULAR  */ { vk::BlendFactor::eSrcAlpha, vk::BlendFactor::eOneMinusSrcAlpha,
                              vk::BlendOp::eAdd },
    /* PG_BLEND_ADD      */ { vk::BlendFactor::eSrcAlpha, vk::BlendFactor::eOne,
                              vk::BlendOp::eAdd },
    /* PG_BLEND_SUBTRACT */ { vk::BlendFactor::eSrcAlpha, vk::BlendFactor::eOne,
                              vk::BlendOp::eReverseSubtract },
};

/* ------------------------------------------------------------------------ */
/* Key ids shared with the scripts (see scripts/PGSSLinker.py).              */
/* The ids were fixed by the original engine, so the mapping table is:       */
/*   0 mouse left, 1 mouse right, 23..26 arrow keys, everything else the     */
/*   lower case ASCII code of the key.                                       */
/* ------------------------------------------------------------------------ */
const int GLFW_KEY_LAST_EXTRA = 348;  // GLFW_KEY_LAST is 348 in GLFW 3.4

const int KEY_MOUSE_LEFT = 0;
const int KEY_MOUSE_RIGHT = 1;
const int KEY_MOUSE_MIDDLE = 2;   // free since PGSS 1.1, which only had left/right
const int KEY_LEFT = 23;
const int KEY_UP = 24;
const int KEY_RIGHT = 25;
const int KEY_DOWN = 26;
/* Keys whose ASCII code is below 32 cannot collide with the ids above: */
const int KEY_BACKSPACE = 8;
const int KEY_TAB = 9;
const int KEY_ENTER = 13;
const int KEY_ESCAPE = 27;
const int KEY_SPACE = 32;
/* Modifier keys live above the ASCII range so that they cannot be confused with
 * a letter or a punctuation key (GLFW_KEY_LAST is 348). */
const int KEY_SHIFT_LEFT = 349;
const int KEY_CONTROL_LEFT = 350;
const int KEY_SHIFT_RIGHT = 351;
const int KEY_CONTROL_RIGHT = 352;

/* Round `value` up to the next multiple of `alignment` (alignment > 0).  The
 * uniform buffer slices need it: a descriptor may only point at an offset that
 * satisfies minUniformBufferOffsetAlignment. */
vk::DeviceSize roundUp(vk::DeviceSize value, vk::DeviceSize alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

/* The projection of the orthographic pipeline family: window pixels onto the
 * frame buffer, one unit of input being one pixel of the frame buffer.
 *
 * glm::ortho is deliberately not used here.  It builds the OpenGL mapping, whose
 * NDC y axis points up, so feeding it the window box flips the image - and this
 * image must not be flipped: Vulkan's NDC y axis points down, which is exactly
 * the way the engine's 2D coordinates grow, so (0, 0) has to reach NDC (-1, -1),
 * the top left corner of the frame buffer.
 *
 * The whole z column is replaced by one constant depth.  For a 2D sprite z is
 * the drawing order key a script chose (any number at all), the orthographic
 * pipelines test and write no depth - and an ordinary projection would clip
 * away every sprite whose key fell outside the near/far pair. */
glm::mat4 pixelProjection(int width, int height) {
    const float w = width > 0 ? static_cast<float>(width) : 1.0f;
    const float h = height > 0 ? static_cast<float>(height) : 1.0f;
    glm::mat4 projection(1.0f);
    projection[0][0] = 2.0f / w;              // x: 0..width   -> -1..1
    projection[1][1] = 2.0f / h;              // y: 0..height  -> -1..1 (no flip)
    projection[2][2] = 0.0f;                  // z: dropped ...
    projection[3][0] = -1.0f;
    projection[3][1] = -1.0f;
    projection[3][2] = 0.5f;                  // ... in favour of one fixed depth
    return projection;
}

} // namespace

/* ------------------------------------------------------------------------ */
/* Camera                                                                    */
/* ------------------------------------------------------------------------ */

void Camera::Basis(glm::vec3 &right, glm::vec3 &up, glm::vec3 &forward) const {
    /* Spherical angles, right handed with +Y up: yaw = pitch = 0 looks down -Z,
     * positive yaw turns to the right (clockwise seen from above), positive
     * pitch looks up.  Callers clamp the pitch to +-89 degrees so that the
     * cross product below never degenerates. */
    forward = glm::vec3(std::sin(yaw) * std::cos(pitch),
                        std::sin(pitch),
                        -std::cos(yaw) * std::cos(pitch));
    right = glm::normalize(glm::cross(forward, glm::vec3(0.0f, 1.0f, 0.0f)));
    up = glm::normalize(glm::cross(right, forward));
}

glm::mat4 Camera::ViewMatrix() const {
    glm::vec3 right, up, forward;
    Basis(right, up, forward);
    return glm::lookAt(position, position + forward, up);
}

glm::mat4 Camera::ProjMatrix(int width, int height) const {
    float aspect = height > 0 ? static_cast<float>(width) / static_cast<float>(height) : 1.0f;
    glm::mat4 proj = glm::perspective(fov, aspect, nearPlane, farPlane);
    /* Vulkan's NDC y axis points down (window coordinates have their origin in
     * the top left corner), so the projection has to flip y for the world to
     * appear the right way round.  Flipping y also mirrors the triangle
     * winding, which is why the engine disables back face culling. */
    proj[1][1] = -proj[1][1];
    return proj;
}

/* ------------------------------------------------------------------------ */
/* Vertex                                                                    */
/* ------------------------------------------------------------------------ */

vk::VertexInputBindingDescription Vertex::getBindingDescription() {
    return {.binding = 0, .stride = sizeof(Vertex), .inputRate = vk::VertexInputRate::eVertex};
}

std::array<vk::VertexInputAttributeDescription, 3> Vertex::getAttributeDescriptions() {
    vk::VertexInputAttributeDescription position{
        .location = 0, .binding = 0, .format = vk::Format::eR32G32B32Sfloat, .offset = offsetof(Vertex, pos)};
    vk::VertexInputAttributeDescription colorShift{
        .location = 1, .binding = 0, .format = vk::Format::eR32G32B32Sfloat, .offset = offsetof(Vertex, colorShift)};
    vk::VertexInputAttributeDescription texCoord{
        .location = 2, .binding = 0, .format = vk::Format::eR32G32Sfloat, .offset = offsetof(Vertex, texCoord)};
    return { position, colorShift, texCoord };
}

bool Vertex::operator==(const Vertex &other) const {
    return pos == other.pos && colorShift == other.colorShift && texCoord == other.texCoord;
}

/* A quad is drawn as two triangles taken from the same index buffer, so that
 * the engine can draw any number of picture sprites with one draw call each
 * and a per sprite `baseVertex` instead of a per sprite index range; corners
 * of a glTF model skip the index buffer and draw as soup (see
 * Sprite3D::DrawGroups).
 *
 * A sprite's four vertices are written in the order top left, top right, bottom
 * right, bottom left (see Sprite2D::Update and Sprite3D::Update), so the two
 * triangles that tile that quad are (0, 1, 2) and (0, 2, 3): both of them use
 * the diagonal from the top left to the bottom right corner, and between them
 * they cover the quad exactly once.
 *
 * An older version of this list read { 1, 0, 3, 2, 3, 0 }.  Its two triangles
 * split the quad along the two *other* diagonals: the left half was covered
 * twice and a triangle was left undrawn - apex in the middle of the quad, base
 * along the right edge.  Because a sprite normally lands on top of the picture
 * it is drawn from, the double coverage was invisible, and the hole only showed
 * as the right hand part of a sprite missing: which is what the texel by texel
 * check in tests/test_readback.py now catches. */
const std::vector<uint16_t> &SpriteBase::SharedIndices() {
    static const std::vector<uint16_t> indices = { 0, 1, 2, 0, 2, 3 };
    return indices;
}

/* A sprite holding one picture is one draw group: its whole quad, drawn
 * through the shared index buffer against its own texture.  An empty view
 * says "no texture of mine" and rebuildDescriptors() substitutes the engine's
 * default white texel, which is what a picture-less sprite has always been
 * drawn against.  Sprite3D overrides this for a glTF model, whose runs are
 * triangle soups against the model's own textures. */
const std::vector<SpriteBase::DrawGroup> &SpriteBase::DrawGroups() const {
    drawGroups.clear();
    if (!vertices.empty()) {
        DrawGroup group;
        group.textureView = texture.valid() ? *texture.view : vk::ImageView();
        group.firstVertex = 0;
        group.vertexCount = static_cast<int>(vertices.size());
        group.indexed = true;
        drawGroups.push_back(group);
    }
    return drawGroups;
}

/* ------------------------------------------------------------------------ */
/* SpriteBase                                                                */
/* ------------------------------------------------------------------------ */

SpriteBase::SpriteBase(VKGraphics *owner)
    : x(0.0f), y(0.0f), z(0.0f),
      blend(PG_BLEND_REGULAR), hue(0.0f), opacity(1.0f), brightShift(0.0f),
      isText(false), needUpdate(true),
      texWidth(0), texHeight(0), baseVertex(-1),
      modelMatrix(1.0f), viewDepth(0.0f),
      handle(0), engine(owner) {}

SpriteBase::SpriteBase(const SpriteBase &s)
    : x(s.x), y(s.y), z(s.z), blend(s.blend), hue(s.hue), opacity(s.opacity),
      brightShift(s.brightShift), texturePath(s.texturePath), isText(s.isText),
      needUpdate(true), texWidth(s.texWidth),
      texHeight(s.texHeight), baseVertex(-1), modelMatrix(s.modelMatrix),
      viewDepth(0.0f), handle(0), engine(s.engine) {
    // A copy never shares the Vulkan texture object of its source; the engine
    // gives the new sprite its own texture the first time it is updated.
}

SpriteBase::~SpriteBase() {
    if (engine != nullptr) {
        // The image itself may still be sampled by a frame that is in flight,
        // so it is only moved to the engine's release queue.
        engine->RetireTexture(const_cast<GPUTexture &>(texture));
    }
}

int SpriteBase::LoadPicture(const char *path, Bitmap &bitmap) {
    if (path == nullptr || *path == '\0') {
        return PG_ERR_INVALID_ARG;
    }
    return FFLoader::GetInstance().LoadPicData(path, bitmap);
}

int SpriteBase::LoadText(const char *text, Bitmap &bitmap) {
    return FTCache::GetInstance().LoadTextBitmap(text ? text : "", bitmap);
}

int SpriteBase::CreateTextureFromBitmap(const Bitmap &bitmap) {
    GPUTexture created;
    int rc = engine->CreateTexture(bitmap, created);
    if (rc != PG_ERR_OK) {
        return rc;
    }
    engine->RetireTexture(const_cast<GPUTexture &>(texture));
    texture = std::move(created);
    texWidth = texture.width;
    texHeight = texture.height;
    MarkDirty();
    return PG_ERR_OK;
}

void SpriteBase::ReleaseTexture() {
    if (engine != nullptr) {
        engine->RetireTexture(const_cast<GPUTexture &>(texture));
    }
    texture = GPUTexture{ nullptr };
    texWidth = texHeight = 0;
    MarkDirty();
}

/* SpriteBase has no family of its own to answer with - it is never constructed,
 * only the concrete classes are, and both override these - but the engine asks
 * through SpriteBase pointers (operator<, the draw list, the pipeline pickers,
 * the PG_SPRITE_ISORTHO query), so the declarations cannot be pure virtual and
 * the vtable needs these fallbacks to exist somewhere. */
bool SpriteBase::IsOrtho() const { return true; }
bool SpriteBase::Is3D() const { return !IsOrtho(); }

bool SpriteBase::operator<(const SpriteBase &other) const {
    /* IsOrtho() dispatches on the concrete class: Sprite2D is always drawn by
     * the orthographic pipeline, Sprite3D always by the 3D one. */
    if (IsOrtho() != other.IsOrtho()) {
        return !IsOrtho();  // the whole 3D family is drawn before the 2D family
    }
    if (!IsOrtho() && viewDepth != other.viewDepth) {
        return viewDepth > other.viewDepth;  // back to front inside the 3D family
    }
    if (z != other.z) {
        return z < other.z;                  // z is the drawing order key
    }
    return handle < other.handle;            // stable tie break
}

/* ---- shared attribute accessors ---------------------------------------- */

float SpriteBase::GetFloat(int req_id) {
    switch (req_id) {
    case PG_SPRITE_X: return x;
    case PG_SPRITE_Y: return y;
    case PG_SPRITE_Z: return z;
    case PG_SPRITE_HUE: return hue;
    case PG_SPRITE_OPACITY: return opacity;
    case PG_SPRITE_BRIGHTSHIFT: return brightShift;
    /* Size and shape.  A billboard is a flat rectangle one texel per
     * PG_SPRITE3D_UNIT world unit, so its width and height are just its texel
     * counts, it has no depth, and its quad is two triangles.  Sprite3D
     * overrides all four for a glTF model, which measures its bounding box
     * the same way. */
    case PG_SPRITE_MODELWIDTH:  return static_cast<float>(texWidth);
    case PG_SPRITE_MODELHEIGHT: return static_cast<float>(texHeight);
    case PG_SPRITE_MODELDEPTH:  return 0.0f;
    case PG_SPRITE_MODELTRIANGLES: return 2.0f;
    default:
        engine->ReportUnknownId("sprite float", req_id);
        return 0.0f;
    }
}

int SpriteBase::GetInt(int req_id) {
    switch (req_id) {
    case PG_SPRITE_BLEND: return blend;
    case PG_SPRITE_ISTEXT: return isText ? 1 : 0;
    case PG_SPRITE_ISORTHO: return IsOrtho() ? 1 : 0;
    case PG_SPRITE_TEXWIDTH: return texWidth;
    case PG_SPRITE_TEXHEIGHT: return texHeight;
    case PG_SPRITE_HANDLE: return handle;
    /* A billboard's quad is two triangles; Sprite3D answers its own number for
     * a glTF model.  See SpriteBase::GetFloat for the size half of this. */
    case PG_SPRITE_MODELTRIANGLES: return 2;
    /* SetInt() takes X / Y / Z because a PGSS 1.1 script writes a position with a
     * whole number, so the read half of that path has to answer too - truncated,
     * which is the mirror image of the write.  Without these cases a script that
     * wrote 12 and read it back got 0. */
    case PG_SPRITE_X: return static_cast<int>(x);
    case PG_SPRITE_Y: return static_cast<int>(y);
    case PG_SPRITE_Z: return static_cast<int>(z);
    default:
        engine->ReportUnknownId("sprite int", req_id);
        return 0;
    }
}

std::pair<const char *, int> SpriteBase::GetStrInt(int req_id) {
    if (req_id == PG_SPRITE_BITMAP) {
        return std::make_pair(texturePath.c_str(), static_cast<int>(texturePath.size()));
    }
    engine->ReportUnknownId("sprite string", req_id);
    return std::make_pair("", 0);
}

int SpriteBase::SetFloat(int req_id, float value) {
    switch (req_id) {
    case PG_SPRITE_X: x = value; break;
    case PG_SPRITE_Y: y = value; break;
    case PG_SPRITE_Z: z = value; break;
    case PG_SPRITE_HUE: hue = value; break;
    case PG_SPRITE_OPACITY:
        opacity = std::clamp(value, 0.0f, 1.0f);
        break;
    case PG_SPRITE_BRIGHTSHIFT:
        brightShift = std::clamp(value, -1.0f, 1.0f);
        break;
    default:
        engine->ReportUnknownId("sprite float", req_id);
        return PG_ERR_INVALID_ARG;
    }
    MarkDirty();
    return PG_ERR_OK;
}

int SpriteBase::SetInt(int req_id, int value) {
    switch (req_id) {
    case PG_SPRITE_BLEND:
        if (value < PG_BLEND_REGULAR || value >= BLEND_MODE_COUNT) {
            return PG_ERR_INVALID_ARG;
        }
        blend = value;
        break;
    case PG_SPRITE_ISTEXT: {
        bool asText = value != 0;
        if (asText == isText) {
            return PG_ERR_OK;
        }
        /* texturePath holds either a picture file name or the text to draw, and
         * this flag is what decides which of the two it is, so switching it is
         * only meaningful if the content is read again the same way: a sprite
         * that was showing a picture and is told IsText = True has to render
         * texturePath with FreeType now, not keep drawing the old bitmap while
         * Text starts reporting a string. */
        isText = asText;
        return ReloadTexture();
    }
    case PG_SPRITE_X: x = static_cast<float>(value); break;
    case PG_SPRITE_Y: y = static_cast<float>(value); break;
    case PG_SPRITE_Z: z = static_cast<float>(value); break;
    case PG_SPRITE_ISORTHO:
    case PG_SPRITE_TEXWIDTH:
    case PG_SPRITE_TEXHEIGHT:
    case PG_SPRITE_HANDLE:
        return PG_ERR_INVALID_ARG;  // read only
    default:
        engine->ReportUnknownId("sprite int", req_id);
        return PG_ERR_INVALID_ARG;
    }
    MarkDirty();
    return PG_ERR_OK;
}

int SpriteBase::SetStrInt(int req_id, std::pair<const char *, int> value) {
    if (req_id != PG_SPRITE_BITMAP) {
        engine->ReportUnknownId("sprite string", req_id);
        return PG_ERR_INVALID_ARG;
    }
    isText = value.second != 0;
    return ReloadTexture();
}

/* Re-read whatever texturePath holds (a picture file name, or the text to draw)
 * and upload the result as the texture of this sprite. */
int SpriteBase::ReloadTexture() {
    Bitmap bitmap;
    int rc;
    if (isText) {
        rc = FTCache::GetInstance().LoadTextBitmap(texturePath.c_str(), bitmap);
    } else if (texturePath.empty()) {
        rc = PG_ERR_OK;  // no picture set: the sprite stays invisible
    } else {
        rc = FFLoader::GetInstance().LoadPicData(texturePath, bitmap);
    }
    if (rc != PG_ERR_OK) {
        Util::Log(1, "sprite %d: cannot load '%s' (error %d)", handle, texturePath.c_str(), rc);
        ReleaseTexture();
        return rc;
    }
    if (bitmap.GetWidth() == 0 || bitmap.GetHeight() == 0) {
        ReleaseTexture();  // empty content: draw nothing rather than a white quad
        return PG_ERR_OK;
    }
    return CreateTextureFromBitmap(bitmap);
}

/* ------------------------------------------------------------------------ */
/* Sprite2D                                                                  */
/* ------------------------------------------------------------------------ */

Sprite2D::Sprite2D(VKGraphics *owner)
    : SpriteBase(owner), ox(0), oy(0), ow(0), oh(0), zoomX(1.0f),
      zoomY(1.0f), sourceSides(0) {}

Sprite2D::Sprite2D(const Sprite2D &s) : SpriteBase(s),
    ox(s.ox), oy(s.oy),
    ow(s.ow), oh(s.oh), zoomX(s.zoomX), zoomY(s.zoomY),
    sourceSides(s.sourceSides) {}

Sprite2D::~Sprite2D() {}

int Sprite2D::LoadBitmap(const char *new_path, bool is_text) {
    texturePath = new_path ? new_path : "";
    isText = is_text;
    return ReloadTexture();
}

/* The rectangle the sprite is showing, worked out from what the script asked for
 * and the texture it is holding right now.
 *
 * A side the script never named follows the texture, which is what makes the
 * common ways of using these four numbers come out the way they read: a sprite
 * that is told OX alone shows the rest of that row, one that is told OH alone
 * shows that many rows from the top, and a sprite nobody talked to shows the
 * whole picture.  Writing 0 to a side hands it back to the texture, so a script
 * can undo a rectangle without remembering what the picture's size was.
 *
 * The sides that were named are clamped here and never stored clamped, for two
 * reasons: a request that does not fit is still the request the script made, and
 * the next picture may be bigger - a sprite sheet animation that was told "32
 * texels wide" keeps meaning that when it is shown a wider sheet, instead of
 * quietly remembering the 9 texels the last, narrower sheet could spare.
 *
 * Nothing here mutates, so GetInt() and Update() can both come through this one
 * function and cannot drift apart. */
void Sprite2D::GetSourceRect(int &outX, int &outY, int &outW, int &outH) const {
    if (texWidth <= 0 || texHeight <= 0) {
        outX = outY = outW = outH = 0;   // nothing to show, and nothing to measure
        return;
    }

    const int x = (sourceSides & SRC_X) != 0 ? std::clamp(ox, 0, texWidth - 1) : 0;
    const int y = (sourceSides & SRC_Y) != 0 ? std::clamp(oy, 0, texHeight - 1) : 0;
    /* An unnamed side runs to the far edge of the texture, so it is never empty:
     * a rectangle that starts on the last column is one texel wide, not zero. */
    const int w = (sourceSides & SRC_W) != 0 ? std::clamp(ow, 1, texWidth - x)
                                             : texWidth - x;
    const int h = (sourceSides & SRC_H) != 0 ? std::clamp(oh, 1, texHeight - y)
                                             : texHeight - y;
    outX = x;
    outY = y;
    outW = w;
    outH = h;
}

void Sprite2D::Update() {
    if (!texture.valid()) {
        vertices.clear();
        needUpdate = false;
        return;
    }

    int srcX, srcY, srcW, srcH;
    GetSourceRect(srcX, srcY, srcW, srcH);

    const float sx = std::fabs(zoomX) * srcW;   // drawn size in window pixels
    const float sy = std::fabs(zoomY) * srcH;

    /* Texture coordinates of the source rectangle, mirrored when the zoom is
     * negative instead of mirroring the geometry. */
    float u0 = static_cast<float>(srcX) / texWidth;
    float u1 = static_cast<float>(srcX + srcW) / texWidth;
    float v0 = static_cast<float>(srcY) / texHeight;
    float v1 = static_cast<float>(srcY + srcH) / texHeight;
    if (zoomX < 0.0f) {
        std::swap(u0, u1);
    }
    if (zoomY < 0.0f) {
        std::swap(v0, v1);
    }

    const glm::vec3 shift(hue, brightShift, opacity);

    /* (x, y) is the top left pixel of the sprite; the orthographic projection
     * maps window pixels onto the frame buffer 1:1.  A Sprite2D is always
     * drawn this way — an object standing in the 3D world is a Sprite3D. */
    const float right = x + sx;
    const float bottom = y + sy;
    vertices.assign({
        { { x,      y,      z }, shift, { u0, v0 } },
        { { right,  y,      z }, shift, { u1, v0 } },
        { { right,  bottom, z }, shift, { u1, v1 } },
        { { x,      bottom, z }, shift, { u0, v1 } },
    });
    modelMatrix = glm::translate(glm::mat4(1.0f), glm::vec3(x, y, z));
    modelMatrix = glm::scale(modelMatrix, glm::vec3(sx, sy, 1.0f));

    needUpdate = false;
}

float Sprite2D::GetFloat(int req_id) {
    switch (req_id) {
    case PG_SPRITE_ZOOMX: return zoomX;
    case PG_SPRITE_ZOOMY: return zoomY;
    default: return SpriteBase::GetFloat(req_id);
    }
}

int Sprite2D::GetInt(int req_id) {
    int x, y, w, h;
    GetSourceRect(x, y, w, h);
    switch (req_id) {
    case PG_SPRITE_OX: return x;
    case PG_SPRITE_OY: return y;
    case PG_SPRITE_OW: return w;
    case PG_SPRITE_OH: return h;
    default: return SpriteBase::GetInt(req_id);
    }
}

std::pair<const char *, int> Sprite2D::GetStrInt(int req_id) {
    return SpriteBase::GetStrInt(req_id);
}

int Sprite2D::SetFloat(int req_id, float value) {
    switch (req_id) {
    case PG_SPRITE_ZOOMX: zoomX = value; break;
    case PG_SPRITE_ZOOMY: zoomY = value; break;
    default: return SpriteBase::SetFloat(req_id, value);
    }
    MarkDirty();
    return PG_ERR_OK;
}

int Sprite2D::SetInt(int req_id, int value) {
    /* Which side a script asked for, in the mask, is as much of the answer as the
     * number is: a side nobody asked for is not a zero the engine has to remember,
     * it is "the texture decides", and writing 0 is how a script says that again. */
    switch (req_id) {
    case PG_SPRITE_OX: ox = value; rememberSide(SRC_X, value); break;
    case PG_SPRITE_OY: oy = value; rememberSide(SRC_Y, value); break;
    case PG_SPRITE_OW: ow = value; rememberSide(SRC_W, value); break;
    case PG_SPRITE_OH: oh = value; rememberSide(SRC_H, value); break;
    default: return SpriteBase::SetInt(req_id, value);
    }
    MarkDirty();
    return PG_ERR_OK;
}

int Sprite2D::SetStrInt(int req_id, std::pair<const char *, int> value) {
    if (req_id != PG_SPRITE_BITMAP) {
        return SpriteBase::SetStrInt(req_id, value);
    }
    return LoadBitmap(value.first, value.second != 0);
}

/* ------------------------------------------------------------------------ */
/* Sprite3D                                                                  */
/* ------------------------------------------------------------------------ */

Sprite3D::Sprite3D(VKGraphics *owner)
    : SpriteBase(owner), horizRotate(0.0f), vertRotate(0.0f),
      depthScaler(1.0f), zoomX(1.0f), zoomY(1.0f), zoomZ(0.0f),
      modelTriangles(0), hasModel(false), faceMode(PG_FACE_AUTO) {}

/* The model travels with the copy: the baked corners, the run table, the
 * bounds and the CPU copies of the pictures are all plain data.  The GPU
 * textures do not, exactly like a billboard's picture - the engine gives the
 * new sprite its own textures the first time UpdateModel() runs, and
 * pendingTextures is what it travels with for that purpose (see the comment
 * on SpriteBase's copy constructor). */
Sprite3D::Sprite3D(const Sprite3D &s) : SpriteBase(s),
    horizRotate(s.horizRotate), vertRotate(s.vertRotate),
    depthScaler(s.depthScaler), zoomX(s.zoomX), zoomY(s.zoomY), zoomZ(s.zoomZ),
    mesh(s.mesh), runs(s.runs), pendingTextures(s.pendingTextures),
    modelMin(s.modelMin), modelMax(s.modelMax),
    modelTriangles(s.modelTriangles), hasModel(s.hasModel), faceMode(s.faceMode) {}

Sprite3D::~Sprite3D() { ClearModel(); }

int Sprite3D::LoadBitmap(const char *new_path, bool is_text) {
    texturePath = new_path ? new_path : "";
    isText = is_text;
    if (!is_text && GLTF::IsModelPath(texturePath)) {
        return LoadGLTF(texturePath.c_str());
    }
    /* A picture or a string of text makes the sprite a billboard again, model
     * and all. */
    ClearModel();
    return ReloadTexture();
}

/* What LoadBitmap() ends up doing when the path names a model file.  The
 * scene comes back from GLTF::LoadModel() already split into parts; this
 * turns it into the flat members documented in VKGraphics.hpp.
 *
 * A draw group is a run of corners that samples one GPU texture, so materials
 * are sorted first into the bitmaps they can share: a material that shows a
 * scene picture unchanged shares the sprite's one copy of it; a material that
 * tints a picture, or wants a solid colour of its own, gets a bitmap built
 * for it.  baseColorFactor has to become pixels somewhere, and GLTF.hpp
 * points at this function as that place - the loader only carries the
 * numbers.  A material with no picture and the default colour needs no bitmap
 * at all: the engine's default white texel already is it, so that material's
 * group number stays -1.  The factor's alpha rides into the texture's alpha
 * channel, where the regular blend pipeline already respects it (see
 * sprite.frag), so an alphaMode BLEND model needs no extra state anywhere.
 * Multiplying happens in the texture's encoded bytes rather than in linear
 * light: a tinted model lands a shade away from a strict glTF reference, but
 * a model with no factor - nearly every real asset - keeps every byte of its
 * pictures exactly where the artist put them. */
int Sprite3D::LoadGLTF(const char *path) {
    GLTF::Model model;
    const int rc = GLTF::LoadModel(path, model);
    if (rc != PG_ERR_OK) {
        Util::Log(1, "sprite could not load model \"%s\"", path);
        return rc;
    }
    ClearModel();

    /* The loader bakes every node transform into the corners, and exporters
    * routinely parent the whole scene to a node that rotates +90° about X so
    * that their authoring tool's +z height lands on the file's +y.  That
    * rotation arrives here as geometry whose extents are taller along z than
    * along y, which in this engine's world (+y up, looking down -z) means the
    * model is lying on its back with its face pointing at the ceiling.
    * Standing it up is a rotation, not a guess: x stays x, height moves from
    * z onto y, and depth moves from y onto -z.  A file that is genuinely
    * taller along y (the ordinary Y-up export) is left exactly as it is.
     */
    if (model.boundsMax.z - model.boundsMin.z > model.boundsMax.y - model.boundsMin.y) {
        for (GLTF::Part &part : model.parts) {
            for (GLTF::Corner &corner : part.corners) {
                corner.position = glm::vec3(corner.position.x, corner.position.z,
                                            -corner.position.y);
            }
        }
        // First work out the box from the corners as they now stand, because
        // the box the loader measured described the corners as they were.
        model.boundsMin = model.boundsMax = model.parts.empty() ||
            model.parts[0].corners.empty()
                ? glm::vec3(0.0f) : model.parts[0].corners[0].position;
        for (const GLTF::Part &part : model.parts) {
            for (const GLTF::Corner &corner : part.corners) {
                model.boundsMin = glm::min(model.boundsMin, corner.position);
                model.boundsMax = glm::max(model.boundsMax, corner.position);
            }
        }
    }

    std::vector<int> groupOf(model.materials.size(), -1);
    std::vector<int> plainGroup(model.textures.size(), -1);
    std::vector<Bitmap> groups;  // becomes pendingTextures once the runs are cut
    for (size_t i = 0; i < model.materials.size(); ++i) {
        const GLTF::Material &mat = model.materials[i];
        const glm::vec4 &factor = mat.baseColorFactor;
        const bool plain = factor.r == 1.0f && factor.g == 1.0f &&
                           factor.b == 1.0f && factor.a == 1.0f;
        const int tex = (mat.texture >= 0 &&
                         (size_t)mat.texture < model.textures.size())
                            ? mat.texture
                            : -1;
        if (tex < 0 && plain) {
            continue;  // the white 1x1 texel already is this material
        }
        Bitmap built;
        if (tex >= 0 && plain) {
            if (plainGroup[tex] >= 0) {
                groupOf[i] = plainGroup[tex];
                continue;  // this picture already became a group
            }
            built = model.textures[tex];
        } else if (tex >= 0) {
            built = model.textures[tex];
            unsigned char *pixel = reinterpret_cast<unsigned char *>(
                built.GetDataMutable());
            const size_t count = built.GetCharSize();
            for (size_t p = 0; p + 3 < count; p += 4) {
                pixel[p + 0] = static_cast<unsigned char>(pixel[p + 0] * factor.r + 0.5f);
                pixel[p + 1] = static_cast<unsigned char>(pixel[p + 1] * factor.g + 0.5f);
                pixel[p + 2] = static_cast<unsigned char>(pixel[p + 2] * factor.b + 0.5f);
                pixel[p + 3] = static_cast<unsigned char>(pixel[p + 3] * factor.a + 0.5f);
            }
        } else {
            built.Resize(1, 1);
            built.Fill(static_cast<int>(factor.r * 255.0f + 0.5f),
                       static_cast<int>(factor.g * 255.0f + 0.5f),
                       static_cast<int>(factor.b * 255.0f + 0.5f),
                       static_cast<int>(factor.a * 255.0f + 0.5f));
        }
        groupOf[i] = static_cast<int>(groups.size());
        if (tex >= 0 && plain) {
            plainGroup[tex] = groupOf[i];
        }
        groups.push_back(std::move(built));
    }

    /* Cut the corner soup, one run per group.  A shared corner comes out
     * three times: nothing in the engine culls a triangle - Camera's
     * projection flips its y, which "mirrors the winding, which is why the
     * engine disables back face culling" - so shared corners and a consistent
     * winding would buy nothing here.  Groups come out in order, the plain
     * colour group (-1) first and each picture after it, which is the best a
     * painter can do when a model's transparent parts overlap; inside a run
     * the parts keep the order the scene gave them. */
    for (int group = -1; group < (int)groups.size(); ++group) {
        MeshRun run;
        run.firstVertex = static_cast<int>(mesh.size());
        run.textureIndex = group;
        run.vertexCount = 0;
        for (size_t p = 0; p < model.parts.size(); ++p) {
            const GLTF::Part &part = model.parts[p];
            const int mine = (part.material >= 0 &&
                              (size_t)part.material < groupOf.size())
                                 ? groupOf[part.material]
                                 : -1;
            if (mine != group) {
                continue;
            }
            for (size_t t = 0; t + 2 < part.indices.size(); t += 3) {
                for (int k = 0; k < 3; ++k) {
                    const GLTF::Corner &corner = part.corners[part.indices[t + k]];
                    mesh.push_back({ corner.position, corner.texCoord });
                }
                run.vertexCount += 3;
            }
        }
        if (run.vertexCount > 0) {
            runs.push_back(run);
        }
    }

    modelMin = model.boundsMin;
    modelMax = model.boundsMax;
    modelTriangles = static_cast<int>(model.triangleCount);
    /* TexWidth / TexHeight keep answering for a model the way they always
     * have, with the size of the sprite's first picture; a solid colour
     * model's first picture is the 1x1 texel of that colour. */
    /* ReleaseTexture() clears the billboard record that follows.  It has to
     * run before the pictures are cut, not after them: it is what zeroes
     * TexWidth / TexHeight, and those two carry on answering for a model the
     * way they always have for a bitmap - with the size of the sprite's first
     * picture, which for a solid colour model is the 1x1 texel of that
     * colour. */
    ReleaseTexture();  // the billboard picture is gone; models have their own
    texWidth = groups.empty() ? 0 : static_cast<int>(groups[0].GetWidth());
    texHeight = groups.empty() ? 0 : static_cast<int>(groups[0].GetHeight());
    pendingTextures = std::move(groups);
    hasModel = true;
    Util::Log(2, "loaded glTF model \"%s\": %d triangles in %d runs over %d pictures",
              path, modelTriangles, static_cast<int>(runs.size()),
              static_cast<int>(pendingTextures.size()));
    MarkDirty();
    return PG_ERR_OK;
}

/* Everything a model sprite owns beyond the base class, dropped together: the
 * GPU textures go onto the engine's retire queue because a frame still in
 * flight may be sampling them.  LoadBitmap() calls this to turn a model sprite
 * back into a billboard, and the destructor calls it on the way out. */
void Sprite3D::ClearModel() {
    for (size_t i = 0; i < modelTextures.size(); ++i) {
        engine->RetireTexture(modelTextures[i]);
    }
    modelTextures.clear();
    pendingTextures.clear();
    runs.clear();
    mesh.clear();
    modelMin = modelMax = glm::vec3(0.0f);
    modelTriangles = 0;
    hasModel = false;
}

/* The frame the two Update() routes lay their corners out in.  Facing the viewer
 * hands back the camera's live basis so the object turns with it; pinned to the
 * world hands back the fixed (X, Y, -Z) frame - the camera basis at its default
 * yaw/pitch - so the object keeps the orientation its coordinates describe and
 * does not follow the camera. */
void Sprite3D::facingBasis(glm::vec3 &right, glm::vec3 &up, glm::vec3 &forward) const {
    if (faceCamera()) {
        engine->GetCamera().Basis(right, up, forward);
        return;
    }
    right   = glm::vec3(1.0f, 0.0f, 0.0f);
    up      = glm::vec3(0.0f, 1.0f, 0.0f);
    forward = glm::vec3(0.0f, 0.0f, -1.0f);
}

void Sprite3D::Update() {
    if (hasModel) {
        UpdateModel();
        return;
    }
    if (!texture.valid()) {
        vertices.clear();
        needUpdate = false;
        return;
    }

    /* One texel of the bitmap is PG_SPRITE3D_UNIT world units, so a 100x80
     * texture is exactly 1.0 x 0.8 units before zooming. */
    const float worldW = std::fabs(zoomX) * texWidth * std::fabs(depthScaler) * PG_SPRITE3D_UNIT;
    const float worldH = std::fabs(zoomY) * texHeight * std::fabs(depthScaler) * PG_SPRITE3D_UNIT;

    float u0 = 0.0f, u1 = 1.0f, v0 = 0.0f, v1 = 1.0f;
    if (zoomX < 0.0f) {
        std::swap(u0, u1);
    }
    if (zoomY < 0.0f) {
        std::swap(v0, v1);
    }

    /* Billboard space: +x to the right of the viewer, +y up, +z away from the
     * viewer.  When the sprite is pinned to the world these become the fixed
     * (X, Y, -Z) frame the default camera looks through, so a fixed billboard is
     * laid out exactly as a billboard seen straight on and only diverges from the
     * camera as the camera moves.  The rotations are applied in this space either
     * way, which is what makes VertRotate = -pi/2 lay the sprite flat like a
     * shadow on the ground. */
    glm::vec3 right, up, forward;
    facingBasis(right, up, forward);
    const glm::mat4 localRotation =
        glm::rotate(glm::mat4(1.0f), horizRotate, glm::vec3(0.0f, 1.0f, 0.0f)) *
        glm::rotate(glm::mat4(1.0f), vertRotate, glm::vec3(1.0f, 0.0f, 0.0f));

    const glm::vec3 anchor = glm::vec3(x, y, z) + forward * (zoomZ * PG_SPRITE3D_UNIT);
    const float halfW = worldW * 0.5f;

    auto corner = [&](float lx, float ly) {
        glm::vec4 rotated = localRotation * glm::vec4(lx, ly, 0.0f, 0.0f);
        return anchor + right * rotated.x + up * rotated.y + forward * rotated.z;
    };

    const glm::vec3 shift(hue, brightShift, opacity);
    vertices.assign({
        { corner(-halfW, worldH), shift, { u0, v0 } },  // top left
        { corner( halfW, worldH), shift, { u1, v0 } },  // top right
        { corner( halfW, 0.0f),   shift, { u1, v1 } },  // bottom right
        { corner(-halfW, 0.0f),   shift, { u0, v1 } },  // bottom left
    });

    /* Kept so that a debugger (or a future collision system) can see where the
     * engine put the object. */
    modelMatrix = glm::mat4(
        glm::vec4(right, 0.0f), glm::vec4(up, 0.0f), glm::vec4(forward, 0.0f),
        glm::vec4(anchor, 1.0f));

    needUpdate = false;
}

/* The model half of Update(), picked by the dispatch at its top.  What the Face
 * flag selects decides the whole orientation here: a world-fixed model (the
 * default) keeps its author's orientation, its mesh already lying along the
 * world's axes, while a camera-facing model is laid out in the camera's frame so
 * it keeps a fixed screen look and turns with the viewer exactly as a billboard
 * does.  Placement is shared either way: nudge the anchor along the view axis by
 * ZoomZ exactly as a billboard does, scale around the bottom-centre pivot, and
 * turn HorizRotate around the vertical axis and VertRotate around the horizontal
 * one.  markAllSpritesDirty() re-bakes every sprite when the camera moves, which
 * is real work only for a camera-facing model — a fixed one keeps its shape. */
void Sprite3D::UpdateModel() {
    /* First frame after a load — and after every copy, because a copy brings
     * the CPU pictures along but no GPU textures (see the copy constructor). */
    if (!pendingTextures.empty()) {
        for (size_t i = 0; i < pendingTextures.size(); ++i) {
            GPUTexture texture;
            if (engine->CreateTexture(pendingTextures[i], texture) != PG_ERR_OK) {
                Util::Log(1, "model picture %d could not become a texture",
                          static_cast<int>(i));
                continue;
            }
            modelTextures.push_back(std::move(texture));
        }
        pendingTextures.clear();
    }

    if (mesh.empty()) {  // an empty scene: nothing to bake, nothing to draw
        vertices.clear();
        needUpdate = false;
        return;
    }

    glm::vec3 right, up, forward;
    engine->GetCamera().Basis(right, up, forward);
    const glm::vec3 anchor = glm::vec3(x, y, z) + forward * (zoomZ * PG_SPRITE3D_UNIT);

    /* Which way the mesh points.  A model that stands in the world (the default)
     * keeps its author's orientation: the mesh already lies along the world axes,
     * so it is placed with no re-basing at all.  A model turned to face the viewer
     * is laid out in the camera's frame instead — its local +x/+y/+z become the
     * camera's right/up/away — which is what keeps a fixed screen orientation as
     * the camera swings around it, exactly as a billboard does.  Only the 3x3
     * re-basing changes; the anchor nudge and the local spins stay as they were. */
    const glm::mat4 face3 = faceCamera()
        ? glm::mat4(glm::vec4(right,   0.0f),
                    glm::vec4(up,      0.0f),
                    glm::vec4(forward, 0.0f),
                    glm::vec4(0.0f, 0.0f, 0.0f, 1.0f))
        : glm::mat4(1.0f);

    /* Bottom centre, model edition: the pivot is the middle of the bounding
     * box in x and z and its lowest point in y, so (x, y, z) puts the model's
     * soles on the ground the way a billboard's anchor puts its bottom edge
     * there. */
    const glm::vec3 pivot((modelMin.x + modelMax.x) * 0.5f, modelMin.y,
                          (modelMin.z + modelMax.z) * 0.5f);

    /* A model's own units are the world's units — the glTF author's metre is
     * the script author's metre, no rescaling of the scene through the
     * bounding box — and ModelWidth reports the extents divided by
     * PG_SPRITE3D_UNIT so the billboard formula TexWidth * ZoomX *
     * PG_SPRITE3D_UNIT carries over as ModelWidth * ZoomX * PG_SPRITE3D_UNIT
     * (see PGSSEnums.h).  A negative ZoomX or ZoomY mirrors the model the way
     * it mirrors a billboard's texture, and a mirrored triangle is nobody's
     * problem because nothing is culled.  ZoomZ stays the view-axis nudge it
     * always was, so the depth axis follows DepthScaler alone. */
    const glm::vec3 scale(zoomX * depthScaler, zoomY * depthScaler, depthScaler);
    const glm::mat4 turnScale =
        glm::rotate(glm::mat4(1.0f), horizRotate, glm::vec3(0.0f, 1.0f, 0.0f)) *
        glm::rotate(glm::mat4(1.0f), vertRotate, glm::vec3(1.0f, 0.0f, 0.0f)) *
        glm::mat4(scale.x, 0.0f, 0.0f, 0.0f,
                  0.0f, scale.y, 0.0f, 0.0f,
                  0.0f, 0.0f, scale.z, 0.0f,
                  0.0f, 0.0f, 0.0f, 1.0f);

    const glm::vec3 shift(hue, brightShift, opacity);
    vertices.resize(mesh.size());
    for (size_t i = 0; i < mesh.size(); ++i) {
        const MeshCorner &corner = mesh[i];
        const glm::vec4 placed = face3 * turnScale * glm::vec4(corner.position - pivot, 0.0f);
        vertices[i] = { anchor + glm::vec3(placed), shift, corner.texCoord };
    }

    /* Kept so that a debugger (or a future collision system) can see where
     * the engine put the object — the same transform the corners got. */
    modelMatrix = glm::translate(glm::mat4(1.0f), anchor) * face3 * turnScale;

    needUpdate = false;
}

/* One triangle soup per picture, each its own draw group: `indexed` is false
 * because flattening already repeats every shared corner three times, so the
 * quad's shared index buffer has nothing left to say about a model's corner
 * order.  A run whose texture is not uploaded yet — or never uploaded, if the
 * engine refused — hands in an empty view and rebuildDescriptors() paints it
 * with the default white texel, which is what an untextured material wanted
 * in the first place. */
const std::vector<SpriteBase::DrawGroup> &Sprite3D::DrawGroups() const {
    if (!hasModel) {
        return SpriteBase::DrawGroups();
    }
    drawGroups.clear();
    for (size_t i = 0; i < runs.size(); ++i) {
        const MeshRun &run = runs[i];
        DrawGroup group;
        if (run.textureIndex >= 0 &&
            (size_t)run.textureIndex < modelTextures.size() &&
            modelTextures[run.textureIndex].valid()) {
            group.textureView = *modelTextures[run.textureIndex].view;
        }
        group.firstVertex = run.firstVertex;
        group.vertexCount = run.vertexCount;
        group.indexed = false;
        drawGroups.push_back(group);
    }
    return drawGroups;
}

float Sprite3D::GetFloat(int req_id) {
    switch (req_id) {
    case PG_SPRITE_ZOOMX: return zoomX;
    case PG_SPRITE_ZOOMY: return zoomY;
    case PG_SPRITE_ZOOMZ: return zoomZ;
    case PG_SPRITE_HORIZROTATE: return horizRotate;
    case PG_SPRITE_VERTROTATE: return vertRotate;
    case PG_SPRITE_DEPTHSCALER: return depthScaler;
    /* Size and shape, in the units TexWidth already uses (see PGSSEnums.h):
     * a billboard is one texel per PG_SPRITE3D_UNIT world unit so the base
     * class can answer with its texel counts, and a model reports its
     * bounding box divided by the same unit — which is what makes
     * ModelWidth * ZoomX * PG_SPRITE3D_UNIT a width in the units the sprite's
     * own position speaks, the way TexWidth * ZoomX * PG_SPRITE3D_UNIT is for
     * a billboard. */
    case PG_SPRITE_MODELWIDTH:
        return hasModel ? (modelMax.x - modelMin.x) / PG_SPRITE3D_UNIT
                        : static_cast<float>(texWidth);
    case PG_SPRITE_MODELHEIGHT:
        return hasModel ? (modelMax.y - modelMin.y) / PG_SPRITE3D_UNIT
                        : static_cast<float>(texHeight);
    case PG_SPRITE_MODELDEPTH:
        return hasModel ? (modelMax.z - modelMin.z) / PG_SPRITE3D_UNIT : 0.0f;
    case PG_SPRITE_MODELTRIANGLES:
        return hasModel ? static_cast<float>(modelTriangles) : 2.0f;
    default: return SpriteBase::GetFloat(req_id);
    }
}

/* A billboard has no source rectangle of its own - Update() always maps the whole
 * texture onto the quad - but the ids exist, and a script (or the linker's OX / OY
 * properties) may still read them.  Answer with the rectangle a billboard really
 * shows, 0, 0, texWidth, texHeight, instead of falling through to the base class,
 * which would report "unknown attribute", log it and return 0 for what is a
 * perfectly well-defined question. */
int Sprite3D::GetInt(int req_id) {
    switch (req_id) {
    case PG_SPRITE_OX:
    case PG_SPRITE_OY: return 0;
    case PG_SPRITE_OW: return texWidth;
    case PG_SPRITE_OH: return texHeight;
    case PG_SPRITE_MODELTRIANGLES:
        return hasModel ? modelTriangles : 2;  // a billboard quad is two triangles
    case PG_SPRITE_FACE:
        // Report the orientation the sprite actually has right now, never AUTO:
        // AUTO hands the choice back to the mode, so a billboard answers CAMERA
        // and a model answers WORLD, and an explicit CAMERA / WORLD answers itself.
        return faceCamera() ? PG_FACE_CAMERA : PG_FACE_WORLD;
    default: return SpriteBase::GetInt(req_id);
    }
}

std::pair<const char *, int> Sprite3D::GetStrInt(int req_id) {
    return SpriteBase::GetStrInt(req_id);
}

int Sprite3D::SetFloat(int req_id, float value) {
    switch (req_id) {
    case PG_SPRITE_ZOOMX: zoomX = value; break;
    case PG_SPRITE_ZOOMY: zoomY = value; break;
    case PG_SPRITE_ZOOMZ: zoomZ = value; break;
    case PG_SPRITE_HORIZROTATE: horizRotate = value; break;
    case PG_SPRITE_VERTROTATE: vertRotate = value; break;
    case PG_SPRITE_DEPTHSCALER:
        depthScaler = std::fabs(value);
        if (depthScaler == 0.0f) {
            depthScaler = 1e-4f;  // a zero sized billboard would disappear
        }
        break;
    default: return SpriteBase::SetFloat(req_id, value);
    }
    MarkDirty();
    return PG_ERR_OK;
}

int Sprite3D::SetInt(int req_id, int value) {
    switch (req_id) {
    case PG_SPRITE_FACE:
        if (value < PG_FACE_AUTO || value > PG_FACE_WORLD) {
            return PG_ERR_INVALID_ARG;  // only AUTO / CAMERA / WORLD are known
        }
        faceMode = static_cast<PGFaceTypeID>(value);
        break;
    case PG_SPRITE_OX:
    case PG_SPRITE_OY:
    case PG_SPRITE_OW:
    case PG_SPRITE_OH:
        // A billboard always shows its whole texture; use a Sprite2D placed in
        // the 3D world when only part of a texture should be visible.
        return PG_ERR_INVALID_ARG;
    default: return SpriteBase::SetInt(req_id, value);
    }
    MarkDirty();
    return PG_ERR_OK;
}

int Sprite3D::SetStrInt(int req_id, std::pair<const char *, int> value) {
    if (req_id != PG_SPRITE_BITMAP) {
        return SpriteBase::SetStrInt(req_id, value);
    }
    return LoadBitmap(value.first, value.second != 0);
}

/* ------------------------------------------------------------------------ */
/* VKGraphics: life cycle                                                    */
/* ------------------------------------------------------------------------ */

VKGraphics &VKGraphics::GetInstance() {
    static VKGraphics instance;  // destroyed at process exit
    return instance;
}

VKGraphics::VKGraphics() {}

VKGraphics::~VKGraphics() {
    Util::Log(2, "engine singleton: destructor started");
    Shutdown();
    Util::Log(2, "engine singleton: destructor returning (Vulkan objects released below)");
}

std::vector<const char *> VKGraphics::requiredInstanceExtensions() const {
    /* GLFW knows which instance extensions its surface creation needs (window
     * system specific), so the engine asks instead of hard coding a list. */
    std::vector<const char *> extensions;
    uint32_t count = 0;
    const char **names = glfwGetRequiredInstanceExtensions(&count);
    if (names != nullptr) {
        for (uint32_t i = 0; i < count; ++i) {
            extensions.push_back(names[i]);
        }
    }
    if (validationEnabled) {
        extensions.push_back(vk::EXTDebugUtilsExtensionName);
    }
    return extensions;
}

std::vector<const char *> VKGraphics::requiredDeviceExtensions() const {
    /* dynamicRendering and synchronization2 became core in Vulkan 1.3, which the
     * engine requires, so only the swapchain has to be named explicitly. */
    static const std::vector<const char *> extensions = {
        vk::KHRSwapchainExtensionName,
        vk::KHRSynchronization2ExtensionName,
    };
    return extensions;
}

void VKGraphics::ReportUnknownId(const char *what, int id) const {
    Util::Log(1, "unknown %s attribute id %d", what, id);
}

int VKGraphics::Init(const EngineOptions &opts) {
    if (initialized) {
        return PG_ERR_OK;
    }
    options = opts;
    validationEnabled = opts.validation;
    /* Where the automatic screenshots go (see NewFrame and Shutdown). */
    capturePath = opts.screenshotPath;

    /* Resource look up: the directory of the executable and its parents (so
     * that build/bin/pgssplayer finds the project folder), plus the current
     * working directory. */
    std::string exeDir = Util::ExecutableDir();
    if (!exeDir.empty()) {
        Util::AddSearchRoot(exeDir);
        Util::AddSearchRoot(exeDir + "/..");
        Util::AddSearchRoot(exeDir + "/../..");
    }
    Util::AddSearchRoot(".");

    try {
        if (!glfwInit()) {
            Util::Log(0, "glfw: initialisation failed (is there a display server?)");
            return PG_ERR_CANNOT_INIT_GL;
        }

        /* The window is created before the Vulkan instance because GLFW tells us
         * which instance extensions a surface needs. */
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
        glfwWindowHint(GLFW_VISIBLE, opts.hiddenWindow ? GLFW_FALSE : GLFW_TRUE);
        window = glfwCreateWindow(opts.width, opts.height, opts.title.c_str(), nullptr, nullptr);
        if (window == nullptr) {
            Util::Log(0, "glfw: could not create a %dx%d window", opts.width, opts.height);
            glfwTerminate();
            return PG_ERR_CANNOT_INIT_GL;
        }
        glfwSetWindowUserPointer(window, this);
        glfwSetFramebufferSizeCallback(window, framebufferSizeCallback);
        glfwSetKeyCallback(window, keyCallback);
        glfwSetMouseButtonCallback(window, mouseButtonCallback);
        glfwSetWindowCloseCallback(window, windowCloseCallback);
        glfwSetCursorPosCallback(window, cursorPosCallback);

        createInstance();
        setupDebugMessenger();
        createSurface();
        pickPhysicalDevice();
        createLogicalDevice();
        /* Before the swapchain, and before any frame can be presented: the knob
         * says how the first presents of this run are to be answered. */
        readPresentationKnob();

        createSwapChain();
        createImageViews();
        createDepthResources();
        createDescriptorSetLayout();
        /* The command pool comes before the render resources on purpose:
         * createRenderResources() uploads the 1x1 default texture, and a texture
         * upload is recorded into a (temporary) command buffer and submitted on a
         * fence of its own, so the pool has to exist and the device has to be
         * here - the upload fences themselves are made on first use, so that a
         * run that never loads a picture never makes one. */
        createCommandPool();
        createRenderResources();
        createCommandBuffers();
        createSyncObjects();
        /* No screenshot staging buffer yet: NewFrame() makes one, sized for the
         * size the window has at the moment the frame is grabbed (see
         * createReadbackBuffer).  A run that never takes a screenshot never
         * allocates one. */

        movie.reset(new Movie(this));

        /* Sound: a machine without a sound card is a supported configuration, the
         * engine simply stays silent (see ALAudio.cpp). */
        int audioRc = ALCtrl::GetInstance().Open(!opts.noAudio);
        if (audioRc != PG_ERR_OK) {
            Util::Log(1, "audio disabled (%d)", audioRc);
        }

        startTime = glfwGetTime();
        lastFrameTime = startTime;
        initialized = true;
        Util::Log(1, "engine ready: %s, %dx%d window, textures up to %ux%u",
                  physicalDevice.getProperties().deviceName.data(), swapChainExtent.width,
                  swapChainExtent.height, static_cast<unsigned>(maxTextureSize),
                  static_cast<unsigned>(maxTextureSize));
        return PG_ERR_OK;
    } catch (const std::exception &exc) {
        Util::Log(0, "initialisation failed: %s", exc.what());
        Shutdown();
        return PG_ERR_CANNOT_INIT_GL;
    }
}

void VKGraphics::Shutdown() {
    if (window == nullptr && !initialized) {
        return;  // nothing was created
    }

    /* Two ways the last frame can still owe us its picture:
     *
     *   - the frame loop queued the grab and then stopped, which is what happens
     *     when a script calls Display.Quit() (the loop notices it one iteration
     *     later), so the grab is submitted but never read back;
     *   - nothing armed a grab yet, because "the last frame" can only be
     *     recognised once the loop has stopped: the scene has not changed since,
     *     so drawing one more frame reproduces exactly what was on screen. */
    if (initialized && !capturePath.empty() && !captureWritten) {
        if (captureSubmitted) {
            finishCapture();
        } else {
            /* A request that no frame ever consumed - either because nothing
             * armed one ("the last frame" is only known once the loop has
             * stopped), or because a script asked for a picture and quit before
             * the loop got to draw it. */
            if (!captureNextFrame && options.screenshotFrame < 0) {
                captureNextFrame = true;
            }
            if (captureNextFrame && renderFault) {
                Util::Log(1, "the screenshot of the last frame was lost with the frame "
                             "that could not be drawn");
            } else if (captureNextFrame) {
                /* One more frame, drawn and submitted the ordinary way; the scene
                 * has not changed since the frame that failed, so what it shows is
                 * what was on screen. */
                if (NewFrame()) {
                    SubmitFrame();
                }
                if (captureSubmitted) {
                    finishCapture();
                }
            }
        }
    }

    /* The movie device goes first: its destructor hands the streaming buffers
     * back to OpenAL - so the audio device has to be open while it runs - and it
     * may still hold a pointer to the sprite that displays its frames. */
    Util::Log(2, "shutdown: closing the movie device");
    movie.reset();
    Util::Log(2, "shutdown: closing audio");
    ALCtrl::GetInstance().Close();

    /* Nothing may be running on the GPU any more before the textures the sprites
     * own are dropped: the frames still in flight sample them through their
     * descriptor sets, and vkDestroyImageView on a view a submitted frame refers
     * to is a spec violation. */
    try {
        if (static_cast<vk::Device>(device) != nullptr) {
            device.waitIdle();
        }
    } catch (const std::exception &exc) {
        Util::Log(2, "waitIdle during shutdown: %s", exc.what());
    }

    /* Sprites own their textures: dropping them before the device keeps every
     * Vulkan object alive that their destructors need. */
    Util::Log(2, "shutdown: dropping %zu sprites", spriteList.size());
    spriteList.clear();
    spriteIndex.clear();
    drawList.clear();
    retiredTextures.clear();

    /* All Vulkan objects first, the window and GLFW last: the surface we created
     * through GLFW is only valid while GLFW still owns the display it came from. */
    releaseVulkanObjects();

    if (window != nullptr) {
        Util::Log(2, "shutdown: destroying the window");
        glfwDestroyWindow(window);
        window = nullptr;
    }
    glfwTerminate();
    initialized = false;
}

/* Releases everything the engine created on the GPU, in the order in which the
 * objects depend on one another: whatever *uses* another object is released
 * first.  vk::raii frees a handle when the C++ object dies, and assigning a
 * `{nullptr}` temporary swaps the handle into the temporary - so the line below
 * both clears the member and destroys the handle it held.
 *
 * Doing this in Shutdown() rather than leaving it to the members' destructors
 * matters because GLFW has to be terminated after the window surface is gone;
 * the singleton's members would only be released at process exit, which is
 * after that. */
void VKGraphics::releaseVulkanObjects() {
    Util::Log(2, "shutdown: releasing Vulkan objects");

    /* An upload that was submitted but never waited for (a script that loaded a
     * picture and the window closed before the next frame) still has its texels on
     * the queue and its command buffer in flight.  Wait those first: every texture
     * below may be the one one of them is still writing into, and the command
     * buffers were allocated from the pool that goes a few lines further down. */
    waitForUploads();

    /* Descriptor sets live in the pools, so they go first. */
    for (auto &sets : slotDescriptorSets) {
        sets.clear();
    }
    descriptorPools.clear();
    descriptorCapacity = 0;
    retiredTextures.clear();
    defaultTexture = GPUTexture{};   // the 1x1 placeholder every textureless sprite samples

    /* The screenshot staging buffers: the one a grab is using, and the one the
     * next grab would have used.  Shutdown() has already read the picture out of
     * the first one, and the GPU is idle, so neither is in use here. */
    captureBuffer = vk::raii::Buffer{ nullptr };
    captureMemory = vk::raii::DeviceMemory{ nullptr };
    readbackBuffer = vk::raii::Buffer{ nullptr };
    readbackMemory = vk::raii::DeviceMemory{ nullptr };
    readbackCapacity = 0;

    /* The texture upload machinery: command buffers first (they come from the pool
     * below), then each slot's staging buffer and its memory, then the fences. */
    for (uint32_t slot = 0; slot < PG_MAX_FRAMES_IN_FLIGHT; ++slot) {
        uploadCommands[slot] = vk::raii::CommandBuffer{ nullptr };
        releaseUploadStaging(slot);
        uploadFences[slot] = vk::raii::Fence{ nullptr };
        uploadPending[slot] = false;
    }
    uploadSlot = 0;

    /* Command buffers were allocated from the pool, so the pool outlives them. */
    commandBuffers.clear();
    commandPool = vk::raii::CommandPool{ nullptr };

    /* Host visible buffers: unmap while their memory is still alive. */
    for (size_t slot = 0; slot < PG_MAX_FRAMES_IN_FLIGHT; ++slot) {
        if (uniformBuffersMapped[slot] != nullptr) {
            uniformBuffersMemory[slot].unmapMemory();
            uniformBuffersMapped[slot] = nullptr;
        }
        uniformBuffers[slot] = vk::raii::Buffer{ nullptr };
        uniformBuffersMemory[slot] = vk::raii::DeviceMemory{ nullptr };
    }
    for (size_t slot = 0; slot < PG_MAX_FRAMES_IN_FLIGHT; ++slot) {
        if (vertexBuffersMapped[slot] != nullptr) {
            vertexBuffersMemory[slot].unmapMemory();
            vertexBuffersMapped[slot] = nullptr;
        }
        vertexBuffers[slot] = vk::raii::Buffer{ nullptr };
        vertexBuffersMemory[slot] = vk::raii::DeviceMemory{ nullptr };
        vertexCapacityBytes[slot] = 0;
    }
    indexBuffer = vk::raii::Buffer{ nullptr };
    indexBufferMemory = vk::raii::DeviceMemory{ nullptr };

    /* The sampler is referenced by every descriptor; the pipelines reference the
     * layout, the layout the descriptor set layout, so both go last of the
     * pipeline side. */
    textureSampler = vk::raii::Sampler{ nullptr };
    pipelines.clear();
    pipelineLayout = vk::raii::PipelineLayout{ nullptr };
    descriptorSetLayout = vk::raii::DescriptorSetLayout{ nullptr };
    vertexModule = vk::raii::ShaderModule{ nullptr };
    fragmentModule = vk::raii::ShaderModule{ nullptr };

    /* Depth buffer, then the swapchain and the views of its images (the images
     * themselves belong to the swapchain and vanish with it). */
    depthImageView = vk::raii::ImageView{ nullptr };
    depthImage = vk::raii::Image{ nullptr };
    depthImageMemory = vk::raii::DeviceMemory{ nullptr };
    swapChainImageViews.clear();
    swapChainImages.clear();
    swapChain = vk::raii::SwapchainKHR{ nullptr };

    /* The synchronisation objects last of all, and only after the swapchain is
     * gone.  Everything they were used for on the queue has been waited for (the
     * waitIdle in Shutdown() covers the submits and the presents), but an acquire
     * that timed out is not queue work: it stays outstanding until the swapchain it
     * was asked against is destroyed, and vkDeviceWaitIdle does not wait for it.
     * Until then the semaphore and the fence that acquire was going to signal are
     * in use and destroying them would be the very thing this file goes out of its
     * way never to do.  Given the swapchain is gone, the outstanding request has
     * completed, so the fence is waited for once more - with a timeout, because a
     * driver that will not answer is a reason to log, not a reason to hang.
     *
     * Only when one actually is outstanding (acquireOutstanding says so, and it is
     * the whole point of that flag).  Waiting the acquire fence of a run that drew
     * its frames the ordinary way waits *nothing*: NewFrame() waited that fence and
     * reset it as soon as the acquire answered, so it sits unsignaled, no request
     * is going to signal it again, and an unconditional wait here cost every run
     * the full 5 s timeout - which is to say that closing the window was the most
     * expensive thing the engine did, and that the log blamed a driver for a stall
     * this file caused itself. */
    if (acquireOutstanding && static_cast<vk::Fence>(acquireFence) != nullptr) {
        try {
            std::array<vk::Fence, 1> armed = { *acquireFence };
            if (device.waitForFences(armed, vk::True, 5ull * 1000 * 1000 * 1000) ==
                    vk::Result::eTimeout) {
                Util::Log(2, "the outstanding acquire did not settle before the teardown");
            }
            device.resetFences(armed);
        } catch (const std::exception &exc) {
            Util::Log(2, "waiting the acquire fence during shutdown: %s", exc.what());
        }
        acquireOutstanding = false;
    }
    acquireFence = vk::raii::Fence{ nullptr };
    inFlightFences.clear();
    presentCompleteSemaphores.clear();
    renderFinishedSemaphores.clear();

    queue = vk::raii::Queue{ nullptr };
    device = vk::raii::Device{ nullptr };
    physicalDevice = vk::raii::PhysicalDevice{ nullptr };   // nothing to destroy

    /* The surface was created by GLFW and must not outlive GLFW's display; the
     * debug messenger and the instance it belongs to go with it. */
    surface = vk::raii::SurfaceKHR{ nullptr };
    debugMessenger = vk::raii::DebugUtilsMessengerEXT{ nullptr };
    instance = vk::raii::Instance{ nullptr };
    Util::Log(2, "shutdown: Vulkan objects released");
}

/* ---- instance, surface, device ----------------------------------------- */

VKAPI_ATTR vk::Bool32 VKAPI_CALL VKGraphics::debugCallback(
        vk::DebugUtilsMessageSeverityFlagBitsEXT severity,
        vk::DebugUtilsMessageTypeFlagsEXT type,
        const vk::DebugUtilsMessengerCallbackDataEXT *callbackData, void *userData) {
    (void)type;
    (void)userData;
    int level = 1;
    if (severity >= vk::DebugUtilsMessageSeverityFlagBitsEXT::eError) {
        level = 0;
    } else if (severity >= vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning) {
        level = 1;
    } else {
        level = 3;  // verbose / information
    }
    Util::Log(level, "validation: %s", callbackData->pMessage);
    return VK_FALSE;
}

void VKGraphics::createInstance() {
    vk::ApplicationInfo appInfo{
        .pApplicationName = "PGSS",
        .applicationVersion = VK_MAKE_VERSION(2, 0, 0),
        .pEngineName = "PGSS Vulkan",
        .engineVersion = VK_MAKE_VERSION(2, 0, 0),
        .apiVersion = vk::ApiVersion14 };

    std::vector<const char *> layers;
    if (validationEnabled) {
        layers.push_back("VK_LAYER_KHRONOS_validation");
    }

    auto availableLayers = context.enumerateInstanceLayerProperties();
    for (const char *wanted : layers) {
        bool found = false;
        for (const auto &property : availableLayers) {
            if (std::strcmp(property.layerName.data(), wanted) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            Util::Log(1, "validation layer '%s' is not available", wanted);
            validationEnabled = false;
            layers.clear();
            break;
        }
    }

    std::vector<const char *> extensions = requiredInstanceExtensions();
    auto availableExtensions = context.enumerateInstanceExtensionProperties();
    for (const char *wanted : extensions) {
        bool found = false;
        for (const auto &property : availableExtensions) {
            if (std::strcmp(property.extensionName.data(), wanted) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            throw std::runtime_error(std::string("instance extension not supported: ") + wanted);
        }
    }

    vk::InstanceCreateInfo createInfo{
        .pApplicationInfo = &appInfo,
        .enabledLayerCount = static_cast<uint32_t>(layers.size()),
        .ppEnabledLayerNames = layers.data(),
        .enabledExtensionCount = static_cast<uint32_t>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data() };
    instance = vk::raii::Instance(context, createInfo);
}

void VKGraphics::setupDebugMessenger() {
    if (!validationEnabled) {
        return;
    }
    vk::DebugUtilsMessengerCreateInfoEXT createInfo{
        .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning
                         | vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
        .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral
                     | vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance
                     | vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation,
        .pfnUserCallback = &debugCallback };
    debugMessenger = instance.createDebugUtilsMessengerEXT(createInfo);
}

void VKGraphics::createSurface() {
    VkSurfaceKHR rawSurface = VK_NULL_HANDLE;
    if (glfwCreateWindowSurface(*instance, window, nullptr, &rawSurface) != VK_SUCCESS) {
        throw std::runtime_error("could not create the window surface");
    }
    surface = vk::raii::SurfaceKHR(instance, rawSurface);
}

bool VKGraphics::isDeviceSuitable(const vk::raii::PhysicalDevice &candidate) {
    /* The engine uses dynamic rendering and the synchronisation2 barrier API,
     * which are part of Vulkan 1.3. */
    if (candidate.getProperties().apiVersion < VK_API_VERSION_1_3) {
        return false;
    }

    auto queueFamilies = candidate.getQueueFamilyProperties();
    bool hasGraphics = false;
    for (const auto &family : queueFamilies) {
        if ((family.queueFlags & vk::QueueFlagBits::eGraphics) != vk::QueueFlagBits{}) {
            hasGraphics = true;
            break;
        }
    }
    if (!hasGraphics) {
        return false;
    }

    for (const char *wanted : requiredDeviceExtensions()) {
        bool found = false;
        for (const auto &property : candidate.enumerateDeviceExtensionProperties()) {
            if (std::strcmp(property.extensionName.data(), wanted) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            Util::Log(2, "%s: missing device extension %s",
                      candidate.getProperties().deviceName.data(), wanted);
            return false;
        }
    }

    auto features = candidate.getFeatures2<vk::PhysicalDeviceFeatures2,
                                          vk::PhysicalDeviceVulkan13Features>();
    const vk::PhysicalDeviceVulkan13Features &v13 =
        features.template get<vk::PhysicalDeviceVulkan13Features>();
    if (!v13.dynamicRendering || !v13.synchronization2) {
        Util::Log(2, "%s: needs dynamicRendering and synchronization2",
                  candidate.getProperties().deviceName.data());
        return false;
    }
    return true;
}

void VKGraphics::pickPhysicalDevice() {
    auto devices = instance.enumeratePhysicalDevices();
    if (devices.empty()) {
        throw std::runtime_error("no Vulkan device found");
    }
    for (auto &candidate : devices) {
        if (isDeviceSuitable(candidate)) {
            physicalDevice = std::move(candidate);
            readTextureLimit();
            return;
        }
    }
    throw std::runtime_error("no Vulkan device supports the engine's requirements");
}

void VKGraphics::readTextureLimit() {
    /* How large a texture this device can hold is worth knowing before anything is
     * asked of it.  It is not a number to guess at - this box reports 32768 texels
     * on a side for the GeForce and 16384 for the llvmpipe that is also installed
     * - and a driver that is asked for more does not say so politely: it fails the
     * create call, which throws, and the place it throws from is wherever the
     * texture happened to be wanted.  Reading the limit once, here, lets
     * CreateTexture refuse the size in one line of its own instead.
     *
     * PGSS_MAX_TEXTURE may only lower the number, never raise it: the engine does
     * not claim room the device did not report, but a test can ask for less and
     * walk the refusal path without anybody allocating a texture the size of a
     * small country. */
    const uint32_t reported = physicalDevice.getProperties().limits.maxImageDimension2D;
    maxTextureSize = reported;

    const char *asked = std::getenv("PGSS_MAX_TEXTURE");
    if (asked == nullptr || asked[0] == '\0') {
        return;
    }
    char *end = nullptr;
    const long value = std::strtol(asked, &end, 10);
    if (end == asked || *end != '\0' || value < 1 || value > static_cast<long>(reported)) {
        Util::Log(2, "PGSS_MAX_TEXTURE='%s' is not a texture size from 1 to %u, ignored: "
                  "textures up to %u texels on a side", asked,
                  static_cast<unsigned>(reported), static_cast<unsigned>(reported));
        return;
    }
    maxTextureSize = static_cast<uint32_t>(value);
    Util::Log(2, "textures capped at %u texels on a side by PGSS_MAX_TEXTURE (the device "
              "would allow %u)", static_cast<unsigned>(maxTextureSize),
              static_cast<unsigned>(reported));
}

/* PGSS_FORCE_SUBOPTIMAL=N: pretend the next N presents said "suboptimal".
 *
 * The word is a driver's, not the engine's, and no driver on this machine has
 * ever said it, which is exactly the trouble: the policy that answers it - twice,
 * and then stops - would otherwise be a paragraph of reasoning nobody had ever
 * watched run.  Asking for the answer N times makes the run walk both halves of
 * it in one go: the two rebuilds, and the frames that get presented anyway after
 * the engine has spent its allowance.
 *
 * Read once, here, rather than at every swapchain creation: a policy that is
 * re-primed by the very rebuild it caused would never get to the second half. */
void VKGraphics::readPresentationKnob() {
    forcedSuboptimalPresents = 0;
    const char *asked = std::getenv("PGSS_FORCE_SUBOPTIMAL");
    if (asked == nullptr || asked[0] == '\0') {
        return;
    }
    char *end = nullptr;
    const long value = std::strtol(asked, &end, 10);
    if (end == asked || *end != '\0' || value < 1) {
        Util::Log(1, "PGSS_FORCE_SUBOPTIMAL='%s' is not a number of presents to pretend, "
                     "ignored", asked);
        return;
    }
    forcedSuboptimalPresents = static_cast<int>(value);
    Util::Log(1, "PGSS_FORCE_SUBOPTIMAL: the next %d presents will be reported as "
                 "suboptimal", forcedSuboptimalPresents);
}

void VKGraphics::createLogicalDevice() {
    auto queueFamilies = physicalDevice.getQueueFamilyProperties();
    queueIndex = 0xFFFFFFFFu;
    for (uint32_t index = 0; index < queueFamilies.size(); ++index) {
        if ((queueFamilies[index].queueFlags & vk::QueueFlagBits::eGraphics) != vk::QueueFlagBits{}
            && physicalDevice.getSurfaceSupportKHR(index, *surface)) {
            queueIndex = index;
            break;
        }
    }
    if (queueIndex == 0xFFFFFFFFu) {
        throw std::runtime_error("no queue family that can both draw and present");
    }

    /* Only the two Vulkan 1.3 features the engine actually uses are requested,
     * so the engine also works on drivers that lack exotic extensions.
     *
     * Every structure of the chain is created from an empty brace list: the
     * vulkan.hpp wrappers give every member a default member initialiser, so
     * that yields a fully zeroed structure *and* the correct sType.  (Writing
     * `{ {} }` instead would be a bug: the outer braces are the aggregate
     * initialiser list, so the inner one would initialise the first member -
     * the sType - which would then read VK_STRUCTURE_TYPE_APPLICATION_INFO.)
     *
     * The chain is linked by hand rather than through vk::StructureChain; the
     * result is the same pNext chain, but it is obvious at a glance which
     * structure points where. */
    vk::PhysicalDeviceVulkan13Features features13{};
    features13.synchronization2 = VK_TRUE;
    features13.dynamicRendering = VK_TRUE;
    vk::PhysicalDeviceFeatures2 features2{};
    features2.pNext = &features13;

    float priority = 1.0f;
    vk::DeviceQueueCreateInfo queueInfo{
        .queueFamilyIndex = queueIndex, .queueCount = 1, .pQueuePriorities = &priority };
    std::vector<const char *> deviceExtensions = requiredDeviceExtensions();
    vk::DeviceCreateInfo createInfo{
        .pNext = &features2,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueInfo,
        .enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size()),
        .ppEnabledExtensionNames = deviceExtensions.data() };

    device = vk::raii::Device(physicalDevice, createInfo);
    queue = vk::raii::Queue(device, queueIndex, 0);
}

/* ---- swapchain --------------------------------------------------------- */

void VKGraphics::createSwapChain() {
    vk::SurfaceCapabilitiesKHR capabilities = physicalDevice.getSurfaceCapabilitiesKHR(*surface);

    /* Extent: the surface size when the driver knows it (0,0 means "choose with
     * the window"), clamped to the supported range. */
    if (capabilities.currentExtent.width != 0xFFFFFFFFu) {
        swapChainExtent = capabilities.currentExtent;
    } else {
        int width = options.width, height = options.height;
        glfwGetFramebufferSize(window, &width, &height);
        width = std::clamp(width, static_cast<int>(capabilities.minImageExtent.width),
                           static_cast<int>(capabilities.maxImageExtent.width));
        height = std::clamp(height, static_cast<int>(capabilities.minImageExtent.height),
                            static_cast<int>(capabilities.maxImageExtent.height));
        swapChainExtent = vk::Extent2D{ static_cast<uint32_t>(width), static_cast<uint32_t>(height) };
    }

    uint32_t imageCount = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0 && imageCount > capabilities.maxImageCount) {
        imageCount = capabilities.maxImageCount;
    }

    auto formats = physicalDevice.getSurfaceFormatsKHR(*surface);
    if (formats.empty()) {
        throw std::runtime_error("the surface offers no pixel format");
    }
    /* Prefer an ordinary 8 bit per channel format: a screenshot copies the frame
     * buffer out four bytes at a time, and a 10 bit packed format would not
     * survive being written to a PNG unchanged.
     *
     * The engine's textures are created in whatever colour space this attachment
     * turns out to be (see textureFormat below and createTexture): sampling turns
     * the texture bytes into linear colours only for an sRGB texture, and storing
     * encodes again only for an sRGB attachment; the two have to agree or every
     * colour would come out of the window the wrong brightness.  With matching
     * formats the round trip is exact for a sprite that is drawn unchanged, and
     * with the sRGB pair blending happens in linear light, which is what the
     * human eye expects. */
    static const vk::Format wanted[] = { vk::Format::eB8G8R8A8Srgb, vk::Format::eR8G8B8A8Srgb,
                                         vk::Format::eB8G8R8A8Unorm, vk::Format::eR8G8B8A8Unorm };
    swapChainSurfaceFormat = formats[0];
    bool formatChosen = false;
    for (vk::Format candidate : wanted) {
        for (const auto &format : formats) {
            if (format.format == candidate) {
                swapChainSurfaceFormat = format;
                formatChosen = true;
                break;
            }
        }
        if (formatChosen) {
            break;
        }
    }
    /* The byte order of the frame buffer decides what a screenshot has to do
     * with the texels it copies out, so it is worth seeing in the log. */
    Util::Log(2, "swapchain pixel format %s in colour space %s",
              vk::to_string(swapChainSurfaceFormat.format).c_str(),
              vk::to_string(swapChainSurfaceFormat.colorSpace).c_str());
    if (!formatChosen) {
        Util::Log(1, "the surface offers no 8 bit per channel format; a screenshot of "
                     "this frame buffer may not round trip unchanged");
    }

    /* Pair the texture format with the colour attachment just chosen.  The
     * pairing is about the colour space, not the byte order: textures keep the
     * R8G8B8A8 order their CPU bitmaps are in (the component order of the frame
     * buffer is sorted out when a screenshot copies the pixels out), and what
     * has to match is whether storing a colour encodes it the way sampling
     * decodes it.  The two cases:
     *   - sRGB frame buffer: sRGB textures.  Sampling decodes the stored bytes
     *     to linear colours, blending happens there, and storing encodes back,
     *     so an unchanged sprite round trips exactly.
     *   - unorm frame buffer: unorm textures.  Nothing encodes or decodes, so
     *     the round trip is exact the other way too; with an sRGB texture
     *     against this frame buffer every colour would land the wrong
     *     brightness (the darkening the comment above describes). */
    textureFormat = vk::Format::eR8G8B8A8Unorm;
    switch (swapChainSurfaceFormat.format) {
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eA8B8G8R8SrgbPack32:
    case vk::Format::eB8G8R8Srgb:
    case vk::Format::eR8G8B8Srgb:
        textureFormat = vk::Format::eR8G8B8A8Srgb;
        break;
    default:
        textureFormat = vk::Format::eR8G8B8A8Unorm;
        break;
    }
    Util::Log(2, "sprite textures created in %s, paired with the frame buffer",
              vk::to_string(textureFormat).c_str());

    auto presentModes = physicalDevice.getSurfacePresentModesKHR(*surface);
    vk::PresentModeKHR presentMode = vk::PresentModeKHR::eFifo;
    for (const auto &mode : presentModes) {
        if (mode == vk::PresentModeKHR::eFifo) {
            presentMode = mode;  // vsync: no tearing, and the frame cap is enough
            break;
        }
    }

    vk::SwapchainCreateInfoKHR createInfo{
        .surface = *surface,
        .minImageCount = imageCount,
        .imageFormat = swapChainSurfaceFormat.format,
        .imageColorSpace = swapChainSurfaceFormat.colorSpace,
        .imageExtent = swapChainExtent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
        .imageSharingMode = vk::SharingMode::eExclusive,
        .preTransform = capabilities.currentTransform,
        .compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eOpaque,
        .presentMode = presentMode,
        .clipped = true };

    swapChain = vk::raii::SwapchainKHR(device, createInfo);
    swapChainImages = swapChain.getImages();  // owned by the swapchain
}

void VKGraphics::createImageViews() {
    swapChainImageViews.clear();
    vk::ImageViewCreateInfo createInfo{
        .viewType = vk::ImageViewType::e2D,
        .format = swapChainSurfaceFormat.format,
        .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 } };
    for (vk::Image image : swapChainImages) {
        createInfo.image = image;
        swapChainImageViews.emplace_back(device, createInfo);
    }
}

vk::Format VKGraphics::findDepthFormat() {
    const vk::Format candidates[] = { vk::Format::eD32Sfloat, vk::Format::eD32SfloatS8Uint,
                                      vk::Format::eD24UnormS8Uint };
    for (vk::Format format : candidates) {
        vk::FormatProperties properties = physicalDevice.getFormatProperties(format);
        if ((properties.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment)
            == vk::FormatFeatureFlagBits::eDepthStencilAttachment) {
            return format;
        }
    }
    throw std::runtime_error("no depth buffer format supported");
}

/* The stencil variants of the depth formats are accepted by findDepthFormat()
 * because a device that only offers D24UnormS8Uint is a device this engine can
 * draw on, and the stencil that comes with them is simply not used: the image view
 * names the depth aspect only, no pipeline here has a stencil test, and
 * clearValue.stencil = 0 in recordCommandBuffer is what keeps the depth clear from
 * leaving anything else behind. */

void VKGraphics::createDepthResources() {
    depthFormat = findDepthFormat();
    vk::FormatProperties properties = physicalDevice.getFormatProperties(depthFormat);
    if ((properties.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage)
        == vk::FormatFeatureFlagBits::eSampledImage) {
        /* Some drivers let a depth image also be sampled; the engine never does,
         * but the usage bit does not hurt and it keeps the image usable for
         * debugging. */
    }

    vk::ImageCreateInfo imageInfo{
        .imageType = vk::ImageType::e2D,
        .format = depthFormat,
        .extent = { swapChainExtent.width, swapChainExtent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eDepthStencilAttachment,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined };
    depthImage = vk::raii::Image(device, imageInfo);

    vk::MemoryRequirements requirements = depthImage.getMemoryRequirements();
    vk::MemoryAllocateInfo allocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = findMemoryType(requirements.memoryTypeBits,
                                          vk::MemoryPropertyFlagBits::eDeviceLocal) };
    depthImageMemory = vk::raii::DeviceMemory(device, allocateInfo);
    depthImage.bindMemory(depthImageMemory, 0);

    depthImageView = createImageView(*depthImage, depthFormat, vk::ImageAspectFlagBits::eDepth);
}

uint32_t VKGraphics::findMemoryType(uint32_t typeFilter, vk::MemoryPropertyFlags properties) {
    vk::PhysicalDeviceMemoryProperties memory = physicalDevice.getMemoryProperties();
    for (uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
        if ((typeFilter & (1u << index)) != 0
            && (memory.memoryTypes[index].propertyFlags & properties) == properties) {
            return index;
        }
    }
    throw std::runtime_error("no memory type with the requested properties");
}

void VKGraphics::createBuffer(vk::DeviceSize size, vk::BufferUsageFlags usage,
                              vk::MemoryPropertyFlags properties,
                              vk::raii::Buffer &buffer, vk::raii::DeviceMemory &memory) {
    vk::BufferCreateInfo createInfo{
        .size = std::max<vk::DeviceSize>(size, 16),  // a zero sized buffer is invalid
        .usage = usage,
        .sharingMode = vk::SharingMode::eExclusive };
    buffer = vk::raii::Buffer(device, createInfo);

    vk::MemoryRequirements requirements = buffer.getMemoryRequirements();
    vk::MemoryAllocateInfo allocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = findMemoryType(requirements.memoryTypeBits, properties) };
    memory = vk::raii::DeviceMemory(device, allocateInfo);
    buffer.bindMemory(memory, 0);
}

vk::raii::ImageView VKGraphics::createImageView(vk::Image image, vk::Format format,
                                                vk::ImageAspectFlags aspects) {
    vk::ImageViewCreateInfo createInfo{
        .image = image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = { aspects, 0, 1, 0, 1 } };
    return vk::raii::ImageView(device, createInfo);
}

vk::raii::ShaderModule VKGraphics::createShaderModule(const std::vector<char> &code) {
    vk::ShaderModuleCreateInfo createInfo{
        .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t *>(code.data()) };
    return vk::raii::ShaderModule(device, createInfo);
}

/* ---- render resources --------------------------------------------------- */

/* Loads a compiled shader next to the executable (see the CMake rule that runs
 * glslangValidator).  Both "shaders/sprite.vert.spv" and a bare file name are
 * accepted, and the letter case of the path does not have to match. */
static std::vector<char> loadShaderModuleCode(const std::string &name) {
    const char *candidates[] = { "shaders/", "" };
    for (const char *prefix : candidates) {
        std::string path = std::string(prefix) + name;
        if (Util::FileExists(Util::ResolvePath(path))) {
            return Util::ReadFile(Util::ResolvePath(path));
        }
    }
    throw std::runtime_error("shader not found: " + name);
}

void VKGraphics::createDescriptorSetLayout() {
    /* binding 0: the uniform buffer with the two projection matrices.
     * binding 1: the texture of the sprite that is about to be drawn.
     * Both are read in the vertex or fragment stage only, never both. */
    std::array<vk::DescriptorSetLayoutBinding, 2> bindings = {
        vk::DescriptorSetLayoutBinding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment },
        vk::DescriptorSetLayoutBinding{
            .binding = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment },
    };
    vk::DescriptorSetLayoutCreateInfo createInfo{
        .bindingCount = static_cast<uint32_t>(bindings.size()), .pBindings = bindings.data() };
    descriptorSetLayout = vk::raii::DescriptorSetLayout(device, createInfo);
}

void VKGraphics::createPipelines() {
    auto bindingDesc = Vertex::getBindingDescription();
    auto attributeDesc = Vertex::getAttributeDescriptions();

    vk::PipelineVertexInputStateCreateInfo vertexInput{
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &bindingDesc,
        .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributeDesc.size()),
        .pVertexAttributeDescriptions = attributeDesc.data() };
    vk::PipelineInputAssemblyStateCreateInfo inputAssembly{
        .topology = vk::PrimitiveTopology::eTriangleList, .primitiveRestartEnable = false };
    /* One viewport and one scissor rectangle, both set dynamically per frame
     * (the frame buffer size is not known when the pipeline is built). */
    vk::PipelineViewportStateCreateInfo viewportState{ .viewportCount = 1, .scissorCount = 1 };
    /* Back face culling is off on purpose.  Camera::ProjMatrix mirrors y (Vulkan's
     * NDC y points down while the world has +Y up), which reverses the winding of
     * everything the 3D pipeline draws, and a billboard is meant to be seen from
     * whichever side faces the camera anyway. */
    vk::PipelineRasterizationStateCreateInfo rasterizer{
        .depthClampEnable = false,
        .rasterizerDiscardEnable = false,
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .depthBiasEnable = false,
        .lineWidth = 1.0f };
    vk::PipelineMultisampleStateCreateInfo multisampling{
        .rasterizationSamples = vk::SampleCountFlagBits::e1, .sampleShadingEnable = false };
    vk::PipelineDepthStencilStateCreateInfo depthOn{
        .depthTestEnable = true,
        .depthWriteEnable = true,
        .depthCompareOp = vk::CompareOp::eLess,
        .depthBoundsTestEnable = false,
        .stencilTestEnable = false };
    vk::PipelineDepthStencilStateCreateInfo depthOff{
        .depthTestEnable = false,
        .depthWriteEnable = false,   // 2D sprites never touch the depth buffer,
        .depthCompareOp = vk::CompareOp::eAlways,   // which is what keeps them in
        .depthBoundsTestEnable = false,             // front of the 3D world.
        .stencilTestEnable = false };

    std::array<vk::DynamicState, 2> dynamicStates = { vk::DynamicState::eViewport,
                                                      vk::DynamicState::eScissor };
    vk::PipelineDynamicStateCreateInfo dynamicState{
        .dynamicStateCount = static_cast<uint32_t>(dynamicStates.size()),
        .pDynamicStates = dynamicStates.data() };

    vk::PipelineShaderStageCreateInfo stages[2] = {
        { .stage = vk::ShaderStageFlagBits::eVertex, .module = vertexModule, .pName = "main" },
        { .stage = vk::ShaderStageFlagBits::eFragment, .module = fragmentModule, .pName = "main" },
    };

    pipelines.clear();
    for (int family = 0; family < PG_PIPELINE_COUNT; ++family) {
        const bool is3D = (family == PG_PIPELINE_3D);
        for (int blend = 0; blend < BLEND_MODE_COUNT; ++blend) {
            const BlendState &state = blendStates[blend];
            vk::PipelineColorBlendAttachmentState attachment{
                .blendEnable = true,
                .srcColorBlendFactor = state.srcColor,
                .dstColorBlendFactor = state.dstColor,
                .colorBlendOp = state.colorOp,
                .srcAlphaBlendFactor = vk::BlendFactor::eOne,
                .dstAlphaBlendFactor = vk::BlendFactor::eZero,
                .alphaBlendOp = vk::BlendOp::eAdd,
                .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG
                                | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA };
            vk::PipelineColorBlendStateCreateInfo blending{
                .logicOpEnable = false, .logicOp = vk::LogicOp::eCopy,
                .attachmentCount = 1, .pAttachments = &attachment };

            /* Dynamic rendering: a pipeline says which attachments it will be
             * rendered into instead of pointing at a render pass object. */
            vk::PipelineRenderingCreateInfo rendering{
                .colorAttachmentCount = 1,
                .pColorAttachmentFormats = &swapChainSurfaceFormat.format,
                .depthAttachmentFormat = depthFormat };

            vk::GraphicsPipelineCreateInfo createInfo{
                .stageCount = 2,
                .pStages = stages,
                .pVertexInputState = &vertexInput,
                .pInputAssemblyState = &inputAssembly,
                .pViewportState = &viewportState,
                .pRasterizationState = &rasterizer,
                .pMultisampleState = &multisampling,
                .pDepthStencilState = is3D ? &depthOn : &depthOff,
                .pColorBlendState = &blending,
                .pDynamicState = &dynamicState,
                .layout = pipelineLayout,
                .renderPass = nullptr,
                .subpass = 0,
                .basePipelineHandle = nullptr,
                .basePipelineIndex = -1 };

            vk::StructureChain<vk::GraphicsPipelineCreateInfo, vk::PipelineRenderingCreateInfo> chain = {
                createInfo, rendering };
            pipelines.push_back(vk::raii::Pipeline(
                device, nullptr, chain.template get<vk::GraphicsPipelineCreateInfo>()));
        }
    }
}

void VKGraphics::createRenderResources() {
    vertexModule = createShaderModule(loadShaderModuleCode("sprite.vert.spv"));
    fragmentModule = createShaderModule(loadShaderModuleCode("sprite.frag.spv"));

    vk::PipelineLayoutCreateInfo layoutInfo{
        .setLayoutCount = 1, .pSetLayouts = &*descriptorSetLayout,
        .pushConstantRangeCount = 0 };
    pipelineLayout = vk::raii::PipelineLayout(device, layoutInfo);

    createPipelines();

    /* One sampler for every texture: sprites are axis aligned quads whose texture
     * coordinates stay inside 0..1, so clamping is the right addressing mode
     * (repeat would bleed the opposite edge of the picture into the sprite). */
    vk::SamplerCreateInfo samplerInfo{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,  // textures have one mip level
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .mipLodBias = 0.0f,
        .anisotropyEnable = false,
        .maxAnisotropy = 1.0f,
        .compareEnable = false,
        .compareOp = vk::CompareOp::eAlways,
        .minLod = 0.0f,
        .maxLod = VK_LOD_CLAMP_NONE };
    textureSampler = vk::raii::Sampler(device, samplerInfo);

    createIndexBuffer();
    createUniformBuffers();
    for (size_t slot = 0; slot < PG_MAX_FRAMES_IN_FLIGHT; ++slot) {
        createVertexBuffer(slot, 64);
    }
    createDefaultTexture();
}

void VKGraphics::createIndexBuffer() {
    const std::vector<uint16_t> &indices = SpriteBase::SharedIndices();
    vk::DeviceSize size = indices.size() * sizeof(uint16_t);
    createBuffer(size, vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eIndexBuffer,
                 vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
                 indexBuffer, indexBufferMemory);
    void *mapped = indexBufferMemory.mapMemory(0, size);
    std::memcpy(mapped, indices.data(), static_cast<size_t>(size));
    indexBufferMemory.unmapMemory();
}

void VKGraphics::createVertexBuffer(size_t slot, size_t spriteCapacity) {
    /* Host visible and mapped: the engine rewrites the whole vertex buffer every
     * frame (a sprite bakes its own placement into its four vertices), and with
     * PG_MAX_FRAMES_IN_FLIGHT slots each slot owns a buffer of its own so that
     * refilling one slot never disturbs the frame drawn through the other.
     *
     * A buffer that is still mapped is not how a scene gets bigger.  The two
     * lines below hand this slot's buffer and the memory bound to it over to the
     * new ones, and vkFreeMemory does not accept memory somebody is still looking
     * at (VUID-vkFreeMemory-mapCount-02432), so the mapping of the frame two
     * frames ago has to be given back before its storage goes.  Every other path
     * that releases mapped storage here does exactly that - releaseUploadStaging()
     * and the tear down in Shutdown() - and only this growth path had forgotten,
     * which nothing notices until a scene has more sprites than the 64 the first
     * buffer is sized for. */
    if (vertexBuffersMapped[slot] != nullptr) {
        vertexBuffersMemory[slot].unmapMemory();
        vertexBuffersMapped[slot] = nullptr;
    }

    vk::DeviceSize size = static_cast<vk::DeviceSize>(spriteCapacity) * 4 * sizeof(Vertex);
    createBuffer(size, vk::BufferUsageFlagBits::eVertexBuffer,
                 vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
                 vertexBuffers[slot], vertexBuffersMemory[slot]);
    vertexBuffersMapped[slot] = vertexBuffersMemory[slot].mapMemory(0, size);
    vertexCapacityBytes[slot] = static_cast<size_t>(size);
}

void VKGraphics::createUniformBuffers() {
    /* minUniformBufferOffsetAlignment says how the two slices of one buffer must
     * be aligned, so that the two descriptor sets of a frame may point into the
     * same buffer at different offsets.  The slice size is therefore the size of
     * one UniformBufferObject rounded *up* to that alignment - the alignment
     * itself must stay the device's value, or the offsets stop being multiples
     * of it. */
    vk::PhysicalDeviceLimits limits = physicalDevice.getProperties().limits;
    uboAlignment = std::max<vk::DeviceSize>(limits.minUniformBufferOffsetAlignment, 1);
    uboSliceSize = roundUp(sizeof(UniformBufferObject), uboAlignment);

    for (size_t slot = 0; slot < PG_MAX_FRAMES_IN_FLIGHT; ++slot) {
        vk::DeviceSize size = uboSliceSize * PG_PIPELINE_COUNT;
        createBuffer(size, vk::BufferUsageFlagBits::eUniformBuffer,
                     vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
                     uniformBuffers[slot], uniformBuffersMemory[slot]);
        uniformBuffersMapped[slot] = uniformBuffersMemory[slot].mapMemory(0, size);
    }
}

/* Staging buffer for a grab that has not been submitted yet.
 *
 * A submitted grab never lives here: SubmitFrame() moves it to
 * captureBuffer/captureMemory, so the buffer in this member is either idle or
 * referenced by a command buffer that has not been submitted yet (recording a
 * second copy into it is fine, the copy simply overwrites the old one).  That
 * is what makes it safe to rebuild it here at any point between frames, which
 * is exactly when a window resize lands. */
void VKGraphics::createReadbackBuffer() {
    vk::DeviceSize size = static_cast<vk::DeviceSize>(swapChainExtent.width) * swapChainExtent.height * 4;
    if (readbackCapacity == static_cast<size_t>(size) && static_cast<vk::Buffer>(readbackBuffer) != nullptr) {
        return;  // already big enough
    }
    readbackBuffer = vk::raii::Buffer{ nullptr };
    readbackMemory = vk::raii::DeviceMemory{ nullptr };
    createBuffer(size, vk::BufferUsageFlagBits::eTransferDst,
                 vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
                 readbackBuffer, readbackMemory);
    readbackCapacity = static_cast<size_t>(size);
}

/* A single use command buffer, already begun.
 *
 * Texture uploads are between frames work, and each one gets a command buffer of
 * its own so that it can go on the queue with a fence of its own instead of
 * riding along with a frame (see uploadBitmapToImage).  The caller must not
 * destroy what it gets back when the submit returns: vkFreeCommandBuffers on a
 * buffer that is still executing is forbidden
 * (VUID-vkFreeCommandBuffers-pCommandBuffers-00047), and a one time submit is
 * still executing until its fence has signalled.  So the buffer travels with the
 * upload into uploadCommands[], beside the staging buffer it reads and the fence
 * that says when both are free again, and is dropped once that fence has been
 * waited for. */
vk::raii::CommandBuffer VKGraphics::beginTemporaryCommands() {
    vk::CommandBufferAllocateInfo allocateInfo{
        .commandPool = commandPool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1 };
    std::vector<vk::raii::CommandBuffer> allocated = device.allocateCommandBuffers(allocateInfo);
    vk::raii::CommandBuffer buffer = std::move(allocated.front());
    buffer.begin(vk::CommandBufferBeginInfo{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit });
    return buffer;
}

/* Takes one upload slot's staging buffer away.
 *
 * The mapping goes before the memory it points into (vkFreeMemory on memory that
 * is still mapped is not how storage is handed back), and the buffer before the
 * memory bound to it (VUID-vkFreeMemory-memoryObjectBound00929). */
void VKGraphics::releaseUploadStaging(uint32_t slot) {
    if (uploadStagingMapped[slot] != nullptr) {
        if (static_cast<vk::DeviceMemory>(uploadStagingMemory[slot]) != nullptr) {
            uploadStagingMemory[slot].unmapMemory();
        }
        uploadStagingMapped[slot] = nullptr;
    }
    uploadStaging[slot] = vk::raii::Buffer{ nullptr };
    uploadStagingMemory[slot] = vk::raii::DeviceMemory{ nullptr };
    uploadStagingCapacity[slot] = 0;
}

/* Carries a bitmap's texels to the GPU.
 *
 * One command buffer does everything the picture needs - the new image is turned
 * into a transfer destination, the texels are copied in, and the image is turned
 * into a texture the shaders may read - and it goes on the queue together with a
 * fence that belongs to it alone.  Nothing waits for the GPU on the way here: the
 * queue runs what it is handed in the order it is handed it, and a frame is always
 * submitted after the uploads its script did between frames, so a sprite samples
 * its own texels only after the copy that brought them has finished.  Waiting for
 * the device after every submit, which is what this used to do, costs a round trip
 * to the GPU per texture and turns a scene that loads thirty pictures into a slide
 * show.
 *
 * What does have to be waited for is the *staging* buffer: this slot's storage is
 * also the one an upload two turns ago used, and its texels may still be on their
 * way.  That upload's fence is waited for first, which is also what says its
 * command buffer has finished and may be replaced. */
bool VKGraphics::uploadBitmapToImage(const void *pixels, vk::DeviceSize size, vk::Image image,
                                     uint32_t width, uint32_t height) {
    const uint32_t slot = uploadSlot;
    uploadSlot = (uploadSlot + 1) % PG_MAX_FRAMES_IN_FLIGHT;

    try {
        if (uploadPending[slot]) {
            std::array<vk::Fence, 1> armed = { *uploadFences[slot] };
            static_cast<void>(device.waitForFences(armed, vk::True,
                                                   std::numeric_limits<uint64_t>::max()));
            device.resetFences(armed);
            uploadPending[slot] = false;
        }
        /* Its fence has been waited for, so this slot's command buffer is no
         * longer executing and may go; freeing it here rather than at the next
         * upload keeps one command buffer per in flight upload and not two. */
        uploadCommands[slot] = vk::raii::CommandBuffer{ nullptr };

        if (uploadStagingCapacity[slot] < size) {
            releaseUploadStaging(slot);   // too small: the fence above says nothing
                                           // still reads it, so it may go now
            createBuffer(size, vk::BufferUsageFlagBits::eTransferSrc,
                         vk::MemoryPropertyFlagBits::eHostVisible
                             | vk::MemoryPropertyFlagBits::eHostCoherent,
                         uploadStaging[slot], uploadStagingMemory[slot]);
            uploadStagingMapped[slot] = uploadStagingMemory[slot].mapMemory(0, size);
            uploadStagingCapacity[slot] = size;
            Util::Log(2, "texture upload: staging buffer %u grown to %llu bytes", slot,
                      static_cast<unsigned long long>(size));
        }
        std::memcpy(uploadStagingMapped[slot], pixels, static_cast<size_t>(size));

        /* The layout steps ride along with the copy instead of each getting their
         * own submit: within one command buffer the barriers order the copy against
         * what comes before and after it, and the queue puts the whole buffer - the
         * copy included - after everything submitted earlier. */
        vk::raii::CommandBuffer commandBuffer = beginTemporaryCommands();
        auto barrier = [&](vk::ImageLayout oldLayout, vk::ImageLayout newLayout,
                           vk::AccessFlags2 srcAccess, vk::AccessFlags2 dstAccess,
                           vk::PipelineStageFlags2 srcStages, vk::PipelineStageFlags2 dstStages) {
            vk::ImageMemoryBarrier2 imageBarrier{
                .srcStageMask = srcStages,
                .srcAccessMask = srcAccess,
                .dstStageMask = dstStages,
                .dstAccessMask = dstAccess,
                .oldLayout = oldLayout,
                .newLayout = newLayout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 } };
            vk::DependencyInfo dependency{
                .dependencyFlags = vk::DependencyFlagBits::eByRegion,
                .imageMemoryBarrierCount = 1,
                .pImageMemoryBarriers = &imageBarrier };
            commandBuffer.pipelineBarrier2(dependency);
        };

        barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                vk::AccessFlags2{}, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eTopOfPipe, vk::PipelineStageFlagBits2::eTransfer);
        vk::BufferImageCopy region{
            .imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
            .imageExtent = { width, height, 1 } };
        commandBuffer.copyBufferToImage(*uploadStaging[slot], image,
                                        vk::ImageLayout::eTransferDstOptimal,
                                        std::array<vk::BufferImageCopy, 1>{ region });
        barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::AccessFlagBits2::eTransferWrite, vk::AccessFlagBits2::eShaderRead,
                vk::PipelineStageFlagBits2::eTransfer, vk::PipelineStageFlagBits2::eFragmentShader);
        commandBuffer.end();

        if (static_cast<vk::Fence>(uploadFences[slot]) == nullptr) {
            /* Created on first use: a run that never loads a picture never makes
             * one, and the first upload happens while the engine is still being
             * built (the 1x1 default texture). */
            uploadFences[slot] = vk::raii::Fence(device, vk::FenceCreateInfo{});
        }
        uploadCommands[slot] = std::move(commandBuffer);

        vk::CommandBuffer raw = *uploadCommands[slot];
        vk::SubmitInfo submitInfo{ .commandBufferCount = 1, .pCommandBuffers = &raw };
        vk::Fence fence = *uploadFences[slot];
        queue.submit(submitInfo, fence);
        uploadPending[slot] = true;
        Util::Log(3, "texture upload: %ux%u on upload slot %u (no wait)", width, height, slot);
    } catch (const std::exception &exc) {
        Util::Log(0, "could not upload a %ux%u texture: %s", width, height, exc.what());
        /* A staging buffer that could not be made, or a queue that refused the
         * submit, is not something the next frame can draw around: the texture
         * stays blank, and the fault ends the run through ShouldQuit() before
         * anything is left waiting for a signal nothing will send. */
        renderFault = true;
        return false;
    }
    return true;
}

/* Waits the uploads that are still on the queue and takes their fences back.
 *
 * An upload is submitted between two frames, which is after the submit whose
 * fence the release queue is waiting for (see RetireTexture), so a frame fence
 * never covers an upload: waiting it does not say that the texels an upload is
 * still copying have arrived.  Everything that *destroys* an image the upload
 * filled has to call this first - drainRetiredResources() and
 * releaseVulkanObjects() - and it is also what a submit that has to be waited for
 * right away (finishCapture, the resize path) leans on through device.waitIdle().
 *
 * In the ordinary case nothing is pending and this does not cost a thing. */
void VKGraphics::waitForUploads() {
    if (static_cast<vk::Device>(device) == nullptr) {
        return;  // no device: there is nothing to wait for, and nothing alive
    }
    for (uint32_t slot = 0; slot < PG_MAX_FRAMES_IN_FLIGHT; ++slot) {
        if (!uploadPending[slot]) {
            continue;
        }
        try {
            std::array<vk::Fence, 1> armed = { *uploadFences[slot] };
            static_cast<void>(device.waitForFences(armed, vk::True,
                                                   std::numeric_limits<uint64_t>::max()));
            device.resetFences(armed);
        } catch (const std::exception &exc) {
            Util::Log(0, "waiting a texture upload failed: %s", exc.what());
            renderFault = true;
        }
        uploadPending[slot] = false;
        /* Not executing any more, so it may go - and it must go before the command
         * pool it was allocated from, which is one of the reasons this is a
         * function and not a loop inside uploadBitmapToImage. */
        uploadCommands[slot] = vk::raii::CommandBuffer{ nullptr };
    }
}

int VKGraphics::CreateTexture(const Bitmap &bitmap, GPUTexture &out) {
    const uint32_t width = std::max<uint32_t>(1, static_cast<uint32_t>(bitmap.GetWidth()));
    const uint32_t height = std::max<uint32_t>(1, static_cast<uint32_t>(bitmap.GetHeight()));
    const vk::DeviceSize size = static_cast<vk::DeviceSize>(width) * height * 4;

    /* The biggest texture this device can hold is read once, at pickPhysicalDevice,
     * because the answer to asking for more is a vkCreateImage that fails and
     * throws from inside whoever happened to want the texture - which is not a
     * thing a game can react to.  Refusing here leaves the sprite on the texture it
     * already has and names, in the engine's own words, what was asked for and what
     * the device allows. */
    if (width > maxTextureSize || height > maxTextureSize) {
        Util::Log(1, "a %ux%u picture does not fit the %u texels this device allows on a "
                     "side: no texture made from it", width, height,
                  static_cast<unsigned>(maxTextureSize));
        return PG_ERR_OUT_OF_MEMORY;
    }

    /* An empty Bitmap is shown as one texel of one colour, which keeps the sprite
     * a pixel instead of failing: `blank` gives those texels a value, because the
     * staging buffer's storage is uninitialised and a 0x0 bitmap used to leave
     * everything past the first texel to whatever the allocator had there. */
    const char *pixels = bitmap.GetData();
    std::vector<unsigned char> blank;
    if (pixels == nullptr || bitmap.IsEmpty()) {
        blank.assign(static_cast<size_t>(size), 0);
        static const unsigned char white[4] = { 255, 255, 255, 255 };
        for (size_t i = 0; i + 3 < blank.size(); i += 4) {
            std::memcpy(&blank[i], white, sizeof(white));
        }
        pixels = reinterpret_cast<const char *>(blank.data());
    } else if (!bitmap.IsValid()) {
        /* A Bitmap whose data does not match its size cannot be uploaded without
         * reading past it; say which one this is instead of copying blind. */
        Util::Log(1, "bitmap %ux%u carries %zu bytes: uploading it as one texel",
                  width, height, bitmap.GetCharSize());
        blank.assign(static_cast<size_t>(size), 0);
        pixels = reinterpret_cast<const char *>(blank.data());
    }

    vk::ImageCreateInfo imageInfo{
        .imageType = vk::ImageType::e2D,
        /* The colour space this run's frame buffer stores (see createSwapChain);
         * sampling a texel has to hand the shader the colour the CPU bitmap
         * meant, and that only round trips when the texture is paired with the
         * attachment it is blended into. */
        .format = textureFormat,
        .extent = { width, height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined };
    GPUTexture created;
    try {
        created.image = vk::raii::Image(device, imageInfo);
        created.width = static_cast<int>(width);
        created.height = static_cast<int>(height);

        vk::MemoryRequirements requirements = created.image.getMemoryRequirements();
        vk::MemoryAllocateInfo allocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = findMemoryType(requirements.memoryTypeBits,
                                              vk::MemoryPropertyFlagBits::eDeviceLocal) };
        created.memory = vk::raii::DeviceMemory(device, allocateInfo);
        created.image.bindMemory(created.memory, 0);

        /* One submit, no wait: see uploadBitmapToImage.  A failure is already logged
         * there and has marked the fault; the texture is handed out anyway, blank and
         * valid, because a sprite with a blank picture is a game that keeps running
         * and a half built texture the engine throws away is a sprite that shows
         * nothing while the run carries on as if nothing had happened. */
        static_cast<void>(uploadBitmapToImage(pixels, size, *created.image, width, height));

        created.view = createImageView(*created.image, textureFormat,
                                       vk::ImageAspectFlagBits::eColor);
    } catch (const std::exception &exc) {
        /* Everything made above is an raii handle, so unwinding hands the image, its
         * memory and any view back to the device; the half made texture needs nothing
         * from here.  The size check at the top is what normally keeps a create from
         * failing at all - this is the part that cannot be predicted, a device that
         * has run out of memory, and the answer is the same as it is for a picture
         * that was too big: say which one it was, and leave the sprite on the texture
         * it already had. */
        Util::Log(1, "could not make a %ux%u texture: %s", width, height, exc.what());
        return PG_ERR_OUT_OF_MEMORY;
    }

    out = std::move(created);
    return PG_ERR_OK;
}

void VKGraphics::createDefaultTexture() {
    /* Sprites that have no bitmap of their own (yet) sample this texel, so that
     * the engine never has to special case a null descriptor. */
    Bitmap one;
    one.Resize(1, 1);
    one.Fill(255, 255, 255, 255);
    if (CreateTexture(one, defaultTexture) != PG_ERR_OK) {
        throw std::runtime_error("could not create the default texture");
    }
}

void VKGraphics::RetireTexture(GPUTexture &texture) {
    if (!texture.valid() && static_cast<vk::Image>(texture.image) == nullptr) {
        return;
    }
    if (static_cast<vk::Device>(device) == nullptr) {
        return;  // the device is gone: the raii destructor will clean up
    }
    /* A texture is not destroyed where it is dropped.  The frame that was drawn
     * with it is only known to be finished once the fence of the frame slot it
     * was submitted through has passed, and the release queue of that slot is the
     * one NewFrame() drains right after waiting that fence (see
     * drainRetiredResources()).
     *
     * The slot being prepared is *not* that slot.  A script runs before the
     * engine prepares its frame (PStart in PGSS.cpp: PumpEvents, main(),
     * NewFrame, SubmitFrame), so by the time a sprite reloads its picture or is
     * deleted, SubmitFrame() of the previous frame has already moved frameIndex
     * on: CurrentFrameSlot() is the slot of a frame that has not been submitted
     * yet, while the work that still samples this texture belongs to the slot
     * used by the last submit - one slot back.  Parking the texture in the slot
     * of that frame is what makes the destruction wait for it. */
    size_t slot = (CurrentFrameSlot() + PG_MAX_FRAMES_IN_FLIGHT - 1)
                  % PG_MAX_FRAMES_IN_FLIGHT;
    if (slot >= retiredTextures.size()) {
        retiredTextures.resize(slot + 1);
    }
    retiredTextures[slot].push_back(std::move(texture));
    texture = GPUTexture{ nullptr };
    Util::Log(3, "texture retired into the release queue of frame slot %zu "
                 "(the last frame was submitted through it)", slot);
}

void VKGraphics::drainRetiredResources() {
    if (frameIndex >= retiredTextures.size()) {
        return;
    }
    if (retiredTextures[frameIndex].empty()) {
        return;
    }
    /* The textures parked here were dropped by the frame that was submitted
     * through this slot - RetireTexture() puts them there precisely because it
     * is - and the caller (NewFrame) has just waited for this slot's fence, which
     * that submit armed.  Nothing that samples these textures is running any
     * more, so the images, their memory and the descriptor sets that referenced
     * them may go now.
     *
     * One thing the frame fence does not cover: a texture that was *uploaded*
     * after that submit, between two frames, and retired again before this one -
     * a sprite whose picture was replaced twice.  Its copy is queue work that the
     * waited fence says nothing about, so the uploads are waited for separately
     * before any image is destroyed (see waitForUploads()). */
    waitForUploads();
    retiredTextures[frameIndex].clear();
}

void VKGraphics::ensureDescriptorCapacity(size_t needed) {
    if (needed <= descriptorCapacity && !descriptorPools.empty()) {
        return;
    }
    size_t capacity = std::max<size_t>(64, (needed + 63) & ~static_cast<size_t>(63));
    /* Growing means throwing away every pool, so no frame may still be using a
     * set from one; this happens rarely (sprite counts grow geometrically). */
    device.waitIdle();
    for (auto &sets : slotDescriptorSets) {
        sets.clear();
    }
    descriptorPools.clear();
    vk::DescriptorPoolSize poolSizes[2] = {
        { .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = static_cast<uint32_t>(capacity) },
        { .type = vk::DescriptorType::eUniformBuffer, .descriptorCount = static_cast<uint32_t>(capacity) },
    };
    for (size_t slot = 0; slot < PG_MAX_FRAMES_IN_FLIGHT; ++slot) {
        vk::DescriptorPoolCreateInfo createInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = static_cast<uint32_t>(capacity),
            .poolSizeCount = 2,
            .pPoolSizes = poolSizes };
        descriptorPools.emplace_back(device, createInfo);
    }
    descriptorCapacity = capacity;
}

void VKGraphics::createCommandPool() {
    vk::CommandPoolCreateInfo createInfo{
        .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
        .queueFamilyIndex = queueIndex };
    commandPool = vk::raii::CommandPool(device, createInfo);
}

void VKGraphics::createCommandBuffers() {
    commandBuffers.clear();
    vk::CommandBufferAllocateInfo allocateInfo{
        .commandPool = commandPool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = PG_MAX_FRAMES_IN_FLIGHT };
    commandBuffers = device.allocateCommandBuffers(allocateInfo);
}

void VKGraphics::createSyncObjects() {
    inFlightFences.clear();
    presentCompleteSemaphores.clear();
    renderFinishedSemaphores.clear();
    acquireFence = vk::raii::Fence{ nullptr };   // the old swapchain is gone, so no
                                                 // acquire of ours is outstanding:
                                                 // destroying a swapchain completes
                                                 // the acquires that were asked
                                                 // against it, and cleanupSwapChain
                                                 // did that before this ran
    acquireOutstanding = false;

    /* The frame fences start out signaled because the first frame of a slot has
     * no earlier submit of its own to wait for; the acquire fence starts out
     * unsignaled because every frame really does arm it. */
    acquireFence = vk::raii::Fence(device, vk::FenceCreateInfo{});

    vk::FenceCreateInfo fenceInfo{ .flags = vk::FenceCreateFlagBits::eSignaled };
    for (size_t i = 0; i < PG_MAX_FRAMES_IN_FLIGHT; ++i) {
        inFlightFences.push_back(vk::raii::Fence(device, fenceInfo));
        presentCompleteSemaphores.push_back(vk::raii::Semaphore(device, vk::SemaphoreCreateInfo{}));
    }
    /* renderFinished is indexed by swapchain image, so it needs one semaphore
     * per image, not per frame slot. */
    for (size_t i = 0; i < swapChainImages.size(); ++i) {
        renderFinishedSemaphores.push_back(vk::raii::Semaphore(device, vk::SemaphoreCreateInfo{}));
    }
}

void VKGraphics::cleanupSwapChain() {
    device.waitIdle();
    for (auto &sets : slotDescriptorSets) {
        sets.clear();
    }   // the sets name the uniform slices and the sprite textures of a frame that
        // is not going to be drawn again, so they go before the pools do
    swapChainImageViews.clear();
    depthImageView = vk::raii::ImageView{ nullptr };
    depthImage = vk::raii::Image{ nullptr };
    depthImageMemory = vk::raii::DeviceMemory{ nullptr };
    pipelines.clear();             // they declare the swapchain pixel format
    /* The screenshot staging buffer stays: it is not tied to the swapchain (its
     * only coupling is its size, which createReadbackBuffer() re-evaluates
     * before the next grab), and dropping it here would throw away the pixels of
     * a grab that has been submitted but not read back yet - a screenshot asked
     * for right before the user dragged the window border would vanish without a
     * word.  A submitted grab's pixels do not even live here any more; they are
     * owned by captureBuffer. */
    renderFinishedSemaphores.clear();
    swapChain = vk::raii::SwapchainKHR{ nullptr };  // destroys the images as well
    swapChainImages.clear();
}

bool VKGraphics::recreateSwapChain() {
    for (int attempt = 0; attempt < 5; ++attempt) {
        int width = 0, height = 0;
        do {
            glfwGetFramebufferSize(window, &width, &height);
            if (width > 0 && height > 0) {
                break;
            }
            /* A minimised window has no surface to build a swapchain for, and a
             * swapchain with an extent of 0 is not a swapchain either: wait for
             * the window to come back instead of spinning, and give up if it was
             * closed while we waited. */
            glfwWaitEvents();
            if (glfwWindowShouldClose(window)) {
                return false;
            }
        } while (true);

        cleanupSwapChain();
        try {
            createSwapChain();
            createImageViews();
            createDepthResources();
            createPipelines();
            createSyncObjects();
        } catch (const vk::OutOfDateKHRError &) {
            /* The window changed size again between the query that picked the
             * extent and the creation that used it - which is what a player
             * dragging a border does, once, in a run that is mostly made of
             * microseconds.  Nothing was half built: measure the window again and
             * try once more, pumping events so the window manager and the engine
             * are looking at the same size. */
            Util::Log(2, "the window changed size again while the swapchain was being rebuilt");
            glfwPollEvents();
            continue;
        } catch (const std::exception &exc) {
            /* Out of device memory, a device that is gone, a surface the window
             * manager took away: none of those can be drawn around, and what is
             * left behind is exactly as much of a swapchain as the failed step got
             * round to building.  Say plainly that the frame is over, mark the
             * fault, and let the frame loop leave through ShouldQuit() - drawing
             * another frame would wait on synchronisation objects this function
             * was halfway through replacing, and nothing is going to signal them. */
            Util::Log(0, "could not rebuild the swapchain: %s", exc.what());
            renderFault = true;
            return false;
        }
        /* No screenshot staging buffer here either: a grab that is still waiting
         * to be read owns its own (captureBuffer), and the buffer for the *next*
         * grab is made by NewFrame() once the image to draw into has been
         * acquired, so it is always sized for the size this frame really has. */
        /* Orthographic sprites are laid out in window pixels, so every one of them
         * has to be rebuilt. */
        markAllSpritesDirty();
        Util::Log(2, "swapchain recreated at %dx%d", swapChainExtent.width, swapChainExtent.height);
        return true;
    }
    /* A window that changed size five times in a row, between our own query and
     * our own creation, is not a window being dragged any more; the run cannot
     * make progress on it, so say so and stop. */
    Util::Log(0, "the window kept changing size while the swapchain was being rebuilt");
    renderFault = true;
    return false;
}

/* ------------------------------------------------------------------------ */
/* Window and input callbacks                                                 */
/* ------------------------------------------------------------------------ */

VKAPI_ATTR void VKAPI_CALL VKGraphics::framebufferSizeCallback(GLFWwindow *window, int width, int height) {
    (void)width;
    (void)height;
    /* Only set a flag: a frame may be in flight, so the swapchain is recreated
     * between frames, in PumpEvents(). */
    VKGraphics *engine = static_cast<VKGraphics *>(glfwGetWindowUserPointer(window));
    if (engine != nullptr) {
        engine->framebufferResized = true;
        /* A window that really changed size starts the "suboptimal presents"
         * count over: the two rebuilds it is allowed are meant to be the answer
         * to *this* change, not the leftovers of an argument the engine had with
         * an earlier window size. */
        engine->suboptimalPresents = 0;
    }
}

VKAPI_ATTR void VKAPI_CALL VKGraphics::keyCallback(GLFWwindow *window, int key, int scancode, int action, int mods) {
    (void)mods;
    VKGraphics *engine = static_cast<VKGraphics *>(glfwGetWindowUserPointer(window));
    if (engine == nullptr || key == GLFW_KEY_UNKNOWN) {
        return;
    }
    int id = glfwToKeyId(key);
    Util::Log(2, "input: key callback engine %p glfwKey %d scancode %d action %d -> id %d",
              static_cast<void *>(engine), key, scancode, action, id);
    if (id < 0) {
        return;  // a key this build does not expose to the scripts
    }
    /* GLFW reports GLFW_REPEAT for a key that is being held down; treating
     * anything but GLFW_RELEASE as "down" keeps the key pressed through the
     * repeats, and registerKeyEvent() tells a repeat from a fresh press before it
     * counts one. */
    engine->registerKeyEvent(id, action != GLFW_RELEASE);
}

VKAPI_ATTR void VKAPI_CALL VKGraphics::mouseButtonCallback(GLFWwindow *window, int button, int action, int mods) {
    (void)mods;
    VKGraphics *engine = static_cast<VKGraphics *>(glfwGetWindowUserPointer(window));
    if (engine == nullptr) {
        return;
    }
    int id = -1;
    if (button == GLFW_MOUSE_BUTTON_LEFT) {
        id = KEY_MOUSE_LEFT;
    } else if (button == GLFW_MOUSE_BUTTON_RIGHT) {
        id = KEY_MOUSE_RIGHT;
    } else if (button == GLFW_MOUSE_BUTTON_MIDDLE) {
        id = KEY_MOUSE_MIDDLE;
    }
    Util::Log(2, "input: mouse callback engine %p glfwButton %d action %d -> id %d",
              static_cast<void *>(engine), button, action, id);
    if (id >= 0) {
        engine->registerKeyEvent(id, action != GLFW_RELEASE);
    }
}

VKAPI_ATTR void VKAPI_CALL VKGraphics::windowCloseCallback(GLFWwindow *window) {
    (void)window;
    /* GLFW sets its own "should close" flag; nothing to do here except keeping
     * the callback installed so that the iconified-window case is reported. */
}

VKAPI_ATTR void VKAPI_CALL VKGraphics::cursorPosCallback(GLFWwindow *window, double x, double y) {
    (void)window;
    VKGraphics *engine = static_cast<VKGraphics *>(glfwGetWindowUserPointer(window));
    if (engine == nullptr) {
        return;
    }
    engine->pointerX = x;
    engine->pointerY = y;
}

/* ---- engine key ids <-> GLFW key codes ---------------------------------- */

/* The inverse of glfwToKeyId(): every engine id that mapping can produce has to
 * come back to the GLFW code it was made from, otherwise a query path that starts
 * from an id - glfwGetKey(window, keyIdToGLFW(id)) - would silently report
 * GLFW_KEY_UNKNOWN for Tab, Backspace and the modifier keys, which are the ids a
 * game script asks for most. */
int VKGraphics::keyIdToGLFW(int engineKey) {
    switch (engineKey) {
    case KEY_MOUSE_LEFT:      return GLFW_MOUSE_BUTTON_LEFT;
    case KEY_MOUSE_RIGHT:     return GLFW_MOUSE_BUTTON_RIGHT;
    case KEY_MOUSE_MIDDLE:    return GLFW_MOUSE_BUTTON_MIDDLE;
    case KEY_BACKSPACE:       return GLFW_KEY_BACKSPACE;
    case KEY_TAB:             return GLFW_KEY_TAB;
    case KEY_ENTER:           return GLFW_KEY_ENTER;
    case KEY_ESCAPE:          return GLFW_KEY_ESCAPE;
    case KEY_SPACE:           return GLFW_KEY_SPACE;
    case KEY_LEFT:            return GLFW_KEY_LEFT;
    case KEY_UP:              return GLFW_KEY_UP;
    case KEY_RIGHT:           return GLFW_KEY_RIGHT;
    case KEY_DOWN:            return GLFW_KEY_DOWN;
    case KEY_SHIFT_LEFT:      return GLFW_KEY_LEFT_SHIFT;
    case KEY_CONTROL_LEFT:    return GLFW_KEY_LEFT_CONTROL;
    case KEY_SHIFT_RIGHT:     return GLFW_KEY_RIGHT_SHIFT;
    case KEY_CONTROL_RIGHT:   return GLFW_KEY_RIGHT_CONTROL;
    default:
        /* Engine ids for letters and digits are their lower case ASCII codes, so
         * a script can ask for 'a' without knowing anything about GLFW. */
        if (engineKey >= 'a' && engineKey <= 'z') {
            return GLFW_KEY_A + (engineKey - 'a');
        }
        if (engineKey >= '0' && engineKey <= '9') {
            return GLFW_KEY_0 + (engineKey - '0');
        }
        /* The punctuation ids glfwToKeyId() hands out are the ASCII codes of the
         * keys, and in GLFW those codes are the key constants themselves, so the
         * ranges survive a round trip unchanged.  Space is listed above because
         * its id (32) is shared with nothing, and the arrow ids (23..26) sit in
         * the ASCII control range where they cannot collide with a key. */
        if ((engineKey >= GLFW_KEY_SPACE && engineKey <= GLFW_KEY_APOSTROPHE)
                || (engineKey >= GLFW_KEY_COMMA && engineKey <= GLFW_KEY_SLASH)
                || (engineKey >= GLFW_KEY_SEMICOLON && engineKey <= GLFW_KEY_GRAVE_ACCENT)
                || (engineKey >= GLFW_KEY_LEFT_BRACKET && engineKey <= GLFW_KEY_BACKSLASH)
                || (engineKey >= GLFW_KEY_RIGHT_BRACKET && engineKey <= GLFW_KEY_WORLD_1)) {
            return engineKey;
        }
        return GLFW_KEY_UNKNOWN;
    }
}

int VKGraphics::glfwToKeyId(int glfwKey) {
    switch (glfwKey) {
    case GLFW_KEY_LEFT:   return KEY_LEFT;
    case GLFW_KEY_UP:     return KEY_UP;
    case GLFW_KEY_RIGHT:  return KEY_RIGHT;
    case GLFW_KEY_DOWN:   return KEY_DOWN;
    case GLFW_KEY_ENTER:  return KEY_ENTER;
    case GLFW_KEY_ESCAPE: return KEY_ESCAPE;
    case GLFW_KEY_SPACE:  return KEY_SPACE;
    case GLFW_KEY_TAB:       return KEY_TAB;
    case GLFW_KEY_BACKSPACE: return KEY_BACKSPACE;
    case GLFW_KEY_LEFT_SHIFT:   return KEY_SHIFT_LEFT;
    case GLFW_KEY_LEFT_CONTROL: return KEY_CONTROL_LEFT;
    case GLFW_KEY_RIGHT_SHIFT:  return KEY_SHIFT_RIGHT;
    case GLFW_KEY_RIGHT_CONTROL:return KEY_CONTROL_RIGHT;
    default:
        if (glfwKey >= GLFW_KEY_A && glfwKey <= GLFW_KEY_Z) {
            return 'a' + (glfwKey - GLFW_KEY_A);
        }
        if (glfwKey >= GLFW_KEY_0 && glfwKey <= GLFW_KEY_9) {
            return '0' + (glfwKey - GLFW_KEY_0);
        }
        /* Punctuation keys carry their ASCII code: it is unique because the
         * reserved engine ids (mouse and arrows) are all below 32. */
        if (glfwKey >= GLFW_KEY_SPACE && glfwKey <= GLFW_KEY_APOSTROPHE) {
            return glfwKey;   /* GLFW_KEY_SPACE .. GLFW_KEY_APOSTROPHE is exactly
                               * the ASCII range 32 .. 39 in GLFW 3.4 */
        }
        if (glfwKey >= GLFW_KEY_COMMA && glfwKey <= GLFW_KEY_SLASH) {
            return glfwKey;   /* ASCII 44 .. 47 */
        }
        if (glfwKey >= GLFW_KEY_SEMICOLON && glfwKey <= GLFW_KEY_GRAVE_ACCENT) {
            return glfwKey;   /* ASCII 59 .. 96 */
        }
        if (glfwKey >= GLFW_KEY_LEFT_BRACKET && glfwKey <= GLFW_KEY_BACKSLASH) {
            return glfwKey;   /* ASCII 91 .. 92 */
        }
        if (glfwKey >= GLFW_KEY_RIGHT_BRACKET && glfwKey <= GLFW_KEY_WORLD_1) {
            return glfwKey;   /* ASCII 93 .. 95 */
        }
        return -1;            /* not addressable from a game script */
    }
}

void VKGraphics::registerKeyEvent(int engineKey, bool pressed) {
    if (engineKey < 0) {
        return;
    }
    if (!pressed) {
        keyStates[engineKey] = 0;
        return;
    }
    /* A key that is being held down makes GLFW repeat this callback, and a repeat
     * is not a new press: it keeps the key "pressed" but must not add to the
     * press counter, or holding the jump key would look like tapping it and
     * GetKeyTrigger() would report presses nobody made.  The recorded state says
     * which of the two this event is, because the release in between cleared it. */
    std::map<int, int>::iterator state = keyStates.find(engineKey);
    const bool alreadyHeld = state != keyStates.end() && state->second != 0;
    keyStates[engineKey] = 1;
    if (!alreadyHeld) {
        keyTriggers[engineKey] += 1;   // cleared by GetKeyTrigger()
    }
}

int VKGraphics::GetKeyTrigger(int key) {
    std::map<int, int>::iterator it = keyTriggers.find(key);
    if (it == keyTriggers.end()) {
        return 0;
    }
    int presses = it->second;
    it->second = 0;                   // "number of presses since the last call"
    return presses;
}

int VKGraphics::GetKeyPress(int key) {
    /* Press means "held right now", and GLFW caches exactly that for every key and
     * mouse button that has a token: glfwGetKey and glfwGetMouseButton return the
     * last state its event handling saw, which is the same state the callbacks fed
     * into keyStates.  So ask GLFW directly whenever the engine id maps back to a
     * GLFW code - which is what keyIdToGLFW is for - and keep the recorded map for
     * the ids it does not answer (a key GLFW has no token for, an id that is really
     * a keyboard equivalent of two physical keys, or a window that is gone), and
     * for the press counters, which GLFW does not keep at all. */
    std::map<int, int>::const_iterator it = keyStates.find(key);
    const int recorded = (it != keyStates.end() && it->second != 0) ? 1 : 0;
    if (window == nullptr) {
        return recorded;
    }
    if (key == KEY_MOUSE_LEFT || key == KEY_MOUSE_RIGHT || key == KEY_MOUSE_MIDDLE) {
        /* Engine ids 0..2 are the mouse buttons, and so are the GLFW button codes,
         * but they are a different array from the keyboard state: a key query of 0
         * would ask about keyboard key 0, not about the left button. */
        return glfwGetMouseButton(window, key) == GLFW_PRESS ? 1 : recorded;
    }
    const int code = keyIdToGLFW(key);
    if (code == GLFW_KEY_UNKNOWN) {
        return recorded;
    }
    return glfwGetKey(window, code) == GLFW_PRESS ? 1 : recorded;
}

float VKGraphics::GetPointerX() const {
    if (window == nullptr || swapChainExtent.width == 0) {
        return 0.0f;
    }
    /* GLFW reports the cursor in *window* coordinates while a 2D sprite is
     * placed in *frame buffer* pixels; on a HiDPI window the two differ. */
    int windowWidth = 0, windowHeight = 0;
    glfwGetWindowSize(window, &windowWidth, &windowHeight);
    if (windowWidth <= 0) {
        return static_cast<float>(pointerX);
    }
    return static_cast<float>(pointerX * (static_cast<double>(swapChainExtent.width) / windowWidth));
}

float VKGraphics::GetPointerY() const {
    if (window == nullptr || swapChainExtent.height == 0) {
        return 0.0f;
    }
    int windowWidth = 0, windowHeight = 0;
    glfwGetWindowSize(window, &windowWidth, &windowHeight);
    if (windowHeight <= 0) {
        return static_cast<float>(pointerY);
    }
    return static_cast<float>(pointerY * (static_cast<double>(swapChainExtent.height) / windowHeight));
}

/* ------------------------------------------------------------------------ */
/* Frame loop                                                                 */
/* ------------------------------------------------------------------------ */

double VKGraphics::GetTime() const {
    return glfwGetTime() - startTime;
}

bool VKGraphics::ShouldQuit() const {
    if (quitRequested) {
        return true;
    }
    if (window != nullptr && glfwWindowShouldClose(window)) {
        return true;
    }
    if (renderFault) {
        /* A Vulkan call this frame could not recover from.  The frame loop is the
         * only place that tears the engine down, and it gets here between frames,
         * which is the earliest safe point: the frame that failed is finished
         * being recorded, submitted and presented (or none of it), and Shutdown()
         * still gets to write a screenshot the run owes. */
        return true;
    }
    if (options.maxFrames > 0 && frameCounter >= options.maxFrames) {
        return true;
    }
    return false;
}

void VKGraphics::PumpEvents() {
    if (!initialized) {
        return;
    }
    /* Frame rate cap.  glfwWaitEventsTimeout sleeps in the window system's event
     * loop, so the window stays responsive (and dragging works) while the engine
     * is throttled, and a key press wakes it up immediately. */
    if (options.fpsLimit > 0) {
        double now = glfwGetTime();
        double due = lastFrameTime + 1.0 / static_cast<double>(options.fpsLimit);
        if (now < due) {
            glfwWaitEventsTimeout(due - now);
        } else {
            glfwPollEvents();
        }
    } else {
        glfwPollEvents();
    }

    if (framebufferResized) {
        framebufferResized = false;
        /* The answer is not acted on here on purpose.  A rebuild that failed says
         * which step broke and marks the fault; a window that was closed while the
         * rebuild waited for it to have a size again says that by being closed.
         * ShouldQuit() reports both, and the frame loop is looked at before the
         * next frame is drawn, which is the first point where either matters. */
        static_cast<void>(recreateSwapChain());
    }
}

/* ---- scene content ------------------------------------------------------- */

SpriteBase *VKGraphics::GenSprite(bool is_3d) {
    if (!initialized) {
        return nullptr;
    }
    std::unique_ptr<SpriteBase> created;
    if (is_3d) {
        created.reset(new Sprite3D(this));
    } else {
        created.reset(new Sprite2D(this));
    }
    SpriteBase *sprite = created.get();
    sprite->handle = nextHandle++;
    spriteIndex[sprite->handle] = sprite;
    spriteList.push_back(std::move(created));
    return sprite;
}

Sprite2D *VKGraphics::GenSprite2D() {
    return static_cast<Sprite2D *>(GenSprite(false));
}

Sprite3D *VKGraphics::GenSprite3D() {
    return static_cast<Sprite3D *>(GenSprite(true));
}

SpriteBase *VKGraphics::FindSprite(int handle) const {
    std::unordered_map<int, SpriteBase *>::const_iterator it = spriteIndex.find(handle);
    return it == spriteIndex.end() ? nullptr : it->second;
}

int VKGraphics::DelSprite(int handle) {
    std::unordered_map<int, SpriteBase *>::iterator it = spriteIndex.find(handle);
    if (it == spriteIndex.end()) {
        return PG_ERR_NO_OBJECT;
    }
    SpriteBase *sprite = it->second;
    spriteIndex.erase(it);
    /* The sorted list of this frame holds a raw pointer to the sprite too; it is
     * rebuilt every frame in NewFrame(), but a script may delete a sprite between
     * two engine calls, so drop the pointer here rather than leave a dangling
     * entry that only the next rebuildDrawList() would clear. */
    drawList.erase(std::remove(drawList.begin(), drawList.end(), sprite), drawList.end());
    for (std::vector<std::unique_ptr<SpriteBase> >::iterator s = spriteList.begin(); s != spriteList.end(); ++s) {
        if (s->get() == sprite) {
            /* The destructor hands the texture of the sprite to the release queue
             * of the frame that is still drawing (see RetireTexture), which is the
             * only way it is safe: a submitted frame names the texture in the
             * descriptor set it binds. */
            spriteList.erase(s);
            break;
        }
    }
    return PG_ERR_OK;
}

int VKGraphics::ClearSprite() {
    spriteIndex.clear();
    drawList.clear();      // the pointers below are in it as well
    spriteList.clear();    // every texture goes to the release queue of the frame
                           // that is still drawing (see RetireTexture)
    return PG_ERR_OK;
}

/* ---- device services ---------------------------------------------------- */

int VKGraphics::SetGlobalBrightness(float value) {
    globalBrightness = std::clamp(value, 0.0f, 1.0f);
    return PG_ERR_OK;
}

int VKGraphics::SetCameraValue(int req_id, float value) {
    switch (req_id) {
    case PG_GRAPHICS_CAMERA_X: camera.position.x = value; break;
    case PG_GRAPHICS_CAMERA_Y: camera.position.y = value; break;
    case PG_GRAPHICS_CAMERA_Z: camera.position.z = value; break;
    case PG_GRAPHICS_CAMERA_YAW:
        camera.yaw = value;
        break;
    case PG_GRAPHICS_CAMERA_PITCH:
        /* +-89 degrees keeps the look-at basis well defined (at +-90 the forward
         * vector is parallel to the up vector used to build it). */
        camera.pitch = std::clamp(value, -1.5533f, 1.5533f);
        break;
    case PG_GRAPHICS_CAMERA_FOV:
        camera.fov = std::clamp(value, 0.01f, 3.1216f);  // ~0.6 .. 179 degrees
        break;
    case PG_GRAPHICS_CAMERA_NEAR:
        camera.nearPlane = std::max(0.001f, value);
        if (camera.nearPlane >= camera.farPlane) {
            camera.farPlane = camera.nearPlane * 10.0f;
        }
        break;
    case PG_GRAPHICS_CAMERA_FAR:
        camera.farPlane = std::max(camera.nearPlane * 1.001f, value);
        break;
    default:
        ReportUnknownId("camera", req_id);
        return PG_ERR_INVALID_ARG;
    }
    /* Billboard orientation and the view space depth used for sorting both
     * depend on the camera, so every 3D sprite has to be rebuilt. */
    cameraDirty = true;
    return PG_ERR_OK;
}

float VKGraphics::GetCameraFloat(int req_id) const {
    switch (req_id) {
    case PG_GRAPHICS_CAMERA_X: return camera.position.x;
    case PG_GRAPHICS_CAMERA_Y: return camera.position.y;
    case PG_GRAPHICS_CAMERA_Z: return camera.position.z;
    case PG_GRAPHICS_CAMERA_YAW: return camera.yaw;
    case PG_GRAPHICS_CAMERA_PITCH: return camera.pitch;
    case PG_GRAPHICS_CAMERA_FOV: return camera.fov;
    case PG_GRAPHICS_CAMERA_NEAR: return camera.nearPlane;
    case PG_GRAPHICS_CAMERA_FAR: return camera.farPlane;
    default:
        ReportUnknownId("camera", req_id);
        return 0.0f;
    }
}

int VKGraphics::GetCameraValue(int req_id) const {
    return static_cast<int>(GetCameraFloat(req_id));
}

int VKGraphics::SetWindowTitle(const char *title) {
    if (window == nullptr) {
        return PG_ERR_NO_OBJECT;
    }
    options.title = title ? title : "";
    glfwSetWindowTitle(window, options.title.c_str());
    return PG_ERR_OK;
}

int VKGraphics::RequestScreenshot(const std::string &path) {
    if (path.empty()) {
        return PG_ERR_INVALID_ARG;
    }
    /* A grab that was submitted but never read owns the staging buffer, and the
     * path is about to change under its feet: get that picture onto disk first -
     * a script calls this between frames, which is exactly when quieting the
     * device is legal - and only then point the next grab at the new path. */
    if (initialized && captureSubmitted && !captureWritten) {
        try {
            device.waitIdle();
        } catch (const std::exception &exc) {
            Util::Log(0, "waiting the outstanding screenshot failed: %s", exc.what());
        }
        finishCapture();
    }
    capturePath = path;
    captureNextFrame = true;
    captureWritten = false;
    return PG_ERR_OK;
}

int VKGraphics::ReplaceSpriteTexture(SpriteBase *sprite, const Bitmap &frame) {
    if (sprite == nullptr) {
        return PG_ERR_INVALID_ARG;
    }
    GPUTexture created;
    int rc = CreateTexture(frame, created);
    if (rc != PG_ERR_OK) {
        return rc;
    }
    RetireTexture(const_cast<GPUTexture &>(sprite->texture));
    sprite->texture = std::move(created);
    sprite->texWidth = sprite->texture.width;
    sprite->texHeight = sprite->texture.height;

    /* A movie frame is shown whole, so a source rectangle from an earlier frame
     * (a still picture sheet) must not stay in the way: the numbers go, and so
     * does the fact that anybody asked for them. */
    Sprite2D *as2D = dynamic_cast<Sprite2D *>(sprite);
    if (as2D != nullptr) {
        as2D->ox = as2D->oy = as2D->ow = as2D->oh = 0;
        as2D->sourceSides = 0;
    }
    sprite->needUpdate = true;
    return PG_ERR_OK;
}

void VKGraphics::markAllSpritesDirty() {
    for (size_t i = 0; i < spriteList.size(); ++i) {
        spriteList[i]->MarkDirty();
    }
}

/* The draw list is the order the engine submits the sprites in:
 *   1. the whole 3D family, sorted back to front in view space, because the 3D
 *      pipeline writes the depth buffer and a transparent billboard only blends
 *      correctly when what is behind it is already there,
 *   2. the whole orthographic family, sorted by z, because those sprites never
 *      touch the depth buffer and are simply blended over everything that was
 *      drawn before them - which is what keeps 2D sprites in front of the world.
 */
void VKGraphics::rebuildDrawList() {
    drawList.clear();
    drawList.reserve(spriteList.size());

    const glm::mat4 view = camera.ViewMatrix();
    for (size_t i = 0; i < spriteList.size(); ++i) {
        SpriteBase *sprite = spriteList[i].get();
        if (!sprite->IsOrtho()) {
            /* View space depth of the anchor point: view space looks down -Z, so
             * a bigger -z means further away. */
            const glm::vec4 viewed = view * glm::vec4(sprite->x, sprite->y, sprite->z, 1.0f);
            sprite->viewDepth = -viewed.z;
        }
        drawList.push_back(sprite);
    }
    std::sort(drawList.begin(), drawList.end(), [](SpriteBase *a, SpriteBase *b) {
        return *a < *b;
    });
}

void VKGraphics::uploadVertices() {
    /* Every sprite that has something to show contributes its four vertices.
     * `baseVertex` is its offset in *vertices* - drawIndexed() adds it to the
     * four indices of the shared index buffer - so the running total has to step
     * by vertices.size(), not by the number of quads. */
    size_t vertexCount = 0;
    for (size_t i = 0; i < drawList.size(); ++i) {
        SpriteBase *sprite = drawList[i];
        sprite->baseVertex = -1;
        if (!sprite->vertices.empty()) {
            sprite->baseVertex = static_cast<int>(vertexCount);
            vertexCount += sprite->vertices.size();
        }
    }

    const size_t neededBytes = std::max<size_t>(4, vertexCount) * sizeof(Vertex);
    if (neededBytes > vertexCapacityBytes[frameIndex]) {
        /* The fence of this frame slot was already waited for in NewFrame(), so
         * nothing is reading this buffer any more and it may be replaced.
         * createVertexBuffer() takes a capacity in *sprites* (four vertices
         * each), so the division has to round *up*: a scene whose vertices do not
         * fill a whole group of four would otherwise get a buffer one vertex
         * short, and the loop below would then drop the last sprite of the frame
         * as if it had nothing to show. */
        createVertexBuffer(frameIndex, std::max<size_t>(64, (vertexCount + 3) / 4));
    }

    size_t written = 0;  // in vertices
    for (size_t i = 0; i < drawList.size(); ++i) {
        SpriteBase *sprite = drawList[i];
        if (sprite->baseVertex < 0) {
            continue;
        }
        const size_t bytes = sprite->vertices.size() * sizeof(Vertex);
        if (written * sizeof(Vertex) + bytes > vertexCapacityBytes[frameIndex]) {
            sprite->baseVertex = -1;   // should not happen, but never write past the buffer
            continue;
        }
        std::memcpy(static_cast<char *>(vertexBuffersMapped[frameIndex]) + written * sizeof(Vertex),
                    sprite->vertices.data(), bytes);
        written += sprite->vertices.size();
    }
}

/* The two pipeline families get two different projection matrices, stored in two
 * slices of the same buffer (see createUniformBuffers) and referenced by two
 * descriptor sets. */
void VKGraphics::updateUniformBuffers() {
    if (uniformBuffersMapped[frameIndex] == nullptr) {
        return;
    }
    const int width = static_cast<int>(swapChainExtent.width);
    const int height = static_cast<int>(swapChainExtent.height);

    UniformBufferObject for3D;
    for3D.view = camera.ViewMatrix();
    for3D.proj = camera.ProjMatrix(width, height);
    for3D.globals = glm::vec4(globalBrightness, 0.0f, 0.0f, 0.0f);

    /* Orthographic: window pixels straight onto the frame buffer.
     *
     * No y flip is wanted here.  Vulkan's NDC y axis points down - the same way
     * the engine's 2D coordinates grow - so window pixel (0, 0) has to leave the
     * vertex shader as NDC (-1, -1), which is the top left corner of the frame
     * buffer, and (width, height) as (1, 1), the bottom right one.  (The 3D
     * family does flip y, see Camera::ProjMatrix: there the world has +Y up, the
     * opposite direction.)
     *
     * The z column is dropped in favour of one constant depth.  For a 2D sprite
     * z is only the drawing order key a script picks, it may be any number, and
     * these pipelines test and write no depth at all - so z must never decide
     * whether a quad survives clipping. */
    UniformBufferObject forOrtho;
    forOrtho.view = glm::mat4(1.0f);
    forOrtho.proj = pixelProjection(width, height);
    forOrtho.globals = glm::vec4(globalBrightness, 0.0f, 0.0f, 0.0f);

    const UniformBufferObject slices[PG_PIPELINE_COUNT] = { for3D, forOrtho };
    for (int family = 0; family < PG_PIPELINE_COUNT; ++family) {
        const size_t offset = static_cast<size_t>(family) * static_cast<size_t>(uboSliceSize);
        std::memcpy(static_cast<char *>(uniformBuffersMapped[frameIndex]) + offset, &slices[family],
                    sizeof(UniformBufferObject));
        const glm::mat4 &m = slices[family].proj;
        Util::Log(3, "uniform slice %d at %zu: proj diagonal %.4f %.4f %.4f, last column "
                     "%.4f %.4f %.4f", family, offset, m[0][0], m[1][1], m[2][2],
                  m[3][0], m[3][1], m[3][2]);
    }
}

/* One descriptor set per sprite that will be drawn this frame: the uniform buffer
 * slice of its pipeline family plus its texture.  All sets of a frame slot come
 * from that slot's descriptor pool, which is reset here - safe because NewFrame
 * has already waited for the fence of the frame that used the previous sets. */
void VKGraphics::rebuildDescriptors() {
    slotDescriptorSets[frameIndex].clear();   // release the handles back to nothing

    /* A DRAW GROUP, not a sprite, is what gets a descriptor set: a sprite
     * holding one picture brings exactly one group (its quad and its own
     * texture), while a sprite holding a model brings one group per run of
     * corners, each against that run's texture (see SpriteBase::DrawGroups).
     * recordCommandBuffer() draws exactly this list in exactly this order,
     * so the two functions never need to disagree about what is being drawn. */
    frameGroups.clear();
    for (size_t i = 0; i < drawList.size(); ++i) {
        SpriteBase *sprite = drawList[i];
        if (sprite->baseVertex < 0) {
            continue;  // nothing to draw this frame
        }
        const std::vector<SpriteBase::DrawGroup> &groups = sprite->DrawGroups();
        for (size_t g = 0; g < groups.size(); ++g) {
            frameGroups.push_back(std::make_pair(sprite, groups[g]));
        }
    }
    if (frameGroups.empty()) {
        return;
    }

    ensureDescriptorCapacity(frameGroups.size());
    /* Every set of this frame slot comes from its own pool, so one reset frees
     * all of them at once. */
    descriptorPools[frameIndex].reset();

    std::vector<vk::DescriptorSetLayout> layouts(frameGroups.size(), *descriptorSetLayout);
    vk::DescriptorSetAllocateInfo allocateInfo{};
    allocateInfo.descriptorPool = *descriptorPools[frameIndex];
    allocateInfo.descriptorSetCount = static_cast<uint32_t>(frameGroups.size());
    allocateInfo.pSetLayouts = layouts.data();
    slotDescriptorSets[frameIndex] = device.allocateDescriptorSets(allocateInfo);

    /* vkWriteDescriptorSet does not copy what its pointers refer to; they are
     * only read by vkUpdateDescriptorSets below.  So every group needs its own
     * entry in storage that outlives the loop - keeping them in loop locals and
     * collecting their addresses made every descriptor of the frame point at the
     * *last* group's uniform slice and texture, because each iteration reuses
     * the same stack slots. */
    const size_t count = frameGroups.size();
    std::vector<vk::DescriptorBufferInfo> bufferInfos(count);
    std::vector<vk::DescriptorImageInfo> imageInfos(count);
    std::vector<vk::WriteDescriptorSet> writes;
    writes.reserve(count * 2);
    for (size_t i = 0; i < count; ++i) {
        SpriteBase *sprite = frameGroups[i].first;
        const SpriteBase::DrawGroup &group = frameGroups[i].second;
        const int family = sprite->IsOrtho() ? PG_PIPELINE_ORTHO : PG_PIPELINE_3D;

        vk::DescriptorBufferInfo &bufferInfo = bufferInfos[i];
        bufferInfo.buffer = *uniformBuffers[frameIndex];
        bufferInfo.offset = static_cast<vk::DeviceSize>(family) * uboSliceSize;
        bufferInfo.range = sizeof(UniformBufferObject);

        /* A group with no view of its own samples the white 1x1 texel: either
         * it is a picture whose sprite lost that picture (and cleared its quad
         * along with it, so nothing is really drawn), or it is a model material
         * with no picture, which wanted plain white anyway. */
        const vk::ImageView view = static_cast<bool>(group.textureView)
                                       ? group.textureView
                                       : *defaultTexture.view;
        vk::DescriptorImageInfo &imageInfo = imageInfos[i];
        imageInfo.sampler = *textureSampler;
        imageInfo.imageView = view;
        imageInfo.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;

        const vk::DescriptorSet set = *slotDescriptorSets[frameIndex][i];
        vk::WriteDescriptorSet uniformWrite{};
        uniformWrite.dstSet = set;
        uniformWrite.dstBinding = 0;
        uniformWrite.dstArrayElement = 0;
        uniformWrite.descriptorCount = 1;
        uniformWrite.descriptorType = vk::DescriptorType::eUniformBuffer;
        uniformWrite.pBufferInfo = &bufferInfo;

        vk::WriteDescriptorSet imageWrite{};
        imageWrite.dstSet = set;
        imageWrite.dstBinding = 1;
        imageWrite.dstArrayElement = 0;
        imageWrite.descriptorCount = 1;
        imageWrite.descriptorType = vk::DescriptorType::eCombinedImageSampler;
        imageWrite.pImageInfo = &imageInfo;

        writes.push_back(uniformWrite);
        writes.push_back(imageWrite);
    }
    device.updateDescriptorSets(writes, nullptr);
}

/* Waits for the frame that used this slot two frames ago and takes its fence back.
 *
 * Two things become safe once this returns.  This slot's vertex and uniform buffers
 * may be rewritten, its descriptor pool reset, the textures that frame was still
 * sampling destroyed and its screenshot read back.  And its present-complete
 * semaphore may be handed to the next acquire: the one operation that could still
 * be pending on it is the wait that frame's submit performs, and this frame's fence
 * is armed by that very submit, so waiting the fence waits the wait - which matters,
 * because VUID-vkAcquireNextImageKHR-semaphore-01779 forbids acquiring with a
 * semaphore that has an uncompleted wait on it, and the validation layer names that
 * VU the moment the acquire goes first.
 *
 * createSyncObjects() creates the frame fences signaled, because the first frame of
 * a slot has no earlier submit of its own to wait for, so the first wait of a slot -
 * and the first wait after a swapchain rebuild, which is what made those fences -
 * answers at once. */
bool VKGraphics::waitForFrameSlotFence() {
    try {
        std::array<vk::Fence, 1> armed = { *inFlightFences[frameIndex] };
        static_cast<void>(device.waitForFences(armed, vk::True,
                                              std::numeric_limits<uint64_t>::max()));
        device.resetFences(armed);
    } catch (const std::exception &exc) {
        Util::Log(0, "waiting the frame fence failed: %s", exc.what());
        renderFault = true;
        return false;
    }
    return true;
}

bool VKGraphics::NewFrame() {
    if (!initialized) {
        return false;
    }
    frameOpen = false;

    const bool stopping = ShouldQuit();

    /* ---- screenshot arming ----
     * screenshotFrame >= 0 : grab exactly that frame (reproducible headless runs),
     * screenshotFrame  < 0 : grab the last frame the engine draws before it stops. */
    if (!options.screenshotPath.empty() && !captureWritten && !captureSubmitted) {
        if (options.screenshotFrame >= 0 && frameCounter == options.screenshotFrame) {
            captureNextFrame = true;
        } else if (options.screenshotFrame < 0 && stopping) {
            captureNextFrame = true;
        }
    }
    if (stopping && !captureNextFrame) {
        return false;   // nothing more to draw: the caller leaves the loop
    }

    /* ---- wait for the frame that used this slot two frames ago ----
     * This slot's fence was armed by SubmitFrame() two frames ago and is waited
     * here, which is what makes it safe to overwrite this slot's vertex and
     * uniform buffers, to reset its descriptor pool, to destroy the textures that
     * frame was still sampling and to read back the screenshot it copied out - and
     * what frees this slot's present-complete semaphore for the acquire below,
     * which is what waitForFrameSlotFence() is for. */
    if (!waitForFrameSlotFence()) {
        return false;
    }

    if (captureSubmitted && captureFrameSlot == frameIndex && !captureWritten) {
        finishCapture();     // the grabbed frame is finished, its pixels are readable
    }
    drainRetiredResources();
    /* ---- acquire the image to draw into ----
     * Nothing is waited for here before asking, because the waiting that matters
     * has already been done above: acquireNextImage only hands back an image the
     * presentation engine is done with, this slot's frame fence has just been
     * waited for - which is also what frees its present-complete semaphore of the
     * wait that frame's submit was doing on it - and the first thing this engine
     * writes into the image happens in SubmitFrame(), after this function returns.
     * Handing the acquire the frame fence as well would only put two owners on one
     * object, so it is told no fence but this frame's own acquire fence, which is
     * what the waits below are for.
     *
     * An acquire that runs out of its timeout is not a failure and not the end of
     * the frame either: the request stays outstanding, and while it does the
     * semaphore it has not signalled yet is in use, so asking again with the same
     * semaphore is forbidden (VUID-vkAcquireNextImageKHR-semaphore-01779) and
     * would leave the first request's signal unclaimed.  A fence, on the other
     * hand, can be waited for from here, so this loop waits for the acquire it
     * already has while letting the window system change underneath it.  An
     * iconified window therefore pauses the game instead of ending it, a restore
     * hands the image over, and a close or a quit request ends the run - and it
     * never spins, because the acquire has already sat on the semaphore for a
     * tenth of a second and every look at the fence sits for a twentieth. */
    const uint64_t acquireTimeout = 100000000;   // 0.1 s, in nanoseconds
    const uint64_t acquireLook  =  50000000;     // a look at the acquire fence: 0.05 s
    bool haveImage = false;
    bool waitedForWindow = false;
    int recreations = 0;
    std::array<vk::Fence, 1> armed = { *acquireFence };
    while (!haveImage) {
        vk::Result acquireResult = vk::Result::eTimeout;
        uint32_t acquired = 0;
        try {
            std::tie(acquireResult, acquired) =
                swapChain.acquireNextImage(acquireTimeout,
                                           *presentCompleteSemaphores[frameIndex],
                                           *acquireFence);
        } catch (const vk::OutOfDateKHRError &) {
            acquireResult = vk::Result::eErrorOutOfDateKHR;
        } catch (const std::exception &exc) {
            Util::Log(0, "acquireNextImage failed: %s", exc.what());
            renderFault = true;
            return false;
        }
        imageIndex = acquired;

        if (acquireResult == vk::Result::eSuccess || acquireResult == vk::Result::eSuboptimalKHR) {
            /* "Acquired" only means the request was answered: the image is really
             * the presentation engine's no longer once the acquire fence signals,
             * which is the point after which drawing into it is safe.  The wait
             * answers straight away in the ordinary case, because an acquire that
             * answered with a result had already completed. */
            try {
                static_cast<void>(device.waitForFences(armed, vk::True,
                                                       std::numeric_limits<uint64_t>::max()));
                device.resetFences(armed);
            } catch (const std::exception &exc) {
                Util::Log(0, "waiting the acquire fence failed: %s", exc.what());
                renderFault = true;
                return false;
            }
            haveImage = true;
        } else if (acquireResult == vk::Result::eTimeout || acquireResult == vk::Result::eNotReady) {
            /* From here on the request is outstanding: this acquire has not answered,
             * and the semaphore and the fence it was going to signal are in use until
             * it does - which, if the frame loop ends before it does, means the
             * teardown may not destroy either until the swapchain they were asked
             * against is gone (see releaseVulkanObjects and acquireOutstanding). */
            acquireOutstanding = true;
            if (!waitedForWindow) {
                Util::Log(2, "the window has no swapchain image to give (iconified?); waiting");
                waitedForWindow = true;
            }
            bool settled = false;
            while (!settled) {
                if (WindowCloseRequested() || QuitRequested()) {
                    /* Off to Shutdown() with an acquisition still outstanding, which
                     * is the one state the teardown has to know about: the semaphore
                     * and this fence are still in use until the swapchain they were
                     * asked against is gone, and releaseVulkanObjects() destroys them
                     * in that order. */
                    Util::Log(2, "leaving with an acquire still outstanding");
                    return false;
                }
                glfwWaitEventsTimeout(0.05);   // a restore, a resize or a close wakes us
                try {
                    if (device.waitForFences(armed, vk::True, acquireLook) == vk::Result::eSuccess) {
                        device.resetFences(armed);
                        settled = true;
                        /* Waited for and taken back: the request that was outstanding
                         * is over, so nothing is using this fence or this frame's
                         * present-complete semaphore any more. */
                        acquireOutstanding = false;
                    }
                } catch (const std::exception &exc) {
                    Util::Log(0, "waiting the acquire fence failed: %s", exc.what());
                    renderFault = true;
                    return false;
                }
            }
            /* The outstanding acquire did complete: the image it reserved is the
             * one it named when it ran out of its timeout, and its signal has been
             * waited for and reset above. */
            haveImage = true;
        } else {
            /* Out of date / surface lost / incomplete: rebuild everything that
             * depends on the window size and try again.  A rebuild hands this slot
             * a brand new frame fence and new semaphores, so the frame fence has to
             * be waited for again afterwards - the wait has to be on the objects
             * this frame really uses, not on ones that were just destroyed.  Only
             * the rebuilds are bounded: a swapchain that goes out of date four times
             * in a row is not a window somebody is dragging. */
            if (++recreations > 3) {
                Util::Log(1, "the swapchain went out of date %d times in a row; giving up",
                          recreations);
                renderFault = true;
                return false;
            }
            Util::Log(2, "swapchain out of date while acquiring (result %s)",
                      vk::to_string(acquireResult).c_str());
            framebufferResized = false;
            suboptimalPresents = 0;   // out of date is a real change: the two answers start again
            if (!recreateSwapChain()) {
                /* Either the rebuild failed (a fault, which ShouldQuit() reports,
                 * so the caller's next look ends the loop) or the window was closed
                 * while the rebuild waited for it to have a size again. */
                return false;
            }
            /* The rebuild replaced this slot's frame fence and both of its
             * semaphores.  Waiting the new frame fence is what makes the submit
             * below arm an unsignaled fence rather than the signaled one a rebuild
             * starts out with. */
            if (!waitForFrameSlotFence()) {
                return false;
            }
            armed = { *acquireFence };   // this frame's acquire fence is new as well
        }
    }
    if (waitedForWindow) {
        Util::Log(2, "the window is handing out images again");
    }


    /* ---- staging buffer for a screenshot of this frame ----
     * Sized here and not where the grab was armed: the acquire above may just
     * have rebuilt the swapchain at another size, and the copy SubmitFrame()
     * records covers the image as it is *now*.  Making the buffer part of the
     * frame also means a run that only ever screenshots on request never
     * allocates one, and a grab that cannot get its buffer is dropped instead of
     * failing the frame - a missing screenshot should not take a game with it. */
    if (captureNextFrame) {
        try {
            createReadbackBuffer();
        } catch (const std::exception &exc) {
            Util::Log(0, "could not make room for a screenshot: %s", exc.what());
            captureNextFrame = false;
        }
    }

    /* ---- CPU side preparation of the frame ---- */
    ALCtrl::GetInstance().UpdateSE();     // retire finished sound effects
    if (movie) {
        movie->Update();                  // may replace a sprite texture
    }
    if (cameraDirty) {
        cameraDirty = false;
        markAllSpritesDirty();            // 3D billboards and 2D quads follow the camera
    }

    rebuildDrawList();
    for (size_t i = 0; i < drawList.size(); ++i) {
        if (drawList[i]->needUpdate) {
            drawList[i]->Update();        // bakes placement, size and colour shifts into the vertices
        }
    }
    updateUniformBuffers();
    uploadVertices();
    rebuildDescriptors();

    frameOpen = true;
    return true;
}

void VKGraphics::recordCommandBuffer(uint32_t swapChainImageIndex, bool capture) {
    /* The command buffers are allocated once and re-recorded every frame (the
     * pool was created with eResetCommandBuffer for exactly that). */
    vk::raii::CommandBuffer &cmd = commandBuffers[frameIndex];
    cmd.reset();

    vk::CommandBufferBeginInfo beginInfo{};
    beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
    cmd.begin(beginInfo);

    /* One helper for every layout transition of the swapchain image of this frame
     * (there are at most three: into the colour attachment, optionally into the
     * transfer source for a screenshot, and out to the presentation engine). */
    auto barrier = [&](vk::ImageLayout oldLayout, vk::ImageLayout newLayout,
                       vk::PipelineStageFlagBits2 srcStage, vk::PipelineStageFlagBits2 dstStage,
                       vk::AccessFlagBits2 srcAccess, vk::AccessFlagBits2 dstAccess) {
        vk::ImageMemoryBarrier2 imageBarrier{};
        imageBarrier.srcStageMask = srcStage;
        imageBarrier.dstStageMask = dstStage;
        imageBarrier.srcAccessMask = srcAccess;
        imageBarrier.dstAccessMask = dstAccess;
        imageBarrier.oldLayout = oldLayout;
        imageBarrier.newLayout = newLayout;
        imageBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imageBarrier.image = swapChainImages[swapChainImageIndex];
        imageBarrier.subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 };

        vk::DependencyInfo dependency{};
        dependency.dependencyFlags = vk::DependencyFlagBits::eByRegion;
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &imageBarrier;
        cmd.pipelineBarrier2(dependency);
    };

    /* vkAcquireNextImageKHR hands back an image whose layout - and contents - are
     * undefined, and a presentation engine is free to have left the image in any
     * layout it liked.  Naming UNDEFINED as the old layout says exactly that: the
     * contents do not matter, and they do not here because the colour attachment
     * is cleared.  The transition is recorded explicitly rather than left to the
     * implicit one of vkCmdBeginRendering so that every layout the later commands
     * name is one the command buffer has actually been told about. */
    barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
            vk::PipelineStageFlagBits2::eNone, vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            vk::AccessFlagBits2::eNone, vk::AccessFlagBits2::eColorAttachmentWrite);

    /* Dynamic rendering (core since Vulkan 1.3) replaces the render pass object:
     * the attachments and their load/store operations are named per frame, which
     * is convenient here because the depth attachment is created and destroyed
     * together with the swapchain. */
    vk::RenderingAttachmentInfo colorAttachment{};
    colorAttachment.imageView = *swapChainImageViews[swapChainImageIndex];
    /* The layout the attachment is used *in* for this render pass.  The image
     * itself arrives in an undefined layout (vkAcquireNextImageKHR does not carry
     * layout information) and is brought into COLOR_ATTACHMENT_OPTIMAL by the
     * barrier above, because vkCmdBeginRendering - unlike a render pass object -
     * transitions nothing: an attachment is used in exactly the layout it is
     * named in, and declaring one here does not put the image into it. */
    colorAttachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
    colorAttachment.loadOp = vk::AttachmentLoadOp::eClear;       // every frame starts black
    colorAttachment.storeOp = vk::AttachmentStoreOp::eStore;     // ... and is presented
    colorAttachment.clearValue.color.float32[0] = 0.0f;
    colorAttachment.clearValue.color.float32[1] = 0.0f;
    colorAttachment.clearValue.color.float32[2] = 0.0f;
    colorAttachment.clearValue.color.float32[3] = 1.0f;

    /* ---- the depth buffer: its layout, and the frame that came before this one
     *
     * The depth image is the one attachment that outlives a single frame: it is
     * built with the swapchain and every frame of the run clears it, writes it
     * and tests against it.  Two things follow that the barriers above say nothing
     * about, because they all name the colour image of this frame.
     *
     * Its layout.  createDepthResources() makes the image in
     * VK_IMAGE_LAYOUT_UNDEFINED and nothing ever changes that, while the render
     * pass below names DEPTH_ATTACHMENT_OPTIMAL - and, as just said about the
     * colour attachment, vkCmdBeginRendering does not move an image into the
     * layout it is told about.  So the transition is recorded here.  UNDEFINED is
     * the honest old layout: the contents of a depth buffer that is about to be
     * cleared to 1.0 do not matter, which is precisely what UNDEFINED says.
     *
     * The previous frame.  Two frames are in flight and their submits wait for
     * nothing but the presentation semaphore of their own frame slot, which is
     * about the colour image; the acquire/present chain owns the ordering of the
     * colour images between frames, and nothing at all ordered this frame's depth
     * clear against the depth writes of the frame submitted before it.  Left to
     * itself, this frame's 3D sprites could be depth tested against a half-finished
     * picture of the frame before.  A barrier cannot span submissions by itself,
     * but Vulkan applies a dependency between submissions to the same queue
     * anyway, and a barrier that spells out its parameters joins this frame's
     * rendering to it: srcStageMask ALL_COMMANDS means "everything every earlier
     * submission on this queue does", and naming *this* queue's family on both
     * sides of the barrier - rather than VK_QUEUE_FAMILY_IGNORED on one of them,
     * which the validation layer correctly reads as an ownership handover from a
     * family that never released the image - is what makes it a dependency between
     * submissions rather than a local one.  The depth buffer needs it and the
     * colour images already have it through acquire and present, so it is spelled
     * out once, here, for the one attachment that is shared. */
    {
        vk::ImageMemoryBarrier2 depthBarrier{};
        depthBarrier.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
        depthBarrier.dstStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests
                                  | vk::PipelineStageFlagBits2::eLateFragmentTests;
        depthBarrier.srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead
                                   | vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        depthBarrier.dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead
                                   | vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        depthBarrier.oldLayout = vk::ImageLayout::eUndefined;
        depthBarrier.newLayout = vk::ImageLayout::eDepthAttachmentOptimal;
        depthBarrier.srcQueueFamilyIndex = queueIndex;
        depthBarrier.dstQueueFamilyIndex = queueIndex;
        depthBarrier.image = *depthImage;
        depthBarrier.subresourceRange = { vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1 };

        vk::DependencyInfo dependency{};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &depthBarrier;
        cmd.pipelineBarrier2(dependency);
    }

    vk::RenderingAttachmentInfo depthAttachment{};
    depthAttachment.imageView = *depthImageView;
    /* The depth image has a depth only aspect (see createDepthResources), so
     * DEPTH_ATTACHMENT_OPTIMAL - not the stencil variant - is the layout its
     * view covers, and the barrier above is what puts the image into it. */
    depthAttachment.imageLayout = vk::ImageLayout::eDepthAttachmentOptimal;
    depthAttachment.loadOp = vk::AttachmentLoadOp::eClear;       // 1.0 = nothing drawn yet
    /* The engine never reads the depth buffer back and never samples it, so what
     * a frame leaves in it is worthless to the next one - which is also why
     * DONT_CARE costs nothing here: the memory is not preserved across the frame
     * boundary in any case that matters. */
    depthAttachment.storeOp = vk::AttachmentStoreOp::eDontCare;
    depthAttachment.clearValue.depthStencil.depth = 1.0f;
    depthAttachment.clearValue.depthStencil.stencil = 0;

    vk::RenderingInfo rendering{};
    rendering.renderArea.offset.x = 0;
    rendering.renderArea.offset.y = 0;
    rendering.renderArea.extent = swapChainExtent;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &colorAttachment;
    rendering.pDepthAttachment = &depthAttachment;
    cmd.beginRendering(rendering);

    vk::Viewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(swapChainExtent.width);
    viewport.height = static_cast<float>(swapChainExtent.height);
    /* Vulkan's depth range is [0, 1] (GLM_FORCE_DEPTH_ZERO_TO_ONE was set when
     * building the projection matrices), so no y-flip of the viewport is needed. */
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    cmd.setViewport(0, std::array<vk::Viewport, 1>{ viewport });

    vk::Rect2D scissor{ .offset = { 0, 0 }, .extent = swapChainExtent };
    cmd.setScissor(0, std::array<vk::Rect2D, 1>{ scissor });

    std::array<vk::Buffer, 1> vertexBuffersRaw = { *vertexBuffers[frameIndex] };
    std::array<vk::DeviceSize, 1> offsets = { 0 };
    cmd.bindVertexBuffers(0, vertexBuffersRaw, offsets);
    cmd.bindIndexBuffer(*indexBuffer, 0, vk::IndexType::eUint16);

    /* Draw the whole scene in the order rebuildDrawList() decided: the 3D family
     * first, the orthographic family last.  The descriptor sets were laid out
     * for the DRAW GROUP list rebuildDescriptors() built, so this walks that
     * same list and the sets line up one by one: a sprite with a picture puts up
     * one group (its quad, drawn through the shared index buffer), and a sprite
     * with a model puts up one group per run of corners, drawn without indices
     * because flattening the model already repeated every shared corner three
     * times over (see Sprite3D::DrawGroups).  Only the pipeline (which differs
     * per family and blend mode) and the descriptor set of the group are bound;
     * the vertex and index buffers stay bound for the entire frame, and the
     * index buffer simply goes unread when a group has no indices to ask for. */
    int boundPipeline = -1;
    size_t setIndex = 0;
    for (size_t i = 0; i < frameGroups.size(); ++i) {
        SpriteBase *sprite = frameGroups[i].first;
        const SpriteBase::DrawGroup &group = frameGroups[i].second;
        const int family = sprite->IsOrtho() ? PG_PIPELINE_ORTHO : PG_PIPELINE_3D;
        const int pipelineIndex = family * BLEND_MODE_COUNT + sprite->blend;
        if (pipelineIndex != boundPipeline) {
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipelines[pipelineIndex]);
            boundPipeline = pipelineIndex;
        }
        std::array<vk::DescriptorSet, 1> set = { *slotDescriptorSets[frameIndex][setIndex] };
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipelineLayout, 0, set,
                               vk::ArrayProxy<const uint32_t>{});
        Util::Log(3, "draw sprite %d: %s pipeline %d, %d %s at %d, texture %dx%d, "
                     "first corner (%.2f, %.2f), third corner (%.2f, %.2f)",
                  sprite->handle, sprite->IsOrtho() ? "ortho" : "3d", pipelineIndex,
                  group.vertexCount, group.indexed ? "quad vertices" : "model corners",
                  sprite->baseVertex + group.firstVertex,
                  sprite->texWidth, sprite->texHeight,
                  sprite->vertices[group.firstVertex].pos.x,
                  sprite->vertices[group.firstVertex].pos.y,
                  sprite->vertices[group.firstVertex + 2].pos.x,
                  sprite->vertices[group.firstVertex + 2].pos.y);
        ++setIndex;
        if (group.indexed) {
            cmd.drawIndexed(static_cast<uint32_t>(SpriteBase::SharedIndices().size()), 1,
                            0,
                            static_cast<uint32_t>(sprite->baseVertex + group.firstVertex),
                            0);
        } else {
            cmd.draw(static_cast<uint32_t>(group.vertexCount), 1,
                     static_cast<uint32_t>(sprite->baseVertex + group.firstVertex), 0);
        }
    }

    cmd.endRendering();

    /* After endRendering the swapchain image is in COLOR_ATTACHMENT_OPTIMAL.  It
     * has to end the frame in PRESENT_SRC_KHR, and in TRANSFER_SRC_OPTIMAL first
     * when this frame is the one being screenshotted.  Both steps use the
     * `barrier` helper defined at the top of this function.  The copy fills the
     * staging buffer NewFrame() sized for this very extent; SubmitFrame() hands
     * that buffer, this extent and the frame buffer format to the grab, which is
     * what lets finishCapture() read the pixels correctly even if the window is
     * resized in between. */
    if (capture) {
        barrier(vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eTransferSrcOptimal,
                vk::PipelineStageFlagBits2::eColorAttachmentOutput, vk::PipelineStageFlagBits2::eTransfer,
                vk::AccessFlagBits2::eColorAttachmentWrite, vk::AccessFlagBits2::eTransferRead);

        vk::BufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;                       // tightly packed rows
        region.bufferImageHeight = 0;
        region.imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 };
        region.imageOffset.x = 0;
        region.imageOffset.y = 0;
        region.imageOffset.z = 0;
        region.imageExtent.width = swapChainExtent.width;
        region.imageExtent.height = swapChainExtent.height;
        region.imageExtent.depth = 1;
        cmd.copyImageToBuffer(swapChainImages[swapChainImageIndex], vk::ImageLayout::eTransferSrcOptimal,
                              *readbackBuffer, std::array<vk::BufferImageCopy, 1>{ region });

        barrier(vk::ImageLayout::eTransferSrcOptimal, vk::ImageLayout::ePresentSrcKHR,
                vk::PipelineStageFlagBits2::eTransfer, vk::PipelineStageFlagBits2::eBottomOfPipe,
                vk::AccessFlagBits2::eTransferRead, vk::AccessFlagBits2::eNone);
    } else {
        barrier(vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::ePresentSrcKHR,
                vk::PipelineStageFlagBits2::eColorAttachmentOutput, vk::PipelineStageFlagBits2::eBottomOfPipe,
                vk::AccessFlagBits2::eColorAttachmentWrite, vk::AccessFlagBits2::eNone);
    }

    cmd.end();
}

/* How many times in a row a "suboptimal" present is answered by rebuilding the
 * swapchain.  Two is what a real size change actually needs: the first rebuild
 * matches the surface as it is measured after the window settled, and the second
 * catches a compositor that reported one size to the query and presented another.
 * Anything past that is a presentation engine that simply prefers something else
 * from what this engine can ask for - the extents it wants are not a thing the
 * swapchain creation takes as an input, and recreateSwapChain() asks the window
 * for its size every time it runs, so a third rebuild buys the same swapchain and
 * a fourth buys it again, one full pipeline rebuild per frame, forever. */
static const int PG_SUBOPTIMAL_REBUILDS = 2;

void VKGraphics::SubmitFrame() {
    if (!frameOpen || !initialized) {
        return;
    }
    const bool capture = captureNextFrame;
    frameOpen = false;

    vk::CommandBuffer rawCommand = *commandBuffers[frameIndex];
    try {
        recordCommandBuffer(imageIndex, capture);

        vk::Semaphore waitSemaphore = *presentCompleteSemaphores[frameIndex];
        vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        vk::Semaphore signalSemaphores[1] = { *renderFinishedSemaphores[imageIndex] };

        vk::SubmitInfo submitInfo{};
        submitInfo.waitSemaphoreCount = 1;
        submitInfo.pWaitSemaphores = &waitSemaphore;
        submitInfo.pWaitDstStageMask = &waitStage;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &rawCommand;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = signalSemaphores;

        /* NewFrame() waited for this fence and reset it, so it is unsignalled and
         * unowned here; submitting on it is what tells the next frame of this slot
         * when the buffers may be rewritten again. */
        vk::Fence fence = *inFlightFences[frameIndex];
        queue.submit(submitInfo, fence);
    } catch (const std::exception &exc) {
        /* This frame is gone - recording broke or the queue refused the submit -
         * and the run cannot simply carry on with it.  This slot's fence was
         * waited for and reset in NewFrame(), and a submit is the only thing that
         * ever arms it, so the next frame of this slot would wait for a signal
         * that nothing is going to send; the present below would wait on a render
         * that was never queued, and the acquire of this frame already took the
         * slot's semaphore, which the failed submit may or may not have consumed.
         * Say so and mark the fault, which ends the loop through ShouldQuit()
         * before any of that happens, and leave the screenshot armed: its copy was
         * never submitted, so nothing has been grabbed. */
        Util::Log(0, "submitting a frame failed: %s", exc.what());
        renderFault = true;
        return;
    }

    if (capture) {
        /* The frame is on the GPU now and its pixels are on their way into the
         * staging buffer, so the buffer stops being "the next grab's scratch
         * space" and becomes the storage of a picture nobody has read yet: hand
         * it to the grab (a vk::raii move only transfers ownership, it destroys
         * nothing, so the VkBuffer the command buffer still refers to stays
         * alive).  finishCapture() gives it back once the bytes are out.
         *
         * The size and the frame buffer format are recorded with it because a
         * resize may land before anybody reads the pixels: the copy covers the
         * rectangle it was recorded for, and only the format that frame buffer
         * really has says whether red and blue have to be exchanged. */
        captureNextFrame = false;
        captureSubmitted = true;
        captureFrameSlot = frameIndex;
        captureWidth = swapChainExtent.width;
        captureHeight = swapChainExtent.height;
        captureFormat = swapChainSurfaceFormat.format;
        captureBuffer = std::move(readbackBuffer);
        captureMemory = std::move(readbackMemory);
        readbackBuffer = vk::raii::Buffer{ nullptr };
        readbackMemory = vk::raii::DeviceMemory{ nullptr };
        readbackCapacity = 0;
    }

    try {
        vk::Semaphore signal = *renderFinishedSemaphores[imageIndex];
        vk::SwapchainKHR swapchain = *swapChain;
        uint32_t presentIndex = imageIndex;

        vk::PresentInfoKHR presentInfo{};
        presentInfo.waitSemaphoreCount = 1;
        presentInfo.pWaitSemaphores = &signal;
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &swapchain;
        presentInfo.pImageIndices = &presentIndex;
        vk::Result presentResult = queue.presentKHR(presentInfo);
        if (forcedSuboptimalPresents > 0 && presentResult == vk::Result::eSuccess) {
            --forcedSuboptimalPresents;
            Util::Log(1, "PGSS_FORCE_SUBOPTIMAL: this present is being reported as "
                         "suboptimal (%d left to pretend)", forcedSuboptimalPresents);
            presentResult = vk::Result::eSuboptimalKHR;
        }
        if (presentResult == vk::Result::eErrorOutOfDateKHR) {
            framebufferResized = true;   // recreated by PumpEvents()
            suboptimalPresents = 0;      // a swapchain this size change outdates is a new story
        } else if (presentResult == vk::Result::eSuboptimalKHR) {
            /* "The frame will be shown, but I would rather you did it
             * differently."  The usual reason is that the surface has changed
             * since this swapchain was made and the image no longer matches it
             * exactly - which a rebuild answers, so it is worth doing, twice; see
             * PG_SUBOPTIMAL_REBUILDS above for where the twice comes from.  What
             * it must not turn into is a rebuild every frame: a compositor that
             * wants something this engine cannot ask for says so on every present,
             * and answering it is the most expensive thing in the frame, so from
             * the third time on the frame is shown as it is and the one line in
             * the log is the whole answer. */
            if (suboptimalPresents < PG_SUBOPTIMAL_REBUILDS) {
                ++suboptimalPresents;
                framebufferResized = true;   // recreated by PumpEvents()
                Util::Log(1, "presenting the frame was suboptimal: rebuilding the swapchain "
                             "(answer %d of %d)", suboptimalPresents, PG_SUBOPTIMAL_REBUILDS);
            } else if (suboptimalPresents == PG_SUBOPTIMAL_REBUILDS) {
                ++suboptimalPresents;        // this is now the "already said it" state
                Util::Log(1, "presenting is still suboptimal after %d rebuilds; the frames are "
                             "shown anyway - another rebuild would only ask the window for the "
                             "size it already has", PG_SUBOPTIMAL_REBUILDS);
            }
        }
    } catch (const vk::OutOfDateKHRError &) {
        framebufferResized = true;
        suboptimalPresents = 0;
    } catch (const std::exception &exc) {
        Util::Log(1, "presenting failed: %s", exc.what());
    }

    /* Average frame rate, fed to the scripts through PG_DISPLAY_FPS. */
    const double now = glfwGetTime();
    const double delta = now - lastFrameTime;
    if (delta > 1e-6) {
        const double instant = 1.0 / delta;
        fpsAverage = fpsAverage > 0.0 ? fpsAverage * 0.9 + instant * 0.1 : instant;
    }
    lastFrameTime = now;
    frameCounter += 1;

    frameIndex = (frameIndex + 1) % PG_MAX_FRAMES_IN_FLIGHT;
}

/* Writes the picture that recordCommandBuffer() copied out, as a PNG.
 *
 * Everything this needs - the buffer, its size, the frame buffer format - came
 * with the grab, so a window resize between the submit and this call cannot
 * confuse it: the rectangle and the byte order still describe the frame that was
 * actually copied.  Waiting for the device is kept as a safety net (the fence of
 * the grab's frame slot has usually passed by the time this runs, but
 * Shutdown() may read a grab whose slot nobody is going to wait for again). */
void VKGraphics::finishCapture() {
    captureSubmitted = false;
    if (static_cast<vk::Buffer>(captureBuffer) == nullptr || captureWidth == 0 || captureHeight == 0) {
        return;   // nothing is owed: no grab was submitted, or this one has been read
    }

    const uint32_t width = captureWidth;
    const uint32_t height = captureHeight;
    const vk::Format format = captureFormat;
    const vk::DeviceSize size = static_cast<vk::DeviceSize>(width) * height * 4;

    if (capturePath.empty()) {
        Util::Log(1, "screenshot dropped: the grabbed frame has nowhere to be written");
    } else {
        try {
            device.waitIdle();
            void *mapped = captureMemory.mapMemory(0, size);
            const unsigned char *pixels = static_cast<const unsigned char *>(mapped);
            /* The frame buffer rows come out top row first and the PNG wants them
             * the same way, but the image was sampled from a VkImage whose (0, 0) is
             * the top left - so no flipping is needed here. */
            std::vector<unsigned char> rgba(pixels, pixels + size);
            captureMemory.unmapMemory();

            /* The bytes arrived in the byte order of the frame buffer format, which
             * on X11 is usually B8G8R8A8 while a PNG - and the engine's own textures
             * - use R8G8B8A8.  Exchange the outer two bytes of every texel when that
             * is the format in use, or every screenshot is written with red and blue
             * the wrong way round. */
            if (format == vk::Format::eB8G8R8A8Srgb || format == vk::Format::eB8G8R8A8Unorm) {
                for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
                    std::swap(rgba[i], rgba[i + 2]);
                }
            }

            if (Util::WritePNG(capturePath, static_cast<int>(width), static_cast<int>(height), rgba.data())) {
                Util::Log(1, "screenshot written to '%s' (%dx%d)", capturePath.c_str(), width, height);
            } else {
                Util::Log(0, "could not write the screenshot to '%s'", capturePath.c_str());
            }
        } catch (const std::exception &exc) {
            Util::Log(0, "reading back the frame failed: %s", exc.what());
        }
    }
    captureWritten = true;   // never retry a failing grab, that would loop forever

    /* Hand the staging buffer back to the next grab rather than freeing it: it
     * is exactly the size a frame of this window needs, and createReadbackBuffer
     * recycles it or rebuilds it once it knows the size the next frame has. */
    if (static_cast<vk::Buffer>(readbackBuffer) == nullptr) {
        readbackBuffer = std::move(captureBuffer);
        readbackMemory = std::move(captureMemory);
        readbackCapacity = static_cast<size_t>(size);
    } else {
        /* Should not happen (a grab is only armed when no buffer is outstanding);
         * keep the live staging buffer and drop this one, image before memory. */
        Util::Log(2, "screenshot staging buffer replaced while another one was live");
        captureBuffer = vk::raii::Buffer{ nullptr };
        captureMemory = vk::raii::DeviceMemory{ nullptr };
    }
    captureWidth = 0;
    captureHeight = 0;
    captureFormat = vk::Format::eUndefined;
}

} // namespace PGSS

