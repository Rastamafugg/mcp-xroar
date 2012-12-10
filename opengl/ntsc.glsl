#version 120

#define WIDTH (512.)

uniform sampler2D vdg_tex;
uniform sampler1D palette_tex;
uniform float phase;

varying vec2 xy0, xy1, xy2, xy3, xy4;

const mat3x3 rgb2yuv = mat3x3(
	0.299, 0.587, 0.114,
	-0.14714, -0.28886, 0.436,
	0.615, -0.51499, -0.10001);

const vec3 rgb2y = vec3(0.299, 0.587, 0.114);

#define TEXTURE(c) texture2D(vdg_tex, (c))
#define PALETTE(c) texture1D(palette_tex, (c))

void main() {

	vec3 tcolour = TEXTURE(xy2).rgb;
	vec3 yuv2 = tcolour * rgb2yuv;
	float y2 = yuv2.x;
	float u2 = yuv2.y;
	float v2 = yuv2.z;
	float y0 = dot(TEXTURE(xy0).rgb, rgb2y);
	float y1 = dot(TEXTURE(xy1).rgb, rgb2y);
	float y3 = dot(TEXTURE(xy3).rgb, rgb2y);
	float y4 = dot(TEXTURE(xy4).rgb, rgb2y);

	float idx = floor(mod(floor(xy2.x * WIDTH) + phase, 2.)) / 2.;
	idx += ((y0 > 0.5) ? (1./4.) : 0.);
	idx += ((y1 > 0.5) ? (1./8.) : 0.);
	idx += ((y2 > 0.5) ? (1./16.) : 0.);
	idx += ((y3 > 0.5) ? (1./32.) : 0.);
	idx += ((y4 > 0.5) ? (1./64.) : 0.);

	vec3 acolour = PALETTE(idx).rgb;

	if (abs(u2) < 0.1 && abs(v2) < 0.1) {
		gl_FragColor = vec4(acolour, 1.);
	} else {
		gl_FragColor = vec4(tcolour, 1.);
	}

}
