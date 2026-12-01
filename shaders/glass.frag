#version 150 core
// Atrium glass material, ported from atrium-desktop/native/core/render/shaders/glass.hlsl
// (MIT License). One signed-distance shape; Liquid and Frosted are parameter presets.
//
// GLSL 1.50 core (OpenGL 3.2+). The backdrop is a mipmapped copy of the
// screen behind the bar; the glass refracts it at the rim, disperses the
// channels, adds a specular rim and a soft drop shadow.

uniform vec2  Size;         // window size in px
uniform vec2  RoiOrigin;    // window origin inside the background ROI texture
uniform vec2  RoiSize;      // ROI texture size
uniform float Radius;       // corner radius in px
uniform float Edge;         // width of the refracting rim in px
uniform float Refract;      // max sample displacement in px
uniform float Dispersion;   // relative channel spread of the displacement
uniform float BlurLod;      // mip level used for the blurred backdrop
uniform float TintMix;
uniform vec4  Tint;
uniform float Highlight;
uniform float Shadow;
uniform vec2  LightDir;     // unit vector pointing towards the light
uniform float Inset;        // shadow room around the shape (sets the shadow's softness)
uniform float BlurMix;      // 0 = sharp backdrop, 1 = fully blurred
uniform float Fade;         // 0 = the glass as is, 1 = gone
uniform vec4  Shape;        // the glass shape in window px: left, top, right, bottom
uniform vec4  Ripple;       // press ripple: centre x, y (window px), ring radius, strength (0 = none)
uniform vec4  Tail;         // Dock label pointer: tip x, base half width, height below, overlap inside

uniform sampler2D Bg;

in vec2 v_uv;
out vec4 fragColor;

// Shared with corner_profile.h. All rounded rectangles, including pills,
// retain quartic straight-edge joins (k = dk/ds = 0).
vec2 cornerProfile(vec2 b, float r)
{
    r = clamp(r, 0.0, min(b.x, b.y));
    float reach = min(r * 1.6, min(b.x, b.y));
    float v = 1.0 - 0.2928932188134525 * r / max(reach, 1e-12);
    float v2 = v * v;
    float a = (b.x == b.y && r == b.x) ? 0.0 : max(0.02, (2.0 * v2 * v2 - v2) / max(1.0 - v2, 1e-12));
    return vec2(reach, a);
}

float cornerEdge(vec2 q, vec2 profile)
{
    float r = profile.x, a = profile.y;
    if (r <= 0.0 || min(q.x, q.y) <= 0.0)
        return max(q.x, q.y) - r;
    vec2 v = q / r, v2 = v * v;
    vec2 den = a + (1.0 - a) * v2;
    vec2 derivative = 2.0 * v * v2 * (2.0 * a + (1.0 - a) * v2) / (den * den);
    return (dot(v2 * v2 / den, vec2(1.0)) - 1.0) * r / max(length(derivative), 1e-12);
}

// Approximate metric distance only for refraction/shading. Coverage below is
// evaluated directly from the analytic implicit equation, not this iteration.
float sdCorner(vec2 q, float r, float a)
{
    if (min(q.x, q.y) <= 0.0)
        return max(q.x, q.y) - r;
    if (r <= 0.0)
        return length(q);
    float n = length(q);
    vec2 v = vec2(0.0), derivative = vec2(0.0);
    for (int i = 0; i < 2; ++i)
    {
        v = q / n;
        vec2 v2 = v * v;
        vec2 denominator = a + (1.0 - a) * v2;
        vec2 f = v2 * v2 / denominator;
        derivative = 2.0 * v * v2 * (2.0 * a + (1.0 - a) * v2) / (denominator * denominator);
        n *= 1.0 + (f.x + f.y - 1.0) / dot(v, derivative);
    }
    return (n - r) * dot(v, derivative) / length(derivative);
}

float sdRoundRect(vec2 p, vec2 b, float r, bool edge)
{
    vec2 profile = cornerProfile(b, r);
    vec2 q = abs(p) - b + profile.x;
    return edge ? cornerEdge(q, profile) : sdCorner(q, profile.x, profile.y);
}

// Signed distance to the glass shape at window px `px` (negative inside).
float ShapeDistance(vec2 px)
{
    vec2 c = px - (Shape.xy + Shape.zw) * 0.5;
    vec2 b = max((Shape.zw - Shape.xy) * 0.5, vec2(1.0));
    float r = min(Radius, min(b.x, b.y));
    float d = sdRoundRect(c, b, r, false);
    return d;
}

