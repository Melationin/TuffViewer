// Static triangles in grid space. Each TLAS instance records its first face.
// The two triangles of a quad retain the CPU mesh's original vertex order.
layout(set=0,binding=18) uniform accelerationStructureEXT sceneAS;
layout(std430,set=0,binding=19) readonly buffer RtFaces { uvec4 faces[]; };

bool decodeTriangle(vec3 offset,uint base,uint prim,vec2 bary,float t,vec3 ro,vec3 rd,float lod,bool testOnly,out SurfaceHit h) {
    uvec4 f=faces[(base<<2u)+(prim>>1u)];
    uint sid=f.w&65535u, kind=(f.w>>16u)&15u;
    h.voxel=ivec3(f.xyz)+ivec3(offset);
    uint meta=blocks[sid].meta, layer=meta&15u, pbr=blocks[sid].pbrMat;
    uint cls=(pbr>>24u)&15u;
    h.hit=true; h.stateId=sid; h.t=t; h.pos=ro+rd*t;
    h.pbrMat=pbr; h.isGlassOrTrans=false;
    vec4 tex;
    vec3 tint;
    if(kind==6u) {
        BakedQuadGpu q=bakedQuads[blocks[sid].bakedQuadOffset+(f.w>>20u)];
        vec3 p0=vec3(q.pos[0],q.pos[1],q.pos[2]);
        vec3 n=cross(vec3(q.pos[3],q.pos[4],q.pos[5])-p0,vec3(q.pos[9],q.pos[10],q.pos[11])-p0);
        if(dot(n,rd)>=-1e-7) return false;
        uint pass=(q.meta>>6u)&3u;
        if(testOnly && pass!=1u && pass!=2u) return true;
        h.geomNorm=normalize(n);
        vec2 ab=(prim&1u)==0u ? vec2(bary.x+bary.y,bary.y) : vec2(bary.x,bary.x+bary.y);
        vec2 uv=mix(mix(vec2(q.uv[0],q.uv[1]),vec2(q.uv[2],q.uv[3]),ab.x),
                    mix(vec2(q.uv[6],q.uv[7]),vec2(q.uv[4],q.uv[5]),ab.x),ab.y);
        tex=textureLod(uBlockTex,vec3(uv,float(q.texLayer)),lod);
        if((pass==1u && tex.a<.5)||(pass==2u && tex.a<.02)) return false;
        if(testOnly) return true;
        tint=resolveTint((q.meta>>8u)&7u,min((q.meta>>3u)&7u,5u),q.meta>>16u);
        h.isGlassOrTrans=cls==1u || (pass==2u && tex.a<.98);
    } else if(kind>=7u) {
        vec3 p=h.pos-vec3(h.voxel);
        vec2 uv=vec2((p.x-kCrossMin)/(kCrossMax-kCrossMin),1.-p.y);
        tex=textureLod(uBlockTex,vec3(uv,float(getBlockFaceTex(sid,0u))),lod);
        if(tex.a<.5) return false;
        if(testOnly) return true;
        h.geomNorm=normalize(vec3(1,0,kind==7u ? -1 : 1));
        if(dot(rd,h.geomNorm)>0.) h.geomNorm=-h.geomNorm;
        tint=resolveTint((meta>>6u)&7u,2u,65535u);
        tex.a=1.;
    } else {
        h.geomNorm=vec3(kNormals[kind]);
        if(dot(rd,h.geomNorm)>=0.) return false;
        if(layer==4u && (blocks[sid].fluidData&65536u)!=0u) layer=1u;
        if(cls==1u) layer=5u;
        if(testOnly && layer!=2u) return true;
        // Greedy opaque faces span several voxels. Recover the actual cell
        // for reverse emitter lookup and discrete material operations.
        if(layer!=4u) h.voxel=ivec3(floor(h.pos-h.geomNorm*.002));
        vec2 uv=computeFaceUv(kind,fract(h.pos));
        uint texLayer=getBlockFaceTex(sid,kind);
        tex=textureLod(uBlockTex,vec3(uv,float(texLayer)),lod);
        if(layer==2u && tex.a<.5) return false;
        if(testOnly) return true;
        uint mode=(meta>>6u)&7u;
        tint=resolveTint(mode,kind,65535u);
        if(mode==4u && kind!=2u && kind!=3u) {
            uint overlay=(meta>>9u)&4095u;
            vec4 ov=textureLod(uBlockTex,vec3(uv,float(overlay==0u ? texLayer+1u : overlay)),lod);
            tex.rgb=mix(tex.rgb,ov.rgb*vec3(.486,.741,.420),ov.a);
            tint=vec3(1);
        }
        h.isGlassOrTrans=layer==4u || layer==5u;
    }
    h.layer=layer;
    h.alpha=tex.a;
    h.albedo=srgbToLinear(tex.rgb*tint);
    h.normal=h.geomNorm;
    if(kind==2u && layer==4u) {
        vec2 p=h.pos.xz;
        float a=sin(p.x*3.7+p.y*2.1)*.018+cos(p.x*6.3-p.y*5.4)*.010;
        float b=cos(p.x*2.9-p.y*4.3)*.018+sin(p.x*5.1+p.y*7.2)*.010;
        h.normal=normalize(vec3(a,1,b));
    }
    return true;
}

