/** \file
 *
 *  \brief FLTK user-interface.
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

// Requires FLTK 1.4, which is not (at time of writing) available in Debian.
// However, FLTK 1.3 was a bit clunky in various regards, and I didn't want to
// try and force XRoar into it.  Consider this future-proofing?

// FLTK doesn't generally use callbacks.  Instead, it asks the programmer to
// subclass widgets and override certain methods.  CFLTK sidesteps that by
// deriving the class for us and exposing callbacks for methods such as
// resize(), handle(), draw().

#ifndef XROAR_FLTK_UI_FLTK_H_
#define XROAR_FLTK_UI_FLTK_H_

#include <stdint.h>

#include "cfl.h"
#include "cfl_group.h"
#include "cfl_menu.h"
#include "cfl_window.h"

#include "ui.h"
#include "vo.h"
#include "vo_opengl.h"

// UI keeps a pointer to VO and vice-versa.  If more vo_* functions were
// delegates, we could probably simple pass the UI data around.  Maybe consider
// that a TODO.

struct ui_fltk_interface;

struct vo_fltk_interface {
	struct vo_opengl_interface vo_opengl;

	// Pointer back to UI interface
	struct ui_fltk_interface *ui_fltk;

	// Output window.  Associated with the OpenGL context, and what we draw
	// emulator output into.
	Fl_Gl_Window *output;

	// Draw area is the area we're allowed to draw into.  FLTK will report
	// its offset into the top level window (e.g. if there's a menubar),
	// but the OpenGL context is relative to the output window, so we keep
	// X and Y set to zero.
	struct vo_draw_area draw_area;
};

struct ui_fltk_interface {
	struct ui_interface ui_interface;

	_Bool user_specified_geometry;

	// Top level window ("form")
	Fl_Window *form;

	// Menubar
	Fl_Sys_Menu_Bar *menubar;

	// Video output
	struct vo_fltk_interface *vo_fltk;

	// Keyboard handling
	struct {
		int8_t fkey_to_dkey[3][256];  // 00xx, FExx, FFxx
		_Bool fkey_preempt[3][256];  // 00xx, FExx, FFxx
	} keyboard;

	// About window
	Fl_Window *about;
};

// General-purpose window close - set data to window pointer

void ui_fltk_close_window(Fl_Widget *w, void *data);

// File requester

void *filereq_fltk_new(void *sptr);

// Video output

struct vo_fltk_interface *vo_fltk_new(struct ui_fltk_interface *ui_fltk,
				      struct vo_cfg *vo_cfg, int w, int h);

// Keyboard handling

void ui_fltk_keyboard_init(struct ui_fltk_interface *ui_fltk);
int ui_fltk_keypress(struct ui_fltk_interface *ui_fltk);
int ui_fltk_keyrelease(struct ui_fltk_interface *ui_fltk);

#endif
