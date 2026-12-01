#version 150 core
// Icon tile shader: one app icon in a square quad, with an optional hover
// plate. The texture is premultiplied RGBA; the plate is a rounded rect in the
// same premultiplied space.

uniform vec4  Rect;        // tile rect in window px: x, y, w, h
uniform vec2  WinSize;     // window size in px
uniform sampler2D Icon;
uniform float Alpha;       // icon opacity
uniform float PlateAlpha;  // hover plate opacity, 0 = none
uniform vec4  PlateColor;  // premultiplied plate colour
uniform float Radius;      // plate corner radius in px
uniform float Lift;        // icon lift in px (magnified icons rise)
uniform float ClipRadius;  // when > 0, the texture is clipped to the tile's rounded rect

in vec2 v_uv;
out vec4 fragColor;

float sdRoundRect(vec2 p, vec2 b, float r)
{
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

void main()
{
    vec2 px = v_uv * WinSize;
    vec2 local = px - Rect.xy;

    // Plate: the full tile, rounded.
    vec2 b = Rect.zw * 0.5;
    float d = sdRoundRect(local - b, b, Radius);
    float aa = max(fwidth(d), 1e-3);
    float plateCov = clamp(0.5 - d / aa, 0.0, 1.0);

    // Icon: the texture fills the tile (it already has padding baked in),
    // lifted by `Lift` while magnified.
    vec2 iconUv = (local - vec2(0.0, -Lift)) / Rect.zw;
    vec4 tex = vec4(0.0);
    if (all(greaterThanEqual(iconUv, vec2(0.0))) && all(lessThanEqual(iconUv, vec2(1.0))))
        tex = texture(Icon, iconUv);

    // PlateColor is premultiplied: its alpha is the plate's opacity and its rgb
    // is already scaled by it. Using PlateAlpha alone here would paint a full
    // rect of PaperColor.rgb (an opaque dark wash) instead of a translucent one.
    vec3 col = PlateColor.rgb * (PlateAlpha * plateCov) + tex.rgb * Alpha;
    float alpha = max(PlateColor.a * PlateAlpha * plateCov, tex.a * Alpha);
    if (ClipRadius > 0.0)
    {
        // Preview thumbnails: a photo, not an icon with its own alpha, so the
        // tile's rounded shape has to come from here.
        float cd = sdRoundRect(local - b, b, ClipRadius);
        float ca = max(fwidth(cd), 1e-3);
        alpha *= clamp(0.5 - cd / ca, 0.0, 1.0);
        col *= clamp(0.5 - cd / ca, 0.0, 1.0);
    }
    fragColor = vec4(col, alpha);
}
