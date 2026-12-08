#version 440
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 fragColor;
struct Row { float width; uint category; };
layout(std430, binding = 0) readonly buffer Rows { Row rows[]; };
layout(std140, binding = 1) uniform Params {
    mat4 mvp;
    vec4 rect;
    vec4 mapping; // column start/count, row start/count, relative to session/high row
    vec4 style; // gap in column units, opacity, device pixels per column, live edge
    vec4 colors[3]; // premultiplied outside / value area / POC
    uvec4 dims; // row count, volume, one-based POC index (zero when absent)
};
float integral(float x, float width) {
    x = clamp(x, 0.0, width);
    if (dims.y != 0u) return x;
    float full = floor(x);
    return full * (1.0 - style.x) + min(x - full, 1.0 - style.x);
}
void main() {
    vec2 point = mapping.xz + uv * mapping.yw;
    vec2 footprint = max(fwidth(point), vec2(1e-9));
    vec2 lo = point - 0.5 * footprint, hi = point + 0.5 * footprint;
    int first = int(clamp(floor(lo.y), 0.0, float(dims.x)));
    int end = int(clamp(ceil(hi.y), 0.0, float(dims.x)));
    vec4 color = vec4(0.0);
    // Exact row integration, including rows much thinner than a device pixel.
    // No fixed sampling cap: zero-volume rows and narrow POC/VA rows keep their share.
    for (int r = first; r < end; ++r) {
        Row row = rows[r];
        float wy = max(0.0, min(hi.y, float(r + 1)) - max(lo.y, float(r)));
        float wx = integral(hi.x, row.width) - integral(lo.x, row.width);
        color += colors[min(row.category, 2u)] * (wx * wy / (footprint.x * footprint.y));
    }
    // Snap a subpixel POC to its centre's device pixel, retaining its full colour.
    if (footprint.y > 1.0 && dims.z > 0u && dims.z <= dims.x) {
        float centre = float(dims.z) - 0.5;
        if (centre >= lo.y && centre < hi.y) {
            Row poc = rows[dims.z - 1u];
            float wx = (integral(hi.x, poc.width) - integral(lo.x, poc.width)) / footprint.x;
            color = color * (1.0 - wx) + colors[2] * wx;
        }
    }
    if (style.w >= 0.0) {
        // Building data only: three device pixels immediately left of the live edge.
        float edge = clamp(min(hi.x, style.w) - max(lo.x, style.w - 3.0 / max(style.z, 1e-9)), 0.0, footprint.x) / footprint.x;
        float stripe = mod(floor((gl_FragCoord.x + gl_FragCoord.y) / 3.0), 2.0) < 1.0 ? 0.8 : 0.25;
        vec4 mark = colors[1] * edge * stripe;
        color = mark + color * (1.0 - mark.a);
    }
    fragColor = color * style.y;
}
