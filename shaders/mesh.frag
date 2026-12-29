#version 450
layout(location=0) in vec3 worldNormal;
layout(location=1) in vec2 texCoord;
layout(location=2) in vec3 worldPosition;
layout(location=0) out vec4 outColor;
layout(std140,binding=0) uniform Draw {
    mat4 mvp, model;
    vec4 color, eye;
    vec2 material;
    int mode, boneCount;
    mat4 bones[128];
} u;
layout(binding=1) uniform sampler2D albedo;
void main() {
    vec3 n = dot(worldNormal,worldNormal) > 0 ? normalize(worldNormal) : vec3(0,0,1);
    if (u.mode == 3) { outColor = vec4(.5 + .5*n,1); return; }
    if (u.mode == 4) { outColor = vec4(fract(texCoord),0,1); return; }
    vec4 base = u.color * texture(albedo, texCoord);
    if (u.mode != 0) { outColor = base; return; }
    if (!gl_FrontFacing) n = -n;
    vec3 l = normalize(vec3(.45,.75,1));
    vec3 v = normalize(u.eye.xyz - worldPosition);
    float diffuse = max(dot(n,l),0);
    float metal = clamp(u.material.x,0,1);
    float rough = clamp(u.material.y,0,1);
    float power = mix(128,4,rough*rough);
    float spec = pow(max(dot(n,normalize(l+v)),0), power);
    vec3 f0 = mix(vec3(.04),base.rgb,metal);
    vec3 lit = base.rgb*(.18 + .82*diffuse*(1-metal)) + f0*spec*diffuse;
    outColor = vec4(lit,base.a);
}
