// Shared by CpuRaymarchCtx and the Vulkan compute shader. Keep BlockRenderInfo
// at 48 bytes: fluid material and boundary flags are per state, not per voxel.
#ifdef __cplusplus
using uint = uint32_t;
using vec2 = glm::vec2;
using vec3 = glm::vec3;
using vec4 = glm::vec4;
using ivec3 = glm::ivec3;
#define FL_CONST const
#define FL_REF(T) T&
uint fluidAt(ivec3 p) const {
    uint sid = sampleWorldVoxelState(p.x, p.y, p.z);
    return sid < blockCount ? blocks[sid].fluidData : 0u;
}
ivec3 fluidStep(uint d) const {
    return ivec3(kNormals[d][0], kNormals[d][1], kNormals[d][2]);
}
vec3 fluidLight(ivec3 p) const {
    if (!hasBrickLights) return lightmapRgb[240];
    uint a = sampleWorldLight(p.x, p.y, p.z);
    uint b = sampleWorldLight(p.x, p.y+1, p.z);
    return lightmapRgb[(std::max(a&240u,b&240u)) | std::max(a&15u,b&15u)];
}
#else
#define FL_CONST
#define FL_REF(T) inout T
uint fluidAt(ivec3 p) { return blocks[sampleWorldVoxelState(p)].fluidData; }
ivec3 fluidStep(uint d) { return kNormals[d]; }
vec3 fluidLight(ivec3 p) {
    uint a = sampleWorldLight(p);
    uint b = sampleWorldLight(p + ivec3(0,1,0));
    return texture(uLightmap, (vec2(max(a&15u,b&15u), max(a>>4u,b>>4u)) + 0.5) / 16.0).rgb;
}
#endif

bool sameFluid(uint a, uint b) FL_CONST {
    return (b & 0xf000u) != 0u && ((a ^ b) & 0x10000u) == 0u;
}
float fluidAmount(uint data) FL_CONST {
    return float((data >> 12u) & 15u) / 9.0f;
}
bool fluidBlocked(uint data, uint dir) FL_CONST {
    return (data & (1u << (19u + dir))) != 0u;
}

// A negative neighbor is solid and contributes no weight. For the horizontal
// flow vector use the local amount even when covered by another fluid cell.
float fluidNeighbor(ivec3 p, uint data, ivec3 stepDir, FL_REF(vec2) flow) FL_CONST {
    uint nb = fluidAt(p);
    float drop = 0.0f;
    float h = (nb & 0x20000u) != 0u ? -1.0f : 0.0f;
    if (sameFluid(data,nb)) {
        h = fluidAmount(nb);
        drop = fluidAmount(data) - h;
        if (sameFluid(data,fluidAt(p+ivec3(0,1,0)))) h = 1.0f;
    } else if (h == 0.0f && (nb & 0xf000u) == 0u) {
        uint lower = fluidAt(p-ivec3(0,1,0));
        if (sameFluid(data,lower))
            drop = fluidAmount(data) - (fluidAmount(lower) - 8.0f/9.0f);
    }
    flow += vec2(float(stepDir.x),float(stepDir.z)) * drop;
    return h;
}

vec2 fluidWeight(float h) FL_CONST {
    float w = h >= 0.8f ? 10.0f : (h >= 0.0f ? 1.0f : 0.0f);
    return vec2(h*w,w);
}

float fluidCorner(ivec3 p, uint data, float a, float b) FL_CONST {
    if (a >= 1.0f || b >= 1.0f) return 1.0f;
    vec2 sum = fluidWeight(fluidAmount(data)) + fluidWeight(a) + fluidWeight(b);
    if (a > 0.0f || b > 0.0f) {
        uint diag = fluidAt(p);
        if (sameFluid(data,diag)) {
            if (sameFluid(data,fluidAt(p+ivec3(0,1,0)))) return 1.0f;
            sum += fluidWeight(fluidAmount(diag));
        } else if ((diag & 0x20000u) == 0u) {
            sum.y += 1.0f;
        }
    }
    return sum.x / sum.y;
}

