// =============================================================================
//  g_probe.glsl -- screen probe layout and maths (functions only, no resources).
//    level 0  UNIFORM probes : one per f.probeSpacing pixels
//    level 1  ADAPTIVE probes: candidate slots every f.probeSpacing/4 pixels; a slot becomes a probe
//             only where the uniform probes around it do not cover the surface
//  Both live in ONE probe image: the adaptive slot grid on top, the uniform grid below it. Every probe
//  has a probeOct x probeOct map of incoming radiance over the hemisphere around its geometric normal.
//  Probes carry no history: they are re-placed and re-traced every frame.
// =============================================================================
#ifndef G_PROBE_GLSL
#define G_PROBE_GLSL
#define PROBE_SPACING int(f.probeSpacing)
#define PROBE_OCT     int(f.probeOct)

int   probeSpacingL(int level){ int a = PROBE_SPACING; return level == 0 ? a : max(4, a/4); }
ivec2 probeGridL(int level){ int s = probeSpacingL(level); return (ivec2(f.resolution) + s - 1) / s; }
ivec2 probeImageSize(){ ivec2 a = probeGridL(0), b = probeGridL(1); return ivec2(max(a.x, b.x), a.y + b.y); }
ivec2 probeIndex(int level, ivec2 g){ return level == 0 ? g + ivec2(0, probeGridL(1).y) : g; }
// where inside its cell a probe sits this frame: an 8 frame cycle of a low discrepancy (R2) sequence,
// the same offset for every cell of a level
ivec2 probeJitterL(uint frame, int level){
    int s = probeSpacingL(level);
    float i = float(frame % 8u) + 1.0;
    vec2 u = fract(vec2(0.5) + float(level)*vec2(0.37, 0.71) + i*vec2(0.7548776662, 0.5698402910));
    return min(ivec2(u*float(s)), ivec2(s-1));
}
// continuous grid coordinate of a pixel position (px + 0.5) in a level's grid (integer = on a probe)
vec2 probeGridCoordL(vec2 pixel, int level){
    return (pixel - (vec2(probeJitterL(f.frameIndex, level)) + 0.5)) / float(probeSpacingL(level));
}

void probeBasis(vec3 n, out vec3 t, out vec3 b){
    float s = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0/(s + n.z), c = n.x*n.y*a;
    t = vec3(1.0 + s*n.x*n.x*a, s*c, -s*n.x);
    b = vec3(c, s + n.y*n.y*a, -n.y);
}
// uv in [0,1]^2 -> world direction (hemi-octahedral around N); w = relative solid angle
vec4 probeDir(vec2 uv, vec3 N){
    vec2 e = uv*2.0 - 1.0;
    vec2 p = vec2(e.x + e.y, e.x - e.y)*0.5;
    vec3 v = vec3(p, 1.0 - abs(p.x) - abs(p.y));
    float l = length(v);
    vec3 t, b; probeBasis(N, t, b);
    v /= l;
    return vec4(t*v.x + b*v.y + N*v.z, 1.0/(l*l*l));
}
// world direction -> continuous texel coordinate (texel centres at integers) in a probe with normal N
bool probeTexelF(vec3 d, vec3 N, out vec2 tc){
    vec3 t, b; probeBasis(N, t, b);
    vec3 v = vec3(dot(d,t), dot(d,b), dot(d,N));
    tc = vec2(0.0);
    if (v.z <= 0.0) return false;
    vec2 p = v.xy / (abs(v.x) + abs(v.y) + v.z);
    tc = (vec2(p.x + p.y, p.x - p.y)*0.5 + 0.5)*float(PROBE_OCT) - 0.5;
    return true;
}
// one probe's map at a world direction: bilinear over the texels, each weighted by its coverage.
// rgb = the radiance of what the probe knows there, a = how much of the direction it knows (0..1);
// a < 0: the direction is below the probe's horizon, the probe has no say about it.
vec4 probeSampleDir(sampler2D atlas, ivec2 probe, vec3 d, vec3 N){
    vec2 tc; if (!probeTexelF(d, N, tc)) return vec4(0.0, 0.0, 0.0, -1.0);
    ivec2 i0 = ivec2(floor(tc)); vec2 fr = tc - vec2(i0);
    vec3 sum = vec3(0.0); float wa = 0.0, wall = 0.0;
    for (int j=0;j<2;++j) for (int i=0;i<2;++i){
        ivec2 tx = clamp(i0 + ivec2(i,j), ivec2(0), ivec2(PROBE_OCT-1));
        vec4 h = texelFetch(atlas, probe*PROBE_OCT + tx, 0);
        float a = covOf(h.a);
        float w = (i==0 ? 1.0-fr.x : fr.x) * (j==0 ? 1.0-fr.y : fr.y) + 1e-3;
        sum += h.rgb*(w*a); wa += w*a; wall += w;
    }
    if (wa <= 0.0) return vec4(0.0);
    return vec4(sum/wa, covOff() ? 1.0 : wa/wall);
}

