// Two 57-dimensional blocks. Offsets 0..7: sun gate, sun UV,
// Fresnel, BSDF lobe, direction UV, retry U. Retry V uses offset 8.
// RIS starts at 9 with six slots per candidate.
const uint SOBOL_STRIDE = 57u;
const uint RIS_BASE = 9u;
struct PathSampler {
    uint index;
    uint key;
    uint baseDim; // ~0u selects the original PCG stream
};

// Direction numbers are appended to the coarse mask buffer, packed in pairs.
uint sobolDirection(uint i) {
    uvec3 dims=ubo.maxCustomDraws.xyz;
    return coarseMasks[dims.x*dims.y*dims.z + (i >> 1u)][i & 1u];
}

// Fast Owen scrambling (Laine-Karras permutation in reversed bit order).
// Each output bit depends only on its prefix and the pixel/dimension seed.
uint owenScramble(uint value, uint seed) {
    uint x = bitfieldReverse(value);
    x += seed;
    x ^= x * 0x6c50b47cu;
    x ^= x * 0xb82f1e52u;
    x ^= x * 0xc7afe638u;
    x ^= x * 0x8d22f6e6u;
    return bitfieldReverse(x);
}

float pathRand(inout uint rng, PathSampler s, uint offset) {
    if (s.baseDim == ~0u) return rand01(rng);
    uint dim = s.baseDim + offset;
    uint bits = s.index ^ (s.index >> 1u);
    uint value = 0u;
    while (bits != 0u) {
        value ^= sobolDirection(dim * 32u + uint(findLSB(bits)));
        bits &= bits - 1u;
    }
    uint seed = pcgHash(s.key ^ (dim * 0x9e3779b9u));
    return float(owenScramble(value, seed) >> 8u) * (1.0 / 16777216.0);
}
