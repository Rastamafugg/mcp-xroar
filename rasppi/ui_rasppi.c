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

#include <stdlib.h>

#include "types.h"
#include "module.h"

extern FileReqModule filereq_null_module;
static FileReqModule *rasppi_filereq_module_list[] = {
	&filereq_null_module,
	NULL
};

extern VideoModule video_rasppi_module;
extern VideoModule video_null_module;
static VideoModule *rasppi_video_module_list[] = {
	&video_rasppi_module,
	&video_null_module,
	NULL
};

extern SoundModule sound_rasppi_module;
extern SoundModule sound_alsa_module;
extern SoundModule sound_null_module;
static SoundModule *rasppi_sound_module_list[] = {
	&sound_rasppi_module,
	&sound_alsa_module,
	&sound_null_module,
	NULL
};

extern KeyboardModule keyboard_rasppi_module;
extern KeyboardModule keyboard_null_module;
static KeyboardModule *rasppi_keyboard_module_list[] = {
	&keyboard_rasppi_module,
	&keyboard_null_module,
	NULL
};

UIModule ui_rasppi_module = {
	.common = { .name = "rasppi", .description = "Raspberry Pi" },
	.filereq_module_list = rasppi_filereq_module_list,
	.video_module_list = rasppi_video_module_list,
	.sound_module_list = rasppi_sound_module_list,
	.keyboard_module_list = rasppi_keyboard_module_list,
};
