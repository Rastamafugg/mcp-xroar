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

/* Included multiple times into vdg.c, this will define the core VDG renderer
 * for various output types, each using a supplied palette to render into a
 * supplied buffer.  This is to avoid video modules having to interpret every
 * single line. */

#define PASTE2(a,b) a##b
#define PASTE(a,b) PASTE2(a,b)
#define PREFIX(t) PASTE(OUT_PREFIX,t)
#define OUTPUT(p) ((OUT_TYPE *)(p))

static void PREFIX(render_border)(void) {
	OUT_TYPE *p = OUTPUT(vdg_output);
	for (unsigned i = vdg_window_x1; i < vdg_window_x2; i++)
		*(p++) = OUTPUT(vdg_palette)[border_colour];
}

static void PREFIX(render_scanline)(void) {
	int beam_to = ((int)(event_current_tick - scanline_start) - VDG_LEFT_BORDER_START) / 2;
	beam_to -= vdg_window_x1;
	if (beam_to > 372)
		beam_to = 372;
	if (beam_pos >= beam_to)
		return;

	while (lborder_remaining > 0) {
		if ((beam_pos & 7) == 4) {
			CSS_ = CSS__;
			nINT_EXT_ = nINT_EXT__;
		}
		*(OUTPUT(pixel)) = OUTPUT(vdg_palette)[border_colour];
		pixel = ((OUT_TYPE *)pixel + 1);
		beam_pos++;
		lborder_remaining--;
		if (beam_pos >= beam_to)
			return;
	}

	while (vram_remaining > 0) {
		if (vram_bit == 0) {
			if (vram_idx == 0)
				vdg_fetch_bytes(16, vram);
			vram_g_data = vram[vram_idx];
			vram_idx = (vram_idx + 1) & 15;
			vram_bit = 8;
			nA_S = vram_g_data & 0x80;

			CSS = CSS_;
			CSS_ = CSS__;
			nINT_EXT = nINT_EXT_;
			nINT_EXT_ = nINT_EXT__;
			cg_colours = !CSS ? VDG_GREEN : VDG_WHITE;

			if (!nA_G && !nA_S) {
				_Bool INV = vram_g_data & 0x40;
				if (!nINT_EXT)
					vram_g_data = vdg_alpha[(vram_g_data&0x3f)*12 + subline];
				if (INV)
					vram_g_data = ~vram_g_data;
			}

			if (!nA_G && nA_S) {
				vram_sg_data = vram_g_data;
				if (!nINT_EXT) {
					if (subline < 6)
						vram_sg_data >>= 2;
					s_fg_colour = (vram_g_data >> 4) & 7;
				} else {
					if (subline < 4)
						vram_sg_data >>= 4;
					else if (subline < 8)
						vram_sg_data >>= 2;
					s_fg_colour = cg_colours + ((vram_g_data >> 6) & 3);
				}
				s_bg_colour = !nA_G ? VDG_BLACK : VDG_GREEN;
				vram_sg_data = ((vram_sg_data & 2) ? 0xf0 : 0) | ((vram_sg_data & 1) ? 0x0f : 0);
			}

			if (!nA_G) {
				render_mode = !nA_S ? VDG_RENDER_RG : VDG_RENDER_SG;
				fg_colour = !CSS ? VDG_GREEN : VDG_BRIGHT_ORANGE;
				bg_colour = !CSS ? VDG_DARK_GREEN : VDG_DARK_ORANGE;
			} else {
				render_mode = GM0 ? VDG_RENDER_RG : VDG_RENDER_CG;
				fg_colour = !CSS ? VDG_GREEN : VDG_WHITE;
				bg_colour = !CSS ? VDG_DARK_GREEN : VDG_BLACK;
			}
		}

		if (is_32byte) {
			switch (render_mode) {
			case VDG_RENDER_SG:
				*(OUTPUT(pixel)) = OUTPUT(vdg_palette)[(vram_sg_data&0x80) ? s_fg_colour : s_bg_colour];
				*(OUTPUT(pixel)+1) = OUTPUT(vdg_palette)[(vram_sg_data&0x40) ? s_fg_colour : s_bg_colour];
				break;
			case VDG_RENDER_CG:
				*(OUTPUT(pixel)) = *(OUTPUT(pixel)+1) = OUTPUT(vdg_palette)[cg_colours + ((vram_g_data & 0xc0) >> 6)];
				break;
			case VDG_RENDER_RG:
				*(OUTPUT(pixel)) = OUTPUT(vdg_palette)[(vram_g_data&0x80) ? fg_colour : bg_colour];
				*(OUTPUT(pixel)+1) = OUTPUT(vdg_palette)[(vram_g_data&0x40) ? fg_colour : bg_colour];
				break;
			}
			pixel = ((OUT_TYPE *)pixel + 2);
			beam_pos += 2;
		} else {
			switch (render_mode) {
			case VDG_RENDER_SG:
				*(OUTPUT(pixel)) = *(OUTPUT(pixel)+1) = OUTPUT(vdg_palette)[(vram_sg_data&0x80) ? s_fg_colour : s_bg_colour];
				*(OUTPUT(pixel)+2) = *(OUTPUT(pixel)+3) = OUTPUT(vdg_palette)[(vram_sg_data&0x40) ? s_fg_colour : s_bg_colour];
				break;
			case VDG_RENDER_CG:
				*(OUTPUT(pixel)) = *(OUTPUT(pixel)+1) = *(OUTPUT(pixel)+2) = *(OUTPUT(pixel)+3) = OUTPUT(vdg_palette)[cg_colours + ((vram_g_data & 0xc0) >> 6)];
				break;
			case VDG_RENDER_RG:
				*(OUTPUT(pixel)) = *(OUTPUT(pixel)+1) = OUTPUT(vdg_palette)[(vram_g_data&0x80) ? fg_colour : bg_colour];
				*(OUTPUT(pixel)+2) = *(OUTPUT(pixel)+3) = OUTPUT(vdg_palette)[(vram_g_data&0x40) ? fg_colour : bg_colour];
				break;
			}
			pixel = ((OUT_TYPE *)pixel + 4);
			beam_pos += 4;
		}

		vram_bit -= 2;
		if (vram_bit == 0) {
			vram_remaining--;
			if (vram_remaining == 0) {
				vdg_fetch_bytes(is_32byte ? 10 : 6, NULL);
			}
		}
		vram_g_data <<= 2;
		vram_sg_data <<= 2;
		if (beam_pos >= beam_to)
			return;
	}

	while (rborder_remaining > 0) {
		if ((beam_pos & 7) == 4) {
			CSS_ = CSS__;
			nINT_EXT_ = nINT_EXT__;
		}
		if (beam_pos == 316) {
			CSS = CSS_;
			nINT_EXT = nINT_EXT_;
		}
		border_colour = nA_G ? cg_colours : VDG_BLACK;
		*(OUTPUT(pixel)) = OUTPUT(vdg_palette)[border_colour];
		pixel = ((OUT_TYPE *)pixel + 1);
		beam_pos++;
		rborder_remaining--;
		if (beam_pos >= beam_to)
			return;
	}
}
