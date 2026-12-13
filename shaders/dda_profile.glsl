// Profiling variant only. Private counters avoid atomics inside traversal.
// All lanes, including padding at the image edges, participate in reduction.
struct DdaCounters {
#define FIELD(name) uint name;
#include "dda_fields.inc"
#undef FIELD
};
layout(std430, set=0, binding=11) writeonly buffer ProfileOutput { DdaCounters records[]; };
DdaCounters counters;
shared DdaCounters groupSum;
#define COUNT(name) counters.name++
#ifdef DDA_CLOCK
#define NOW() clock2x32ARB().x
// Count one interval per active subgroup. Summing per-lane intervals would
// charge idle lanes waiting at a branch to their enclosing traversal loop.
uint elapsed(uint start) {
    uint duration = NOW() - start;
    return subgroupElect() ? duration : 0u;
}
#else
#define NOW() 0u
uint elapsed(uint start) { return 0u; }
#endif
#define BEGIN_TIME(name) uint start_##name = NOW()
#define END_TIME(name) counters.name += elapsed(start_##name)
// Comma expressions sequence both reads around the operation, even when the
// caller exits on a hit. Nested calls time distinct, inclusive scopes.
DdaCounters startTick;
bool testResult;
#define TIMED_TEST(name, call) (startTick.name = NOW(), testResult = (call), counters.name += elapsed(startTick.name), testResult)

void prepareProfile() {
#define FIELD(name) counters.name = 0u;
#include "dda_fields.inc"
#undef FIELD
    if (gl_LocalInvocationIndex == 0u) {
#define FIELD(name) groupSum.name = 0u;
#include "dda_fields.inc"
#undef FIELD
    }
    barrier();
}
void finishProfile(uint groupsX) {
    counters.longVoxels = uint(counters.voxels >= 64u);
    counters.longQuads = uint(counters.quads >= 64u);
#define FIELD(name) atomicAdd(groupSum.name, counters.name);
#include "dda_fields.inc"
#undef FIELD
    barrier();
    if (gl_LocalInvocationIndex == 0u)
        records[gl_WorkGroupID.y * groupsX + gl_WorkGroupID.x] = groupSum;
}
