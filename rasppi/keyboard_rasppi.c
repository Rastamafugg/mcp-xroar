/*  Copyright 2003-2012 Ciaran Anscomb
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

#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <linux/kd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "config.h"

#include "events.h"
#include "input.h"
#include "keyboard.h"
#include "logging.h"
#include "machine.h"
#include "module.h"
#include "printer.h"
#include "xroar.h"

static _Bool init(void);
static void shutdown(void);
static void update_kbd_translate(void);

KeyboardModule keyboard_rasppi_module = {
	.common = { .name = "rasppi", .description = "Linux raw keyboard input",
	            .init = init, .shutdown = shutdown },
	.update_kbd_translate = update_kbd_translate,
};

struct keymap {
	const char *name;
	unsigned int *raw;
};

//#include "keyboard_rasppi_mappings.c"

static unsigned int control = 0, shift = 0;
static unsigned int emulate_joystick = 0;

static char scancode_to_keymap[128] = {
	1, 0x1b,
	'1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
	':', '-',
	0x08, 0x09,
	'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '@', 1,
	0x0d, 0, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ';', 1, 0x0c,
	0x00, 1,
	'Z', 'X', 'C', 'V', 'B', 'N', 'M', ',', '.', '/',
	0x00, 1,
	1, ' ', 1,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1,
	1,
	1, 1,
	1, 1, 1, 1, 1, 1, 1,
	0x0d, 1, 1, 1, 1, 0x1b,
	0x0c, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 1, 1, 1, 1, 1, 0x1b,
	1, 1, 1, 1, 1, 1, 1, 1
};

static struct event *poll_event;
static void do_poll(void *);

static struct termios tty_attr_old;
static int old_keyboard_mode;

static _Bool init(void) {
	struct termios tty_attr;
	int flags;

	/* make stdin non-blocking */
	flags = fcntl(0, F_GETFL);
	flags |= O_NONBLOCK;
	fcntl(0, F_SETFL, flags);

	/* save old keyboard mode */
	if (ioctl(0, KDGKBMODE, &old_keyboard_mode) < 0) {
		return 0;
	}

	tcgetattr(0, &tty_attr_old);

	/* turn off buffering, echo and key processing */
	tty_attr = tty_attr_old;
	tty_attr.c_lflag &= ~(ICANON | ECHO | ISIG);
	tty_attr.c_iflag &= ~(ISTRIP | INLCR | ICRNL | IGNCR | IXON | IXOFF);
	tcsetattr(0, TCSANOW, &tty_attr);

	ioctl(0, KDSKBMODE, K_MEDIUMRAW);

	poll_event = event_new(do_poll, NULL);
	if (poll_event == NULL) {
		return 0;
	}
	poll_event->at_tick = event_current_tick + (OSCILLATOR_RATE / 200);
	event_queue(&UI_EVENT_LIST, poll_event);

	return 1;
}

static void shutdown(void) {
	tcsetattr(0, TCSAFLUSH, &tty_attr_old);
	ioctl(0, KDSKBMODE, old_keyboard_mode);
}

static void update_kbd_translate(void) {
}

static void emulator_command(uint8_t sym) {
	switch (sym) {
	case '1': case '2': case '3': case '4':
		if (shift) {
			xroar_new_disk(sym - '1');
		} else {
			xroar_insert_disk(sym - '1');
		}
		break;
	case '5': case '6': case '7': case '8':
		if (shift) {
			xroar_select_write_back(sym - '5', XROAR_TOGGLE);
		} else {
			xroar_select_write_enable(sym - '5', XROAR_TOGGLE);
		}
		break;
	case 'A':
		xroar_select_cross_colour(XROAR_CYCLE);
		break;
	case 'C':
	case 'Q':
		xroar_quit();
		break;
	case 'E':
		xroar_set_cart(XROAR_TOGGLE);
		break;
	case 'F':
		xroar_fullscreen(XROAR_TOGGLE);
		break;
	case 'I':
		if (shift) {
			xroar_load_file(xroar_cart_exts);
		} else {
			xroar_run_file(xroar_cart_exts);
		}
		break;
	case 'J':
		if (shift) {
			input_control_press(INPUT_SWAP_JOYSTICKS, 0);
		} else {
			if (emulate_joystick) {
				input_control_press(INPUT_SWAP_JOYSTICKS, 0);
			}
			emulate_joystick = (emulate_joystick + 1) % 3;
		}
		break;
	case 'K':
		xroar_set_keymap(XROAR_CYCLE);
		break;
	case 'B':
	case 'H':
	case 'T':
	case 'L':
		if (shift) {
			xroar_run_file(NULL);
		} else {
			xroar_load_file(NULL);
		}
		break;
	case 'M':
		xroar_set_machine(XROAR_CYCLE);
		break;
	case 'P':
		if (shift)
			printer_flush();
		break;
	case 'R':
		machine_reset(shift ? RESET_HARD : RESET_SOFT);
		break;
	case 'S':
		xroar_save_snapshot();
		break;
	case 'W':
		xroar_select_tape_output();
		break;
#ifdef TRACE
	case 'V':
		xroar_set_trace(XROAR_TOGGLE);
		break;
#endif
	case 'Z': // running out of letters...
		xroar_set_kbd_translate(XROAR_TOGGLE);
		break;
	default:
		break;
	}
	return;
}

