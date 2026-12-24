/*
 * GLTF.hpp
 *
 *  Reading a glTF 2.0 scene into the geometry the engine can draw.
 *
 *  Both shapes of the format are accepted: a text `.gltf` whose buffers, binary
 *  blobs and pictures are separate files (or `data:` URIs inside the JSON), and
 *  a binary `.glb`, which carries the JSON and everything it points at in one
 *  file.  A `.glb` is what a modelling tool exports, so it is what a game script
 *  names; the `.gltf` shape is what a test writes by hand, and it is also the
 *  shape that shows that an image referenced by name - not embedded - is found
 *  next to the file that names it.
 *
 *  What a model means to *this* engine (see VKGraphics.hpp for the sprite
 *  classes): a mesh is a set of triangles with a position, a texture coordinate
 *  and a base colour picture per corner, sitting in a scene graph of nodes that
 *  place, spin and scale meshes.  That is all this module produces:
 *
 *      Model::parts      one entry per index run that is drawn with one material,
 *                        corners already moved into model space by the node
 *                        hierarchy that shows them
 *      Model::materials  the base colour factor and picture of each part, plus
 *                        the two things the engine can act on: is it see-through,
 *                        and are both of its sides solid
 *      Model::textures   every picture the materials ask for, already decoded to
 *                        RGBA (a glTF file holds PNG or JPEG bytes)
 *
 *  Things a glTF file may also carry and this engine has no use for are read
 *  past rather than emulated: normals and tangents (a sprite is lit by its
 *  texture, not by a light rig), skins and animation (a script moves a model by
 *  writing X / Y / Z / HorizRotate), metallic and roughness (there is no shader
 *  that could use them) and `KHR_draco_mesh_compression` (the triangles would
 *  have to be unpacked before anything could look at them).  `extensionsRequired`
 *  is checked for exactly that reason: a file whose *required* extension this
 *  loader does not implement is refused with a message that says which one,
 *  instead of being drawn with its compressed mesh silently missing.
 *
 *  glTF and this engine agree on the two conventions that matter most, which is
 *  why no axis flip or texture flip happens here: both are right handed with
 *  +Y up and -Z away from the viewer, and both put the origin of texture
 *  coordinates in the TOP-LEFT corner of the picture (glTF 2.0 specification
 *  3.9; the engine's textures are uploaded row 0 first and its quads map v = 0
 *  to the top row, see Sprite2D::Update).  tests/test_model3d.py checks that the
 *  two really do line up by drawing a mesh whose UVs run across a fixture
 *  picture texel for texel.
 *
 *  Created on: 2026-11-15
 *      Author: AClarkson
 */

#ifndef GLTF_HPP_
#define GLTF_HPP_

#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "Bitmap.hpp"
#include "PGSSEnums.h"

namespace PGSS {
namespace GLTF {

/* One corner of a mesh, in model space.
 *
 * A glTF mesh also carries a NORMAL (and sometimes a TANGENT) per corner.  They
 * are read past: this engine shades a sprite from its picture and from the hue /
 * brightness / opacity a script wrote, with no light in the scene, so a normal
 * would be decoded, transformed, uploaded to the GPU and never looked at. */
struct Corner {
    glm::vec3 position;
    glm::vec2 texCoord;
};

/* What this engine needs to know about one glTF material. */
struct Material {
    std::string name;
    /* pbrMetallicRoughness.baseColorFactor, 0..1 per channel.  It is multiplied
     * into the picture by whoever builds the texture (see Sprite3D in
     * VKGraphics.cpp); a material with no picture is drawn in this colour. */
    glm::vec4 baseColorFactor{1.0f, 1.0f, 1.0f, 1.0f};
    /* Index into Model::textures, or -1 for "no picture, just the factor". */
    int texture = -1;
    /* alphaMode: "BLEND" is true (the engine's regular blend does the same job
     * with no extra state); "MASK" and the default "OPAQUE" are false. */
    bool transparent = false;
    /* doubleSided: the engine culls no triangle anywhere, so both spellings look
     * the same on screen; it is kept so that a script can be told about it. */
    bool doubleSided = false;
};

/* One run of triangles that shares a material, already placed in model space by
 * the node that holds the mesh it came from. */
struct Part {
    std::string name;
    std::vector<Corner> corners;      // positions in model space
    std::vector<uint32_t> indices;    // three per triangle, indexes into `corners`
    int material = -1;                // index into Model::materials, -1 = the default
};

/* A whole scene, flattened: the node hierarchy has already been walked and its
 * transforms baked into the corner positions, because the engine bakes every
 * sprite's placement into its own vertices on the CPU (see the note in
 * sprite.vert about no model matrix). */
struct Model {
    std::string name;                 // file name without its directory or suffix
    std::vector<Part> parts;
    std::vector<Material> materials;  // indexed by Part::material
    std::vector<Bitmap> textures;     // indexed by Material::texture

    /* Bounding box of every corner, in model space.  A sprite uses it to stand
     * the model on its bottom centre and to answer ModelWidth / ModelHeight /
     * ModelDepth (see PGSSEnums.h). */
    glm::vec3 boundsMin{0.0f, 0.0f, 0.0f};
    glm::vec3 boundsMax{0.0f, 0.0f, 0.0f};

    uint32_t triangleCount = 0;       // sum of indices.size() / 3 over the parts
    uint32_t cornerCount = 0;         // sum of corners.size() over the parts

    bool empty() const { return parts.empty(); }
    void clear();

    /* Adds one part and folds it into the box and the two counts.  This is the
     * only way geometry gets into a Model, because that is what keeps the box a
     * sprite stands the model on and the vertex and triangle counts the read
     * only sprite attributes answer from drifting away from what is drawn. */
    void addPart(Part &&part);
};

/* Read `path` (a `.gltf` or a `.glb`, resolved through Util::ResolvePath like
 * every other asset name a script writes) and fill `out` with what can be
 * drawn from it.  Side car files named by a `.gltf` - buffers, `.bin` blobs and
 * pictures - are looked for next to that file first, and then through the
 * engine's search roots, so a model directory stays movable.
 *
 * Returns PG_ERR_OK when at least one mesh with triangles was found.  The
 * failure codes are the engine's own (PGSSEnums.h):
 *   PG_ERR_BAD_FILE           the file is not there, too small, or not a glTF
 *   PG_ERR_UNKNOWN_FORMAT     glTF 1.x, a required extension this loader does
 *                             not implement, a sparse accessor, a mode it cannot
 *                             turn into triangles
 *   PG_ERR_INVALID_ARG        `path` was empty
 * A model that parses but holds no mesh (a scene of empty nodes) comes back
 * PG_ERR_OK with `out` empty; the sprite then draws nothing, which is what a
 * script that names a scene of lights expects.
 *
 * A picture that cannot be decoded is not a failure: the material falls back to
 * the plain base colour and the run says which picture it could not read. */
int LoadModel(const std::string &path, Model &out);

/* File name suffixes this loader takes for `.gltf` / `.glb` (used by the sprite
 * class to tell a model request from a picture request). */
bool IsModelPath(const std::string &path);

} // namespace GLTF
} // namespace PGSS

#endif /* GLTF_HPP_ */
