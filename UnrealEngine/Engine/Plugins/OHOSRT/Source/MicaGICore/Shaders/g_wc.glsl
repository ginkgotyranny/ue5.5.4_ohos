// =============================================================================
//  g_wc.glsl -- world space radiance cache (functions; the slot table is declared here on the binding
//  the including shader names with WC_SLOTS_BINDING, writable when WC_SLOTS_WRITE is defined).
//  Probes sit on a 1 m lattice fixed in the frame-stable world (position + f.worldOrigin) and are kept
//  over frames. A probe holds the radiance arriving from the whole sphere (16x16 octahedral map);
//  alpha = distance of what it saw (0 = that direction is unknown). A second map of the same layout holds
//  the COVERAGE of each direction: the running share of its rays that came back known. 32x16x32 slots, "cell mod size",
//  used only for the cells inside the box of that size around the camera (see wcMarkAround).
//  Everything about the cache lives on the GPU: the CPU never reads any of it.
// =============================================================================
#ifndef G_WC_GLSL
#define G_WC_GLSL
const int   WC_OCT = 16;
const int   WC_ATLAS_PROBES = 128;       // probes per atlas row (128 x 128 = 32*16*32 slots)
const float WC_SPACING = 1.0;
const uint  WC_VALID = 0x80000000u;
const uint  WC_SLOT_COUNT = 16384u;

uint  wcPack(ivec3 c){ return uint(c.x + 512) | (uint(c.y + 512) << 10) | (uint(c.z + 512) << 20); }
ivec3 wcUnpack(uint p){ return ivec3(int(p & 1023u), int((p >> 10) & 1023u), int((p >> 20) & 1023u)) - 512; }
uint  wcSlot(ivec3 c){ return uint((c.x & 31) + (c.z & 31)*32 + (c.y & 15)*1024); }
ivec2 wcAtlasBase(uint slot){ return ivec2(int(slot) % WC_ATLAS_PROBES, int(slot) / WC_ATLAS_PROBES) * WC_OCT; }
const vec3 WC_OFFSET = vec3(0.37, 0.5, 0.41);      // lattice shifted off the axes (not inside floors / walls)
// lattice cell <-> position in the caller's world space of this frame
vec3  wcPos(ivec3 c){ return (vec3(c) + WC_OFFSET) * WC_SPACING - f.worldOrigin.xyz; }
vec3  wcGridCoord(vec3 P){ return (P + f.worldOrigin.xyz) / WC_SPACING - WC_OFFSET; }

vec3 wcDir(vec2 uv){
    vec2 e = uv*2.0 - 1.0;
    vec3 v = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0) v.xy = (1.0 - abs(v.yx)) * vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return normalize(v);
}
ivec2 wcTexel(vec3 d){
    d /= (abs(d.x) + abs(d.y) + abs(d.z));
    vec2 e = d.z >= 0.0 ? d.xy : (1.0 - abs(d.yx)) * vec2(d.x >= 0.0 ? 1.0 : -1.0, d.y >= 0.0 ? 1.0 : -1.0);
    return clamp(ivec2((e*0.5 + 0.5) * float(WC_OCT)), ivec2(0), ivec2(WC_OCT - 1));
}

#ifdef WC_SLOTS_BINDING
// per slot 4 uints: [0] frame + 1 of the last use (written by the probe placement passes)
//                   [1] the lattice cell that asked for it (packed)
//                   [2] the cell the slot's atlas tile holds | WC_VALID (written by the schedule pass)
//                   [3] unused
#ifdef WC_SLOTS_WRITE
layout(set=0, binding=WC_SLOTS_BINDING, std430) buffer WcSlots { uint wcSlots[]; };
void wcMarkAround(vec3 P){
    ivec3 b = ivec3(floor(wcGridCoord(P)));
    // Only cells inside the 32x16x32 box around the camera get a probe: there "cell mod size" is unique.
    // Further out two cells share a slot and evict each other every frame (a large outdoor view does
    // that all the time); those places are answered by the long ray instead.
    ivec3 cc = ivec3(floor(wcGridCoord(f.camPos.xyz)));
    for (int k=0;k<8;++k){
        ivec3 c = b + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        ivec3 dc = abs(c - cc);
        if ((f.flags & 0x20000u) == 0u && (dc.x >= 16 || dc.y >= 8 || dc.z >= 16)) continue;   // MICA_GI_FRAME_DEBUG_WC_UNBOUNDED
        uint s = wcSlot(c);
        wcSlots[4u*s] = f.frameIndex + 1u; wcSlots[4u*s + 1u] = wcPack(c);
    }
}
#else
layout(set=0, binding=WC_SLOTS_BINDING, std430) readonly buffer WcSlots { uint wcSlots[]; };
// Radiance arriving at P from direction D, from the 8 world probes around P; false if none can answer.
// A probe that does not see P takes no part; the direction is corrected for the probe not being at P.
// cov = how much of that direction the probes know: a probe that sees P but has nothing there counts as 0.
bool wcLookup(sampler2D atlas, sampler2D covMap, vec3 P, vec3 D, out vec3 L, out float cov){
    vec3 gp = wcGridCoord(P); ivec3 b = ivec3(floor(gp)); vec3 fr = gp - vec3(b);
    vec3 sum = vec3(0.0); float ws = 0.0, wc = 0.0, wall = 0.0;
    const float R = 3.0*WC_SPACING;
    const bool noCov = covOff();
    for (int k=0;k<8;++k){
        ivec3 o = ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        ivec3 c = b + o;
        uint s = wcSlot(c);
        if (wcSlots[4u*s + 2u] != (wcPack(c) | WC_VALID)) continue;
        vec3 w3 = mix(1.0 - fr, fr, vec3(o));
        float w = w3.x*w3.y*w3.z + 0.02;
        ivec2 base = wcAtlasBase(s);
        vec3 oc = P - wcPos(c); float dp = length(oc);
        if (dp > 0.05){
            float seen = texelFetch(atlas, base + wcTexel(oc/dp), 0).a;
            if (seen > 0.0 && seen < dp - 0.15) continue;      // something stands between the probe and P
            if (seen == 0.0) w *= 0.25;                         // the probe does not know
        }
        float bq = dot(oc, D), cq = dot(oc, oc) - R*R;
        float tt = -bq + sqrt(max(bq*bq - cq, 0.0));
        ivec2 tx = base + wcTexel(normalize(oc + D*tt));
        vec4 r = texelFetch(atlas, tx, 0);
        wall += w;
        if (r.a <= 0.0) continue;
        float cv = noCov ? 1.0 : texelFetch(covMap, tx, 0).r;
        sum += r.rgb*(w*cv); ws += w; wc += w*cv;
    }
    L = wc > 0.0 ? sum/wc : vec3(0.0);
    cov = noCov ? 1.0 : wc/max(wall, 1e-6);
    return ws > 0.05 && wc > 0.0;
}
#endif
#endif
#endif
