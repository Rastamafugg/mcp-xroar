/** \file
 *
 *  \brief FLTK keyboard handling.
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

// For strsep()
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _DARWIN_C_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfl.h"
#include "cfl_enums.h"

#include "array.h"
#include "xalloc.h"

#include "dkbd.h"
#include "joystick.h"
#include "keyboard.h"
#include "logging.h"
#include "printer.h"
#include "ui_fltk.h"
#include "vdrive.h"
#include "xroar.h"

static struct joystick_axis *configure_axis(char *, unsigned);
static struct joystick_button *configure_button(char *, unsigned);
static void unmap_axis(struct joystick_axis *axis);
static void unmap_button(struct joystick_button *button);

struct joystick_submodule fltk_js_submod_keyboard = {
	.name = "keyboard",
	.configure_axis = configure_axis,
	.configure_button = configure_button,
	.unmap_axis = unmap_axis,
	.unmap_button = unmap_button,
};

struct axis {
        int key0, key1;
        unsigned value;
};

struct button {
        int key;
        _Bool value;
};

#define MAX_AXES (4)
#define MAX_BUTTONS (4)

static struct axis *enabled_axis[MAX_AXES];
static struct button *enabled_button[MAX_BUTTONS];

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

struct fkey_dkey_mapping {
	int fkey;
	int8_t dkey;
	_Bool preempt;
};

static struct fkey_dkey_mapping fkey_dkey_default[] = {
	{ '-', DSCAN_COLON, 0 },
	{ '=', DSCAN_MINUS, 0 },
	{ '[', DSCAN_AT, 0 },
	{ ';', DSCAN_SEMICOLON, 0 },
	{ '`', DSCAN_CLEAR, 1 },
	{ ',', DSCAN_COMMA, 0 },
	{ '.', DSCAN_FULL_STOP, 0 },
	{ '/', DSCAN_SLASH, 0 },

	// Common
	{ Fl_Key_Escape, DSCAN_BREAK, 1 },
	{ Fl_Key_Enter, DSCAN_ENTER, 0 },
	{ Fl_Key_Home, DSCAN_CLEAR, 1 },
	{ Fl_Key_ShiftL, DSCAN_SHIFT, 1 },
	{ Fl_Key_ShiftR, DSCAN_SHIFT, 1 },
	{ ' ', DSCAN_SPACE, 0 },

	// Not so common
	//{ CLEAR, DSCAN_CLEAR, 1 },

	// Cursor keys
	{ Fl_Key_Up, DSCAN_UP, 1 },
	{ Fl_Key_Down, DSCAN_DOWN, 1 },
	{ Fl_Key_Left, DSCAN_LEFT, 1 },
	{ Fl_Key_Right, DSCAN_RIGHT, 1 },
	{ Fl_Key_BackSpace, DSCAN_BACKSPACE, 1 },
	{ Fl_Key_Delete, DSCAN_BACKSPACE, 1 },
	{ Fl_Key_Tab, DSCAN_RIGHT, 1 },

	// CoCo 3
	{ 0xfe03, DSCAN_ALT, 1 },  // not defined by FLTK, but reported (in X11)
	{ Fl_Key_AltR, DSCAN_ALT, 1 },
	{ Fl_Key_CapsLock, DSCAN_CTRL, 1 },
	{ Fl_Key_MetaL, DSCAN_CTRL, 1 },
	{ Fl_Key_MetaR, DSCAN_CTRL, 1 },
	{ Fl_Key_F1, DSCAN_F1, 1 },
	{ Fl_Key_F2, DSCAN_F2, 1 },

	// Keypad
	//{ KP_MULTIPLY, DSCAN_COLON, 1 },
	//{ KP_MINUS, DSCAN_MINUS, 1 },
	//{ KP_PLUS, DSCAN_SEMICOLON, 1 },
	//{ KP_PERIOD, DSCAN_FULL_STOP, 1 },
	//{ KP_DIVIDE, DSCAN_SLASH, 1 },
	{ Fl_Key_KPEnter, DSCAN_ENTER, 0 },
};

void ui_fltk_keyboard_init(struct ui_fltk_interface *ui_fltk) {
	// Clear table
	for (unsigned t = 0; t < 3; t++) {
		for (unsigned i = 0; i < 256; i++) {
			ui_fltk->keyboard.fkey_to_dkey[t][i] = DSCAN_INVALID;
			ui_fltk->keyboard.fkey_preempt[t][i] = 0;
		}
	}

	for (unsigned i = 0; i < ARRAY_N_ELEMENTS(fkey_dkey_default); i++) {
		int fkey = fkey_dkey_default[i].fkey;
		int preempt = fkey_dkey_default[i].preempt;
		int dkey = fkey_dkey_default[i].dkey;
		int t;
		switch ((fkey >> 8) & 0xff) {
		case 0x00: t = 0; break;
		case 0xfe: t = 1; break;
		case 0xff: t = 2; break;
		default: continue;
		}
		fkey &= 0xff;
		ui_fltk->keyboard.fkey_to_dkey[t][fkey] = dkey;
		ui_fltk->keyboard.fkey_preempt[t][fkey] = preempt;
	}

	for (unsigned i = 0; i <= 9; i++) {
		ui_fltk->keyboard.fkey_to_dkey[0]['0' + i] = DSCAN_0 + i;
	}
	for (unsigned i = 0; i <= 25; i++) {
		ui_fltk->keyboard.fkey_to_dkey[0]['a' + i] = DSCAN_A + i;
	}

}

static void emulator_command(struct ui_fltk_interface *ui_fltk, int fkey, _Bool shift);

int ui_fltk_keypress(struct ui_fltk_interface *ui_fltk) {
	int fkey = Fl_event_key();
	int fstate = Fl_event_state();

	if (logging.debug_ui & LOG_UI_KBD_EVENT) {
		LOG_PRINT("fltk.key press   key=%04x\n", fkey);
	}

	for (unsigned i = 0; i < MAX_AXES; i++) {
		if (enabled_axis[i]) {
			if (fkey == enabled_axis[i]->key0) {
				enabled_axis[i]->value = 0;
				return 1;
			}
			if (fkey == enabled_axis[i]->key1) {
				enabled_axis[i]->value = 65535;
				return 1;
			}
		}
	}
	for (unsigned i = 0; i < MAX_BUTTONS; i++) {
		if (enabled_button[i]) {
			if (fkey == enabled_button[i]->key) {
				enabled_button[i]->value = 1;
				return 1;
			}
		}
	}

	_Bool shift = fstate & Fl_Shortcut_Shift;
	_Bool control = fstate & Fl_Shortcut_Ctrl;

	switch (fkey) {
	case Fl_Key_F11:
		xroar_set_fullscreen(1, XROAR_NEXT);
		return 1;

	case Fl_Key_F12:
		if (shift) {
			xroar_set_ratelimit_latch(1, XROAR_NEXT);
		} else {
			xroar_set_ratelimit(0);
		}
		return 1;

	default:
		break;
	}

	if (control) {
		emulator_command(ui_fltk, fkey, shift);
		return 1;
	}

	int t;
	switch ((fkey >> 8) & 0xff) {
	case 0x00: t = 0; break;
	case 0xfe: t = 1; break;
	case 0xff: t = 2; break;
	default: return 0;
	}
	fkey &= 0xff;
	int dkey = ui_fltk->keyboard.fkey_to_dkey[t][fkey];
	keyboard_press(xroar.keyboard_interface, dkey);
	return 1;
}

int ui_fltk_keyrelease(struct ui_fltk_interface *ui_fltk) {
	int fkey = Fl_event_key();

	if (logging.debug_ui & LOG_UI_KBD_EVENT) {
		LOG_PRINT("fltk.key release key=%04x\n", fkey);
	}

	for (unsigned i = 0; i < MAX_AXES; i++) {
		if (enabled_axis[i]) {
			if (fkey == enabled_axis[i]->key0) {
				if (enabled_axis[i]->value < 32768)
					enabled_axis[i]->value = 32256;
				break;
			}
			if (fkey == enabled_axis[i]->key1) {
				if (enabled_axis[i]->value >= 32768)
					enabled_axis[i]->value = 33280;
				break;
			}
		}
	}
	for (unsigned i = 0; i < MAX_BUTTONS; i++) {
		if (enabled_button[i]) {
			if (fkey == enabled_button[i]->key) {
				enabled_button[i]->value = 0;
				break;
			}
		}
	}

	switch (fkey) {
	case Fl_Key_F12:
		xroar_set_ratelimit(1);
		return 1;

	default:
		break;
	}

	int t;
	switch ((fkey >> 8) & 0xff) {
	case 0x00: t = 0; break;
	case 0xfe: t = 1; break;
	case 0xff: t = 2; break;
	default: return 0;
	}
	fkey &= 0xff;
	int dkey = ui_fltk->keyboard.fkey_to_dkey[t][fkey];
	keyboard_release(xroar.keyboard_interface, dkey);
	return 0;
}

static void emulator_command(struct ui_fltk_interface *ui_fltk, int fkey, _Bool shift) {
	switch (fkey) {
	case '1': case '2': case '3': case '4':
		if (shift) {
			xroar_new_disk(fkey - '1');
		} else {
			xroar_insert_disk(fkey - '1');
		}
		return;

	case '5': case '6': case '7': case '8':
		if (shift) {
			xroar_set_write_back(1, fkey - '5', XROAR_NEXT);
		} else {
			xroar_set_write_enable(1, fkey - '5', XROAR_NEXT);
		}
		return;
	case 'a':
		xroar_set_tv_input(1, XROAR_NEXT);
		return;
	case 'd':
		if (shift) {
			vdrive_flush(xroar.vdrive_interface);
		} else {
			DELEGATE_CALL(ui_fltk->ui_interface.update_state, ui_tag_drive_control, 0, NULL);
		}
		return;
	case 'e':
		xroar_toggle_cart();
		return;
	case 'f':
		xroar_set_fullscreen(1, XROAR_NEXT);
		return;
	case 'h':
		if (shift) {
			xroar_set_pause(1, XROAR_NEXT);
		}
		return;
	case 'i':
		if (shift) {
			xroar_set_vdg_inverted_text(1, XROAR_NEXT);
		} else {
			xroar_run_file();
		}
		return;
	case 'j':
		if (shift) {
			xroar_swap_joysticks(1);
		} else {
			xroar_cycle_joysticks(1);
		}
		return;
	case 'k':
		xroar_set_keyboard_type(1, XROAR_NEXT);
		return;
	case 'l':
		if (shift) {
			xroar_run_file();
		} else {
			xroar_load_file();
		}
		return;
	case 'm':
		xroar_set_menubar(XROAR_NEXT);
		return;
	case 'p':
		if (shift) {
			printer_flush(xroar.printer_interface);
		}
		return;
	case 'q':
		xroar_quit();
		return;
	case 'r':
		if (shift) {
			xroar_hard_reset();
		} else {
			xroar_soft_reset();
		}
		return;
	case 's':
		if (shift) {
#ifdef SCREENSHOT
			xroar_screenshot();
#endif
		} else {
			xroar_save_snapshot();
		}
		return;
	case 'w':
		xroar_insert_output_tape();
		return;
	case 't':
		DELEGATE_CALL(ui_fltk->ui_interface.update_state, ui_tag_tape_control, 0, NULL);
		return;
	case 'v':
		if (shift) {
			DELEGATE_CALL(ui_fltk->ui_interface.update_state, ui_tag_tv_controls, 0, NULL);
		} else {
#ifdef TRACE
			xroar_set_trace(XROAR_NEXT);
#endif
		}
		return;
	case 'z':
		xroar_set_kbd_translate(1, XROAR_NEXT);
		return;
	case '-':
		//ui_fltk_zoom_out(ui_fltk);
		return;
	case '+':
		//ui_fltk_zoom_in(ui_fltk);
		return;

	case ',':
	case '<':
		xroar_set_picture(1, XROAR_NEXT);
		return;
	case '.':
	case '>':
		xroar_set_picture(1, XROAR_PREV);
		return;

	default:
		break;
	}
}

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

static unsigned read_axis(struct axis *a) {
        return a->value;
}

static _Bool read_button(struct button *b) {
        return b->value;
}

static int get_key_by_name(const char *name) {
	// XXX ok how do we do this in FLTK?
	/*
	if (isdigit(name[0]))
		return strtol(name, NULL, 0);
	for (int i = 0; i < SDL_NUM_SCANCODES; i++) {
		int sym = SDL_GetKeyFromScancode(i);
		if (0 == c_strcasecmp(name, SDL_GetKeyName(sym)))
			return sym;
	}
	return SDL_SCANCODE_UNKNOWN;
	*/
	return 0;
}

