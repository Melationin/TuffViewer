// Heitz visible-normal sampling for isotropic GGX, in the stretched view frame.
vec3 visibleGGX(vec3 n, vec3 V, float alpha, vec2 u) {
    vec3 t,b;
    buildONB(n,t,b);
    vec3 v=normalize(vec3(alpha*dot(t,V),alpha*dot(b,V),max(dot(n,V),1e-6)));
    float l2=dot(v.xy,v.xy);
    vec3 x=l2>0.0 ? vec3(-v.y,v.x,0)*inversesqrt(l2) : vec3(1,0,0);
    vec3 y=cross(v,x);
    float phi=2.0*kPi*u.x;
    vec2 p=sqrt(u.y)*vec2(cos(phi),sin(phi));
    p.y=mix(sqrt(max(0.,1.-p.x*p.x)),p.y,.5*(1.+v.z));
    vec3 m=p.x*x+p.y*y+sqrt(max(0.,1.-dot(p,p)))*v;
    return normalize(alpha*(t*m.x+b*m.y)+n*max(0.,m.z));
}

bool areaMIS() { return (pc.flags & 2048u)!=0u; }
bool useVNDF() { return (pc.flags & 1024u)!=0u; }

float reflectionPdf(float nv,float nh,float vh,float alpha) {
    if (vh<=0. || nh<=0.) return 0.;
    float a2=alpha*alpha;
    float d=1.-nh*nh+a2*nh*nh;
    float D=a2/(kPi*d*d);
    return .25*D*(useVNDF() ? smithG1(nv,alpha)/nv : nh/vh);
}

// Use the same deterministic partition on both paths. The pre-resampling
// mixture PDF defines the partition, not the density of the RIS winner.
float powerWeight(float a,float b) {
    vec2 p=vec2(a,b)/max(max(a,b),1e-30);
    return p.x*p.x/max(dot(p,p),1e-30);
}
float lightPmf(EmissiveLightGpu lt,float localCount,bool local) {
    float global=dot(lt.radCdf.rgb,vec3(.299,.587,.114))*lt.posScale.w/ubo.frustumPlanes[4].y;
    return localCount>0. ? .25*global+(local ? .75/localCount : 0.) : global;
}

vec3 lampSize(ivec3 cell,uint sid) {
    float height=1.;
    if ((blocks[sid].meta&15u)==4u &&
        (blocks[sampleWorldVoxelState(cell+ivec3(0,1,0))].meta&15u)!=4u)
        height=fluidHeight(sid);
    return vec3(1,height,1);
}
vec3 facingAreas(vec3 local,vec3 size) {
    return mix(vec3(0),size.yzx*size.zxy,greaterThan(abs(local-size*.5),size*.5));
}

// Sample front-facing quads proportional to area. Remap a single variate
// after each reservoir decision, so the remaining value stays uniform.
float lampQuads(uint sid,vec3 local,float u,out uint chosen) {
    float total=0.;
    chosen=0u;
    for(uint i=0u;i<blocks[sid].bakedQuadCount;++i) {
        uint idx=blocks[sid].bakedQuadOffset+i;
        BakedQuadGpu q=bakedQuads[idx];
        vec3 p=vec3(q.pos[0],q.pos[1],q.pos[2]);
        vec3 c=cross(vec3(q.pos[3],q.pos[4],q.pos[5])-p,
                     vec3(q.pos[9],q.pos[10],q.pos[11])-p);
        if(dot(c,local-p)<=0.) continue;
        float area=length(c);
        if(area<1e-5) continue;
        float prob=area/(total+area);
        if(u<prob || prob==1.) {
            chosen=idx;
            u/=prob;
        } else u=(u-prob)/(1.-prob);
        total+=area;
    }
    return total;
}

