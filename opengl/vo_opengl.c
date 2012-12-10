/*  Copyright 2003-2013 Ciaran Anscomb
 *
 *  This file is part of XRoar.
 *
 *  XRoar is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  XRoar is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with XRoar.  If not, see <http://www.gnu.org/licenses/>.
 */

/* OpenGL code is common to several video modules.  All the stuff that's not
 * toolkit-specific goes in here. */

/* This code supports two ways of generating the final output with NTSC
 * artifacting:
 *
 * VDG output is preprocessed into a faux NTSC artifacted texture, which is
 * used to render to screen, or
 *
 * VDG output is processed by a fragment shader program to generate NTSC
 * artifacted colours in another texture which is then used to render to
 * screen.
 *
 * The second method can only be used when GLSL is detected.  It currently
 * makes use of a third "palette" texture and does exactly the same thing as
 * the CPU-based code.
 *
 * For whatever reason, things don't seem to work if the active TIU is not
 * GL_TEXTURE0 when rendering to screen.  For this reason, RENDER_TEX_UNIT is
 * defined as 0, and in the case where no render-to-texture is occuring, the
 * active unit is left as GL_TEXTURE0. */

#define GL_GLEXT_PROTOTYPES

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "portalib/glib.h"

#include "config.h"

#if defined(__APPLE_CC__)
# include <OpenGL/gl.h>
#else
# include <GL/gl.h>
#endif

#ifdef WINDOWS32
#include "windows32/common_windows32.h"
#include <GL/glext.h>
#endif

#include "logging.h"
#include "vdg.h"
#include "xroar.h"
#include "opengl/vo_opengl.h"

#ifdef HAVE_OPENGL_GLSL
#include "opengl/ntsc_glsl.h"
#include "opengl/vertex_glsl.h"
#endif

/*** ***/

/* Define stuff required for vo_generic_ops and include it */

/* More pixels are drawn into the texture than are displayed to provide extra
 * data used by the shader when computing the rightmost pixels.  If a NPOT
 * texture is used in future, this will not be required (GL_CLAMP_TO_EDGE will
 * sort it). */

typedef uint16_t Pixel;
#define MAPCOLOUR(r,g,b) ( (((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | (((b) & 0xf8) >> 3) )
#define VIDEO_SCREENBASE (vdg_data)
#define XSTEP 1
#define NEXTLINE 0
#define VIDEO_TOPLEFT VIDEO_SCREENBASE
#define VIDEO_VIEWPORT_YOFFSET (0)
#define LOCK_SURFACE
#define UNLOCK_SURFACE

static Pixel *vdg_data;

#include "vo_generic_ops.c"

/*** ***/

static unsigned window_width, window_height;
static GLuint vdg_tex = 0;
static GLint xoffset, yoffset;

static enum {
	FILTER_AUTO,
	FILTER_NEAREST,
	FILTER_LINEAR,
} filter;

static const GLfloat render_coords[][2] = {
	{ 0., 0. },
	{ 0., 0.9375 },
	{ 0.625, 0. },
	{ 0.625, 0.9375 },
};

static const GLfloat render_vertices[][2] = {
	{ 0., 256. - 0. },
	{ 0., 256. - 240. },
	{ 320., 256. - 0. },
	{ 320., 256. - 240. },
};

static const GLfloat tex_coords[][2] = {
	{ 0., 0. },
	{ 0., 0.9375 },
	{ 0.625, 0. },
	{ 0.625, 0.9375 },
};

static GLfloat screen_vertices[4][2];

/* Orthographic projection matrix for rendering texture */
static const GLfloat projection_matrix[] = {
	2. / 512., 0., 0., 0.,
	0., 2. / -256., 0., 0.,
	0., 0., -2. / 2., 0.,
	-1., 1., 0., 1.
};

static _Bool initialised = 0;
static _Bool use_filter_nearest = 0;

#ifdef HAVE_OPENGL_GLSL

static _Bool have_shader = 0;
static _Bool use_shader = 0;
static GLuint shader_vp, shader_fp;
static GLuint shader_id;
static GLuint palette_tex = 0;
static GLuint render_tex = 0;
static GLuint render_fb = 0;
static void compile_shaders(void);

/* ID the different texture units in use */
#define VDG_TEX_UNIT (2)
#define PALETTE_TEX_UNIT (1)
#define RENDER_TEX_UNIT (0)

