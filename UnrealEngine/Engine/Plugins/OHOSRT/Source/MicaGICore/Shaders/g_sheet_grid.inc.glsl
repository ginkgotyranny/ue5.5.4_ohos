// Screen sheet -- the depth buffer as a coarse mesh, built the way the frame interpolation mesh of
// Arena Breakout is (GridReproject compute shader): ONE WORK GROUP = ONE GRID VERTEX, its GRID x GRID
// threads = the pixels of the vertex's block. Each thread reads its 2x2 depths with one gather and
// offers the depth gradient there; the thread with the largest gradient in the group wins (ties: the
// lowest thread number, so a flat block keeps its corner) and writes the vertex: the world position of
// the nearest of its 2x2 pixels. All other threads return after the three barriers.
// Vertices are shared between quads and the index buffer never changes (written once by the CPU).
// A vertex that only sees sky gets a NaN position: triangles using it are inactive in the BLAS.
// The including file sets GRID (4 or 8) before the layout line below.
layout(local_size_x = GRID, local_size_y = GRID) in;

layout(set=0, binding=1) uniform sampler2D uDepth;
layout(set=0, binding=2, std430) writeonly buffer ScreenVB { vec4 scrVB[]; };

shared uint groupMaxGradient;
shared uint groupMinThread;

void main(){
    uvec2 lid = gl_LocalInvocationID.xy, gid = gl_WorkGroupID.xy;
    if (lid.x == 0u && lid.y == 0u){ groupMaxGradient = 0u; groupMinThread = 99999u; }
    barrier();

    uvec2 res = uvec2(f.resolution);
    uint vw = f.screenW, vh = f.screenH;
    // the last column / row of vertices lies past the image: its first thread stands in for the last pixel
    uvec2 px = gl_GlobalInvocationID.xy;
    if (gid.x*uint(GRID) >= res.x && lid.x == 0u) px.x = res.x - 1u;
    if (gid.y*uint(GRID) >= res.y && lid.y == 0u) px.y = res.y - 1u;
    bool outside = px.x >= res.x || px.y >= res.y;
    // the outermost vertices stay on the screen border: only the border pixels of their block compete
    if ((gid.x == 0u && lid.x != 0u) || (gid.y == 0u && lid.y != 0u)) outside = true;

    // g.w = (x,y)  g.z = (x+1,y)  g.x = (x,y+1)  g.y = (x+1,y+1)
    vec4 g = textureGather(uDepth, (vec2(px) + 1.0) * f.invResolution);
    float ddx = g.z - g.w, ddy = g.x - g.w;
    uint key = outside ? 0u : floatBitsToUint(ddx*ddx + ddy*ddy) + 1u;
    atomicMax(groupMaxGradient, key);
    barrier();

    uint me = lid.x + uint(GRID)*lid.y;
    if (key == groupMaxGradient && !outside) atomicMin(groupMinThread, me);
    barrier();
    if (me != groupMinThread) return;

    // ---- one thread per group from here: the nearest of the 2x2 pixels (reverse-Z: largest depth) ----
    float dn = g.w; uvec2 pn = px;
    if (px.x + 1u < res.x && g.z > dn){ dn = g.z; pn = px + uvec2(1u,0u); }
    if (px.y + 1u < res.y && g.x > dn){ dn = g.x; pn = px + uvec2(0u,1u); }
    if (px.x + 1u < res.x && px.y + 1u < res.y && g.y > dn){ dn = g.y; pn = px + uvec2(1u,1u); }

    vec4 v = vec4(uintBitsToFloat(0x7FC00000u));                  // sky: NaN = triangles with this vertex are skipped
    if (dn > 0.0) v = vec4(worldFromPixel(ivec2(pn), dn), 1.0);
    scrVB[gid.y*vw + gid.x] = v;
}