static struct joystick_axis *configure_axis(char *spec, unsigned jaxis) {
	int key0, key1;
	// sensible defaults
	if (jaxis == 0) {
		key0 = Fl_Key_Left;
		key1 = Fl_Key_Right;
	} else {
		key0 = Fl_Key_Up;
		key1 = Fl_Key_Down;
	}
	char *a0 = NULL;
	char *a1 = NULL;
	if (spec) {
		a0 = strsep(&spec, ",");
		a1 = spec;
	}
	if (a0 && *a0)
		key0 = get_key_by_name(a0);
	if (a1 && *a1)
		key1 = get_key_by_name(a1);
	struct axis *axis_data = xmalloc(sizeof(*axis_data));
	axis_data->key0 = key0;
	axis_data->key1 = key1;
	axis_data->value = 32256;
	struct joystick_axis *axis = xmalloc(sizeof(*axis));
	axis->read = (js_read_axis_func)read_axis;
	axis->data = axis_data;
	for (unsigned i = 0; i < MAX_AXES; i++) {
		if (!enabled_axis[i]) {
			enabled_axis[i] = axis_data;
			break;
		}
	}
	return axis;
}

static struct joystick_button *configure_button(char *spec, unsigned jbutton) {
	int key = (jbutton == 0) ? Fl_Key_AltL : Fl_Key_MetaL;
	if (spec && *spec)
		key = get_key_by_name(spec);
	struct button *button_data = xmalloc(sizeof(*button_data));
	button_data->key = key;
	button_data->value = 0;
	struct joystick_button *button = xmalloc(sizeof(*button));
	button->read = (js_read_button_func)read_button;
	button->data = button_data;
	for (unsigned i = 0; i < MAX_BUTTONS; i++) {
		if (!enabled_button[i]) {
			enabled_button[i] = button_data;
			break;
		}
	}
	return button;
}

static void unmap_axis(struct joystick_axis *axis) {
	if (!axis)
		return;
	for (unsigned i = 0; i < MAX_AXES; i++) {
		if (axis->data == enabled_axis[i]) {
			enabled_axis[i] = NULL;
		}
	}
	free(axis->data);
	free(axis);
}

static void unmap_button(struct joystick_button *button) {
	if (!button)
		return;
	for (unsigned i = 0; i < MAX_BUTTONS; i++) {
		if (button->data == enabled_button[i]) {
			enabled_button[i] = NULL;
		}
	}
	free(button->data);
	free(button);
}
