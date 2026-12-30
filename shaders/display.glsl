// Translucent block displays are independent surfaces, even when many
// transformed blocks fit in one voxel. See display_bvh.hpp for node layout.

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

bool displayFace(uint records, uint key, vec3 ro, vec3 rd, out float t) {
    uint i=records+13u*(key>>3u);
    mat3 rows=mat3(displayVec(i+4u),displayVec(i+7u),displayVec(i+10u));
    vec3 origin=(ro-displayVec(i+1u))*rows;
    vec3 dir=rd*rows;
    vec3 inv=displayReciprocal(dir);
    vec3 a=(-.5-origin)*inv, b=(.5-origin)*inv;
    vec3 lo=min(a,b), hi=max(a,b);
    uint axis=lo.y>lo.x ? 1u : 0u;
    if (lo.z>lo[axis]) axis=2u;
    t=lo[axis];
    if (t<0. || t>min(min(hi.x,hi.y),hi.z)) return false;
    uint face=2u*axis+uint(dir[axis]>0.);
    // Use the original slab tie-break: a ray through an edge contributes once.
    if (face!=(key&7u)) return false;
    return true;
}

vec4 displayShade(uint records, uint key, vec3 ro, vec3 rd, float t) {
    uint i=records+13u*(key>>3u);
    mat3 rows=mat3(displayVec(i+4u),displayVec(i+7u),displayVec(i+10u));
    vec3 origin=(ro-displayVec(i+1u))*rows;
    vec3 dir=rd*rows;
    uint face=key&7u, axis=face>>1u;
    vec4 color;
    vec2 uv=computeFaceUv(face,clamp(origin+dir*t+.5,0.,1.));
    uint layer=getBlockFaceTex(brickVoxels[i],face);
    color=textureLod(uBlockTex,vec3(uv,float(layer)),0.);
    vec3 n=normalize(rows[axis])*(dir[axis]>0. ? -1. : 1.);
    color.rgb*=dot(n*n,vec3(.6,n.y>=0. ? 1. : .5,.8));
    return color;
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

// Insert into four sorted lanes and forward the displaced pair.
// Depth ties use the original instance/face ID across both vectors and batches.
void insertDisplay(inout vec4 depths, inout uvec4 keys, inout float t, inout uint key) {
    bvec4 move=lessThan(vec4(t),depths);
    move=mix(move,lessThan(uvec4(key),keys),equal(depths,vec4(t)));
    vec4 shifted=mix(depths.xxyz,vec4(t),not(bvec4(false,move.xyz)));
    uvec4 ids=mix(keys.xxyz,uvec4(key),not(bvec4(false,move.xyz)));
    if (move.w) { t=depths.w; key=keys.w; }
    depths=mix(depths,shifted,move);
    keys=mix(keys,ids,move);
}

void compositeDisplayRange(uint root,uint tree,vec3 ro,vec3 rd,vec3 inv,float start,float limit,
                           inout vec3 rgb,inout float remain) {
    float enter, leave;
    float cursor=start,searchStart=start;
    uint prev=0u;
    const uint K=8u;
    for (;;) {
        uint stack[32];
        // Keep only depths and face IDs. Sample textures in consumption order.
        vec4 lo=vec4(limit),hi=vec4(limit);
        uvec4 ilo=uvec4(0),ihi=uvec4(0);
        uint n=0u,top=0u;
        uint node=tree;
        // If nothing was dropped, eight hits do not imply a ninth.
        // Track the earliest possible unconsumed depth, including whole
        // subtrees pruned by the current batch's farthest hit.
        float deferred=limit;
        float farT=limit;
        for(;;){
            if(displayBounds(node,ro,inv,enter,leave) && enter<limit && leave>=searchStart) {
                if (enter>farT) deferred=min(deferred,enter);
                else {
                    uint right=brickVoxels[node+3u],meta=brickVoxels[node+7u];
                    if(right!=0u) {
                        right+=root-1u;
                        bool rev=rd[meta]<0.;
                        stack[top++]=rev?node+8u:right;
                        node=rev?right:node+8u;
                        continue;
                    }
                    for(uint i=0u;i<meta;++i) {
                        uint key=brickVoxels[node+8u+i];
                        float t;
                        if (!displayFace(root+7u,key,ro,rd,t) || t<cursor || t>=limit ||
                            (t==cursor && key+1u<=prev)) continue;
                        if (t>farT) {
                            deferred=min(deferred,t);
                            continue;
                        }
                        insertDisplay(lo,ilo,t,key);
                        insertDisplay(hi,ihi,t,key);
                        deferred=min(deferred,t);
                        n=min(n+1u,K);
                        farT=hi.w;
                    }
                }
            }
            if(top==0u)break;
            node=stack[--top];
        }
        for(uint i=0u;i<n;++i) {
            uint lane=i&3u;
            uint key=i<4u ? ilo[lane] : ihi[lane];
            float t=i<4u ? lo[lane] : hi[lane];
            vec4 c=displayShade(root+7u,key,ro,rd,t);
            rgb+=remain*c.a*c.rgb;
            remain*=1.-c.a;
            if(remain<.0005)break;
        }
        if(deferred>=limit || remain<.0005)break;
        // Only cull bounds with the lower bound. Preserve the exact cursor
        // and ID for equal-depth hits split across batches.
        searchStart=deferred;
        cursor=hi.w;
        prev=ihi.w+1u;
    }
}

vec4 displayLayers(vec3 ro, vec3 rd, float start, float limit) {
    if (ubo.camSec.w==0) return vec4(0);
    uint root=uint(ubo.camSec.w);
    vec3 inv=displayReciprocal(rd);
    float enter,leave;
    if (!displayBounds(root,ro,inv,enter,leave) || enter>limit || leave<start) return vec4(0);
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
        compositeDisplayRange(root,group,ro,rd,inv,start,limit,rgb,remain);
        if (remain<.0005 || exitT>=limit) break;
        walk=uintBitsToFloat(floatBitsToUint(max(exitT,walk))+1u);
    }
#else
    compositeDisplayRange(root,root-1u+brickVoxels[root+3u],ro,rd,inv,start,limit,rgb,remain);
#endif
    return vec4(rgb,1.-remain);
}