#version 460

layout(std140, set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    vec4 frustumPlanes[6];
    ivec4 camSec;
    vec4 camFract;
    vec4 fogColor;
    vec4 skyZenith;
    vec4 sunDir;
    uvec4 maxDrawsPerPass;
    uvec4 maxMeshletsPerBin;
    uvec4 maxCustomDraws;
    vec4 sliceBounds;
    vec4 lodParams;
} ubo;

layout(std430, set = 0, binding = 1) readonly buffer EntityInstanceBuf {
    uvec4 records[]; // EntityPlacement array followed by the EntityStyle palette
};

layout(push_constant) uniform EntityDrawPC {
    vec3 originToCam; // scene.origin - camWorldPos
    uint width;
    float bandScaleY;
    float bandBiasY;
    uint bandRows;
    uint flags;
    uint reverseEnd;
} pc;

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

layout(location = 0) out vec3 vWorldRel;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUv;
layout(location = 3) flat out uint vTexLayer;
layout(location = 4) flat out uint vTintRgba;
layout(location = 5) flat out uint vFlags;
layout(location = 6) flat out vec4 vUvRect;

void main() {
    uint index = uint(gl_InstanceIndex);
    uvec4 placement = records[pc.reverseEnd != 0u ? pc.reverseEnd - 1u - index : index];
    uint base = placement.w;
    vec4 uvRect = uintBitsToFloat(records[base+3u]);
    uvec4 material = records[base+4u];
    mat4 model = mat4(uintBitsToFloat(records[base]),
                      uintBitsToFloat(records[base+1u]),
                      uintBitsToFloat(records[base+2u]),
                      uintBitsToFloat(uvec4(placement.xyz, material.w)));
    vec4 localWorld = model * vec4(inPos, 1.0);
    vec3 worldRel = localWorld.xyz + pc.originToCam;

    mat3 m3 = mat3(model);
    float det = determinant(m3);
    mat3 normalMat = (abs(det) > 1e-8) ? transpose(inverse(m3)) : mat3(1.0);
    vec3 wn = normalMat * inNormal;
    float nLen = length(wn);
    vNormal = (nLen > 1e-6) ? (wn / nLen) : vec3(0.0, 1.0, 0.0);

    vWorldRel = worldRel;
    vUv = uvRect.xy + inUv * uvRect.zw;
    vTexLayer = material.x;
    vTintRgba = material.y;
    vFlags = material.z;
    vUvRect = uvRect;

    vec4 clip = ubo.viewProj * vec4(worldRel, 1.0);
    clip.y = clip.y * pc.bandScaleY + clip.w * pc.bandBiasY;
    vec2 full = vec2(ubo.maxDrawsPerPass.zw);
    vec2 tile = vec2(pc.width,pc.bandRows);
    clip.xy = (clip.xy * full + clip.w*(full - tile - 2.0*vec2(ubo.maxDrawsPerPass.xy))) / tile;
    gl_Position = clip;
}
