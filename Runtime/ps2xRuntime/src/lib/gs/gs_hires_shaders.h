#pragma once

// The shaders of gs_hires.cpp: the GS's drawing rules for a picture with SCALE x SCALE pixels per console
// pixel. The console samples a pixel at its upper left corner, so pixel p of the large picture stands for
// the position p / SCALE; at a scale of 1 the rules are the console's own.

namespace GSHiResShaders
{
    // Follows "#version" and "#define SCALE".
    inline constexpr const char *kCommon = R"(
struct State
{
    uint mode, mask, blend, fog;
    ivec4 scissor;
    ivec2 offset;
    uint depthMax, depthKeep;
    vec2 texelScale;
    uint texa, primitive;
    ivec2 texLo, texHi, texAnd, texOr;
    uvec2 dither;
    ivec2 texOrigin;
    vec2 texInverse;
    uvec2 unused;
};
layout(std430, binding = 1) readonly buffer States { State states[]; };
layout(location = 0) uniform uint uState; // the highest bit: hidden pixels can be dropped early
#define S states[uState & 0x7FFFFFFFu]

const uint TEXTURED = 1u << 0, LINEAR = 1u << 1, BLENDED = 1u << 2, FOGGED = 1u << 3, SMOOTH = 1u << 4, TEXEL_COORDINATES = 1u << 5;
const uint TFX_SHIFT = 6u, TEXTURE_ALPHA = 1u << 8, ALPHA_TEST = 1u << 9, ATST_SHIFT = 10u, AFAIL_SHIFT = 13u, RGB_ONLY = 1u << 15;
const uint DEST_TEST = 1u << 16, DEST_BIT = 1u << 17, FORCE_ALPHA = 1u << 18, PABE = 1u << 19, COLOUR_CLAMP = 1u << 20;
const uint DEPTH_READ = 1u << 21, DEPTH_WRITE = 1u << 22, DEPTH_GREATER = 1u << 23, FRAME24 = 1u << 24, FRAME16 = 1u << 25;
const uint TRUNCATE = 1u << 26, DITHERED = 1u << 27, PICTURE = 1u << 28, BY_HAND = 1u << 29, SHADOW = 1u << 31;
const float N = float(SCALE);
)";

    inline constexpr const char *kVertex = R"(
struct Vertex { uint xy, z, rgba; float s, t, q; uint uv, fog; };
struct Primitive { uint state; uint unused[7]; Vertex v[3]; };
layout(std430, binding = 0) readonly buffer Primitives { Primitive primitives[]; };
layout(location = 1) uniform vec2 uPixel; // a pixel's size in clip space

flat out uvec4 fFlat;    // colour, lowest and highest depth, 1: the texture is copied pixel for pixel
flat out dvec3 fDepth;   // at the first vertex, and its slopes per console pixel
flat out vec3 fOrigin;   // the first vertex, in console pixels; a sprite's fog
flat out vec4 fSprite;   // texel coordinates at (0, 0) and their slopes: u, du, v, dv
flat out vec4 fRange;    // the texel coordinates the console's pixels have: lowest, highest
noperspective out vec4 nColour;
noperspective out vec4 nTexture; // S, T, Q in texels, fog

ivec2 place(Vertex v) { return ivec2(v.xy & 0xFFFFu, v.xy >> 16) - S.offset; } // sixteenths
vec4 colourOf(Vertex v) { return vec4(uvec4(v.rgba, v.rgba >> 8, v.rgba >> 16, v.rgba >> 24) & 255u); }
vec3 coordinates(Vertex v)
{
    if ((S.mode & TEXEL_COORDINATES) != 0u)
        return vec3(vec2(v.uv & 0xFFFFu, v.uv >> 16) / 16.0, 1.0);
    return vec3(vec2(v.s, v.t) * S.texelScale, v.q);
}

