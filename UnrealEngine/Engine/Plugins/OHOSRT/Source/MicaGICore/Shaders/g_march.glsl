// =============================================================================
//  g_march.glsl -- one GI ray against THIS FRAME'S SCREEN by marching the depth buffer (no acceleration
//  structure, no ray query). Same giRay() interface as g_ray_grid.glsl.
//  The including shader declares sampler2D uDepth, uGNormal and uLit first.
// =============================================================================
#ifndef G_MARCH_GLSL
#define G_MARCH_GLSL
const int HIT_NONE = 0, HIT_FRONT = 1, HIT_BACK = 2;

// Walk the ray over the screen: at most 64 steps of at least 3 pixels; jitter in [0,1) shifts the steps.
//   HIT_FRONT  the ray enters a surface whose normal faces it: hitPx is the pixel
//   HIT_BACK   it enters a surface from behind, or goes BEHIND something on screen by more than the
//              assumed thickness (0.2 m + 2 % of the distance): unknown from the depth buffer
//   HIT_NONE   nothing met (the ray may have left the screen)
int marchScreen(vec3 O, vec3 D, float tMax, float jitter, out ivec2 hitPx, out float hitT){
    hitPx = ivec2(0); hitT = tMax;
    vec4 c0 = f.viewProj * vec4(O, 1.0), c1 = f.viewProj * vec4(O + D*tMax, 1.0);
    const float WN = 0.05;
    float t0 = 0.0, t1 = tMax;
    if (c0.w < WN && c1.w < WN) return HIT_NONE;                           // all of it behind the camera
    if (c0.w < WN){ float k = (WN - c0.w)/(c1.w - c0.w); t0 = tMax*k; c0 = mix(c0, c1, k); }
    if (c1.w < WN){ float k = (WN - c0.w)/(c1.w - c0.w); t1 = mix(t0, tMax, k); c1 = mix(c0, c1, k); }
    vec2 uv0 = c0.xy/c0.w*0.5 + 0.5, uv1 = c1.xy/c1.w*0.5 + 0.5;
    float iw0 = 1.0/c0.w, iw1 = 1.0/c1.w;
    vec2 dpx = (uv1 - uv0)*f.resolution;
    float len = max(abs(dpx.x), abs(dpx.y));
    int n = int(clamp(len/3.0, 1.0, 64.0));
    float wPrev = c0.w;
    for (int i=1; i<=n; ++i){
        float s = (float(i) - jitter)/float(n);
        float iw = mix(iw0, iw1, s), w = 1.0/iw;
        vec2 uv = mix(uv0, uv1, s);
        float span = abs(w - wPrev); wPrev = w;
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) continue;
        if (t0 == 0.0 && length((uv - uv0)*f.resolution) < 1.5) continue;  // still on the surface it started from
        ivec2 px = ivec2(uv*f.resolution);
        float d = texelFetch(uDepth, px, 0).r;
        if (d <= 0.0) continue;                                            // sky
        float diff = w - linearDepth(d);
        if (diff < 0.02 + 0.004*w) continue;                               // in front of what the screen shows
        hitT = mix(t0, t1, (s*iw1)/iw);
        hitPx = px;
        if (diff < 0.2 + 0.02*w + span){
            vec3 nrm = normalize(texelFetch(uGNormal, px, 0).xyz*2.0 - 1.0);
            return dot(nrm, D) < 0.0 ? HIT_FRONT : HIT_BACK;
        }
        return HIT_BACK;                                                   // went behind something
    }
    return HIT_NONE;
}
const float GI_RAY_FAR = 200.0;
// same contract as giRay() in g_ray_grid.glsl (tNear is not needed by the march)
vec4 giRay(vec3 O, vec3 D, float tMax, float tNear, float jitter, out float hitT, out bool clean){
    clean = false;
    ivec2 px;
    int k = marchScreen(O, D, tMax, jitter, px, hitT);
    if (k == HIT_FRONT) return vec4(texelFetch(uLit, px, 0).rgb, 1.0);
    if (k == HIT_NONE) clean = true;
    hitT = 0.0;
    return vec4(0.0);
}
#endif
