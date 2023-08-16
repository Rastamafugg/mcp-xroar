/** \file
 *
 *  \brief FLTK user-interface module.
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

#include <FL/fl_config.h>  // just for FLTK_USE_X11 macro really

#include "cfl.h"
#include "cfl_button.h"
#include "cfl_enums.h"
#include "cfl_group.h"
#include "cfl_box.h"
#include "cfl_menu.h"
#include "cfl_widget.h"
#include "cfl_window.h"

#include "xalloc.h"

#include "events.h"
#include "logging.h"
#include "ui.h"
#include "ui_fltk.h"
#include "xroar.h"

static void *ui_fltk_new(void *cfg);
static void ui_fltk_free(void *sptr);
static void ui_fltk_run(void *sptr);
static void ui_fltk_set_state(void *sptr, int tag, int value, const void *data);

extern struct module filereq_fltk_module;
extern struct module filereq_cli_module;
extern struct module filereq_null_module;

static struct module * const fltk_filereq_module_list[] = {
	&filereq_fltk_module,
#ifdef HAVE_CLI
	&filereq_cli_module,
#endif
	&filereq_null_module,
	NULL
};

struct ui_module ui_fltk_module = {
	.common = { .name = "fltk", .description = "FLTK UI",
		.new = ui_fltk_new,
	},
	.filereq_module_list = fltk_filereq_module_list,
	//.joystick_module_list = fltk_js_modlist,
};

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// Menu callbacks

static void run(Fl_Widget *w, void *data);
static void load(Fl_Widget *w, void *data);
static void save_snapshot(Fl_Widget *w, void *data);
static void screenshot(Fl_Widget *w, void *data);
static void inverse_text(Fl_Widget *w, void *data);
static void swap_joysticks(Fl_Widget *w, void *data);
static void soft_reset(Fl_Widget *w, void *data);
static void hard_reset(Fl_Widget *w, void *data);
static void keyboard_translation(Fl_Widget *w, void *data);
static void rate_limit(Fl_Widget *w, void *data);
static void about(Fl_Widget *w, void *data);

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

static char **dummy_argv = NULL;

static void *ui_fltk_new(void *cfg) {
	struct ui_cfg *ui_cfg = cfg;

	struct ui_fltk_interface *ui_fltk = xmalloc(sizeof(*ui_fltk));
	*ui_fltk = (struct ui_fltk_interface){0};
	struct ui_interface *ui = &ui_fltk->ui_interface;

	ui->free = DELEGATE_AS0(void, ui_fltk_free, ui_fltk);
	ui->run = DELEGATE_AS0(void, ui_fltk_run, ui_fltk);
	ui->update_state = DELEGATE_AS3(void, int, int, cvoidp, ui_fltk_set_state, ui_fltk);

	// Flag which file requester belongs to this UI
	ui->filereq_module = &filereq_fltk_module;

	Fl_init_all();

	// FLTK potentially exposes quite a nice amount of information about
	// screen DPI (even where it varies between screens, if possible).
	//
	// However, it will default to scaling dimensions relative to 96DPI,
	// making user-specified geometry inaccurate.  So for now I'm just
	// going to disable such scaling.
	//
	// In future, it might be an idea to allow the user to turn "high DPI"
	// off and on.  Then we need to decide whether to allow FLTK to do its
	// thing, or to record the scaling factor and use it to vary things
	// like dialog and font sizes ourselves.

	int nscreens = Fl_screen_count();
	for (int i = 0; i < nscreens; i++) {
		Fl_set_screen_scale(i, 1.0);
	}

	// Set up a fake "-geometry" option to be used later by
	// Fl_Window_show_with_args().

	int dummy_argc = 0;
	if (ui_cfg->vo_cfg.geometry) {
		dummy_argv = xmalloc(4 * sizeof(char *));
		dummy_argv[0] = xstrdup("xroar");
		dummy_argv[1] = xstrdup("-geometry");
		dummy_argv[2] = xstrdup(ui_cfg->vo_cfg.geometry);
		dummy_argv[3] = NULL;
		dummy_argc = 3;
	}

	int ow = 640;
	int oh = 480;

	// Set up top level window ("form")

	// XXX Fl_Sys_Menu_Bar would be the top-of-screen menubar in Mac OS X+,
	// but a regular top-of-window menubar anywhere else.  As such, its
	// dimensions would be irrelevant in Mac OS X+.

	// XXX the menubar height of 24 specified here works well enough for
	// the default UI font FLTK uses, but we should probably query that
	// somehow!

#ifdef HAVE_COCOA
# define MENUBAR_HEIGHT 0
#else
# define MENUBAR_HEIGHT 24
#endif

	Fl_Window *form;
	form = ui_fltk->form = Fl_Window_new_wh(ow, oh + MENUBAR_HEIGHT, "XRoar");
	Fl_Window_set_callback(form, ui_fltk_close_window, form);

	Fl_Window_begin(form);

	Fl_Pack *vpack = Fl_Pack_new(0, 0, ow, oh + MENUBAR_HEIGHT, "");

	ui_fltk->menubar = Fl_Sys_Menu_Bar_new(0, 0, ow, MENUBAR_HEIGHT, "");

	// File menu
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&File/&Run", Fl_Shortcut_Ctrl | Fl_Shortcut_Shift | 'l', run, form, 0);
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&File/&Load", Fl_Shortcut_Ctrl | 'l', load, form, Fl_MenuFlag_MenuDivider);
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&File/&Save", Fl_Shortcut_Ctrl | 's', save_snapshot, form, Fl_MenuFlag_MenuDivider);
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&File/Screenshot to PNG", Fl_Shortcut_Ctrl | Fl_Shortcut_Shift | 's', screenshot, form, Fl_MenuFlag_MenuDivider);
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&File/&Quit", Fl_Shortcut_Ctrl | 'q', ui_fltk_close_window, form, 0);

	// View menu
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&View/&Inverse Text", Fl_Shortcut_Ctrl | Fl_Shortcut_Shift | 'i', inverse_text, ui_fltk, Fl_MenuFlag_Toggle);

	// Hardware menu
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "H&ardware/Swap _Joysticks", Fl_Shortcut_Ctrl | Fl_Shortcut_Shift | 'j', swap_joysticks, ui_fltk, Fl_MenuFlag_MenuDivider);
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "H&ardware/&Soft Reset", Fl_Shortcut_Ctrl | 'r', soft_reset, ui_fltk, 0);
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "H&ardware/&Hard Reset", Fl_Shortcut_Ctrl | Fl_Shortcut_Shift | 'r', hard_reset, ui_fltk, 0);

	// Tool menu
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&Tool/&Keyboard Translation", Fl_Shortcut_Ctrl | 'z', keyboard_translation, ui_fltk, Fl_MenuFlag_Toggle);
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&Tool/&Rate Limit", Fl_Shortcut_Shift | Fl_Key_F12, rate_limit, ui_fltk, Fl_MenuFlag_Toggle);

	// Help menu
	Fl_Sys_Menu_Bar_add(ui_fltk->menubar, "&Help/&About", 0, about, ui_fltk, 0);

	Fl_Sys_Menu_Bar_set_box(ui_fltk->menubar, Fl_BoxType_UpBox);  // or Fl_BoxType_FlatBox?
	Fl_Pack_add(vpack, (Fl_Widget *)ui_fltk->menubar);

	// Initialise video output
	struct vo_fltk_interface *vo_fltk = vo_fltk_new(ui_fltk, &ui_cfg->vo_cfg, ow, oh);
	Fl_Pack_add(vpack, (Fl_Widget *)vo_fltk->output);

	Fl_Pack_end(vpack);

	Fl_Window_end(form);

	// Vertical packing is resizable with output window as child that fits
	Fl_Pack_resizable(vpack, vo_fltk->output);
	// Form is resizable with vertical packing as child that fits
	Fl_Window_resizable(form, vpack);

	// Expose video interface
	ui_fltk->vo_fltk = vo_fltk;
	ui->vo_interface = &vo_fltk->vo_opengl.vo;

	// Show window
	Fl_Window_show_with_args(form, dummy_argc, dummy_argv);

	ui_fltk_keyboard_init(ui_fltk);

	return ui;
}

static void ui_fltk_free(void *sptr) {
	struct ui_fltk_interface *ui_fltk = sptr;
	Fl_Window_hide(ui_fltk->form);
	if (dummy_argv)
		free(dummy_argv);
	free(ui_fltk);
}

// Runs until the last window is closed ("hidden")

static void ui_fltk_run(void *sptr) {
	struct ui_fltk_interface *ui_fltk = sptr;
	(void)ui_fltk;
	while (Fl_check()) {
		xroar_run(EVENT_MS(10));
	}
}

static void ui_fltk_set_state(void *sptr, int tag, int value, const void *data) {
	struct ui_fltk_interface *ui_fltk = sptr;
	(void)data;
	Fl_Menu_Item *menu_item;

	switch (tag) {
	case ui_tag_vdg_inverse:
		menu_item = Fl_Sys_Menu_Bar_get_item(ui_fltk->menubar, "&View/&Inverse Text");
		Fl_Menu_Item_set_value(menu_item, value);
		break;

	case ui_tag_kbd_translate:
		menu_item = Fl_Sys_Menu_Bar_get_item(ui_fltk->menubar, "&Tool/&Keyboard Translation");
		Fl_Menu_Item_set_value(menu_item, value);
		break;

	case ui_tag_ratelimit:
		menu_item = Fl_Sys_Menu_Bar_get_item(ui_fltk->menubar, "&Tool/&Rate Limit");
		Fl_Menu_Item_set_value(menu_item, value);
		break;

	default:
		break;
	}
}

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// General-purpose window close - set data to window pointer

void ui_fltk_close_window(Fl_Widget *w, void *data) {
	(void)w;
	struct Fl_Window *window = data;
	Fl_Window_hide(window);
}

// Menu callbacks

static void run(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_run_file();
}

static void load(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_load_file();
}

static void save_snapshot(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_save_snapshot();
}

static void screenshot(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_screenshot();
}

static void inverse_text(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_set_vdg_inverted_text(0, XROAR_NEXT);
}

static void swap_joysticks(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_swap_joysticks(1);
}

static void soft_reset(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_soft_reset();
}

static void hard_reset(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_hard_reset();
}

static void keyboard_translation(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_set_kbd_translate(1, XROAR_NEXT);
}

static void rate_limit(Fl_Widget *w, void *data) {
	(void)w; (void)data;
	xroar_set_ratelimit_latch(1, XROAR_NEXT);
}

static void about(Fl_Widget *w, void *data) {
	(void)w;
	struct ui_fltk_interface *ui_fltk = data;
	if (!ui_fltk->about) {
		ui_fltk->about = Fl_Window_new_wh(500, 380, "XRoar " VERSION);
		Fl_Window_begin(ui_fltk->about);
		Fl_Box *box = Fl_Box_new(20, 20, 460, 300, "XRoar " VERSION "\n"
"\n"
"Copyright © " PACKAGE_YEAR " Ciaran Anscomb <xroar@@6809.org.uk>\n"
"\n"
"XRoar is free software; you can redistribute it and/or modify it under "
"the terms of the GNU General Public License as published by the Free Free "
"Software Foundation, either version 3 of the License, or (at your option) "
"any later version.\n"
"\n"
"XRoar is distributed in the hope that it will be useful, but WITHOUT "
"ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or "
"FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License "
"for more details.\n"
"\n"
"You should have received a copy of the GNU General Public License along "
"with XRoar.  If not, see <https://www.gnu.org/licenses/>.");
		Fl_Box_set_align(box, Fl_Align_Inside | Fl_Align_Top | Fl_Align_Left | Fl_Align_Wrap);

		Fl_Button *button = Fl_Button_new(410, 340, 70, 20, "Close");
		Fl_Button_set_callback(button, ui_fltk_close_window, ui_fltk->about);
		Fl_Window_end(ui_fltk->about);
	}
	Fl_Window_show(ui_fltk->about);
}
