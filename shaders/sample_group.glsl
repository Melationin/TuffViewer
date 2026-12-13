// All lanes of one pixel must be consecutive and in the same 8x8 group.
// 1, 4 and 16 samples cover 8x8, 4x4 and 2x2 pixels per group respectively.
uvec2 samplePixel(out uint lane,out uint count) {
    count=pc.ssaa*pc.ssaa;
    lane=gl_LocalInvocationIndex&(count-1u);
    uvec2 lid=gl_GlobalInvocationID.xy;
    if (count>1u) {
        // Consecutive lanes cover one pixel, with 4x4 (or 2x2) pixels per group.
        uint bits=count==4u ? 2u : 1u;
        uint p=gl_LocalInvocationIndex>>(6u-2u*bits);
        lid=(gl_WorkGroupID.xy<<bits)+uvec2(p&((1u<<bits)-1u),p>>bits);
    }
    return lid;
}
