/** \file
 *
 *  \brief FLTK file requester module.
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
#include <sys/stat.h>

#include "cfl.h"
#include "cfl_enums.h"
#include "cfl_dialog.h"

#include "xalloc.h"

#include "fs.h"
#include "module.h"
#include "ui_fltk.h"
#include "vo.h"

struct filereq_fltk_interface {
	struct filereq_interface filereq_interface;

	// Maintain a copy of the last filename chosen (load or save).  We free
	// and NULL this before presenting any new dialog box.
	char *filename;

	// Load and save directories start will default to cwd, but after that,
	// track each separately.
	char *load_dir;
	char *save_dir;
};

static void *fr_fltk_new(void *sptr);
static void fr_fltk_free(void *sptr);
static char *fr_load_filename(void *sptr, char const *title);
static char *fr_save_filename(void *sptr, char const *title);

struct module filereq_fltk_module = {
	.name = "fltk", .description = "FLTK 1.4 file requester",
	.new = fr_fltk_new
};

// CFLTK callbacks

static void *fr_fltk_new(void *sptr) {
	struct ui_fltk_interface *ui_fltk = sptr;
	struct filereq_fltk_interface *fr_fltk = xmalloc(sizeof(*fr_fltk));
	*fr_fltk = (struct filereq_fltk_interface){0};
	struct filereq_interface *fr = &fr_fltk->filereq_interface;

	// If I can work out how to make this work outside the FLTK UI, it
	// would be useful to do some basic initialisation here.  For now though,
	// it doesn't seem to dismiss the requester window if FLTK doesn't have
	// a main window?

	(void)ui_fltk;
	/*
	if (!ui_fltk) {
		int nscreens = Fl_screen_count();
		for (int i = 0; i < nscreens; i++) {
			Fl_set_screen_scale(i, 1.0);
		}
	}
	*/

	// Delegates

	fr->free = DELEGATE_AS0(void, fr_fltk_free, fr_fltk);
	fr->load_filename = DELEGATE_AS1(charp, charcp, fr_load_filename, fr_fltk);
	fr->save_filename = DELEGATE_AS1(charp, charcp, fr_save_filename, fr_fltk);

	return fr_fltk;
}

static void fr_fltk_free(void *sptr) {
	struct filereq_fltk_interface *fr_fltk = sptr;
	if (fr_fltk->filename)
		free(fr_fltk->filename);
	if (fr_fltk->load_dir)
		free(fr_fltk->load_dir);
	if (fr_fltk->save_dir)
		free(fr_fltk->save_dir);
	free(fr_fltk);
}

static char *fr_load_filename(void *sptr, char const *title) {
	struct filereq_fltk_interface *fr_fltk = sptr;

	// Free old copy of filename
	if (fr_fltk->filename) {
		free(fr_fltk->filename);
		fr_fltk->filename = NULL;
	}

	Fl_File_Chooser *chooser = Fl_File_Chooser_new("", NULL, Fl_FileChooserType_Single, title);
	Fl_File_Chooser_set_preview(chooser, 0);

	// Default load dir to cwd
	if (!fr_fltk->load_dir)
		fr_fltk->load_dir = fs_getcwd();
	// Set previous load dir
	if (fr_fltk->load_dir)
		Fl_File_Chooser_set_directory(chooser, fr_fltk->load_dir);

	Fl_File_Chooser_show(chooser);
	while (Fl_File_Chooser_visible(chooser))
	       Fl_wait();

	const char *filename = Fl_File_Chooser_value(chooser, 0);
	if (filename) {
		// Preserve current load dir on successfully getting filename
		const char *dir = Fl_File_Chooser_directory(chooser);
		if (dir) {
			if (fr_fltk->load_dir)
				free(fr_fltk->load_dir);
			fr_fltk->load_dir = xstrdup(dir);
		}
		// Copy of filename
		fr_fltk->filename = xstrdup(filename);
	}
	return fr_fltk->filename;
}

static char *fr_save_filename(void *sptr, char const *title) {
	struct filereq_fltk_interface *fr_fltk = sptr;

	// Free old copy of filename
	if (fr_fltk->filename) {
		free(fr_fltk->filename);
		fr_fltk->filename = NULL;
	}

	Fl_File_Chooser *chooser = Fl_File_Chooser_new("", NULL, Fl_FileChooserType_Create, title);
	Fl_File_Chooser_set_preview(chooser, 0);

	// Default save dir to cwd
	if (!fr_fltk->save_dir)
		fr_fltk->save_dir = fs_getcwd();
	// Set previous save dir
	if (fr_fltk->save_dir)
		Fl_File_Chooser_set_directory(chooser, fr_fltk->save_dir);

	const char *filename = NULL;
	for (;;) {
		Fl_File_Chooser_show(chooser);
		while (Fl_File_Chooser_visible(chooser))
			Fl_wait();

		// No file?  User must have cancelled
		filename = Fl_File_Chooser_value(chooser, 0);
		if (!filename)
			break;

		// If file doesn't exist already, don't need to prompt
		struct stat sb;
		if (stat(filename, &sb) != 0)
			break;

		// Pop up a confirmation dialog
		int choice = Fl_choice(0, 0, "File exists.  Overwrite?", "Replace", "Cancel", "");
		// Done if user chose "Replace", else loop and re-show the chooser
		if (choice == 0)
			break;
	}

	if (filename) {
		// Preserve current save dir on successfully getting filename
		const char *dir = Fl_File_Chooser_directory(chooser);
		if (dir) {
			if (fr_fltk->save_dir)
				free(fr_fltk->save_dir);
			fr_fltk->save_dir = xstrdup(dir);
		}
		// Copy of filename
		fr_fltk->filename = xstrdup(filename);
	}
	return fr_fltk->filename;
}
