// =============================================================================
//  g_common.glsl -- shared by every shader of the Mica GI plug-in (plugin/src/mica_gi.cpp).
//  Only ONE resource is declared here: the per-frame constants at (set 0, binding 0). Everything else
//  a pass touches is declared in that pass's own shader.
//  The struct mirrors `FrameData` in mica_gi.cpp. Its members are ordered so that std140 leaves no
//  holes (the plug-in must not depend on scalarBlockLayout: the host's device may not have it on).
//  All positions are in the CALLER's world space of this frame; f.worldOrigin moves them into the
//  space that stays the same over frames (only the world probes need that).
// =============================================================================
#ifndef G_COMMON_GLSL
#define G_COMMON_GLSL

struct Frame {
    mat4 viewProj;        // world -> clip, in the plug-in's convention (reverse-Z: depth 0 = far / sky)
    mat4 prevViewProj;    // THIS frame's world -> last frame's clip
    mat4 invViewProj;
    mat4 proj;
    mat4 normalToWorld;   // rotation applied to the caller's normals (identity, or view -> world)
    vec4 camPos;          // xyz
    vec4 ambientColor;    // rgb: indirect light where nothing is known
    vec4 worldOrigin;     // xyz: added to a position to get the frame-stable position
    vec4 inputSize;       // xy = size of the caller's images, zw = 1 / size
    vec4 inputParams;     // x = radiance scale, yz = jitter (uv of the input), w unused
    vec2 resolution;      // working resolution = size of the output image
    vec2 invResolution;
    uint  frameIndex;
    float pixelAngle;     // world size of one pixel at distance 1
    uint  screenW;        // screen sheet: grid vertices per row / column
    uint  screenH;
    uint  screenStep;     // pixels between two grid vertices
    uint  probeSpacing;   // pixels between two uniform screen probes
    uint  probeOct;       // direction texels per side of a screen probe
    uint  flags;          // bit 0 input depth is reverse-Z, bits 4..7 normal encoding, bits 16..23 MICA_GI_FRAME_DEBUG_*
};
layout(set=0, binding=0, std140) uniform FrameBlock { Frame f; };

// Reverse-Z: depth 0 = far plane / sky. Any Y flip is inside the caller's projection matrix.
vec3 worldFromDepth(vec2 uv, float depth){
    vec4 w = f.invViewProj * vec4(uv*2.0-1.0, depth, 1.0);
    return w.xyz / w.w;
}
vec3 worldFromPixel(ivec2 px, float depth){ return worldFromDepth((vec2(px)+0.5)*f.invResolution, depth); }
// xy = uv, z = reverse-Z depth, w = clip w = distance along the view axis (<= 0: behind the camera)
vec4 projectWorld(mat4 vp, vec3 p){
    vec4 c = vp * vec4(p,1.0);
    float iw = 1.0/max(abs(c.w),1e-6);
    return vec4(c.xy*iw*0.5+0.5, c.z*iw, c.w);
}
// depth -> clip w. Works for either sign of the projection's w row (looking down -z or +z).
float linearDepth(float d){ return f.proj[3][2] / (d - f.proj[2][2]/f.proj[2][3]); }
float luminance(vec3 c){ return dot(c, vec3(0.2126,0.7152,0.0722)); }
// Coverage: from the world probes to the SH pass the alpha of a radiance sample says HOW MUCH of that
// direction is known (0..1), and every average weights a sample by it. A direction somebody does not know
// lowers the coverage of the result instead of being left out of it: otherwise something small and bright in
// front of an unknown background (a lamp shade in front of an off-screen ceiling) is never diluted and ends up
// many times too bright. MICA_GI_FRAME_DEBUG_NO_COVERAGE brings back alpha = known / unknown.
bool  covOff(){ return (f.flags & 0x40000u) != 0u; }
float covOf(float a){ return covOff() ? step(0.5, a) : clamp(a, 0.0, 1.0); }

uint pcgHash(uint v){
    uint state = v*747796405u + 2891336453u;
    uint word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}
float randFloat(inout uint seed){
    seed = pcgHash(seed);
    return float(seed) * (1.0/4294967296.0);
}
#endif