float EdgeDistance(vec2 px)
{
    vec2 c = px - (Shape.xy + Shape.zw) * 0.5;
    vec2 b = max((Shape.zw - Shape.xy) * 0.5, vec2(1.0));
    float r = min(Radius, min(b.x, b.y));
    return sdRoundRect(c, b, r, true);
}

float Dist(vec2 px) { return ShapeDistance(px); }

vec3 bg(vec2 px, float lod) { return textureLod(Bg, (px + RoiOrigin) / RoiSize, lod).rgb; }

vec3 blurred(vec2 px)
{
    // A few taps at a coarse mip hide the mip's box filter structure.
    float s = exp2(BlurLod) * 0.75;
    vec3 c = bg(px, BlurLod) * 0.4;
    c += bg(px + vec2(s, 0), BlurLod) * 0.15;
    c += bg(px - vec2(s, 0), BlurLod) * 0.15;
    c += bg(px + vec2(0, s), BlurLod) * 0.15;
    c += bg(px - vec2(0, s), BlurLod) * 0.15;
    return c;
}

vec3 sharpBackdrop(vec2 px, vec2 off)
{
    vec3 sharp;
    sharp.r = bg(px + off * (1.0 + Dispersion), 0.0).r;
    sharp.g = bg(px + off, 0.0).g;
    sharp.b = bg(px + off * (1.0 - Dispersion), 0.0).b;
    return sharp;
}

// The frosted path: dispersion shifts each channel's blurred sample by its own
// offset, so the rim's lens still splits colours without importing sharp
// backdrop detail (which the replicated-row fill would render as streaks).
vec3 frostedBackdrop(vec2 px, vec2 off)
{
    vec3 c;
    c.r = blurred(px + off * (1.0 + Dispersion)).r;
    c.g = blurred(px + off).g;
    c.b = blurred(px + off * (1.0 - Dispersion)).b;
    return c;
}

// Signed distance to the dock label's pointer triangle (a rounded-ish wedge).
float sdTail(vec2 px)
{
    float width = Shape.z - Shape.x;
    float margin = max(0.5, Tail.w * 0.25);
    float halfWidth = min(Tail.y, max(0.5, width * 0.5 - margin));
    float centre = clamp(Tail.x, Shape.x + halfWidth + margin,
                         max(Shape.x + halfWidth + margin, Shape.z - halfWidth - margin));
    vec2 a = vec2(centre - halfWidth, Shape.w - Tail.w);
    vec2 b = vec2(centre + halfWidth, a.y), c = vec2(Tail.x, Shape.w + Tail.z);
    vec2 e0 = b - a, e1 = c - b, e2 = a - c;
    vec2 v0 = px - a, v1 = px - b, v2 = px - c;
    vec2 q0 = v0 - e0 * clamp(dot(v0, e0) / max(dot(e0, e0), 1e-12), 0.0, 1.0);
    vec2 q1 = v1 - e1 * clamp(dot(v1, e1) / max(dot(e1, e1), 1e-12), 0.0, 1.0);
    vec2 q2 = v2 - e2 * clamp(dot(v2, e2) / max(dot(e2, e2), 1e-12), 0.0, 1.0);
    float distance = sqrt(min(dot(q0, q0), min(dot(q1, q1), dot(q2, q2))));
    bool inside = (e0.x * v0.y - e0.y * v0.x >= 0.0) && (e1.x * v1.y - e1.y * v1.x >= 0.0) &&
                  (e2.x * v2.y - e2.y * v2.x >= 0.0);
    return inside ? -distance : distance;
}

