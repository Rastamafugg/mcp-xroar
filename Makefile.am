ACLOCAL_AMFLAGS = -I m4
AUTOMAKE_OPTIONS = foreign

EXTRA_DIST = \
	README \
	README.SDS \
	COPYING.GPL \
	COPYING.LGPL \
	top-config.h

SUBDIRS = portalib
DIST_SUBDIRS = tools portalib cfltk src doc

if UI_FLTK
SUBDIRS += cfltk
endif

SUBDIRS += src doc

clean-local:
	rm -f a.wasm

clena: clean
	@echo "How much clena do you want it?"