// do a point (P, N, distance to the camera) and a probe (Pn, Nn) lie on the same surface, close by?
// reach = how far along the surface the probe may be, in uniform-probe cells
float probeMatch(vec3 P, vec3 N, float dist, vec3 Pn, vec3 Nn, float reach){
    float span = dist * f.pixelAngle * float(PROBE_SPACING);     // world size of one uniform cell here
    float pd = abs(dot(Pn - P, N));
    float r  = length(Pn - P);
    float rr = reach*span + 0.05;
    float nd = max(dot(N, Nn), 0.0);
    return exp(-pd/(0.08*span + 0.02)) * exp(-r*r/(rr*rr)) * nd*nd;
}

// ---- L2 spherical harmonics (9 coefficients) ----
void shBasis(vec3 d, out float Y[9]){
    Y[0] = 0.282095;
    Y[1] = 0.488603*d.y; Y[2] = 0.488603*d.z; Y[3] = 0.488603*d.x;
    Y[4] = 1.092548*d.x*d.y; Y[5] = 1.092548*d.y*d.z; Y[6] = 0.315392*(3.0*d.z*d.z - 1.0);
    Y[7] = 1.092548*d.x*d.z; Y[8] = 0.546274*(d.x*d.x - d.y*d.y);
}
// irradiance / pi (= cosine-weighted mean radiance) around normal n
vec3 shIrradianceOverPi(vec3 c[9], vec3 n){
    float Y[9]; shBasis(n, Y);
    vec3 e = 3.141593*c[0]*Y[0]
           + 2.094395*(c[1]*Y[1] + c[2]*Y[2] + c[3]*Y[3])
           + 0.785398*(c[4]*Y[4] + c[5]*Y[5] + c[6]*Y[6] + c[7]*Y[7] + c[8]*Y[8]);
    return max(e, vec3(0.0)) / 3.141593;
}

// How well do the four uniform probes around a pixel position cover the surface point (P, N)?
float probeUniformCoverage(sampler2D posTex, sampler2D nrmTex, vec3 P, vec3 N, float dist, vec2 pixel){
    ivec2 gs = probeGridL(0);
    vec2 gp = probeGridCoordL(pixel, 0);
    ivec2 ip = ivec2(floor(gp)); vec2 fr = gp - vec2(ip);
    float cov = 0.0;
    for (int j=0;j<2;++j) for (int i=0;i<2;++i){
        ivec2 idx = probeIndex(0, clamp(ip + ivec2(i,j), ivec2(0), gs-1));
        vec4 qp = texelFetch(posTex, idx, 0);
        if (qp.w < 0.5) continue;
        cov += (i==0 ? 1.0-fr.x : fr.x) * (j==0 ? 1.0-fr.y : fr.y) * probeMatch(P, N, dist, qp.xyz, texelFetch(nrmTex, idx, 0).xyz, 2.0);
    }
    return cov;
}

#ifdef M_PROBE_GEONORMAL
// geometric normal from the depth buffer (per axis the neighbour closer in depth), facing the camera;
// falls back to the shading normal where the neighbours straddle an edge. Needs uDepth and uNormal.
vec3 geoNormal(ivec2 px, float d, vec3 P, ivec2 res){
    ivec2 pl = max(px+ivec2(-1,0), ivec2(0)), pr = min(px+ivec2(1,0), res-1);
    ivec2 pu = max(px+ivec2(0,-1), ivec2(0)), pd = min(px+ivec2(0,1), res-1);
    float dl = texelFetch(uDepth,pl,0).r, dr = texelFetch(uDepth,pr,0).r;
    float du = texelFetch(uDepth,pu,0).r, dd = texelFetch(uDepth,pd,0).r;
    vec3 dx = abs(dl-d) < abs(dr-d) ? P - worldFromPixel(pl,dl) : worldFromPixel(pr,dr) - P;
    vec3 dy = abs(du-d) < abs(dd-d) ? P - worldFromPixel(pu,du) : worldFromPixel(pd,dd) - P;
    vec3 n = cross(dx, dy);
    float l = length(n);
    vec3 V = normalize(f.camPos.xyz - P);
    vec3 sn = normalize(texelFetch(uNormal, px, 0).xyz*2.0-1.0);
    if (l < 1e-12) return sn;
    n /= l;
    if (dot(n, V) < 0.0) n = -n;
    return dot(n, sn) < 0.3 ? sn : n;
}
#endif
#endif
