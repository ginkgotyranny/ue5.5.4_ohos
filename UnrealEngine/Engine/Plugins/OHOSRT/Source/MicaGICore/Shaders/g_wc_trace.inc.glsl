// P5 world probe trace. The schedule pass (P4) wrote the list of probes to trace and the size of this
// dispatch (it is an INDIRECT dispatch: exactly 16 rows of threads per listed probe). One thread = one
// direction texel of one listed probe (16 x 16 = 256 rays per probe, over the whole sphere, jittered
// inside the texel). The ray starts at the probe's lattice point and is tested against this frame's screen.
// The result is blended into what the probe already holds; a direction that was known keeps its radiance
// when this frame's ray comes back unknown, and its COVERAGE (ioCov: the running share of the rays of this
// direction that came back known) goes down. FMT_COV is given by the build (r8 / r32f).
layout(local_size_x=8, local_size_y=8) in;

#ifndef G_MARCH
layout(set=0, binding=1) uniform accelerationStructureEXT screenTLAS;
#endif
layout(set=0, binding=2) uniform sampler2D uLit;                               // the caller's radiance, ingested
layout(set=0, binding=3, rgba16f) uniform image2D ioAtlas;                     // rgb radiance, a = hit distance (0 unknown)
layout(set=0, binding=4, std430) readonly buffer WcList { uint wcList[]; };   // per entry { slot | new << 31, packed cell }
layout(set=0, binding=5) uniform sampler2D uDepth;
layout(set=0, binding=6) uniform sampler2D uGNormal;
layout(set=0, binding=7, FMT_COV) uniform image2D ioCov;                      // r coverage of the direction, 0..1

layout(push_constant) uniform PC { float blend; float maxLum; } pc;
const float WC_COV_BLEND = 0.25;     // slower than the radiance: one lucky ray in a mostly unknown direction must not count as "known"

#ifdef G_MARCH
#include "g_march.glsl"
#else
#include "g_ray_grid.glsl"
#endif
#include "g_miss.glsl"

void main(){
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    if (gid.x >= WC_OCT) return;
    uint entry = uint(gid.y / WC_OCT);
    ivec2 t = ivec2(gid.x, gid.y % WC_OCT);
    uint sw = wcList[2u*entry];
    uint slot = sw & 0x7FFFFFFFu; bool fresh = (sw & 0x80000000u) != 0u;
    vec3 C = wcPos(wcUnpack(wcList[2u*entry + 1u]));
    ivec2 at = wcAtlasBase(slot) + t;

    uint seed = pcgHash(uint(at.x) + uint(at.y)*6151u + f.frameIndex*12289u);
    vec2 jit = vec2(randFloat(seed), randFloat(seed));
    vec3 D = wcDir((vec2(t) + jit) / float(WC_OCT));

    float hitT; bool clean;
    vec4 r = giRay(C, D, GI_RAY_FAR, 0.05, randFloat(seed), hitT, clean);
    if (clean){ r = giMiss(C, D); hitT = GI_RAY_FAR; }      // the sky, where the screen shows it
    float lum = luminance(r.rgb);
    if (lum > pc.maxLum) r.rgb *= pc.maxLum/lum;
    vec4 now = vec4(r.rgb, r.a > 0.5 ? max(hitT, 0.01) : 0.0);

    vec4 old = fresh ? vec4(0.0) : imageLoad(ioAtlas, at);
    vec4 res = now;
    if (old.a > 0.0) res = now.a > 0.0 ? mix(old, now, pc.blend) : old;
    imageStore(ioAtlas, at, res);

    float cov;
    if (covOff()) cov = res.a > 0.0 ? 1.0 : 0.0;
    else if (fresh) cov = now.a > 0.0 ? 1.0 : 0.0;
    else {
        float oc = imageLoad(ioCov, at).r;
        // the small subtraction lets a direction that is never seen again reach 0 in an 8 bit map
        cov = now.a > 0.0 ? mix(oc, 1.0, WC_COV_BLEND) : max(oc*(1.0 - WC_COV_BLEND) - 0.002, 0.0);
    }
    imageStore(ioCov, at, vec4(cov));
}
