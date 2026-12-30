#version 460

#include "entity_material.glsl"

layout(location = 0) in vec3 vWorldRel;
layout(location = 1) in vec3 vNormal;
// For partially covered MSAA pixels the pixel center may lie outside the
// face and sample a different part of the skin.
layout(location = 2) centroid in vec2 vUv;
layout(location = 3) flat in uint vTexLayer;
layout(location = 4) flat in uint vTintRgba;
layout(location = 5) flat in uint vFlags;
layout(location = 6) flat in vec4 vUvRect;

layout(location = 0) out vec4 outColor;

#ifdef EARLY_GLASS
layout(early_fragment_tests) in;
#endif
void main() {
    if (ubo.sliceBounds.z > 0.5) {
        float y = float(ubo.camSec.y) * 16. + ubo.camFract.y + vWorldRel.y;
        if (y < ubo.sliceBounds.x || y >= ubo.sliceBounds.y + 1.) discard;
    }
#ifdef EARLY_GLASS
    const bool blend = true;
    vec4 texel = texture(uBlockTex,vec3(vUv,float(vTexLayer)));
#else
    bool blend = (vFlags & 64u) != 0u;
    bool isGlyph = (vFlags & 2u) != 0u;
    vec4 texel;
    if ((vFlags & 4u) != 0u) {
        texel = blend ? texture(uBlockTex,vec3(vUv,float(vTexLayer)))
                      : sampleSharpEntityTex(uBlockTex, vUv, vTexLayer, vUvRect, false, dFdx(vUv), dFdy(vUv));
    } else {
        texel = sampleSharpEntityTex(uEntityTex, vUv, vTexLayer, vUvRect, isGlyph, dFdx(vUv), dFdy(vUv));
    }

    // Smooth derivative-sharpened coverage for MSAA on sign glyphs & cutout entities
    float covAlpha = texel.a;
    if (blend) {
        // Count the entry face only, including mirrored display transforms.
        vec3 direction = (pc.flags & 8u) != 0u ? ubo.frustumPlanes[0].xyz : vWorldRel;
        if (dot(direction,vNormal)>=0. || texel.a<=0.) discard;
    } else if (isGlyph || covAlpha < 0.99) {
        float fwA = max(fwidth(covAlpha), 1e-4);
        covAlpha = clamp((covAlpha - 0.5) / fwA + 0.5, 0.0, 1.0);
        if (covAlpha < 0.05) {
            discard;
        }
    }

#endif
    vec4 tint = unpackUnorm4x8(vTintRgba);
    vec3 albedo = texel.rgb * tint.rgb;
#ifndef EARLY_GLASS
    if ((vFlags & 32u) != 0u) {
        // Static portal layers in view space, continuous across adjacent blocks.
        if (dot(vWorldRel, vNormal) >= 0.0) discard;
        vec3 ray = normalize(vWorldRel);
        vec2 uv = ray.xy + vec2(0.4, 0.75) * ray.z;
        albedo = vec3(0.008, 0.014, 0.022);
        for (int i = 0; i < 8; ++i) {
            uv = mat2(0.8, 0.6, -0.6, 0.8) * uv + vec2(0.37, 0.17);
            vec2 st = fract(uv * (3.5 - 0.4 * float(i)));
            vec3 tc = vec3(vUvRect.xy + st * vUvRect.zw, float(vTexLayer));
            albedo += textureLod(uEntityTex, tc, 0.0).rgb *
                      mix(vec3(0.02, 0.10, 0.13), vec3(0.24, 0.54, 0.40), float(i) / 7.0);
        }
    }

#endif
    // Flip normal on back-facing double-sided triangles so thin parts shade smoothly
    vec3 n = normalize(vNormal);
    if (!blend && !gl_FrontFacing) {
        n = -n;
    }

    vec3 lit = shadeEntity(n,albedo,vFlags,vWorldRel);

#ifdef EARLY_GLASS
    float a = texel.a * tint.a;
    outColor = vec4(clamp(lit,0.,1.) * a, a);
#else
    if (blend) {
        // Hardware SrcAlpha blending supplies premultiplied colour to the resolve.
        gl_SampleMask[0] = -1;
        outColor = vec4(clamp(lit,0.,1.),texel.a*tint.a);
        return;
    }
    // Each surviving sample is opaque. A second multiplication by the
    // coverage during resolve would leave translucent holes on opaque skies.
    int samples = int(ubo.maxMeshletsPerBin.y);
    int covered = int(round(covAlpha * float(samples)));
    gl_SampleMask[0] = (1 << covered) - 1;
    outColor = vec4(clamp(lit, 0.0, 1.0), 1.0);
#endif
}
