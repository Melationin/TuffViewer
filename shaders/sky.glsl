vec3 evaluateSky(vec3 dir) {
    if ((pc.flags & 64u) != 0u) return unpackUnorm4x8(ubo.maxMeshletsPerBin.x).rgb;
    vec3 horizon = ubo.fogColor.rgb;
    vec3 zenith = ubo.skyZenith.rgb;

    float up = clamp(dir.y, 0.0, 1.0);
    vec3 skyCol = mix(horizon, zenith, pow(up, 0.55));
    if (dir.y < 0.0) {
        skyCol = mix(horizon, horizon * 0.72, clamp(-dir.y * 4.0, 0.0, 1.0));
    }

    vec3 sunD = normalize(ubo.sunDir.xyz);
    vec3 sunRight = abs(sunD.y) < 0.99
        ? normalize(cross(vec3(0.0, 1.0, 0.0), sunD))
        : vec3(1.0, 0.0, 0.0);
    vec3 sunUp = cross(sunD, sunRight);

    float sunDot = dot(dir, sunD);
    if (sunDot > 0.0) {
        float ux = abs(dot(dir, sunRight));
        float uy = abs(dot(dir, sunUp));
        float dSq = max(ux, uy);
        float sunVis = smoothstep(-0.08, 0.12, sunD.y);
        if (dSq < 0.072) {
            skyCol = mix(skyCol, vec3(1.0, 0.97, 0.84), sunVis);
        } else if (dSq < 0.145) {
            float halo = 1.0 - (dSq - 0.072) / 0.073;
            skyCol += vec3(0.32, 0.25, 0.14) * (halo * halo) * sunVis;
        }
    } else {
        vec3 moonD = -sunD;
        float ux = abs(dot(dir, sunRight));
        float uy = abs(dot(dir, sunUp));
        float dSq = max(ux, uy);
        float moonVis = smoothstep(-0.08, 0.12, moonD.y);
        if (dSq < 0.055) {
            skyCol = mix(skyCol, vec3(0.86, 0.90, 0.98), moonVis * 0.9);
        }
    }

    float horizonBlend = 1.0 - smoothstep(0.0, 0.18, abs(dir.y));
    return mix(skyCol, horizon, horizonBlend * 0.65);
}

vec3 rayDirForUv(vec2 uv) {
    vec2 ndc = uv * 2.0 - 1.0;
    vec4 pNear = ubo.invViewProj * vec4(ndc, 1.0, 1.0);
    vec4 pFar  = ubo.invViewProj * vec4(ndc, 0.0, 1.0);
    return normalize((pFar.xyz / pFar.w) - (pNear.xyz / pNear.w));
}
