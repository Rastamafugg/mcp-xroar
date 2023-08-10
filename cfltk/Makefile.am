AUTOMAKE_OPTIONS = subdir-objects

AM_CPPFLAGS = -I$(top_srcdir)

noinst_LIBRARIES = libcfltk.a

libcfltk_a_SOURCES =
libcfltk_a_CXXFLAGS = -I$(srcdir)/include

if UI_FLTK
libcfltk_a_CXXFLAGS += $(FLTK_CXXFLAGS) -DCFLTK_USE_GL

libcfltk_a_SOURCES += \
	include/cfl.h \
	include/cfl_box.h \
	include/cfl_browser.h \
	include/cfl_button.h \
	include/cfl_dialog.h \
	include/cfl_draw.h \
	include/cfl_enums.h \
	include/cfl_group.h \
	include/cfl_image.h \
	include/cfl_input.h \
	include/cfl_lock.h \
	include/cfl_macros.h \
	include/cfl_menu.h \
	include/cfl_misc.h \
	include/cfl_printer.h \
	include/cfl_surface.h \
	include/cfl_table.h \
	include/cfl_text.h \
	include/cfl_tree.h \
	include/cfl_utils.h \
	include/cfl_valuator.h \
	include/cfl_widget.h \
	include/cfl_widget.hpp \
	include/cfl_window.h \
	src/cfl_new.cpp \
	src/cfl_lock.cpp \
	src/cfl.cpp \
	src/cfl_window.cpp \
	src/cfl_button.cpp \
	src/cfl_widget.cpp \
	src/cfl_group.cpp \
	src/cfl_text.cpp \
	src/cfl_box.cpp \
	src/cfl_input.cpp \
	src/cfl_menu.cpp \
	src/cfl_dialog.cpp \
	src/cfl_valuator.cpp \
	src/cfl_browser.cpp \
	src/cfl_misc.cpp \
	src/cfl_image.cpp \
	src/cfl_draw.cpp \
	src/cfl_table.cpp \
	src/cfl_tree.cpp \
	src/cfl_surface.cpp \
	src/cfl_font.cpp \
	src/cfl_utils.cpp \
	src/glad.c

# XXX need a more generic specified of Mac OS X+ now
if UI_COCOA
libcfltk_a_SOURCES += src/cfl_nswindow.m
endif

endif