// NW, SW, SE, NE. Adjacent cells share the same corner samples. The two
// triangles share NW--SE, as in the client's quad index buffer.
vec4 fluidHeights(ivec3 p, uint data, FL_REF(vec2) flow) FL_CONST {
    float h[4];
    vec4 result;
    for (int i=0; i<4; ++i) {
        uint d = i==0 ? 1u : (i==1 ? 4u : (i==2 ? 0u : 5u));
        ivec3 offset = fluidStep(d);
        h[i] = fluidNeighbor(p+offset,data,offset,flow);
    }
    for (int i=0; i<4; ++i) {
        ivec3 offset = ivec3(i<2 ? -1 : 1,0,(i==0 || i==3) ? -1 : 1);
        result[i] = fluidCorner(p+offset,data,h[i],h[(i+3)&3]);
    }
    return result;
}

float localFluidHeight(vec4 h, vec3 p) FL_CONST {
    return p.x < p.z ? h.x + (h.y-h.x)*p.z + (h.z-h.y)*p.x
                     : h.x + (h.w-h.x)*p.x + (h.z-h.w)*p.z;
}

// Shared by the exact voxel walk and homogeneous spans with uniform lighting.
void absorbWater(ivec3 gv, float t0, float distanceInWater, FL_REF(TransState) ts) FL_CONST {
    if (distanceInWater <= 0.0f || mediumAbsorption() <= 0.0f) return;
    if (ts.firstT < 0.0f) ts.firstT = t0;
    float absorbed = 1.0f-exp(-mediumAbsorption() * distanceInWater);
    ts.accum += ts.remain * absorbed * resolveTint(3u,2u,65535u) * fluidLight(gv);
    ts.remain *= 1.0f-absorbed;
}

// A glass span can reuse the previous surface only for the exact same state.
// If it could terminate the ray, keep the original voxel, normal and hit order.
bool skipGlassSpan(float dt, bool volume, FL_REF(TransState) ts) FL_CONST {
    if (!volume || ts.medSigma <= 0.0f) return true;
    float absorbed = 1.0f-exp(-ts.medSigma * dt);
    float remain = ts.remain * (1.0f-absorbed);
    if (remain < 0.03001f) return false;
    ts.accum += ts.remain * (ts.medRgb * absorbed);
    ts.remain = remain;
    return true;
}