void main()
{
    vec2 px = v_uv * Size;
    float d = Dist(px);

    // Soft drop shadow outside the shape, fading smoothly to zero before the window inset boundary.
    float shadowA = 0.0;
    if (d >= 0.0)
    {
        float ds = Dist(px - vec2(0.0, Inset * 0.16));
        float edgeFade = 1.0 - smoothstep(Inset * 0.50, max(Inset - 0.5, 1.0), d);
        float dist = (max(ds, 0.0) * 0.75 + d * 0.25) / max(Inset * 0.34, 1.0);
        shadowA = Shadow * exp(-dist * (0.85 + 0.30 * dist)) * edgeFade;
    }

    // The implicit edge distance is exact only near the outline: where a corner
    // meets a straight side, deep inside, it jumps by hundreds of px between
    // neighbours, and fwidth would leave a half-covered line there. Past 2 px in
    // the shape is plainly covered.
    float edgeDistance = EdgeDistance(px);
    float aa = max(fwidth(edgeDistance), 1e-3);
    float cov = d < -2.0 ? 1.0 : clamp(0.5 - edgeDistance / aa, 0.0, 1.0);
    float keep = clamp(1.0 - Fade, 0.0, 1.0);
    shadowA *= keep;

    bool hasTail = Tail.z > 0.0;
    if (hasTail)
    {
        float tailD = sdTail(px);
        float tailCov = clamp(0.5 - tailD / max(fwidth(tailD), 1e-3), 0.0, 1.0);
        if (tailCov > cov)
            cov = tailCov;
    }

    if (cov <= 0.0)
    {
        fragColor = vec4(0.0, 0.0, 0.0, shadowA);
        return;
    }

    vec2 g = vec2(Dist(px + vec2(1.0, 0.0)) - Dist(px - vec2(1.0, 0.0)),
                  Dist(px + vec2(0.0, 1.0)) - Dist(px - vec2(0.0, 1.0)));
    float gl = length(g);
    vec2 n = gl > 1e-5 ? g / gl : vec2(0.0);

    float depth = max(-d, 0.0);
    float t = clamp(1.0 - depth / max(Edge, 1.0), 0.0, 1.0);
    float profile = 1.0 - sqrt(clamp(1.0 - t * t, 0.0, 1.0)); // circular lens cross-section
    vec2 off = -n * Refract * profile;

    // Press ripple: a ring of displacement running outwards from the point that
    // was pressed, as if the glass gave way under the finger and sprang back.
    float ring = 0.0;
    if (Ripple.w > 0.0)
    {
        vec2 dv = px - Ripple.xy;
        float dl = length(dv);
        float w = max(Ripple.z * 0.30, 6.0);
        float x = (dl - Ripple.z) / w;
        ring = exp(-x * x) * Ripple.w;
        vec2 dir = dl > 1e-3 ? dv / dl : vec2(0.0);
        off += dir * ring * (6.0 + Refract * 0.35);
        off -= dv * 0.06 * Ripple.w * clamp(1.0 - dl / max(Ripple.z, 1.0), 0.0, 1.0);
    }

    vec3 col;
    if (BlurMix >= 1.0)
        col = frostedBackdrop(px, off);
    else if (BlurMix <= 0.0)
        col = sharpBackdrop(px, off);
    else
        col = mix(sharpBackdrop(px, off), frostedBackdrop(px, off), BlurMix);

    // Vibrancy: content under the glass reads a little richer and brighter,
    // as on macOS, before the tint is mixed in.
    float luma = dot(col, vec3(0.2126, 0.7152, 0.0722));
    col = mix(vec3(luma), col, 1.0 + 0.22 * Highlight) * (1.0 + 0.04 * Highlight);

    col = mix(col, Tint.rgb, TintMix);

    // Light: a crisp specular line along the rim, strongest facing the light,
    // a softer glow just inside it, and a faint sheen from the top.
    float lit = clamp(dot(n, LightDir), 0.0, 1.0);
    float back = clamp(dot(n, -LightDir), 0.0, 1.0);
    float rimLine = 1.0 - smoothstep(0.0, 1.6, depth);
    float glow = clamp(1.0 - depth / (Edge * 1.6), 0.0, 1.0);
    col += Highlight * rimLine * (0.22 + 0.78 * lit + 0.35 * back);
    col += Highlight * glow * glow * lit * 0.16;
    float shapeTop = Shape.y, shapeBottom = Shape.w;
    float sheen = clamp(1.0 - (px.y - shapeTop) / max(shapeBottom - shapeTop, 1.0), 0.0, 1.0);
    col += Highlight * 0.045 * sheen * sheen;

    // Depth: subtle bevel shade on dark/translucent glass, faded out on light or high-tint panels.
    float band = smoothstep(0.0, Edge * 0.5, depth) * (1.0 - smoothstep(Edge * 0.5, Edge * 1.3, depth));
    float colLuma = dot(clamp(col, 0.0, 1.0), vec3(0.2126, 0.7152, 0.0722));
    float shadeWeight = 0.025 * (1.0 - smoothstep(0.50, 0.88, colLuma)) * (1.0 - 0.75 * TintMix);
    col *= 1.0 - shadeWeight * band * (1.0 - lit);
    col += ring * 0.10 * (0.4 + Highlight);

    vec4 glass = vec4(clamp(col, 0.0, 1.0) * cov, cov) * keep;
    fragColor = glass + (1.0 - cov) * vec4(0.0, 0.0, 0.0, shadowA);
}
