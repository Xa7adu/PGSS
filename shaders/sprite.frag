/*
 * sprite.frag  --  fragment shader shared by BOTH pipeline families.
 *
 * Takes one texel of the sprite texture and applies, in this order:
 *   1. hue rotation    (fragColorShift.x, in radians, via the YIQ colour space)
 *   2. brightness      (fragColorShift.y, -1 = black .. +1 = white)
 *   3. global brightness of the whole scene (ubo.globals.x, 1 = unchanged)
 *   4. opacity         (fragColorShift.z, multiplied into the texel alpha)
 *
 * The original version computed `shiftedColor` and then still wrote the
 * unshifted texel to the output, so neither Hue nor Brightshift ever reached
 * the screen; the fixed version is below.
 *
 * Alpha is straight (not premultiplied): the pipeline blend states are
 *   regular   : SRC_ALPHA  * src + ONE_MINUS_SRC_ALPHA * dst
 *   add       : SRC_ALPHA  * src + ONE                  * dst
 *   subtract  : SRC_ALPHA  * src + ONE                  * dst, reversed
 * so partially transparent sprites lighten/darken the background proportionally
 * to their opacity.  Blend cannot be moved into the shader for the subtract
 * mode because a fragment shader cannot read the destination pixel.
 */
#version 450

layout(binding = 1) uniform sampler2D texSampler;

/* Same block as in sprite.vert; only the global brightness is used here. */
layout(binding = 0) uniform UniformBufferObject {
    mat4 view;
    mat4 proj;
    vec4 globals;
} ubo;

layout(location = 0) in vec3 fragColorShift;
layout(location = 1) in vec2 fragTexCoord;

layout(location = 0) out vec4 outColor;

/* Luma (Y) plus the two chroma axes (I, Q).  Rotating around the Y axis keeps
 * the perceived brightness of the pixel while changing its hue. */
const mat3 rgb2yiq = mat3(0.299,  0.5957,  0.2115,
                          0.587, -0.2745, -0.5226,
                          0.114, -0.3213,  0.3111);
const mat3 yiq2rgb = mat3(1.0, 1.0,     1.0,
                          0.9563, -0.2721, -1.1070,
                          0.6210, -0.6474,  1.7046);

vec3 shiftHueYIQ(vec3 color, float hueAngle) {
    vec3 yiq = rgb2yiq * color;
    float c = cos(hueAngle);
    float s = sin(hueAngle);
    yiq.yz = mat2(c, s, -s, c) * yiq.yz;   // rotate the chroma vector
    return yiq2rgb * yiq;
}

/* brightnessShift == -1 maps everything to black, 0 keeps the colour and +1
 * maps everything to white: a linear ramp towards black or towards white. */
vec3 shiftBrightness(vec3 color, float brightnessShift) {
    float p = max(brightnessShift, 0.0);
    return vec3(1.0, 1.0, 1.0) * p + color * (1.0 + brightnessShift - 2.0 * p);
}

void main() {
    vec4 texel = texture(texSampler, fragTexCoord);
    vec3 color = shiftBrightness(shiftHueYIQ(texel.xyz, fragColorShift.x), fragColorShift.y);
    color *= ubo.globals.x;                          // global scene brightness
    outColor = vec4(color, texel.w * fragColorShift.z);
}
