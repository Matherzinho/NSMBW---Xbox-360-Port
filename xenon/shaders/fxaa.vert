#version 450
// The picture's 720 rows of the target, for fxaa.frag: clip x and y, then the texture's coordinates.
layout(location = 0) in vec4 a_position;
layout(location = 0) out vec2 v_uv;

void main()
{
	gl_Position = vec4(a_position.xy, 0.0, 1.0);
	v_uv = a_position.zw;
}
