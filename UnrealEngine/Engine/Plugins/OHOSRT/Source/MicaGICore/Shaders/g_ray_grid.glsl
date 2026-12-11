// =============================================================================
//  g_ray_grid.glsl -- one GI ray against the GRID screen sheet (g_sheet_grid4 / 8: a coarse mesh with
//  shared vertices that also bridges depth edges). The sheet only says roughly where the ray meets
//  the screen; the pixel there decides what it is. The hit point is projected to its pixel:
//    depth agrees, surface faces the ray -> this frame's lit colour of that pixel        KNOWN
//    depth agrees, seen from behind      -> near the ray start: the surface it left, go on; else UNKNOWN
//    hit point behind the pixel's depth  -> the ray went behind something on screen      UNKNOWN
//    hit point in front of it            -> the camera sees through that spot (a bridge triangle): go on
//  The including shader declares `accelerationStructureEXT screenTLAS`, `sampler2D uLit`, `uDepth`, `uGNormal`.
// =============================================================================
#ifndef G_RAY_GRID_GLSL
#define G_RAY_GRID_GLSL
// rgb = radiance, a = 1 known / 0 unknown; clean = nothing was met: the world cache or a longer ray may answer
const float GI_RAY_FAR = 200.0;
vec4 giRay(vec3 O, vec3 D, float tMax, float tNear, float jitter, out float hitT, out bool clean){
    hitT = 0.0; clean = false;
    float start = 0.0;
    rayQueryEXT rq;
    for (int a=0; a<4; ++a){
        if (tMax - start <= 1e-3){ clean = true; return vec4(0.0); }
        rayQueryInitializeEXT(rq, screenTLAS, gl_RayFlagsOpaqueEXT, 0xFF, O + D*start, 0.0, D, tMax - start);
        while (rayQueryProceedEXT(rq)) {}
        if (rayQueryGetIntersectionTypeEXT(rq,true) == gl_RayQueryCommittedIntersectionNoneEXT){ clean = true; return vec4(0.0); }
        float t = start + rayQueryGetIntersectionTEXT(rq,true);
        vec4 c = projectWorld(f.viewProj, O + D*t);
        if (c.w <= 0.0 || any(lessThan(c.xy, vec2(0.0))) || any(greaterThanEqual(c.xy, vec2(1.0)))) return vec4(0.0);
        ivec2 px = ivec2(c.xy*f.resolution);
        float sd = texelFetch(uDepth, px, 0).r;
        float z = sd > 0.0 ? linearDepth(sd) : 1e30;
        if (abs(z - c.w) <= 0.05 + 0.03*c.w){
            vec3 n = texelFetch(uGNormal, px, 0).xyz*2.0 - 1.0;
            if (dot(D, n) < 0.0){ hitT = t; return vec4(textureLod(uLit, c.xy, 0.0).rgb, 1.0); }
            if (t >= tNear) return vec4(0.0);
        } else if (c.w > z) return vec4(0.0);
        start = t + 0.02;
    }
    return vec4(0.0);
}
#endif