#else

#define have_shader (0)
#define use_shader (0)

#endif

static void check_errors(int line);

_Bool vo_opengl_init(void) {
	vdg_data = g_malloc(324 * 240 * sizeof(Pixel));
	window_width = 0;
	window_height = 0;
	xoffset = yoffset = 0;

	switch (xroar_opt_gl_filter) {
	case XROAR_GL_FILTER_NEAREST:
		filter = FILTER_NEAREST;
		break;
	case XROAR_GL_FILTER_LINEAR:
		filter = FILTER_LINEAR;
		break;
	default:
		filter = FILTER_AUTO;
		break;
	}

	alloc_colours();
	vdg_window_x1 = VDG_tLB - 32;
	vdg_window_y1 = VDG_TOP_BORDER_START + 1;
	vdg_window_x2 = vdg_window_x1 + 324;
	vdg_window_y2 = vdg_window_y1 + 240;
	pixel = VIDEO_TOPLEFT + VIDEO_VIEWPORT_YOFFSET;
	return 1;
}

void vo_opengl_cleanup(void) {
	if (!initialised)
		return;
#ifdef HAVE_OPENGL_GLSL
	if (have_shader) {
		glUseProgram(0);
		glDetachShader(shader_id, shader_fp);
		glDetachShader(shader_id, shader_vp);
		glDeleteShader(shader_fp);
		glDeleteProgram(shader_id);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &render_fb);
		glActiveTexture(GL_TEXTURE0);
		glDeleteTextures(1, &palette_tex);
		glDeleteTextures(1, &render_tex);
		have_shader = use_shader = 0;
	}
#endif
	glDeleteTextures(1, &vdg_tex);
	check_errors(__LINE__);
	initialised = 0;
}

void vo_opengl_shutdown(void) {
	vo_opengl_cleanup();
	free(vdg_data);
}

void vo_opengl_alloc_colours(void) {
	alloc_colours();
}

void vo_opengl_set_window_size(unsigned w, unsigned h) {

	vo_opengl_cleanup();

	window_width = w;
	window_height = h;

	int width, height;

	if (((float)window_width/(float)window_height)>(4.0/3.0)) {
		height = window_height;
		width = ((float)height/3.0)*4;
		xoffset = (window_width - width) / 2;
		yoffset = 0;
	} else {
		width = window_width;
		height = ((float)width/4.0)*3;
		xoffset = 0;
		yoffset = (window_height - height)/2;
	}

	use_filter_nearest = (filter == FILTER_NEAREST || (filter == FILTER_AUTO && (width % 320) == 0 && (height % 240) == 0));

	/* GLint max_tiu;
	glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &max_tiu);
	LOG_DEBUG(0, "GL_MAX_TEXTURE_IMAGE_UNITS = %d\n", max_tiu); */

#ifdef HAVE_OPENGL_GLSL
	compile_shaders();
#endif

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	check_errors(__LINE__);

	glEnable(GL_TEXTURE_2D);
	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	check_errors(__LINE__);

	glClearColor(0., 0., 0., 1.);
	glColor4f(1., 1., 1., 1.);
	glClear(GL_COLOR_BUFFER_BIT);
	check_errors(__LINE__);

#ifdef HAVE_OPENGL_GLSL

	if (have_shader) {

		// Create "palette" texture containing the 5-bit lookup table
		glGenTextures(1, &palette_tex);
		glActiveTexture(GL_TEXTURE0 + PALETTE_TEX_UNIT);
		glBindTexture(GL_TEXTURE_1D, palette_tex);
		glTexImage1D(GL_TEXTURE_1D, 0, GL_RGB, 64, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, artifact_5bit);
		glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		check_errors(__LINE__);

		// Create a new Frame Buffer Object (FBO)
		glGenFramebuffers(1, &render_fb);
		glBindFramebuffer(GL_FRAMEBUFFER, render_fb);
		check_errors(__LINE__);

		// Create texture to attach to FBO
		glGenTextures(1, &render_tex);
		glActiveTexture(GL_TEXTURE0 + RENDER_TEX_UNIT);
		glBindTexture(GL_TEXTURE_2D, render_tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 512, 256, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		check_errors(__LINE__);

		// Attach texture to FBO
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0);
		check_errors(__LINE__);

		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
			LOG_WARN("OpenGL: uh-oh, FBO is incomplete\n");
		}

		glClear(GL_COLOR_BUFFER_BIT);
		check_errors(__LINE__);

		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		check_errors(__LINE__);

		glActiveTexture(GL_TEXTURE0);
		glClientActiveTexture(GL_TEXTURE0);

	}

