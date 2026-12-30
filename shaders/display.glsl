// Translucent block displays are independent surfaces, even when many
// transformed blocks fit in one voxel. See display_bvh.hpp for node layout.
layout(constant_id = 3) const bool sceneHasDisplays = false;

vec3 displayVec(uint i) {
    return uintBitsToFloat(uvec3(brickVoxels[i],brickVoxels[i+1u],brickVoxels[i+2u]));
}

vec3 displayReciprocal(vec3 v) {
    return 1.0/mix(v,vec3(1e-30),equal(v,vec3(0.0)));
}

bool displayBounds(uint i, vec3 ro, vec3 inv, out float enter, out float leave) {
    vec3 a=(displayVec(i)-ro)*inv, b=(displayVec(i+4u)-ro)*inv;
    vec3 lo=min(a,b), hi=max(a,b);
    enter=max(max(lo.x,lo.y),lo.z);
    leave=min(min(hi.x,hi.y),hi.z);
    return leave>=max(enter,0.);
}

bool displayFace(uint i, vec3 ro, vec3 rd, out float t, out vec4 color) {
    mat3 rows=mat3(displayVec(i+11u),displayVec(i+14u),displayVec(i+17u));
    vec3 origin=(ro-displayVec(i+8u))*rows;
    vec3 dir=rd*rows;
    vec3 inv=displayReciprocal(dir);
    vec3 a=(-.5-origin)*inv, b=(.5-origin)*inv;
    vec3 lo=min(a,b), hi=max(a,b);
    uint axis=lo.y>lo.x ? 1u : 0u;
    if (lo.z>lo[axis]) axis=2u;
    t=lo[axis];
    if (t<0. || t>min(min(hi.x,hi.y),hi.z)) return false;
    uint face=2u*axis+uint(dir[axis]>0.);
    vec2 uv=computeFaceUv(face,clamp(origin+dir*t+.5,0.,1.));
    uint layer=getBlockFaceTex(brickVoxels[i+7u],face);
    color=textureLod(uBlockTex,vec3(uv,float(layer)),0.);
    vec3 n=normalize(rows[axis])*(dir[axis]>0. ? -1. : 1.);
    color.rgb*=dot(n*n,vec3(.6,n.y>=0. ? 1. : .5,.8));
    return color.a>0.;
}

#ifdef DISPLAY_QUERY
layout(set=0,binding=22) uniform accelerationStructureEXT glassAS;

// The hardware query is conservative and unordered. Recheck the packed
// bounds before committing, and process only the closest disjoint group.
uint nearestGlassGroup(uint root, vec3 ro, vec3 rd, vec3 inv, float tMin, float tMax, out float exitT) {
    uint ids=root-1u+brickVoxels[root-1u];
    rayQueryEXT query;
    rayQueryInitializeEXT(query,glassAS,gl_RayFlagsNoneEXT,255u,ro,tMin,rd,tMax);
    uint nearest=0u;
    float best=tMax;
    while (rayQueryProceedEXT(query)) {
        uint node=root-1u+brickVoxels[ids+rayQueryGetIntersectionPrimitiveIndexEXT(query,false)];
        float enter,leave;
        if (displayBounds(node,ro,inv,enter,leave) && leave>=tMin) {
            float t=max(enter,tMin);
            if(t<best) {
                best=t;
                exitT=leave;
                nearest=node;
                rayQueryGenerateIntersectionEXT(query,t);
            }
        }
    }
    return nearest;
}

#endif

// Pre-multiplied front-to-back composition. A disjoint split guarantees
// geometric order along the ray, so the entire stack takes one traversal.
// Only a crossing split needs repeated nearest-hit queries. Preserve the
// pending siblings above that subtree on the same bounded traversal stack.
void compositeDisplayGroup(uint root, uint group, vec3 ro, vec3 rd, vec3 inv, float start, float limit,
                           inout vec3 rgb, inout float remain) {
    float enter,leave;
    uint stack[32];
    uint top=0u, node=group, restart=0u, base=0u;
    uint previous=0u, chosen=0u;
    float cursor=-1., closest=limit;
    vec4 best=vec4(0);
    for (;;) {
        if (displayBounds(node,ro,inv,enter,leave) && enter<=closest && leave>=cursor) {
            uint right=brickVoxels[node+3u];
            if (right!=0u) {
                uint split=brickVoxels[node+7u];
                // Nested overlaps are already covered by the outer search.
                if (restart==0u && (split&4u)!=0u) {
                    restart=node;
                    base=top;
                }
                right+=root-1u;
                uint left=node+8u;
                bool reverse=rd[split&3u]<0.;
                stack[top++]=reverse ? left : right;
                node=reverse ? right : left;
                continue;
            }
            float t;
            vec4 tex;
            if (displayFace(node,ro,rd,t,tex) && t>=start && t<limit) {
                if (restart==0u) {
                    rgb+=remain*tex.a*tex.rgb;
                    remain*=1.-tex.a;
                    if (remain<.0005) break;
                } else if ((t>cursor || (t==cursor && node>previous)) &&
                           (t<closest || (t==closest && node<chosen))) {
                    best=tex;
                    closest=t;
                    chosen=node;
                }
            }
        }
        if (restart!=0u && top==base) {
            if (chosen!=0u) {
                rgb+=remain*best.a*best.rgb;
                remain*=1.-best.a;
                if (remain<.0005) break;
                previous=chosen;
                cursor=closest;
                chosen=0u;
                closest=limit;
                node=restart;
                continue;
            }
            // No further hits here. Resume ordered traversal of the parent.
            restart=0u;
            cursor=-1.;
            previous=0u;
        }
        if (top==0u) break;
        node=stack[--top];
    }
}

vec4 displayLayers(vec3 ro, vec3 rd, float start, float limit) {
    if (!sceneHasDisplays || ubo.camSec.w==0) return vec4(0);
    uint root=uint(ubo.camSec.w);
    vec3 inv=displayReciprocal(rd);
    float enter,leave;
    if (!displayBounds(root,ro,inv,enter,leave) || enter>limit || leave<start) return vec4(0);
    // Keep sub-voxel separations representable when the camera is far away.
    float offset=max(0.,enter-max(1e-3,abs(enter)*1e-5));
    ro+=rd*offset;
    start-=offset;
    limit-=offset;
    vec3 rgb=vec3(0);
    float remain=1.;
#ifdef DISPLAY_QUERY
    // Groups have strictly disjoint bounds. Advance by one representable
    // distance beyond the exit, never by a fixed epsilon between thin panes.
    float walk=max(start,0.);
    while (walk<limit) {
        float exitT;
        uint group=nearestGlassGroup(root,ro,rd,inv,walk,limit,exitT);
        if (group==0u) break;
        compositeDisplayGroup(root,group,ro,rd,inv,start,limit,rgb,remain);
        if (remain<.0005 || exitT>=limit) break;
        walk=uintBitsToFloat(floatBitsToUint(max(exitT,walk))+1u);
    }
#else
    compositeDisplayGroup(root,root,ro,rd,inv,start,limit,rgb,remain);
#endif
    return vec4(rgb,1.-remain);
}