// Which texel coordinates may be read for a rectangle that shows a part of a texture from one corner to the
// other. The console's outermost pixels (first, last) often lie well inside; the finer ones here would reach
// what is beside that part. Where texels are small, as in writing, half a texel at the border is not shown
// either, for on the console a trace of the neighbour can get in there.
vec4 shownPart(vec2 corner, vec2 other, vec2 first, vec2 last, vec2 slope)
{
    vec2 low = min(first, last), high = max(first, last);
    if ((S.mode & LINEAR) != 0u && (S.mode & PICTURE) == 0u)
    {
        const vec2 a = ceil(min(corner, other) - 0.5 - 1.0 / 32.0) + 0.5, b = floor(max(corner, other) - 0.5 + 1.0 / 32.0) + 0.5;
        const bvec2 fine = bvec2(abs(slope.x) >= 0.25 && a.x <= b.x, abs(slope.y) >= 0.25 && a.y <= b.y);
        low = mix(low, clamp(low, a, b), fine);
        high = mix(high, clamp(high, a, b), fine);
    }
    return vec4(low, high);
}

void main()
{
    const uint type = S.primitive;
    const bool triangle = type >= 3u && type <= 5u;
    const uint per = triangle ? 3u : 6u;
    const uint index = uint(gl_VertexID) / per, corner = uint(gl_VertexID) % per;
    const Vertex a = primitives[index].v[0];
    const ivec2 pa = place(a);
    fOrigin = vec3(vec2(pa) / 16.0, 0.0);
    fSprite = vec4(0.0);
    fRange = vec4(0.0);
    fDepth = dvec3(double(a.z), 0.0LF, 0.0LF);
    vec2 position;
    if (triangle)
    {
        const Vertex b = primitives[index].v[1], c = primitives[index].v[2];
        const ivec2 d1 = place(b) - pa, d2 = place(c) - pa;
        const double area = double(d1.x) * double(d2.y) - double(d2.x) * double(d1.y);
        const double inverse = area != 0.0LF ? 16.0LF / area : 0.0LF;
        const double z1 = double(b.z) - double(a.z), z2 = double(c.z) - double(a.z);
        fDepth.y = (z1 * double(d2.y) - z2 * double(d1.y)) * inverse;
        fDepth.z = (z2 * double(d1.x) - z1 * double(d2.x)) * inverse;
        fFlat = uvec4(c.rgba, min(min(a.z, min(b.z, c.z)), S.depthMax), min(max(a.z, max(b.z, c.z)), S.depthMax), 0u);
        const Vertex v = primitives[index].v[corner];
        nColour = colourOf(v);
        nTexture = vec4(coordinates(v), float(v.fog));
        fRange = vec4(vec2(-1e9), vec2(1e9));
        const vec3 ta = coordinates(a), tb = coordinates(b), tc = coordinates(c);
        if ((S.mode & TEXTURED) != 0u && ta.z == tb.z && ta.z == tc.z && ta.z != 0.0)
        {
            // Half of an upright rectangle that shows an upright part of a texture, as writing and menus do.
            const ivec2 pb = pa + d1, pc = pa + d2, low = min(pa, min(pb, pc)), high = max(pa, max(pb, pc));
            const bvec2 ha = equal(pa, high), hb = equal(pb, high), hc = equal(pc, high);
            const vec2 from = mix(ta.xy, mix(tb.xy, tc.xy, hb), ha), to = mix(mix(tc.xy, tb.xy, hb), ta.xy, ha);
            const vec2 off = max(abs(ta.xy - mix(from, to, ha)), max(abs(tb.xy - mix(from, to, hb)), abs(tc.xy - mix(from, to, hc))));
            const ivec2 first = (low + 15) >> 4, last = ((high + 15) >> 4) - 1;
            if (all(equal((pa - low) * (pa - high) | (pb - low) * (pb - high) | (pc - low) * (pc - high), ivec2(0))) &&
                all(lessThan(off, vec2(ta.z / 64.0))) && all(greaterThanEqual(last, first)))
            {
                const vec2 slope = (to - from) * 16.0 / vec2(high - low), start = from - vec2(low) / 16.0 * slope;
                fRange = shownPart(from / ta.z, to / ta.z, (start + vec2(first) * slope) / ta.z, (start + vec2(last) * slope) / ta.z, slope / ta.z);
            }
        }
        // A pixel's middle lies half a pixel after its position. The 256th puts what lies exactly on a left
        // or upper edge inside and what lies on a right or lower one outside, as on the console.
        position = vec2(place(v)) * (N / 16.0) + 0.5 - 1.0 / 256.0;
    }
    else
    {
        const Vertex b = primitives[index].v[type == 0u ? 0 : 1];
        const ivec2 pb = place(b);
        const vec2 side = vec2(corner == 1u || corner == 4u || corner == 5u, corner == 2u || corner == 3u || corner == 5u);
        nColour = colourOf(b);
        nTexture = vec4(coordinates(b), float(b.fog));
        fFlat = uvec4(b.rgba, min(uvec2(b.z), uvec2(S.depthMax)), 0u);
        fOrigin.z = float(b.fog);
        if (type == 6u)
        {
            // Whole console pixels.
            const ivec2 first = (min(pa, pb) + 15) >> 4, last = (max(pa, pb) + 15) >> 4;
            position = mix(vec2(first), vec2(last), side) * N;
            const vec3 ta = coordinates(a), tb = coordinates(b);
            const vec2 ua = ta.xy / (ta.z != 0.0 ? ta.z : 1.0), ub = tb.xy / (tb.z != 0.0 ? tb.z : 1.0);
            const vec2 slope = (ub - ua) * 16.0 / vec2(pb - pa);
            const vec2 start = ua - vec2(pa) / 16.0 * slope;
            const vec2 u0 = start + vec2(first) * slope, u1 = start + vec2(last - 1) * slope;
            fSprite = vec4(start.x, slope.x, start.y, slope.y);
            fRange = shownPart(ua, ub, u0, u1, slope);
            fFlat.w = all(lessThan(abs(slope - 1.0), vec2(1.0 / 1024.0))) ? 1u : 0u;
        }
        else if (type == 0u)
            position = (vec2((pa + 8) >> 4) + side) * N;
        else
        {
            // A line is one console pixel wide across its shorter direction.
            const ivec2 d = pb - pa;
            const bool steep = abs(d.y) > abs(d.x);
            const bool atEnd = side.x > 0.5;
            const float across = side.y - 0.5;
            position = (vec2(atEnd ? pb : pa) / 16.0 + (steep ? vec2(across, 0.0) : vec2(0.0, across))) * N + 0.5;
            if (!atEnd)
            {
                if ((S.mode & SMOOTH) != 0u)
                    nColour = colourOf(a);
                nTexture = vec4(coordinates(a), float(a.fog));
            }
            const double along = double(steep ? d.y : d.x) / 16.0LF;
            const double slope = along != 0.0LF ? (double(b.z) - double(a.z)) / along : 0.0LF;
            fDepth.y = steep ? 0.0LF : slope;
            fDepth.z = steep ? slope : 0.0LF;
            fFlat.yz = uvec2(min(min(a.z, b.z), S.depthMax), min(max(a.z, b.z), S.depthMax));
        }
    }
    gl_Position = vec4(position * uPixel - 1.0, 0.0, 1.0);
}
)";

    inline constexpr const char *kFragment = R"(