#endif

	glViewport(0, 0, window_width, window_height);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, window_width, window_height , 0, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	check_errors(__LINE__);

	// Create VDG texture
	glGenTextures(1, &vdg_tex);
	glBindTexture(GL_TEXTURE_2D, vdg_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 512, 256, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
	if (use_filter_nearest) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	} else {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	check_errors(__LINE__);

	glVertexPointer(2, GL_FLOAT, 0, screen_vertices);
	glTexCoordPointer(2, GL_FLOAT, 0, tex_coords);

#ifdef HAVE_OPENGL_GLSL
	if (have_shader) {
		glUseProgram(shader_id);
		GLint proj_mat_loc = glGetUniformLocation(shader_id, "projection_matrix");
		glUniformMatrix4fv(proj_mat_loc, 1, GL_FALSE, projection_matrix);
		GLint vdg_tex_loc = glGetUniformLocation(shader_id, "vdg_tex");
		glUniform1i(vdg_tex_loc, VDG_TEX_UNIT);
		GLint palette_tex_loc = glGetUniformLocation(shader_id, "palette_tex");
		glUniform1i(palette_tex_loc, PALETTE_TEX_UNIT);
		GLint phase_loc = glGetUniformLocation(shader_id, "phase");
		glUniform1f(phase_loc, 0.0);
		glUseProgram(0);
		check_errors(__LINE__);
	}
#endif

	screen_vertices[0][0] = xoffset;
	screen_vertices[0][1] = yoffset;
	screen_vertices[1][0] = xoffset;
	screen_vertices[1][1] = window_height - yoffset;
	screen_vertices[2][0] = window_width - xoffset;
	screen_vertices[2][1] = yoffset;
	screen_vertices[3][0] = window_width - xoffset;
	screen_vertices[3][1] = window_height - yoffset;

	vo_opengl_update_cross_colour_phase();

	initialised = 1;

}

void vo_opengl_vsync(void) {

	if (use_shader) {

		// Update VDG texture from data
		glActiveTexture(GL_TEXTURE0 + VDG_TEX_UNIT);
		glBindTexture(GL_TEXTURE_2D, vdg_tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
		                324, 240, GL_RGB,
		                GL_UNSIGNED_SHORT_5_6_5, vdg_data);

		// Bind to FBO, enable shader & render to texture
		glBindFramebuffer(GL_FRAMEBUFFER, render_fb);
		glViewport(0, 0, 512, 256);
		glClientActiveTexture(GL_TEXTURE0 + VDG_TEX_UNIT);
		glVertexPointer(2, GL_FLOAT, 0, render_vertices);
		glTexCoordPointer(2, GL_FLOAT, 0, render_coords);
		glUseProgram(shader_id);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glUseProgram(0);

		// Now draw to screen
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(0, 0, window_width, window_height);
		glActiveTexture(GL_TEXTURE0 + RENDER_TEX_UNIT);
		glBindTexture(GL_TEXTURE_2D, render_tex);
		// Drawing to screen, GL_LINEAR is ok
		if (!use_filter_nearest) {
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		}
		glClientActiveTexture(GL_TEXTURE0 + RENDER_TEX_UNIT);
		glVertexPointer(2, GL_FLOAT, 0, screen_vertices);
		glTexCoordPointer(2, GL_FLOAT, 0, tex_coords);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		// Set back to GL_NEAREST for next use with FBO
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

	} else {

		// Otherwise, everything left set up for simple behaviour
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
		                324, 240, GL_RGB,
		                GL_UNSIGNED_SHORT_5_6_5, vdg_data);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

	}

	pixel = VIDEO_TOPLEFT + VIDEO_VIEWPORT_YOFFSET;
	/* Video module should now do whatever's required to swap buffers */
}

void vo_opengl_render_scanline(uint8_t *scanline_data) {
	render_scanline(scanline_data);
}

