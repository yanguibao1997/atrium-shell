#version 150 core
// One window's live texture, composited into the backdrop target.
// The window texture is the redirected pixmap of a real window (shared GPU
// memory via EGL_NATIVE_PIXMAP_KHR — no CPU copy anywhere); this pass just
// places it at its root position, topmost windows drawn first with premul
// source-over (the X server's own compositing rule).
//
// Orientation conventions, matched to the shared-memory uploads the glass
// shader was built for: the target texture's v=0 is the region's TOP row, so
// region y grows downward from v=1; a window texture's v=0 is its own top row
// (pixmap memory order).
uniform sampler2D Tex;
uniform vec4 Win;     // window rect in region px: x, y, w, h (y from region top)
uniform vec2 Region;  // region size in px

in vec2 v_uv;
out vec4 fragColor;

void main()
{
    // v_uv covers the target: (0,0) = top-left of the viewport, (1,1) =
    // bottom-right. Region y is measured from the top, and the region's top
    // row must land at v=1 (the texture's v=0): flip it here.
    vec2 rp = vec2(v_uv.x * Region.x, (1.0 - v_uv.y) * Region.y);
    vec2 uv = (rp - Win.xy) / max(Win.zw, vec2(1.0));
    if (uv.x < 0.0 || uv.y < 0.0 || uv.x > 1.0 || uv.y > 1.0)
        discard;
    fragColor = texture(Tex, uv);
}
