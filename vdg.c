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

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "events.h"
#include "logging.h"
#include "machine.h"
#include "mc6809.h"
#include "mc6821.h"
#include "module.h"
#include "sam.h"
#include "vdg.h"
#include "vdg_bitmaps.h"
#include "xroar.h"

/* Offset to the first displayed pixel. */
#define SCAN_OFFSET (VDG_LEFT_BORDER_START)

/* External handler to fetch data for display.  First arg is number of bytes,
 * second a pointer to a buffer to receive them. */
void (*vdg_fetch_bytes)(int, uint8_t *);

static event_ticks scanline_start;
static _Bool is_32byte;

static int beam_pos;

static _Bool nA_S;
static _Bool nA_G;
static _Bool nINT_EXT, nINT_EXT_, nINT_EXT__;
static _Bool GM0;
static _Bool CSS, CSS_, CSS__;

static uint8_t s_fg_colour;
static uint8_t s_bg_colour;
static uint8_t fg_colour;
static uint8_t bg_colour;
static uint8_t cg_colours;
static uint8_t border_colour;

static unsigned scanline;
static unsigned int subline;
static int frame;

enum vdg_render_mode {
	VDG_RENDER_SG,
	VDG_RENDER_CG,
	VDG_RENDER_RG,
};

static enum vdg_render_mode render_mode;

static uint8_t vram[32];
static int lborder_remaining;
static int vram_remaining;
static int rborder_remaining;
static int vram_bit = 0;
static int vram_idx = 0;
static uint8_t vram_g_data;
static uint8_t vram_sg_data;

static struct event hs_fall_event, hs_rise_event;
static void do_hs_fall(void *);
static void do_hs_rise(void *);

#define SCANLINE(s) ((s) % VDG_FRAME_DURATION)

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// The default values here define a centred 320x240 window
#define DEFAULT_X1 ((VDG_tLB / 2) - 32)
#define DEFAULT_Y1 (VDG_TOP_BORDER_START + 1)
unsigned vdg_window_x1 = DEFAULT_X1;
unsigned vdg_window_y1 = DEFAULT_Y1;
unsigned vdg_window_x2 = DEFAULT_X1 + 320;
unsigned vdg_window_y2 = DEFAULT_Y1 + 240;

uint8_t vdg_pixel_buffer[VDG_tAVB/2];
const uint8_t vdg_dummy_palette[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };

static const void *vdg_palette = vdg_dummy_palette;
void *vdg_output = vdg_pixel_buffer;
static void *pixel = NULL;

// Define 8-bit renderer:

#define OUT_TYPE uint8_t
#define OUT_PREFIX uint8_
#include "vdg_generic.c"

// Define 16-bit renderer:

#undef OUT_TYPE
#define OUT_TYPE uint16_t
#undef OUT_PREFIX
#define OUT_PREFIX uint16_
#include "vdg_generic.c"

// Define 32-bit renderer:

#undef OUT_TYPE
#define OUT_TYPE uint32_t
#undef OUT_PREFIX
#define OUT_PREFIX uint32_
#include "vdg_generic.c"

static void (*render_border)(void) = uint8_render_border;
static void (*render_scanline)(void) = uint8_render_scanline;

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

void vdg_init(void) {
	event_init(&hs_fall_event, do_hs_fall, NULL);
	event_init(&hs_rise_event, do_hs_rise, NULL);
	memset(vdg_pixel_buffer, 0, sizeof(vdg_pixel_buffer));
}

void vdg_set_output_uint8(const uint8_t *palette) {
	render_border = uint8_render_border;
	render_scanline = uint8_render_scanline;
	vdg_palette = palette;
	pixel = vdg_output;
}

void vdg_set_output_uint16(const uint16_t *palette) {
	render_border = uint16_render_border;
	render_scanline = uint16_render_scanline;
	vdg_palette = palette;
	pixel = vdg_output;
}

void vdg_set_output_uint32(const uint32_t *palette) {
	render_border = uint32_render_border;
	render_scanline = uint32_render_scanline;
	vdg_palette = palette;
	pixel = vdg_output;
}

void vdg_reset(void) {
	video_module->vsync();
	pixel = vdg_output;
	frame = 0;
	scanline = 0;
	subline = 0;
	scanline_start = event_current_tick;
	hs_fall_event.at_tick = event_current_tick + VDG_LINE_DURATION;
	event_queue(&MACHINE_EVENT_LIST, &hs_fall_event);
	vdg_set_mode(0);
	beam_pos = 0;
	vram_idx = 0;
	vram_bit = 0;
	lborder_remaining = (VDG_tLB / 2) - vdg_window_x1;
	vram_remaining = is_32byte ? 32 : 16;
	//rborder_remaining = VDG_tRB / 2;
	rborder_remaining = vdg_window_y2 - 256 - lborder_remaining - vdg_window_x1;
}

