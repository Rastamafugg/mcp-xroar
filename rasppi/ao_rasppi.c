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

#include "config.h"

#include <stdlib.h>
#include <time.h>
#include <bcm_host.h>
#include <ilclient.h>

#include "types.h"

#include "logging.h"
#include "machine.h"
#include "module.h"
#include "sound.h"
#include "xroar.h"
#include "rasppi/rasppi_audio.h"

static _Bool init(void);
static void shutdown(void);
static void *write_buffer(void *buffer);

SoundModule sound_rasppi_module = {
	.common = { .name = "rasppi", .description = "Raspberry Pi audio",
		    .init = init, .shutdown = shutdown },
	.write_buffer = write_buffer,
};

static AUDIOPLAY_STATE_T *state = NULL;

static int sample_rate;
static int channels;
static unsigned int fragment_samples;
static int fragment_size;

static _Bool init(void) {
	const char *device = xroar_opt_ao_device ? xroar_opt_ao_device : "local";
	sample_rate = 48000;
	channels = 1;
	fragment_samples = 1024;
	unsigned nframes = fragment_samples * channels;
	fragment_size = nframes * sizeof(uint16_t);
	if (audioplay_create(&state, sample_rate, channels, 16, 4, fragment_size) != 0)
		goto cleanup;
	if (audioplay_set_dest(state, device) != 0)
		goto cleanup_audioplay;

	uint8_t *next_buffer = audioplay_get_buffer(state);
	sound_init(next_buffer, SOUND_FMT_S16_LE, sample_rate, channels, nframes);
	return 1;

cleanup_audioplay:
	if (state) {
		audioplay_delete(state);
		state = NULL;
	}
cleanup:
	return 0;
}

static void shutdown(void) {
	audioplay_delete(state);
	state = NULL;
}

static void *write_buffer(void *buffer) {
	struct timespec elapsed, tv;
	uint8_t *next_buffer;

	do {
		uint32_t latency = audioplay_get_latency(state);
		if (latency > fragment_samples * 3) {
			int delay = ((latency - (fragment_samples * 3)) * 1000) / sample_rate;
			elapsed.tv_sec = delay / 1000;
			elapsed.tv_nsec = (delay % 1000) * 1000000;
			do {
				errno = 0;
				tv.tv_sec = elapsed.tv_sec;
				tv.tv_nsec = elapsed.tv_nsec;
			} while (nanosleep(&tv, &elapsed) && errno == EINTR);
		}
	} while ((next_buffer = audioplay_get_buffer(state)) == NULL);

	if (buffer)
		audioplay_play_buffer(state, buffer, fragment_size);
	return next_buffer;
}
