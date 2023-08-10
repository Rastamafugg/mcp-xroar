/** \file
 *
 *  \brief FLTK video output module.
 *
 *  \copyright Copyright 2023 Ciaran Anscomb
 *
 *  \licenseblock This file is part of XRoar, a Dragon/Tandy CoCo emulator.
 *
 *  XRoar is free software; you can redistribute it and/or modify it under the
 *  terms of the GNU General Public License as published by the Free Software
 *  Foundation, either version 3 of the License, or (at your option) any later
 *  version.
 *
 *  See COPYING.GPL for redistribution conditions.
 *
 *  \endlicenseblock
 */

#include "top-config.h"

#include <stdlib.h>

#include "cfl.h"
#include "cfl_enums.h"
#include "cfl_window.h"

#include "logging.h"
#include "ui_fltk.h"
#include "vo.h"

// VO delegates

static void draw(void *sptr);
static void set_viewport(void *sptr, int vp_w, int vp_h);
static void notify_frame_rate(void *, _Bool is_60hz);

// CFLTK callbacks

static void output_draw(Fl_Widget *widget, void *data);
static void output_resize(Fl_Widget *widget, int x, int y, int w, int h, void *data);
static int output_handle(Fl_Widget *widget, int event, void *data);

struct vo_fltk_interface *vo_fltk_new(struct ui_fltk_interface *ui_fltk,
				      struct vo_cfg *vo_cfg, int w, int h) {
	struct vo_fltk_interface *vo_fltk = vo_opengl_new(sizeof(*vo_fltk));
	*vo_fltk = (struct vo_fltk_interface){0};
	struct vo_opengl_interface *vo_opengl = &vo_fltk->vo_opengl;
	struct vo_interface *vo = &vo_opengl->vo;

	vo_fltk->ui_fltk = ui_fltk;

	// Create output window

	Fl_Gl_Window *output = vo_fltk->output = Fl_Gl_Window_new(0, 0, w, h, NULL);
	Fl_Gl_Window_draw(output, output_draw, vo_fltk);
	Fl_Gl_Window_resize_callback(output, output_resize, vo_fltk);
	Fl_Gl_Window_handle(output, output_handle, vo_fltk);

	// Initialise OpenGL

	vo_opengl_configure(vo_opengl, vo_cfg);

	// Delegates

	vo->draw = DELEGATE_AS0(void, draw, vo_fltk);

	vo->set_viewport = DELEGATE_AS2(void, int, int, set_viewport, vo_fltk);

	struct vo_render *vr = vo->renderer;

	vr->notify_frame_rate = DELEGATE_AS1(void, bool, notify_frame_rate, vo_fltk);

	return vo_fltk;
}

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// draw() simply asks FLTK to redraw ASAP.  FLTK will call output_draw() when
// it's ready.

static void draw(void *sptr) {
	struct vo_fltk_interface *vo_fltk = sptr;
	Fl_Gl_Window_redraw(vo_fltk->output);
}

static void set_viewport(void *sptr, int vp_w, int vp_h) {
	struct vo_fltk_interface *vo_fltk = sptr;
	struct vo_opengl_interface *vo_opengl = &vo_fltk->vo_opengl;
	struct vo_interface *vo = &vo_opengl->vo;
	struct vo_render *vr = vo->renderer;

	// XXX resize window if it's an exact multiple of viewport
	(void)vr;

	vo_opengl_set_viewport(vo_opengl, vp_w, vp_h);
}

static void notify_frame_rate(void *sptr, _Bool is_60hz) {
	struct vo_fltk_interface *vo_fltk = sptr;
	struct vo_opengl_interface *vo_opengl = &vo_fltk->vo_opengl;
        vo_opengl_set_frame_rate(vo_opengl, is_60hz);
}

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// Callback for FLTK to actually draw the output window contents.

static void output_draw(Fl_Widget *widget, void *data) {
	Fl_Gl_Window *output = (Fl_Gl_Window *)widget;
	struct vo_fltk_interface *vo_fltk = data;
	struct vo_opengl_interface *vo_opengl = &vo_fltk->vo_opengl;

	// At the moment any screen scaling is forced to 1.0 in the UI module,
	// so pixel_w() and pixel_h() will be identical to the passed in width
	// and height.  If we change approach to screen scaling, pixel_w() and
	// pixel_h() will return the actual scaled values, which is what the
	// OpenGL rendering needs.  So might as well query them here.

	// Set up OpenGL context if required
	if (!Fl_Gl_Window_context_valid(output)) {
		vo_fltk->draw_area.w = Fl_Gl_Window_pixel_w(output);
		vo_fltk->draw_area.h = Fl_Gl_Window_pixel_h(output);
		vo_opengl_setup_context(vo_opengl, &vo_fltk->draw_area);
	}

	// Render output
	vo_opengl_draw(vo_opengl);
}

// FLTK doesn't notify widget resize as an event, it wants us to override a
// resize() method in a derived class.  Instead, CFLTK allows us to set a
// callback, which we point here.

static void output_resize(Fl_Widget *widget, int x, int y, int w, int h, void *data) {
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	(void)data;

	// Simply flag the OpenGL context as invalid to FLTK, and the next call
	// to output_draw() will set it up again.
	Fl_Gl_Window_set_context_valid((Fl_Gl_Window *)widget, 0);
}

// Event handler for output window.

static int output_handle(Fl_Widget *widget, int event, void *data) {
	(void)widget;
	struct vo_fltk_interface *vo_fltk = data;
	struct ui_fltk_interface *ui_fltk = vo_fltk->ui_fltk;

	switch (event) {
	case Fl_Event_Focus:
		// Unless we claim to have handled the Focus event, FLTK will
		// not send us any keypress information.
		return 1;

	case Fl_Event_Unfocus:
		// Maybe use this to release keypresses?
		return 1;

	case Fl_Event_KeyDown:
		return ui_fltk_keypress(ui_fltk);

	case Fl_Event_KeyUp:
		return ui_fltk_keyrelease(ui_fltk);

	default:
		break;
	}

	return 0;
}
