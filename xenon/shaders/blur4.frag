#version 450
// the credits' soft shadows: the game adds the same half-size screen copy four times over the whole screen, each
// shifted a pixel and a half. One pass that reads the four (xenon_gx.cpp, Blur4).
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv0;
layout(location = 2) in vec2 v_uv1;
layout(location = 3) in vec2 v_uv2;
layout(location = 4) in vec2 v_uv3;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_tex0;
// 0: the coordinate's scale and offset in the texture; 1-2: the other three quads' shifts, in the texture; 3: the
// copy's edges in it; 4: the channel wanted
layout(push_constant) uniform Blur { vec4 k[5]; } g;

void main()
{
	vec2 a = v_uv0 * g.k[0].xy + g.k[0].zw;
	vec4 t = texture(u_tex0, clamp(a, g.k[3].xy, g.k[3].zw)) + texture(u_tex0, clamp(a + g.k[1].xy, g.k[3].xy, g.k[3].zw))
	       + texture(u_tex0, clamp(a + g.k[1].zw, g.k[3].xy, g.k[3].zw)) + texture(u_tex0, clamp(a + g.k[2].xy, g.k[3].xy, g.k[3].zw));
	o_color = vec4(dot(t, g.k[4]));
}
