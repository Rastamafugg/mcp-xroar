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

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <bcm_host.h>
#include "portalib/glib.h"

#include "config.h"

#include "logging.h"
#include "module.h"
#include "vdg.h"
#include "xroar.h"

static _Bool init(void);
static void shutdown(void);
static void alloc_colours(void);
static void vsync(void);
static void render_scanline(void);

VideoModule video_rasppi_module = {
	.common = { .name = "rasppi", .description = "Raspberry Pi video",
	            .init = init, .shutdown = shutdown },
	.update_palette = alloc_colours,
	.vsync = vsync,
	.render_scanline = render_scanline
};

/* Define stuff required for vo_generic_ops and include it */

typedef uint16_t Pixel;
#define RENDERER uint16
#define MAPCOLOUR(r,g,b) ( (((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | (((b) & 0xf8) >> 3))
#define VIDEO_SCREENBASE (overlay)
#define XSTEP 1
#define NEXTLINE 0
#define VIDEO_TOPLEFT VIDEO_SCREENBASE
#define VIDEO_VIEWPORT_YOFFSET (0)
#define LOCK_SURFACE
#define UNLOCK_SURFACE

#define OVL_WIDTH (320)
#define OVL_HEIGHT (240)

static Pixel *overlay;

#include "vo_generic_ops.c"

/* */

static DISPMANX_ELEMENT_HANDLE_T dispman_element;
static DISPMANX_DISPLAY_HANDLE_T dispman_display;
static DISPMANX_UPDATE_HANDLE_T dispman_update;
static DISPMANX_RESOURCE_HANDLE_T dispman_resource;
static uint32_t screen_width, screen_height;
static uint32_t vc_image_ptr;

#define ALIGN_UP(x,y) ((x + (y)-1) & ~((y)-1))

#define DISPMANX_RECT_SET(r,xoff,yoff,w,h) do { \
		(r)->x = (int32_t)(xoff); \
		(r)->y = (int32_t)(yoff); \
		(r)->width = (int32_t)(w); \
		(r)->height = (int32_t)(h); \
	} while (0)

static int pitch;

static _Bool init(void) {
	bcm_host_init();

	pitch = ALIGN_UP(OVL_WIDTH * 2, 32);
	overlay = g_malloc(pitch * OVL_HEIGHT * sizeof(Pixel));
	alloc_colours();
	vdg_set_output_uint16(vdg_colour);
	pixel = VIDEO_TOPLEFT + VIDEO_VIEWPORT_YOFFSET;

	DISPMANX_MODEINFO_T info;
	dispman_display = vc_dispmanx_display_open(0 /* LCD */);
	if (vc_dispmanx_display_get_info(dispman_display, &info) != 0)
		goto failed;
	screen_width = info.width;
	screen_height = info.height;

	dispman_update = vc_dispmanx_update_start(0);
	dispman_resource = vc_dispmanx_resource_create(VC_IMAGE_RGB565, OVL_WIDTH, OVL_HEIGHT, &vc_image_ptr);

	/* add initial element so that vsync() can just go remove it again! */
	VC_RECT_T src_rect;
	VC_RECT_T dst_rect;
	DISPMANX_RECT_SET(&src_rect, 0, 0, OVL_WIDTH << 16, OVL_HEIGHT << 16);
	DISPMANX_RECT_SET(&dst_rect, 0, 0, screen_width, screen_height);
	dispman_element = vc_dispmanx_element_add(dispman_update, dispman_display, 2000, &dst_rect, dispman_resource, &src_rect, DISPMANX_PROTECTION_NONE, NULL, 0, 0);

	vsync();
	return 1;

failed:
	shutdown();
	return 0;
}

static void shutdown(void) {
	dispman_update = vc_dispmanx_update_start(0);
	(void)vc_dispmanx_element_remove(dispman_update, dispman_element);
	(void)vc_dispmanx_update_submit_sync(dispman_update);
	(void)vc_dispmanx_resource_delete(dispman_resource);
	(void)vc_dispmanx_display_close(dispman_display);
	if (overlay)
		free(overlay);
	bcm_host_deinit();
}

static void vsync(void) {
	VC_RECT_T src_rect;
	VC_RECT_T dst_rect;

	// note to self: check out vc_dispmanx_element_change_source

	DISPMANX_RECT_SET(&dst_rect, 0, 0, OVL_WIDTH, OVL_HEIGHT);
	(void)vc_dispmanx_resource_write_data(dispman_resource, VC_IMAGE_RGB565, pitch, overlay, &dst_rect);
	dispman_update = vc_dispmanx_update_start(10);
	DISPMANX_RECT_SET(&src_rect, 0, 0, OVL_WIDTH << 16, OVL_HEIGHT << 16);
	DISPMANX_RECT_SET(&dst_rect, 0, 0, screen_width, screen_height);
	(void)vc_dispmanx_element_remove(dispman_update, dispman_element);
	dispman_element = vc_dispmanx_element_add(dispman_update, dispman_display, 2000, &dst_rect, dispman_resource, &src_rect, DISPMANX_PROTECTION_NONE, NULL, 0, 0);
	(void)vc_dispmanx_update_submit_sync(dispman_update);

	pixel = VIDEO_TOPLEFT + VIDEO_VIEWPORT_YOFFSET;
	if (xroar_machine_config->cross_colour_phase == CROSS_COLOUR_OFF)
		vdg_output = pixel;
}
