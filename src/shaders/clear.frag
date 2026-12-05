#version 450
// glClear with a partial color mask (D69): the clear color; the pipeline's color mask keeps the rest.
layout(push_constant) uniform Push { vec4 color; } pc;
layout(location = 0) out vec4 o_color;
void main() { o_color = pc.color; }