layout(pixel_interlock_ordered) in;
layout(binding = 0, r32ui) coherent uniform uimage2D uFrame;
layout(binding = 1, r32ui) coherent uniform uimage2D uDepth;
layout(binding = 0) uniform sampler2D uTexture;

flat in uvec4 fFlat;
flat in dvec3 fDepth;
flat in vec3 fOrigin;
flat in vec4 fSprite;
flat in vec4 fRange;
noperspective in vec4 nColour;
noperspective in vec4 nTexture;

ivec4 unpack(uint c) { return ivec4(uvec4(c, c >> 8, c >> 16, c >> 24) & 255u); }
uint pack(ivec4 c) { return uint(c.r) | (uint(c.g) << 8) | (uint(c.b) << 16) | (uint(c.a) << 24); }
ivec2 wrapped(ivec2 c) { return (clamp(c, S.texLo, S.texHi) & S.texAnd) | S.texOr; }

// The alpha of formats that have no full one.
ivec4 expand(ivec4 c)
{
    const uint texa = S.texa, format = texa >> 24;
    if (format == 0u)
        return c;
    const bool black = (texa & 0x10000u) != 0u && all(lessThan(c.rgb, ivec3(format == 2u ? 8 : 1)));
    if (format == 2u && c.a >= 128)
        return ivec4(c.rgb, int((texa >> 8) & 255u));
    return ivec4(c.rgb, black ? 0 : int(texa & 255u));
}
ivec4 bytes(vec4 c) { return ivec4(c * 255.0 + 0.5); }
ivec4 texel(ivec2 c)
{
    c = wrapped(c);
    if ((S.mode & PICTURE) != 0u)
        return expand(bytes(texelFetch(uTexture, c * SCALE, 0)));
    return bytes(texelFetch(uTexture, c - S.texOrigin, 0));
}
#if SCALE > 1
// How much of a pixel's surroundings the shadow volumes left in shadow. Its edges become smooth that way, and
// what is only a pixel wide, where two faces of a volume miss each other, disappears.
float shadowed(ivec2 at)
{
    const int reach = min(SCALE / 2, 3);
    const ivec2 high = (max(S.texLo, S.texHi) + 1) * SCALE - 1;
    int n = 0;
    for (int y = -reach; y <= reach; ++y)
        for (int x = -reach; x <= reach; ++x)
            n += any(greaterThanEqual(texelFetch(uTexture, clamp(at + ivec2(x, y), ivec2(0), high), 0).rgb, vec3(8.0 / 255.0 - 0.001))) ? 1 : 0;
    const float across = float(2 * reach + 1), least = 1.0 / across + 0.02;
    return clamp((float(n) / (across * across) - least) / (1.0 - 2.0 * least), 0.0, 1.0);
}
#endif
// Exactly what the console does with a coordinate, sixteenths of texels included.
ivec4 byHand(vec2 uv)
{
    ivec2 c = ivec2(floor(uv * 16.0 + 1.0 / 256.0));
    if ((S.mode & LINEAR) == 0u)
        return texel(c >> 4);
    c -= 8;
    const ivec2 f = c & 15;
    c >>= 4;
    const ivec4 c00 = texel(c), c10 = texel(c + ivec2(1, 0)), c01 = texel(c + ivec2(0, 1)), c11 = texel(c + ivec2(1, 1));
    const ivec4 top = (c00 << 4) + (c10 - c00) * f.x, bottom = (c01 << 4) + (c11 - c01) * f.x;
    return ((top << 4) + (bottom - top) * f.y) >> 8;
}
ivec3 pick(uint which, ivec3 source, ivec3 dest) { return which == 0u ? source : which == 1u ? dest : ivec3(0); }

