#version 150 core
// Text shader for the hover label. The texture is premultiplied white coverage
// (rgb = alpha), so the ink colour multiplies straight through. Atrium paints
// popup text with a soft halo (Theme::For), which keeps it readable over the
// changing backdrop behind the glass.

uniform vec4  Rect;      // ink rect in window px: x, y, w, h
uniform vec2  WinSize;   // window size in px
uniform sampler2D Ink;
uniform vec4  Color;     // premultiplied ink colour
uniform vec4  Halo;      // rgb = halo colour (unpremultiplied), a = strength

in vec2 v_uv;
out vec4 fragColor;

void main()
{
    vec2 px = v_uv * WinSize;
    vec2 uv = (px - Rect.xy) / max(Rect.zw, vec2(1.0));
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
    {
        fragColor = vec4(0.0);
        return;
    }
    float a = texture(Ink, uv).a;
    // Halo: a cheap blur by tapping the texture around the sample.
    vec2 texel = 1.0 / vec2(textureSize(Ink, 0));
    float h = 0.0;
    for (int i = -2; i <= 2; ++i)
    {
        h += texture(Ink, uv + vec2(float(i) * texel.x * 1.6, 0.0)).a;
        h += texture(Ink, uv + vec2(0.0, float(i) * texel.y * 1.6)).a;
    }
    h /= 10.0;
    vec3 halo = Halo.rgb * (h * Halo.a);
    fragColor = vec4(Color.rgb * a + halo, Color.a * a + h * Halo.a);
}
