#version 450
// the half-resolution layer (premultiplied colour, coverage in alpha) as it is, for blending over the picture.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_tex0;

void main()
{
	o_color = texture(u_tex0, v_uv);
}