static void do_hs_fall(void *data) {
	(void)data;
	/* Finish rendering previous scanline */
	if (frame == 0) {
		if (scanline >= vdg_window_y1 && scanline < VDG_ACTIVE_AREA_START) {
			render_border();
			video_module->render_scanline();
			pixel = vdg_output;
		} else if (scanline >= VDG_ACTIVE_AREA_START && scanline < VDG_ACTIVE_AREA_END) {
			render_scanline();
			sam_vdg_hsync();
			subline++;
			if (subline > 11)
				subline = 0;
			video_module->render_scanline();
			pixel = vdg_output;
		} else if (scanline >= VDG_ACTIVE_AREA_END && scanline < vdg_window_y2) {
			render_border();
			video_module->render_scanline();
			pixel = vdg_output;
		}
	}

	/* HS falling edge */
	PIA_RESET_Cx1(PIA0.a);

	scanline_start = hs_fall_event.at_tick;
	/* Next HS rise and fall */
	hs_rise_event.at_tick = scanline_start + VDG_HS_RISING_EDGE;
	hs_fall_event.at_tick = scanline_start + VDG_LINE_DURATION;

	/* Two delays of 25 scanlines each occur 24 lines after FS falling edge
	 * and at FS rising edge in PAL systems */
	if (IS_PAL) {
		if (scanline == SCANLINE(VDG_ACTIVE_AREA_END + 24)
		    || scanline == SCANLINE(VDG_ACTIVE_AREA_END + 32)) {
			hs_rise_event.at_tick += 25 * VDG_PAL_PADDING_LINE;
			hs_fall_event.at_tick += 25 * VDG_PAL_PADDING_LINE;
		}
	}

	event_queue(&MACHINE_EVENT_LIST, &hs_rise_event);
	event_queue(&MACHINE_EVENT_LIST, &hs_fall_event);

	/* Next scanline */
	scanline = SCANLINE(scanline + 1);
	beam_pos = 0;
	vram_idx = 0;
	vram_bit = 0;
	lborder_remaining = (VDG_tLB / 2) - vdg_window_x1;
	vram_remaining = is_32byte ? 32 : 16;
	rborder_remaining = vdg_window_x2 - 256 - lborder_remaining - vdg_window_x1;

	if (scanline == VDG_ACTIVE_AREA_START) {
		subline = 0;
	}

	if (scanline == VDG_ACTIVE_AREA_END) {
		/* FS falling edge */
		PIA_RESET_Cx1(PIA0.b);
	}

	if (scanline == VDG_VBLANK_START) {
		/* FS rising edge */
		PIA_SET_Cx1(PIA0.b);
		sam_vdg_fsync();
		frame--;
		if (frame < 0)
			frame = xroar_frameskip;
		if (frame == 0) {
			video_module->vsync();
			pixel = vdg_output;
		}
	}

}

static void do_hs_rise(void *data) {
	(void)data;
	/* HS rising edge */
	PIA_SET_Cx1(PIA0.a);
}

void vdg_set_mode(unsigned mode) {
	/* Render scanline so far before changing modes */
	if (frame == 0 && scanline >= VDG_ACTIVE_AREA_START && scanline < VDG_ACTIVE_AREA_END) {
		render_scanline();
	}

	unsigned GM = (mode >> 4) & 7;
	GM0 = mode & 0x10;
	CSS__ = mode & 0x08;
	nINT_EXT__ = mode & 0x10;
	_Bool new_nA_G = mode & 0x80;
	/* If switching from graphics to alpha/semigraphics */
	if (nA_G && !new_nA_G) {
		subline = 0;
		render_mode = VDG_RENDER_RG;
		border_colour = VDG_BLACK;
		if (nA_S) {
			vram_g_data = 0x3f;
			fg_colour = VDG_GREEN;
			bg_colour = VDG_DARK_GREEN;
		} else {
			fg_colour = !CSS ? VDG_GREEN : VDG_BRIGHT_ORANGE;
			bg_colour = !CSS ? VDG_DARK_GREEN : VDG_DARK_ORANGE;
		}
	}
	if (!nA_G && new_nA_G) {
		border_colour = cg_colours;
		fg_colour = !CSS ? VDG_GREEN : VDG_WHITE;
		bg_colour = !CSS ? VDG_DARK_GREEN : VDG_BLACK;
	}
	nA_G = new_nA_G;

	if (nA_G) {
		render_mode = GM0 ? VDG_RENDER_RG : VDG_RENDER_CG;
	}

	is_32byte = !nA_G || !(GM == 0 || (GM0 && GM != 7));
}