bool sampleLamp(vec3 center,vec3 origin,vec3 u,out vec3 point,out vec3 normal,
                out float invAreaPdf,out vec3 Le) {
    ivec3 cell=ivec3(floor(center));
    uint sid=sampleWorldVoxelState(cell);
    uint count=blocks[sid].bakedQuadCount;
    uint meta=blocks[sid].meta;
    vec3 alb;
    if (count!=0u) {
        uint idx;
        invAreaPdf=lampQuads(sid,origin-vec3(cell),u.x,idx);
        if(invAreaPdf<=0.) return false;
        BakedQuadGpu q=bakedQuads[idx];
        uint face=q.meta&7u;
        if (face<6u) {
            uint other=sampleWorldVoxelState(cell+kNormals[face]);
            if (other!=0u && ((blocks[other].meta&16u)!=0u || (other==sid && (meta&32u)!=0u))) return false;
        }
        vec3 p0=vec3(q.pos[0],q.pos[1],q.pos[2]);
        vec3 e1=vec3(q.pos[3],q.pos[4],q.pos[5])-p0;
        vec3 e2=vec3(q.pos[9],q.pos[10],q.pos[11])-p0;
        vec3 c=cross(e1,e2);
        float area=length(c);
        if (area<1e-5) return false;
        normal=c/area;

        point=vec3(cell)+p0+u.y*e1+u.z*e2;
        vec2 uv=mix(mix(vec2(q.uv[0],q.uv[1]),vec2(q.uv[2],q.uv[3]),u.y),
                    mix(vec2(q.uv[6],q.uv[7]),vec2(q.uv[4],q.uv[5]),u.y),u.z);
        vec4 tex=textureLod(uBlockTex,vec3(uv,float(q.texLayer)),1.);
        uint pass=(q.meta>>6u)&3u;
        if ((pass==1u && tex.a<.5)||(pass==2u && tex.a<.02)) return false;
        alb=srgbToLinear(tex.rgb*resolveTint((q.meta>>8u)&7u,min((q.meta>>3u)&7u,5u),q.meta>>16u));
    } else {
        if ((meta&15u)==3u) return false; // crossed plants are BSDF-only
        vec3 size=lampSize(cell,sid);
        vec3 local=origin-vec3(cell);
        vec3 areas=facingAreas(local,size);
        invAreaPdf=dot(areas,vec3(1));
        if (invAreaPdf<=0.) return false;
        float f=u.x*invAreaPdf;
        int a=f<areas.x ? 0 : (f<areas.x+areas.y ? 1 : 2);
        uint face=uint(2*a+int(local[a]<0.));
        normal=vec3(kNormals[face]);
        vec3 p;
        p[a]=local[a]<0. ? 0. : 1.;
        p[(a+1)%3]=u.y;
        p[(a+2)%3]=u.z;
        point=vec3(cell)+size*p;
        vec2 uv=computeFaceUv(face,fract(point));
        vec4 tex=textureLod(uBlockTex,vec3(uv,float(getBlockFaceTex(sid,face))),1.);
        if ((meta&15u)==2u && tex.a<.5) return false;
        alb=srgbToLinear(tex.rgb*resolveTint((meta>>6u)&7u,face,0xffffu));
    }
    uint mat=blocks[sid].pbrMat;
    Le=resolveEmissiveColor(mat>>28u,alb)*(float(mat&255u)*14./255.);
    return true;
}

float hitLampPdf(SurfaceHit h,vec3 origin,vec3 rd,uint localCount,ivec3 prevCell) {
    uvec4 info=uvec4(ubo.frustumPlanes[3]);
    vec3 center=vec3(h.voxel)+.5;
    ivec3 mc=posToMacroCell(center,info);
    EmissiveCellGpu cell=emissiveCells[uint(mc.x)+info.x*(uint(mc.z)+info.z*uint(mc.y))];
    uint lo=cell.offset, hi=lo+cell.count;
    while(lo<hi) {
        uint mid=(lo+hi)>>1;
        EmissiveLightGpu lt=emissiveLights[uint(emissiveLights[mid].radCdf.w)];
        vec3 d=lt.posScale.xyz-center;
        if (all(equal(d,vec3(0)))) {
            float area;
            if (blocks[h.stateId].bakedQuadCount==0u) {
                if (h.layer==3u) return 0.;
                area=dot(facingAreas(origin-vec3(h.voxel),lampSize(h.voxel,h.stateId)),vec3(1));
            } else {
                uint unused;
                area=lampQuads(h.stateId,origin-vec3(h.voxel),0.,unused);
            }
            float cosine=-dot(rd,h.geomNorm);
            if (area<=0. || cosine<=0.) return 0.;
            bool local=all(lessThanEqual(abs(mc-prevCell),ivec3(1)));
            return lightPmf(lt,float(localCount),local)*h.t*h.t/(area*cosine);
        }
        if ((d.y!=0. ? d.y : (d.z!=0. ? d.z : d.x))<0.) lo=mid+1u;
        else hi=mid;
    }
    return 0.; // No competing NEE path for a culled/subsampled light.
}
