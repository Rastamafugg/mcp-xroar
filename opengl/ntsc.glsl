#version 120

#define WIDTH (512.)

uniform sampler2D input_texture;
uniform sampler2D palette_texture;
uniform float phase;

#define TEXTURE(c) texture2D(input_texture, (c))
#define PALETTE(c) texture2D(palette_texture, (c))

void main() {
	mat3x3 rgb2yuv = mat3x3(0.299, 0.587, 0.114,
	                        -0.14714, -0.28886, 0.436,
	                        0.615, -0.51499, -0.10001);

	vec2 xy2 = gl_TexCoord[0].st;
	xy2.x = (floor(xy2.x * WIDTH) + 0.5) / WIDTH;
	vec2 xy0 = xy2 - vec2(2. / WIDTH, 0.);
	vec2 xy1 = xy2 - vec2(1. / WIDTH, 0.);
	vec2 xy3 = xy2 + vec2(1. / WIDTH, 0.);
	vec2 xy4 = xy2 + vec2(2. / WIDTH, 0.);

	vec3 tcolour = TEXTURE(xy2).rgb;
	vec3 yuv2 = tcolour * rgb2yuv;
	float y2 = yuv2.x;
	float u2 = yuv2.y;
	float v2 = yuv2.z;
	float y0 = (TEXTURE(xy0).rgb * rgb2yuv).x;
	float y1 = (TEXTURE(xy1).rgb * rgb2yuv).x;
	float y3 = (TEXTURE(xy3).rgb * rgb2yuv).x;
	float y4 = (TEXTURE(xy4).rgb * rgb2yuv).x;

	float idx = ((y0 > 0.5) ? (1./2.) : 0.);
	idx += ((y1 > 0.5) ? (1./4.) : 0.);
	idx += ((y2 > 0.5) ? (1./8.) : 0.);
	idx += ((y3 > 0.5) ? (1./16.) : 0.);
	idx += ((y4 > 0.5) ? (1./32.) : 0.);

	float idy = floor(mod(floor(xy2.x * WIDTH) + phase, 2.));

	vec3 acolour = PALETTE(vec2(idx, idy)).rgb;

	if (abs(u2) < 0.1 && abs(v2) < 0.1) {
		gl_FragColor = vec4(acolour, 0.);
	} else {
		gl_FragColor = vec4(tcolour, 0.);
	}
}
