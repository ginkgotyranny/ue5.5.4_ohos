// P6 screen probe trace. One thread = one direction texel of one probe's hemisphere map (probeOct x
// probeOct rays per probe, jittered inside the texel). Threads of empty probe slots return at once.
//   1) a SHORT ray (wcDist metres) against this frame's screen: a ray query into the screen sheet
//      (g_probe_trace_rq) or a march over the depth buffer (g_probe_trace_march)
//        hits a surface from the front -> its radiance                 KNOWN
//        goes behind something on screen                              UNKNOWN
//   2) nothing met on that stretch -> the 8 world probes around answer for everything further away  KNOWN as far as they know it
//   3) they cannot -> the ray is traced to the end against the screen (as 1); nothing met at all -> g_miss.glsl
// Output per texel: rgb radiance, a = coverage: 1 known / 0 unknown, in between for a world probe answer.
layout(local_size_x=8, local_size_y=8) in;

#ifndef G_MARCH
layout(set=0, binding=1) uniform accelerationStructureEXT screenTLAS;
#endif
layout(set=0, binding=2) uniform sampler2D uLit;                      // the caller's radiance, ingested
layout(set=0, binding=3) uniform sampler2D uPos;
layout(set=0, binding=4) uniform sampler2D uNrm;
layout(set=0, binding=5, rgba16f) uniform writeonly image2D oTrace;
layout(set=0, binding=6) uniform sampler2D uWc;                       // world probe atlas
layout(set=0, binding=8) uniform sampler2D uDepth;
layout(set=0, binding=9) uniform sampler2D uGNormal;
layout(set=0, binding=10) uniform sampler2D uWcCov;                   // world probe coverage map

layout(push_constant) uniform PC { float wcDist; float maxLum; } pc;

#ifdef G_MARCH
#include "g_march.glsl"
#else
#include "g_ray_grid.glsl"
#endif
#include "g_miss.glsl"

void main(){
    ivec2 g = ivec2(gl_GlobalInvocationID.xy) / PROBE_OCT;      // probe
    ivec2 t = ivec2(gl_GlobalInvocationID.xy) % PROBE_OCT;      // direction texel inside its map
    ivec2 gs = probeImageSize();
    if (g.x >= gs.x || g.y >= gs.y) return;
    ivec2 at = g*PROBE_OCT + t;

    vec4 pp = texelFetch(uPos, g, 0);
    if (pp.w < 0.5){ imageStore(oTrace, at, vec4(0.0)); return; }
    vec3 P = pp.xyz, N = texelFetch(uNrm, g, 0).xyz;
    float dist = length(P - f.camPos.xyz);

    uint seed = pcgHash(uint(at.x) + uint(at.y)*6151u + f.frameIndex*12289u);
    vec2 jit = vec2(randFloat(seed), randFloat(seed));
    vec3 D = probeDir((vec2(t) + jit) / float(PROBE_OCT), N).xyz;
    if (dot(D, N) < 0.03){ imageStore(oTrace, at, vec4(0.0)); return; }
    vec3 O = P + N*(0.02 + 0.004*dist);
    float tNear = 0.25 + 0.02*dist;

    float hitT; bool clean;
    vec4 r = giRay(O, D, pc.wcDist, tNear, randFloat(seed), hitT, clean);
    if (clean){
        vec3 Lw; float cv;
        if (wcLookup(uWc, uWcCov, O, D, Lw, cv)) r = vec4(Lw, cv);
        else {
            r = giRay(O, D, GI_RAY_FAR, tNear, randFloat(seed), hitT, clean);
            if (clean) r = giMiss(O, D);                  // nothing all the way: the sky, where the screen shows it
        }
    }
    float lum = luminance(r.rgb);
    if (lum > pc.maxLum) r.rgb *= pc.maxLum/lum;
    imageStore(oTrace, at, r);
}
