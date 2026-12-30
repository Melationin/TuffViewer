#version 460
#ifdef ENTITY_RAY_QUERY
#extension GL_EXT_ray_query : require
layout(set=0,binding=7) uniform accelerationStructureEXT entityAS;
#endif
#include "entity_material.glsl"

layout(std430,set=0,binding=1) readonly buffer Instances { uvec4 records[]; };
layout(std430,set=0,binding=4) readonly buffer Tree { uvec4 nodes[]; };
layout(std430,set=0,binding=6) readonly buffer Guide { vec4 depths[]; };
layout(location=0) out vec4 outColor;
layout(constant_id=0) const bool translucentPass=false;

struct Ray { vec3 origin, dir, dx, dy; };
struct Hit { float t; uint index, face; vec4 color; };
vec3 reciprocal(vec3 v) { return 1./mix(v,vec3(1e-30),equal(v,vec3(0))); }
vec3 xyz(uint i) { return uintBitsToFloat(nodes[i].xyz); }

bool intersects(uint i, vec3 ro, vec3 inv, float start, float limit) {
    vec3 a=(xyz(i)-ro)*inv, b=(xyz(i+1)-ro)*inv;
    vec3 lo=min(a,b), hi=max(a,b);
    return max(max(lo.x,lo.y),max(lo.z,start))<=min(min(hi.x,hi.y),min(hi.z,limit));
}

// Share the cutout, winding, ordering and filtering rules across both traversals.
bool shadeCandidate(uint idx, uvec4 placement, mat3 inv, uvec4 mesh, vec3 ro, vec3 rd,
                    uint node, Ray ray, bool alpha, Hit prev, inout Hit hit,
                    uint primitive, float hardwareT, vec2 hardwareBary) {
    vec3 a=xyz(node), e=xyz(node+1), f=xyz(node+2);
    vec3 p=cross(rd,f);
    float det=dot(e,p);
    if (abs(det)<1e-20) return false;
#ifdef ENTITY_RAY_QUERY
    float t=hardwareT;
    vec2 bary=hardwareBary;
    if (nodes[node+1].w!=0u) {
        if ((primitive&1u)==0u) bary.x+=bary.y;
        else bary.y+=bary.x;
    }
#else
    vec3 q=cross(ro-a,e);
    float t=dot(f,q)/det;
    if (!(t>=prev.t && t<=hit.t)) return false;
    vec2 bary=vec2(dot(ro-a,p),dot(rd,q))/det;
    bool quad=nodes[node+1].w!=0u;
    float edge=quad ? max(bary.x,bary.y) : bary.x+bary.y;
    if (min(bary.x,bary.y)<-1e-6 || edge>1.000001) return false;
#endif
    uint face=nodes[node].w;
    // Coplanar opaque primitives follow the raster draw order. A
    // shared diagonal on a transparent quad must not blend twice.
    if (t==hit.t && (idx>hit.index || (idx==hit.index && face>=hit.face))) return false;
    if (alpha && prev.color.a>0. && t==prev.t && idx<=prev.index) return false;
    vec3 normal=normalize(xyz(node+3)*inv);
    if (alpha && dot(ray.dir,normal)>=0.) return false;
    if (!alpha && ((det<0.)!=(mesh.z!=0u))) normal=-normal;
    vec4 rect=uintBitsToFloat(records[placement.w+3]);
    uvec4 mat=records[placement.w+4];
    vec4 st=uintBitsToFloat(nodes[node+4]);
    mat2 uvAxes=mat2(st.zw,uintBitsToFloat(nodes[node+5].xy));
    vec2 uv=rect.xy+rect.zw*(st.xy+uvAxes*bary);
    // Differentiate the ray-plane intersection analytically. Adjacent
    // lanes may be in unrelated models or texture layers.
    float scale=(pc.flags&8u)!=0u ? 1. : t;
    vec3 dx=inv*ray.dx*scale, dy=inv*ray.dy*scale;
    vec3 v=cross(e,rd);
    vec2 du=rect.zw*(uvAxes*vec2(dot(p,dx),dot(v,dx)))/det;
    vec2 dv=rect.zw*(uvAxes*vec2(dot(p,dy),dot(v,dy)))/det;
    vec4 tex;
    if ((mat.z&4u)!=0u)
        tex=alpha ? textureGrad(uBlockTex,vec3(uv,float(mat.x)),du,dv)
                  : sampleSharpEntityTex(uBlockTex,uv,mat.x,rect,false,du,dv);
    else tex=sampleSharpEntityTex(uEntityTex,uv,mat.x,rect,(mat.z&2u)!=0u,du,dv);
    if (alpha ? tex.a<=0. : tex.a<.5) return false;
    vec4 tint=unpackUnorm4x8(mat.y);
    vec3 c=shadeEntity(normal,tex.rgb*tint.rgb,mat.z,ray.origin+t*ray.dir);
    hit=Hit(t,idx,face,vec4(c,alpha ? tex.a*tint.a : 1.));
    return true;
}

