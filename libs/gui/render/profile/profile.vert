#version 440
layout(location = 0) out vec2 uv;
layout(std140, binding = 1) uniform Params {
    mat4 mvp;
    vec4 rect;
    vec4 mapping;
    vec4 style;
    vec4 colors[3];
    uvec4 dims;
};
void main() {
    uv = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    gl_Position = mvp * vec4(rect.xy + uv * rect.zw, 0.0, 1.0);
}
