#version 450
layout(location=0) in vec3 position;
layout(location=1) in vec3 normal;
layout(location=2) in vec2 uv;
layout(location=3) in uvec4 joints;
layout(location=4) in vec4 weights;
layout(location=0) out vec3 worldNormal;
layout(location=1) out vec2 texCoord;
layout(location=2) out vec3 worldPosition;
layout(std140,binding=0) uniform Draw {
    mat4 mvp, model;
    vec4 color, eye;
    vec2 material;
    int mode, boneCount;
    mat4 bones[128];
} u;
void main() {
    mat4 skin = mat4(1);
    if (u.boneCount > 0) {
        mat4 sum = mat4(0);
        float total = 0;
        for (int i=0; i<4; ++i) {
            if (weights[i] > 0 && joints[i] < uint(u.boneCount)) {
                sum += weights[i] * u.bones[joints[i]];
                total += weights[i];
            }
        }
        if (total > 0) skin = sum / total;
    }
    vec4 p = skin * vec4(position,1);
    gl_Position = u.mvp * p;
    worldPosition = (u.model * p).xyz;
    worldNormal = transpose(inverse(mat3(u.model * skin))) * normal;
    texCoord = uv;
}
