// Linear radiance and coverage are never overwritten by the display filter.
struct PathPixel {
    vec4 mean;
    float depth;
    float secondMoment;
    uint normal;
    uint albedo;
};
float luminance(vec3 c) { return dot(c,vec3(.2126,.7152,.0722)); }
vec3 displayColor(vec3 rgb) {
    vec3 x = max(rgb,vec3(0.0))*ubo.frustumPlanes[5].x;
    vec3 mapped = (x*(2.51*x+0.03))/(x*(2.43*x+0.59)+0.14);
    return pow(clamp(mapped,0.0,1.0),vec3(1.0/2.2));
}

void resolvePath(uint bufIdx, vec4 mean) {
    vec3 rgb=mean.a>0.0 ? displayColor(mean.rgb/mean.a) : vec3(0);
    // A chosen display background must not be affected by exposure/tone mapping.
    if ((pc.flags&64u)!=0u && (pc.flags&128u)==0u) {
        rgb=mix(unpackUnorm4x8(ubo.maxMeshletsPerBin.x).rgb,rgb,mean.a);
        mean.a=1.0;
    }
    outRgba[bufIdx]=packUnorm4x8(vec4(rgb,mean.a));
}
