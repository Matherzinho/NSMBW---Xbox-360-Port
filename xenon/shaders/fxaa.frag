#version 450
// Edges smoothed along their direction, from the luma of the four pixels around the corners and the pixel's own; a
// pixel whose neighbours differ little (textures, gradients) stays as it was. g.k[0]: one pixel (x, y), the least
// contrast, and the contrast as a part of the brightest.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_tex0;
layout(push_constant) uniform Fx { vec4 k[1]; } g;

void main()
{
	vec2 px = g.k[0].xy;
	vec3 w = vec3(0.299, 0.587, 0.114);
	vec4 m = texture(u_tex0, v_uv);
	float nw = dot(texture(u_tex0, v_uv + vec2(-px.x, -px.y)).rgb, w);
	float ne = dot(texture(u_tex0, v_uv + vec2(px.x, -px.y)).rgb, w);
	float sw = dot(texture(u_tex0, v_uv + vec2(-px.x, px.y)).rgb, w);
	float se = dot(texture(u_tex0, v_uv + vec2(px.x, px.y)).rgb, w);
	float c = dot(m.rgb, w);
	float lo = min(c, min(min(nw, ne), min(sw, se)));
	float hi = max(c, max(max(nw, ne), max(sw, se)));
	// Along the edge: across its gradient.
	vec2 d = vec2((sw + se) - (nw + ne), (nw + sw) - (ne + se));
	float r = 1.0 / (min(abs(d.x), abs(d.y)) + max((nw + ne + sw + se) * 0.03125, 0.0078125));
	d = clamp(d * r, vec2(-4.0), vec2(4.0)) * px;
	vec3 a = 0.5 * (texture(u_tex0, v_uv - d * 0.16666667).rgb + texture(u_tex0, v_uv + d * 0.16666667).rgb);
	vec3 b = 0.5 * a + 0.25 * (texture(u_tex0, v_uv - d * 0.5).rgb + texture(u_tex0, v_uv + d * 0.5).rgb);
	// The longer blur only while it stays within what is around.
	float lb = dot(b, w);
	float inside = step(lo, lb) * step(lb, hi);
	vec3 edge = mix(a, b, inside);
	float on = step(max(g.k[0].z, hi * g.k[0].w), hi - lo);
	o_color = vec4(mix(m.rgb, edge, on), m.a);
}
