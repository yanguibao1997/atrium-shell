#version 150 core
// Full-screen triangle vertex shader (no vertex buffer needed).
// Each draw is one quad covering the whole window; the fragment shader works
// in window px.

out vec2 v_uv;

void main()
{
    // id from gl_VertexID: a single triangle covering [-1,1]^2.
    vec2 uv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_uv = uv;
    gl_Position = vec4(uv * vec2(2.0, -2.0) + vec2(-1.0, 1.0), 0.0, 1.0);
}
