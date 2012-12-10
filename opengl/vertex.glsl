#version 120

#define WIDTH (512.)

uniform mat4 projection_matrix;

varying vec2 xy0, xy1, xy2, xy3, xy4;

void main(void) {
	gl_Position = projection_matrix * gl_Vertex;
	xy2 = gl_MultiTexCoord0.xy;
	xy0 = xy2 - vec2(2. / WIDTH, 0.);
	xy1 = xy2 - vec2(1. / WIDTH, 0.);
	xy3 = xy2 + vec2(1. / WIDTH, 0.);
	xy4 = xy2 + vec2(2. / WIDTH, 0.);
}