void main()
{
    const uint mode = S.mode;
    const ivec2 p = ivec2(gl_FragCoord.xy);
    const bool sprite = S.primitive == 6u || S.primitive == 0u;
    const vec3 gx = dFdx(nTexture.xyz), gy = dFdy(nTexture.xyz);
#if SCALE == 1
    // For comparisons: without the 256th of a pixel that decides about edges.
    const vec4 smoothColour = nColour - (dFdx(nColour) + dFdy(nColour)) / 256.0 + 1.0 / 512.0;
    const vec4 coordinates = nTexture - (dFdx(nTexture) + dFdy(nTexture)) / 256.0;
#else
    const vec4 smoothColour = nColour + 1.0 / 256.0;
    const vec4 coordinates = nTexture;
#endif
    bool alive = true;

    uint z = fFlat.y;
    if ((mode & (DEPTH_READ | DEPTH_WRITE)) != 0u)
    {
        if (fFlat.y != fFlat.z)
        {
            const vec2 d = vec2(p) / N - fOrigin.xy;
            z = uint(clamp(floor(fDepth.x + fDepth.y * double(d.x) + fDepth.z * double(d.y)), double(fFlat.y), double(fFlat.z)));
        }
        if ((uState >> 31) != 0u)
        {
            const uint stored = imageLoad(uDepth, p).x & ~S.depthKeep;
            alive = (mode & DEPTH_GREATER) != 0u ? z > stored : z >= stored;
        }
    }

    ivec4 colour = unpack(fFlat.x);
    if ((mode & SMOOTH) != 0u)
        colour = ivec4(clamp(smoothColour, 0.0, 255.0));
    if (alive && (mode & TEXTURED) != 0u)
    {
        const float q = coordinates.z != 0.0 ? coordinates.z : 1.0;
        const vec2 at = (vec2(p) + 0.5) / N - 0.5;
        vec2 uv = sprite ? clamp(fSprite.xz + at * fSprite.yw, fRange.xy, fRange.zw) : coordinates.xy / q;
#if SCALE > 1
        uv = clamp(uv, fRange.xy, fRange.zw);
#endif
        ivec4 t;
        if ((mode & BY_HAND) != 0u)
            t = byHand(uv);
        else if ((mode & PICTURE) != 0u)
        {
            const ivec2 console = p / SCALE;
#if SCALE > 1
            if ((mode & SHADOW) != 0u && fFlat.w != 0u)
                t = ivec4(int(shadowed(wrapped(ivec2(floor(fSprite.xz + vec2(console) * fSprite.yw))) * SCALE + p - console * SCALE) * float(S.texa & 255u) + 0.5));
            else
#endif
            if (fFlat.w != 0u) // copied one to one
                t = expand(bytes(texelFetch(uTexture, wrapped(ivec2(floor(fSprite.xz + vec2(console) * fSprite.yw))) * SCALE + p - console * SCALE, 0)));
            else
            {
                uv = clamp(uv, vec2(S.texLo) + 0.5, vec2(S.texHi) + 1.5 - 1.0 / N);
                t = expand(ivec4(textureLod(uTexture, ((uv - 0.5) * N + 0.5) * S.texInverse, 0.0) * 255.0 + 1.0 / 64.0));
            }
        }
        else
        {
            const vec2 dx = sprite ? vec2(fSprite.y / N, 0.0) : (gx.xy - uv * gx.z) / q;
            const vec2 dy = sprite ? vec2(0.0, fSprite.w / N) : (gy.xy - uv * gy.z) / q;
            uv = clamp(uv, vec2(S.texLo) + 0.5, vec2(S.texHi) + 0.5) - vec2(S.texOrigin);
            t = ivec4(textureGrad(uTexture, uv * S.texInverse, dx * S.texInverse, dy * S.texInverse) * 255.0 + 1.0 / 64.0);
        }
        const int alpha = colour.a;
        switch ((mode >> TFX_SHIFT) & 3u)
        {
        case 0u: colour = min((t * colour) >> 7, ivec4(255)); break;
        case 1u: colour = t; break;
        case 2u: colour = ivec4(min(((t.rgb * colour.rgb) >> 7) + alpha, ivec3(255)), min(t.a + alpha, 255)); break;
        default: colour = ivec4(min(((t.rgb * colour.rgb) >> 7) + alpha, ivec3(255)), t.a); break;
        }
        if ((mode & TEXTURE_ALPHA) == 0u)
            colour.a = alpha;
    }
    if ((mode & FOGGED) != 0u)
    {
        const int amount = int(clamp((sprite ? fOrigin.z : coordinates.w) + 1.0 / 512.0, 0.0, 255.0));
        colour.rgb = (colour.rgb * amount + unpack(S.fog).rgb * (255 - amount)) >> 8;
    }

    uint bits = S.mask;
    bool writeDepth = (mode & DEPTH_WRITE) != 0u;
    if ((mode & ALPHA_TEST) != 0u)
    {
        const int reference = int((S.blend >> 16) & 255u);
        bool pass;
        switch ((mode >> ATST_SHIFT) & 7u)
        {
        case 0u: pass = false; break;
        case 2u: pass = colour.a < reference; break;
        case 3u: pass = colour.a <= reference; break;
        case 4u: pass = colour.a == reference; break;
        case 5u: pass = colour.a >= reference; break;
        case 6u: pass = colour.a > reference; break;
        default: pass = colour.a != reference; break;
        }
#if SCALE > 1
        if ((mode & SHADOW) != 0u && fFlat.w != 0u)
            pass = colour.a != 0;
#endif
        if (!pass)
            switch ((mode >> AFAIL_SHIFT) & 3u)
            {
            case 0u: alive = false; break;
            case 1u: writeDepth = false; break;
            case 2u: bits = 0u; break;
            default:
                writeDepth = false;
                if ((mode & RGB_ONLY) != 0u)
                    bits &= 0xFFFFFFu;
                break;
            }
    }
    alive = alive && (writeDepth || bits != 0u);

    beginInvocationInterlockARB();
    if (alive)
    {
        uint depthWord = 0u;
        if ((mode & DEPTH_READ) != 0u || S.depthKeep != 0u)
        {
            depthWord = imageLoad(uDepth, p).x;
            const uint stored = depthWord & ~S.depthKeep;
            if ((mode & DEPTH_READ) != 0u)
                alive = (mode & DEPTH_GREATER) != 0u ? z > stored : z >= stored;
        }
        if (alive)
        {
            const uint word = imageLoad(uFrame, p).x;
            if ((mode & DEST_TEST) != 0u)
                alive = ((word >> 31) != 0u) == ((mode & DEST_BIT) != 0u);
            if (alive)
            {
                if (writeDepth)
                    imageStore(uDepth, p, uvec4(z | (depthWord & S.depthKeep)));
                if (bits != 0u)
                {
                    if ((mode & BLENDED) != 0u && ((mode & PABE) == 0u || colour.a >= 128))
                    {
                        const ivec4 dest = unpack(word);
                        const uint blend = S.blend;
                        const uint by = (blend >> 4) & 3u;
                        const int factor = by == 0u ? colour.a : by == 1u ? ((mode & FRAME24) != 0u ? 128 : dest.a) : int((blend >> 8) & 255u);
                        const ivec3 c = (((pick(blend & 3u, colour.rgb, dest.rgb) - pick((blend >> 2) & 3u, colour.rgb, dest.rgb)) * factor) >> 7) + pick((blend >> 6) & 3u, colour.rgb, dest.rgb);
                        colour.rgb = (mode & COLOUR_CLAMP) != 0u ? clamp(c, 0, 255) : c & 255;
                    }
                    if ((mode & DITHERED) != 0u)
                    {
                        const int at = ((p.y & 3) * 4 + (p.x & 3)) * 4;
                        const int raw = int((at < 32 ? S.dither.x >> at : S.dither.y >> (at - 32)) & 7u);
                        const ivec3 c = colour.rgb + (raw >= 4 ? raw - 8 : raw);
                        colour.rgb = (mode & COLOUR_CLAMP) != 0u ? clamp(c, 0, 255) : c & 255;
                    }
                    if ((mode & FORCE_ALPHA) != 0u)
                        colour.a |= 128;
                    uint result = (word & ~bits) | (pack(colour) & bits);
                    if ((mode & FRAME16) != 0u)
                        result &= (mode & TRUNCATE) != 0u ? 0x80F8F8F8u : 0x80FFFFFFu;
                    imageStore(uFrame, p, uvec4(result));
                }
            }
        }
    }
    endInvocationInterlockARB();
}
)";
}
