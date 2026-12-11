// =============================================================================
//  g_miss.glsl -- a GI ray that met nothing on its whole length (GI_RAY_FAR): what lies that way?
//    it ends in front of a pixel that shows the sky, or something further away than the ray reaches
//        -> that pixel's colour (the caller's radiance image contains its sky)            KNOWN
//    anything else (it left the screen, or it ended behind what the pixel shows)          UNKNOWN
//  Included after g_ray_grid.glsl / g_march.glsl; uses the includer's uLit and uDepth.
// =============================================================================
#ifndef G_MISS_GLSL
#define G_MISS_GLSL
vec4 giMiss(vec3 O, vec3 D){
    if ((f.flags & 0x10000u) != 0u) return vec4(0.0);       // MICA_GI_FRAME_DEBUG_NO_SKY_MISS
    vec4 c = projectWorld(f.viewProj, O + D*GI_RAY_FAR);
    if (c.w <= 0.0 || any(lessThan(c.xy, vec2(0.0))) || any(greaterThanEqual(c.xy, vec2(1.0)))) return vec4(0.0);
    float sd = texelFetch(uDepth, ivec2(c.xy*f.resolution), 0).r;
    if (sd > 0.0 && linearDepth(sd) <= c.w) return vec4(0.0);
    return vec4(textureLod(uLit, c.xy, 0.0).rgb, 1.0);
}
#endif