void vo_opengl_update_cross_colour_phase(void) {
	if (!have_shader) {
		update_cross_colour_phase();
		return;
	}

#ifdef HAVE_OPENGL_GLSL
	video_module->render_scanline = render_scanline;
	int phase = 0;
	if (xroar_machine_config->cross_colour_phase == CROSS_COLOUR_OFF) {
		phase = 0;
		use_shader = 0;
	} else {
		phase = xroar_machine_config->cross_colour_phase - 1;
		use_shader = 1;
	}

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, window_width, window_height);

	glUseProgram(shader_id);
	GLint phase_loc = glGetUniformLocation(shader_id, "phase");
	glUniform1f(phase_loc, (float)phase);
	glUseProgram(0);
	check_errors(__LINE__);

	if (!use_shader) {
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, vdg_tex);
	} else {
		glActiveTexture(GL_TEXTURE0 + VDG_TEX_UNIT);
		glBindTexture(GL_TEXTURE_2D, vdg_tex);
	}
	check_errors(__LINE__);

	// If using the shader, this will be used as an intermediate texture
	// that shouldn't use GL_LINEAR.
	if (use_shader || use_filter_nearest) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	} else {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	}
	check_errors(__LINE__);
#endif

}

#ifdef HAVE_OPENGL_GLSL
static char logbuf[1024];

static void compile_shaders(void) {
	if (!xroar_opt_opengl_shader) {
		have_shader = 0;
		return;
	}

	shader_vp = glCreateShader(GL_VERTEX_SHADER);
	glShaderSource(shader_vp, 1, &vertex_glsl, NULL);
	glCompileShader(shader_vp);
	check_errors(__LINE__);
	logbuf[0] = 0;
	glGetShaderInfoLog(shader_vp, sizeof(logbuf), NULL, logbuf);
	check_errors(__LINE__);
	if (logbuf[0]) {
		printf("vertex: ");
		puts(logbuf);
	}

	shader_fp = glCreateShader(GL_FRAGMENT_SHADER);
	glShaderSource(shader_fp, 1, &ntsc_glsl, NULL);
	glCompileShader(shader_fp);
	check_errors(__LINE__);
	logbuf[0] = 0;
	glGetShaderInfoLog(shader_fp, sizeof(logbuf), NULL, logbuf);
	check_errors(__LINE__);
	if (logbuf[0]) {
		printf("fragment: ");
		puts(logbuf);
	}

	shader_id = glCreateProgram();
	glAttachShader(shader_id, shader_vp);
	glAttachShader(shader_id, shader_fp);
	glLinkProgram(shader_id);
	check_errors(__LINE__);
	logbuf[0] = 0;
	glGetProgramInfoLog(shader_id, sizeof(logbuf), NULL, logbuf);
	check_errors(__LINE__);
	if (logbuf[0]) {
		printf("link: ");
		puts(logbuf);
	}
	glValidateProgram(shader_id);
	check_errors(__LINE__);
	GLint success;
	glGetProgramiv(shader_id, GL_VALIDATE_STATUS, &success);
	have_shader = (success == GL_TRUE);
}
#endif

static void check_errors(int line) {
	GLenum err;
	while ((err = glGetError()) != GL_NO_ERROR) {
		LOG_ERROR("%d: ", line);
		switch (err) {
		case GL_INVALID_ENUM: LOG_DEBUG(0, "GL_INVALID_ENUM\n"); break;
		case GL_INVALID_VALUE: LOG_DEBUG(0, "GL_INVALID_VALUE\n"); break;
		case GL_INVALID_OPERATION: LOG_DEBUG(0, "GL_INVALID_OPERATION\n"); break;
		case GL_INVALID_FRAMEBUFFER_OPERATION: LOG_DEBUG(0, "GL_INVALID_FRAMEBUFFER_OPERATION\n"); break;
		case GL_OUT_OF_MEMORY: LOG_DEBUG(0, "GL_OUT_OF_MEMORY\n"); break;
		case GL_STACK_UNDERFLOW: LOG_DEBUG(0, "GL_STACK_UNDERFLOW\n"); break;
		case GL_STACK_OVERFLOW: LOG_DEBUG(0, "GL_STACK_OVERFLOW\n"); break;
		default: LOG_DEBUG(0, "Unknown OpenGL error\n"); break;
		}
	}
}