static void rasppi_keypress(uint8_t sym) {
	if (emulate_joystick) {
		if (sym == 72 || sym == 103) { input_control_press(INPUT_JOY_RIGHT_Y, 0); return; }
		if (sym == 80 || sym == 108) { input_control_press(INPUT_JOY_RIGHT_Y, 255); return; }
		if (sym == 75 || sym == 105) { input_control_press(INPUT_JOY_RIGHT_X, 0); return; }
		if (sym == 77 || sym == 106) { input_control_press(INPUT_JOY_RIGHT_X, 255); return; }
		if (sym == 56) { input_control_press(INPUT_JOY_RIGHT_FIRE, 0); return; }
	}
	if (sym == 42 || sym == 54) {
		shift = 1;
		KEYBOARD_PRESS_SHIFT();
		return;
	}
	if (sym == 29 || sym == 97) { control = 1; return; }
	if (sym == 87) {
		xroar_fullscreen(XROAR_TOGGLE);
		return;
	}
	if (sym == 88) {
		xroar_noratelimit = 1;
		xroar_frameskip = 10;
	}
	if (control) {
		emulator_command(scancode_to_keymap[sym]);
		return;
	}
	if (sym == 72 || sym == 103) { KEYBOARD_PRESS(KEYMAP_UP); return; }
	if (sym == 80 || sym == 108) { KEYBOARD_PRESS(KEYMAP_DOWN); return; }
	if (sym == 75 || sym == 105) { KEYBOARD_PRESS(KEYMAP_LEFT); return; }
	if (sym == 77 || sym == 106) { KEYBOARD_PRESS(KEYMAP_RIGHT); return; }
	if (sym == 102) { KEYBOARD_PRESS(KEYMAP_CLEAR); return; }
	//if (sym == SDLK_WORLD_18) sym = KEYMAP_CLEAR;
	if (sym < 128) {
		KEYBOARD_PRESS((int)scancode_to_keymap[sym]);
	}
}

#define JOY_UNLOW(j) if (j < 127) j = 127;
#define JOY_UNHIGH(j) if (j > 128) j = 128;

static void rasppi_keyrelease(uint8_t sym) {
	if (emulate_joystick) {
		if (sym == 72 || sym == 103) { input_control_release(INPUT_JOY_RIGHT_Y, 0); return; }
		if (sym == 80 || sym == 108) { input_control_release(INPUT_JOY_RIGHT_Y, 255); return; }
		if (sym == 75 || sym == 105) { input_control_release(INPUT_JOY_RIGHT_X, 0); return; }
		if (sym == 77 || sym == 106) { input_control_release(INPUT_JOY_RIGHT_X, 255); return; }
		if (sym == 56) { input_control_release(INPUT_JOY_RIGHT_FIRE, 0); return; }
	}
	if (sym == 42 || sym == 54) {
		shift = 0;
		KEYBOARD_RELEASE_SHIFT();
		return;
	}
	if (sym == 29 || sym == 97) { control = 0; return; }
	if (sym == 88) {
		xroar_noratelimit = 0;
		xroar_frameskip = xroar_opt_frameskip;
	}
	if (sym == 72 || sym == 103) { KEYBOARD_RELEASE(KEYMAP_UP); return; }
	if (sym == 80 || sym == 108) { KEYBOARD_RELEASE(KEYMAP_DOWN); return; }
	if (sym == 75 || sym == 105) { KEYBOARD_RELEASE(KEYMAP_LEFT); return; }
	if (sym == 77 || sym == 106) { KEYBOARD_RELEASE(KEYMAP_RIGHT); return; }
	if (sym == 102) { KEYBOARD_RELEASE(KEYMAP_CLEAR); return; }
	//if (sym == SDLK_WORLD_18) sym = KEYMAP_CLEAR;
	if (sym < 128) {
		KEYBOARD_RELEASE((int)scancode_to_keymap[sym]);
	}
}

static void do_poll(void *data) {
	(void)data;
	uint8_t sym;
	while (read(0, &sym, 1) > 0) {
		if (!(sym & 0x80)) {
			rasppi_keypress(sym);
		} else {
			rasppi_keyrelease(sym & 0x7f);
		}
	}
	poll_event->at_tick = event_current_tick + (OSCILLATOR_RATE / 200);
	event_queue(&UI_EVENT_LIST, poll_event);
}
