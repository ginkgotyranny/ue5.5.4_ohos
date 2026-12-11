// Body of the two spatial filter passes in PROBE space (M8: trace -> A, M9: A -> B). Each pass is its
// own shader module and pipeline with its own descriptor set; only this source text is shared.
// One thread = one direction texel of one probe. It gathers the same WORLD direction from the probes
// around it that lie on the same surface: the 3x3 uniform probes and the 5x5 adaptive slots around the
// probe's screen position. Every sample is weighted by its coverage (alpha), so a direction this probe
// lost is filled from its neighbours; a neighbour that does not know the direction either lowers the
// coverage of the result. alpha of the result: the coverage, 0 = still unknown.
layout(local_size_x=8, local_size_y=8) in;

layout(set=0, binding=1) uniform sampler2D uIn;        // probe atlas: rgb radiance, a = coverage
layout(set=0, binding=2) uniform sampler2D uPos;
layout(set=0, binding=3) uniform sampler2D uNrm;
layout(set=0, binding=4, rgba16f) uniform writeonly image2D oOut;

void main(){
    ivec2 idx = ivec2(gl_GlobalInvocationID.xy) / PROBE_OCT;      // probe
    ivec2 t   = ivec2(gl_GlobalInvocationID.xy) % PROBE_OCT;      // direction texel inside its map
    ivec2 sz = probeImageSize();
    if (idx.x >= sz.x || idx.y >= sz.y) return;
    ivec2 at = idx*PROBE_OCT + t;

    vec4 pp = texelFetch(uPos, idx, 0);
    if (pp.w < 0.5){ imageStore(oOut, at, vec4(0.0)); return; }
    vec3 P = pp.xyz, N = texelFetch(uNrm, idx, 0).xyz;
    float dist = length(P - f.camPos.xyz);
    vec3 D = probeDir((vec2(t) + 0.5) / float(PROBE_OCT), N).xyz;      // the world direction of this texel
    vec2 pixel = projectWorld(f.viewProj, P).xy * f.resolution;

    vec4 own = texelFetch(uIn, at, 0);
    float oa = covOf(own.a);
    vec3 sum = own.rgb*oa; float wsum = oa, wall = 1.0;      // wsum: weight x coverage, wall: weight

    for (int level=0; level<2; ++level){
        ivec2 gs = probeGridL(level);
        ivec2 ip = ivec2(floor(probeGridCoordL(pixel, level) + 0.5));
        int rad = level == 0 ? 1 : 2;
        for (int j=-rad;j<=rad;++j) for (int i=-rad;i<=rad;++i){
            ivec2 pg = ip + ivec2(i,j);
            if (pg.x < 0 || pg.y < 0 || pg.x >= gs.x || pg.y >= gs.y) continue;
            ivec2 ni = probeIndex(level, pg);
            if (ni == idx) continue;
            vec4 np = texelFetch(uPos, ni, 0);
            if (np.w < 0.5) continue;
            vec3 nn = texelFetch(uNrm, ni, 0).xyz;
            float w = probeMatch(P, N, dist, np.xyz, nn, 1.5);
            if (w < 1e-4) continue;
            vec4 s = probeSampleDir(uIn, ni, D, nn);
            if (s.a < 0.0) continue;                             // below that probe's horizon
            sum += s.rgb*(w*s.a); wsum += w*s.a; wall += w;
        }
    }
    imageStore(oOut, at, wsum > 1e-4 ? vec4(sum/wsum, covOff() ? 1.0 : wsum/wall) : vec4(0.0));
}