bool traceRay(vec3 ro,vec3 rd,float maxDist,float lod,uint maxSecSteps,
              bool shadow,inout vec3 trans,out SurfaceHit hit) {
    hit.hit=false;
    if(maxDist<=.0001) return false;
    rayQueryEXT rq;
    uint flags=shadow ? gl_RayFlagsTerminateOnFirstHitEXT : gl_RayFlagsNoneEXT;
    rayQueryInitializeEXT(rq,sceneAS,flags,255u,ro,.0001,rd,maxDist);
    int foliage=0;
    while(rayQueryProceedEXT(rq)) {
        if(rayQueryGetIntersectionTypeEXT(rq,false)!=gl_RayQueryCandidateIntersectionTriangleEXT) continue;
        SurfaceHit c;
        if(!decodeTriangle(rayQueryGetIntersectionObjectToWorldEXT(rq,false)[3],rayQueryGetIntersectionInstanceCustomIndexEXT(rq,false),
              rayQueryGetIntersectionPrimitiveIndexEXT(rq,false),rayQueryGetIntersectionBarycentricsEXT(rq,false),
              rayQueryGetIntersectionTEXT(rq,false),ro,rd,lod,!shadow,c)) continue;
        if(shadow) {
            if(c.isGlassOrTrans) {
                trans*=c.layer==4u ? vec3(.62,.82,.94) :
                    mix(vec3(1),max(c.albedo,vec3(.08)),clamp(c.alpha*.82,.14,.85));
                if(max(trans.r,max(trans.g,trans.b))>=.02) continue;
            } else if(((c.pbrMat>>24u)&15u)==3u && foliage<2) {
                ++foliage;
                trans*=c.albedo*.14;
                if(max(trans.r,max(trans.g,trans.b))>=.01) continue;
            }
        }
        rayQueryConfirmIntersectionEXT(rq);
    }
    if(rayQueryGetIntersectionTypeEXT(rq,true)==gl_RayQueryCommittedIntersectionNoneEXT) return false;
    if(shadow) { trans=vec3(0); return true; }
    return decodeTriangle(rayQueryGetIntersectionObjectToWorldEXT(rq,true)[3],rayQueryGetIntersectionInstanceCustomIndexEXT(rq,true),
           rayQueryGetIntersectionPrimitiveIndexEXT(rq,true),rayQueryGetIntersectionBarycentricsEXT(rq,true),
           rayQueryGetIntersectionTEXT(rq,true),ro,rd,lod,false,hit);
}
