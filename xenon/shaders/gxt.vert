#version 450
// gx.vert with per-vertex texture matrices: position.w holds 2^23 + their palette
// entries, 6 bits a coordinate (0 or 3, 1, 2); a coordinate whose flags have w set takes rows 0 and 1 from its entry.
// GX's transform on the GPU (xenon_gx.cpp, kVertexFloats): each vertex brings its raw position, normal, colour and
// texture coordinates TEX0-TEX3, and in the normal's w its position matrix's entry in the palette. The constants (g.k):
//   0-3   clip rows: projection and viewport, applied to (world xyz, position.w)
//   4+9c  texture coordinate c (0 to 3): source weights (position, normal, TEX0, TEX1), (TEX2, TEX3, -, -),
//         matrix rows 0-2, flags (normalize, post-transform, divide, -), post-transform rows 0-2.
//   48+   the palette: position matrix e's rows at 48 + 3e (xenon_gx.cpp).
// A draw xenon_gx.cpp transforms itself (per-vertex texture matrices, TEX4-7) sends clip coordinates as the position
// with w, identity rows, and its texture coordinates as TEX0-3 with pass-through constants.
// (location 2 on are TEXCOORD0 on, xsc.md "Interface conventions").
layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec4 a_normal;
layout(location = 3) in vec4 a_uv01;
layout(location = 4) in vec4 a_uv23;
layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv0;
layout(location = 2) out vec2 v_uv1;
layout(location = 3) out vec2 v_uv2;
layout(location = 4) out vec2 v_uv3;
layout(push_constant) uniform Xf { vec4 k[240]; } g;

void main()
{
	// 40-47: raw integer components (bits of 1.5 * 2^23 + value) to floats: (raw - magic) * scale.
	vec4 p1 = vec4((a_position.xyz - g.k[40].x) * g.k[40].y, 1.0);
	int e = 48 + 3 * int(a_normal.w + g.k[40].z + 0.5);   // 40.z: a cached list's first entry
	vec4 w1 = vec4(dot(g.k[e], p1), dot(g.k[e + 1], p1), dot(g.k[e + 2], p1), 1.0);
	float t = a_position.w - 8388608.0;
	float e2 = floor(t * (1.0 / 4096.0));
	t -= e2 * 4096.0;
	float e1 = floor(t * (1.0 / 64.0));
	float e0 = t - e1 * 64.0;
	gl_Position = vec4(dot(g.k[0], w1), dot(g.k[1], w1), dot(g.k[2], w1), dot(g.k[3], w1));
	v_color = (a_color - g.k[41]) * g.k[42] + vec4(g.k[5].zw, g.k[14].zw);   // + a cached list's material colour
	vec4 sp = p1;
	vec4 sn = vec4((a_normal.xyz - g.k[43].x) * g.k[43].y, 1.0);
	vec4 uv01 = (a_uv01 - g.k[44]) * g.k[45];
	vec4 uv23 = (a_uv23 - g.k[46]) * g.k[47];
	vec4 s0 = vec4(uv01.xy, 1.0, 1.0);
	vec4 s1 = vec4(uv01.zw, 1.0, 1.0);
	vec4 s2 = vec4(uv23.xy, 1.0, 1.0);
	vec4 s3 = vec4(uv23.zw, 1.0, 1.0);
	vec4 i;
	vec3 st;
	vec4 f;
	vec3 n;
	vec4 n1;
	vec3 ps;
	float z;
	// coordinate 0
	i = g.k[4].x * sp + g.k[4].y * sn + g.k[4].z * s0 + g.k[4].w * s1 + g.k[5].x * s2 + g.k[5].y * s3;
	f = g.k[9];
	e = 48 + 3 * int(e0 + g.k[40].z + 0.5);
	st = vec3(dot(mix(g.k[6], g.k[e], min(f.w, 1.0)), i), dot(mix(g.k[7], g.k[e + 1], min(f.w, 1.0)), i), dot(mix(g.k[8], g.k[e + 2], max(f.w - 1.0, 0.0)), i));
	n = st * mix(1.0, inversesqrt(max(dot(st, st), 1e-30)), f.x);
	n1 = vec4(n, 1.0);
	ps = mix(n, vec3(dot(g.k[10], n1), dot(g.k[11], n1), dot(g.k[12], n1)), f.y);
	z = mix(1.0, ps.z, f.z);
	z = mix(z, 1.0, step(abs(z), 1e-6));
	v_uv0 = ps.xy / z;
	// coordinate 1
	i = g.k[13].x * sp + g.k[13].y * sn + g.k[13].z * s0 + g.k[13].w * s1 + g.k[14].x * s2 + g.k[14].y * s3;
	f = g.k[18];
	e = 48 + 3 * int(e1 + g.k[40].z + 0.5);
	st = vec3(dot(mix(g.k[15], g.k[e], min(f.w, 1.0)), i), dot(mix(g.k[16], g.k[e + 1], min(f.w, 1.0)), i), dot(mix(g.k[17], g.k[e + 2], max(f.w - 1.0, 0.0)), i));
	n = st * mix(1.0, inversesqrt(max(dot(st, st), 1e-30)), f.x);
	n1 = vec4(n, 1.0);
	ps = mix(n, vec3(dot(g.k[19], n1), dot(g.k[20], n1), dot(g.k[21], n1)), f.y);
	z = mix(1.0, ps.z, f.z);
	z = mix(z, 1.0, step(abs(z), 1e-6));
	v_uv1 = ps.xy / z;
	// coordinate 2
	i = g.k[22].x * sp + g.k[22].y * sn + g.k[22].z * s0 + g.k[22].w * s1 + g.k[23].x * s2 + g.k[23].y * s3;
	f = g.k[27];
	e = 48 + 3 * int(e2 + g.k[40].z + 0.5);
	st = vec3(dot(mix(g.k[24], g.k[e], min(f.w, 1.0)), i), dot(mix(g.k[25], g.k[e + 1], min(f.w, 1.0)), i), dot(mix(g.k[26], g.k[e + 2], max(f.w - 1.0, 0.0)), i));
	n = st * mix(1.0, inversesqrt(max(dot(st, st), 1e-30)), f.x);
	n1 = vec4(n, 1.0);
	ps = mix(n, vec3(dot(g.k[28], n1), dot(g.k[29], n1), dot(g.k[30], n1)), f.y);
	z = mix(1.0, ps.z, f.z);
	z = mix(z, 1.0, step(abs(z), 1e-6));
	v_uv2 = ps.xy / z;
	// coordinate 3
	i = g.k[31].x * sp + g.k[31].y * sn + g.k[31].z * s0 + g.k[31].w * s1 + g.k[32].x * s2 + g.k[32].y * s3;
	f = g.k[36];
	e = 48 + 3 * int(e0 + g.k[40].z + 0.5);
	st = vec3(dot(mix(g.k[33], g.k[e], min(f.w, 1.0)), i), dot(mix(g.k[34], g.k[e + 1], min(f.w, 1.0)), i), dot(mix(g.k[35], g.k[e + 2], max(f.w - 1.0, 0.0)), i));
	n = st * mix(1.0, inversesqrt(max(dot(st, st), 1e-30)), f.x);
	n1 = vec4(n, 1.0);
	ps = mix(n, vec3(dot(g.k[37], n1), dot(g.k[38], n1), dot(g.k[39], n1)), f.y);
	z = mix(1.0, ps.z, f.z);
	z = mix(z, 1.0, step(abs(z), 1e-6));
	v_uv3 = ps.xy / z;
}