// Return a hit only for opaque lava. Water composites into the same front to
// back accumulator as glass. stopT is the nearest solid model in this voxel.
bool traceFluid(ivec3 gv, uint sid, vec3 ro, vec3 rd, vec3 rdDx, vec3 rdDy,
                float t0, float t1, uint entryDir, float stopT, bool volume,
                FL_REF(TransState) ts, FL_REF(HitInfo) hit) FL_CONST {
    if (t1 <= t0 || stopT <= t0 + 0.00001f) return false;
    uint data = blocks[sid].fluidData;
    bool lava = (data & 0x10000u) != 0u;
    uint above = fluidAt(gv+ivec3(0,1,0));
    bool covered = sameFluid(data,above);
    vec3 start = (ro-vec3(gv)) + rd*t0;
    vec3 finish = start + rd*(t1-t0);
    vec2 flow = vec2(0.0f);
    vec4 h = vec4(1.0f);
    bool top = !covered && !fluidBlocked(data,2u);
    if (!covered) {
        h = fluidHeights(gv,data,flow);
        if (fluidBlocked(above,3u) && h.x==1.0f && h.y==1.0f && h.z==1.0f && h.w==1.0f)
            top = false;
        if (top) h -= vec4(0.001f);
    }

    // Surface intersections in travel order: entry wall, sloped top, exit wall.
    // Never count a boundary shared by two cells of the same liquid.
    float topT = t1 + 1.0f;
    vec3 normal = vec3(0,1,0);
    if (top) {
        for (int tri=0; tri<2; ++tri) {
            vec3 n = tri==0 ? vec3(h.y-h.z,1.0f,h.x-h.y) : vec3(h.x-h.w,1.0f,h.w-h.z);
            float denom = dot(rd,n);
            if (denom > -1e-7f && denom < 1e-7f) continue;
            float dt = (h.x-dot(n,start))/denom;
            if (dt < -0.00001f || dt > t1-t0+0.00001f || t0+dt >= topT) continue;
            vec3 p = start+rd*dt;
            if (tri==0 ? p.x>p.z+0.00001f : p.z>p.x+0.00001f) continue;
            topT = t0+dt;
            normal = n;
        }
    }
    vec3 sideDist = vec3(rd.x>0.0f ? 1.0f-finish.x : finish.x,
                         rd.y>0.0f ? 1.0f-finish.y : finish.y,
                         rd.z>0.0f ? 1.0f-finish.z : finish.z);
    uint exitDir = sideDist.x < sideDist.y && sideDist.x < sideDist.z ? (rd.x>0.0f ? 0u : 1u)
                 : sideDist.y < sideDist.z ? (rd.y>0.0f ? 2u : 3u) : (rd.z>0.0f ? 4u : 5u);
    vec3 light = vec3(1.0f);
    bool hasLight = false;
    resetTransMedia(ts);
    for (int face=0; face<3; ++face) {
        float t = (face==0 ? t0 : (face==1 ? topT : t1));
        if (t > t1 + 0.00001f || t >= stopT-0.00001f || t < 0.0f) continue;
        uint dir = face==0 ? entryDir : (face==1 ? 2u : exitDir);
        vec3 p = start + rd*(t-t0);
        vec3 n = normal;
        vec3 u = vec3(1,0,0);
        vec3 v = vec3(0,0,1);
        vec2 uv = vec2(p.x,p.z);
        uint layer = data & 4095u;
        if (face==1) {
            if (dot(flow,flow) > 1e-10f) {
                vec2 f = normalize(flow)*0.5f;
                u = vec3(f.y,0,-f.x);
                v = vec3(f.x,0,f.y);
                vec3 rel = p - vec3(0.5f);
                uv = vec2(0.5f) + vec2(dot(rel,u),dot(rel,v));
                layer += 1u;
            }
        } else {
            if (dir >= 6u || dir==2u || (face==2 && dir==3u) || fluidBlocked(data,dir)) continue;
            ivec3 offset = fluidStep(dir);
            n = vec3(offset);
            // A ray starting inside the voxel has no entry face.
            if (dot(p-vec3(0.5f),n)<0.499f) continue;
            uint nb = fluidAt(gv+offset);
            if (sameFluid(data,nb) || fluidBlocked(nb,dir^1u)) continue;
            if (dir!=3u) {
                if (p.y > localFluidHeight(h,p)) continue;
                bool overlayFace = !lava && (nb & 0x40000u)!=0u;
                if (overlayFace && face==2) continue;
                layer += overlayFace ? 2u : 1u;
                u = vec3(-n.z,0,n.x)*0.5f;
                v = vec3(0,-0.5f,0);
                uv = vec2(0.25f+dot(p-vec3(0.5f),u), (1.0f-p.y)*0.5f);
            }
        }
        vec4 texel = samplePlaneTexGrad(layer,uv,n,u,v,t,rd,rdDx,rdDy,vec2(1.0f));
        vec3 rgb = vec3(texel.x,texel.y,texel.z);
        if (lava) {
            hit.hit = true;
            hit.isWater = false;
            hit.isCustomOrCross = false;
            hit.disableAo = false;
            hit.t = t;
            hit.dir = 6u;
            hit.stateId = sid;
            hit.vox = gv;
            hit.localPos = p;
            hit.albedo = vec4(rgb,1.0f);
            return true;
        }
        if (!hasLight) {
            light = fluidLight(gv) * resolveTint(3u,2u,65535u);
            hasLight = true;
        }
        float alpha = texel.w * (volume ? 0.25f : 1.0f);
        if (ts.firstT < 0.0f) ts.firstT = t;
        ts.accum += ts.remain * (alpha*kDirShade[dir]) * rgb * light;
        ts.remain *= 1.0f-alpha;
    }
    if (volume && !lava && mediumAbsorption() > 0.0f) {
        float endT = stopT<t1 ? stopT : t1;
        float split = topT<endT ? topT : endT;
        // At a downward crossing start.y can be exactly 1. A covered cell
        // is full even on that boundary and has no internal top intersection.
        bool immersed = covered || start.y < localFluidHeight(h,start);
        float distanceInWater = immersed ? split-t0 : endT-split;
        absorbWater(gv, t0, distanceInWater, ts);
    }
    return false;
}
#undef FL_CONST
#undef FL_REF