#ifdef ENTITY_RAY_QUERY
Hit closest(uint root, Ray ray, bool alpha, Hit prev, float limit) {
    Hit hit=Hit(limit,0xffffffffu,0xffffffffu,vec4(0));
    float start=max(prev.t,0.);
    if (!(limit>=start)) return hit;
    rayQueryEXT query;
    rayQueryInitializeEXT(query,entityAS,gl_RayFlagsNoOpaqueEXT,alpha ? 2u : 1u,
                          ray.origin-pc.originToCam,start,ray.dir,limit);
    while (rayQueryProceedEXT(query)) {
        uint leaf=rayQueryGetIntersectionInstanceCustomIndexEXT(query,false);
        uint primitive=rayQueryGetIntersectionPrimitiveIndexEXT(query,false);
        uint idx=nodes[leaf+1].w, xf=nodes[leaf+2].x;
        mat3 inv=mat3(xyz(xf),xyz(xf+1),xyz(xf+2));
        uvec4 mesh=nodes[xf+3];
        uint node=nodes[mesh.w+primitive/4u][primitive%4u];
        // Reject transparent texels before committing so objects behind them remain visible.
        if (shadeCandidate(idx,records[idx],inv,mesh,vec3(0),inv*ray.dir,node,ray,alpha,prev,hit,
                           primitive,rayQueryGetIntersectionTEXT(query,false),
                           rayQueryGetIntersectionBarycentricsEXT(query,false)))
            rayQueryConfirmIntersectionEXT(query);
    }
    return hit;
}
#else
// Transform each ray once per instance. Do not normalize the direction:
// t must be comparable across non-uniformly scaled models.
void traceModel(uint leaf, Ray ray, bool alpha, Hit prev, inout Hit hit) {
    uint idx=nodes[leaf+1].w, xf=nodes[leaf+2].x;
    uvec4 placement=records[idx];
    mat3 inv=mat3(xyz(xf),xyz(xf+1),xyz(xf+2));
    uvec4 mesh=nodes[xf+3];
    vec3 ro=inv*(ray.origin-(uintBitsToFloat(placement.xyz)+pc.originToCam));
    vec3 rd=inv*ray.dir, rcp=reciprocal(rd);
    uint node=mesh.x;
    while (node<mesh.y) {
        uint escape=nodes[node].w, count=nodes[node+1].w;
        if (!intersects(node,ro,rcp,prev.t,hit.t)) { node=escape; continue; }
        node+=2;
        for (uint j=0;j<count;++j,node+=6) {
            shadeCandidate(idx,placement,inv,mesh,ro,rd,node,ray,alpha,prev,hit,0u,0.,vec2(0));
        }
    }
}

Hit closest(uint root, Ray ray, bool alpha, Hit prev, float limit) {
    uint stack[32], top=0, node=root;
    vec3 inv=reciprocal(ray.dir);
    Hit hit=Hit(limit,0xffffffffu,0xffffffffu,vec4(0));
    for (;;) {
        if (intersects(node,ray.origin-pc.originToCam,inv,prev.t,hit.t)) {
            uint right=nodes[node].w;
            if (right!=0) {
                bool rev=ray.dir[nodes[node+1].w]<0.;
                stack[top++]=rev ? node+2 : right;
                node=rev ? right : node+2;
                continue;
            }
            traceModel(node,ray,alpha,prev,hit);
        }
        if (top==0) break;
        node=stack[--top];
    }
    return hit;
}

#endif

void main() {
    const bool alpha=translucentPass;
    vec2 size=vec2(ubo.maxDrawsPerPass.zw);
    vec2 pixel=floor(gl_FragCoord.xy)+gl_SamplePosition+vec2(ubo.maxDrawsPerPass.xy);
    vec2 ndc=pixel*(2./size)-1.;
    Ray ray;
    if ((pc.flags&8u)!=0u) {
        ray.dir=ubo.frustumPlanes[0].xyz;
        ray.dx=ubo.frustumPlanes[1].xyz*ubo.lodParams.x*ubo.lodParams.y;
        ray.dy=-ubo.frustumPlanes[2].xyz*ubo.lodParams.x;
        ray.origin=ndc.x*ray.dx+ndc.y*ray.dy;
    } else {
        ray.origin=vec3(0);
        ray.dir=(ubo.invViewProj*vec4(ndc,1,1)).xyz;
        ray.dx=ubo.invViewProj[0].xyz;
        ray.dy=ubo.invViewProj[1].xyz;
    }
    ray.dx*=2./size.x;
    ray.dy*=2./size.y;
    vec4 o=ubo.viewProj*vec4(ray.origin,1), d=ubo.viewProj*vec4(ray.dir,0);
    float nearT=(o.w-o.z)/(d.z-d.w);
    float z=alpha ? depths[uint(gl_FragCoord.y)*pc.width+uint(gl_FragCoord.x)].x : 0.;
    float limit=(o.z-z*o.w)/(z*d.w-d.z);
    Hit prev=Hit(nearT,0u,0u,vec4(0));
    vec4 accum=vec4(0);
    float first=0.;
    do {
        Hit h=closest(alpha ? nodes[0].y : nodes[0].x,ray,alpha,prev,limit);
        if (h.index==0xffffffffu) break;
        if (accum.a==0.) first=h.t;
        accum+=(1.-accum.a)*h.color.a*vec4(h.color.rgb,1.);
        prev=h;
    } while (alpha && accum.a<.9995);
    if (accum.a<=0.) discard;
    gl_FragDepth=(o.z+first*d.z)/(o.w+first*d.w);
    outColor=vec4(accum.rgb/accum.a,accum.a);
}
