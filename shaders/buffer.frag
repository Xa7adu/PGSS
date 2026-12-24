#version 450

layout(binding = 1) uniform sampler2D texSampler;

layout(location = 0) in vec3 fragColorShift; // hue in radians, brightness shift from -1 to 1， opacity from 0 to 1
layout(location = 1) in vec2 fragTexCoord;

layout(location = 0) out vec4 outColor;

const mat3 rgb2yiq = mat3(0.299, 0.5957, 0.2115, 0.587, -0.2745, -0.5226, 0.114, -0.3213, 0.3111);
const mat3 yiq2rgb = mat3(1.0, 1.0, 1.0, 0.9563, -0.2721, -1.1070, 0.6210, -0.6474, 1.7046);

vec3 shiftHueYIQ(vec3 color, float hueAngle) {
    vec3 yiq = rgb2yiq * color;
    float c = cos(hueAngle);
    float s = sin(hueAngle);
    // Rotate the I and Q components
    yiq.yz = mat2(c, s, -s, c) * yiq.yz;
    return yiq2rgb * yiq;
}

vec3 shiftBrightness(vec3 color, float brightnessShift) {
    float p = max(brightnessShift, 0.0);
    vec3 newColor = vec3(1.0, 1.0, 1.0) * p + color * (1.0 + brightnessShift - p - p);
    return newColor;
}

void main() {
    vec4 fragColor = texture(texSampler, fragTexCoord);
    //vec3 shiftedColor = shiftBrightness(shiftHueYIQ(fragColor.xyz, fragColorShift.x), fragColorShift.y);
    //fragColor = vec4(fragColor.xyz, fragColor.w * fragColorShift.z);
    outColor = fragColor;
}