/*
 * sprite.vert  --  vertex shader shared by BOTH pipeline families.
 *
 * The engine feeds it four vertices per sprite plus a shared index buffer
 * { 0, 1, 2, 0, 2, 3 }:
 *
 *      v0(0,0) ---- v1(1,0)          triangles (0,1,2) and (0,2,3), which tile
 *         |             |            the quad along its v0-v2 diagonal
 *         |      uv     |            v0 = top left,     v1 = top right,
 *         |             |            v2 = bottom right, v3 = bottom left
 *      v3(0,1) ---- v2(1,1)
 *
 * so every sprite is two triangles covering its quad, drawn with one indexed
 * draw call and no degenerate vertices.
 *
 * A sprite showing a glTF model skips the index buffer instead: its vertices
 * are the model's triangles with every shared corner repeated three times,
 * drawn by a non-indexed call per picture.  Nothing in the engine culls a
 * back face, so the quad's index trick is a saving for picture sprites and
 * nothing a model needs (see Sprite3D in src/VKGraphics.cpp).
 *
 * Positions arrive already transformed to the space the *bound* projection
 * expects: window pixels for the orthographic pipeline, world coordinates for
 * the 3D one.  That is why the same shader works for both and why no model
 * matrix is needed: every sprite bakes its own placement into its vertices on
 * the CPU (which also lets the engine sort and flip sprites without touching
 * any matrix).
 */
#version 450

/* view / proj of the active pipeline family, see UniformBufferObject in
 * src/VKGraphics.hpp. */
layout(binding = 0) uniform UniformBufferObject {
    mat4 view;
    mat4 proj;
    vec4 globals;   // x: global brightness (1 = unchanged)
} ubo;

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inColorShift;  // hue radians, brightness -1..1, opacity 0..1
layout(location = 2) in vec2 inTexCoord;

layout(location = 0) out vec3 fragColorShift;
layout(location = 1) out vec2 fragTexCoord;

void main() {
    gl_Position = ubo.proj * ubo.view * vec4(inPosition, 1.0);
    fragColorShift = inColorShift;
    fragTexCoord = inTexCoord;
}
