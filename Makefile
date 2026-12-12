# dwm - dynamic window manager
# See LICENSE file for copyright and license details.

include config.mk

SRC = drw.c dwm.c util.c
OBJ = ${SRC:.c=.o}

all: dwm audio

AUDIO_PKGS = gtk+-3.0 libpulse x11 xi gio-unix-2.0
AUDIO_SRC = audio/main.c audio/model.c audio/backend.c audio/storage.c audio/service.c audio/panel.c
AUDIO_FLAGS = -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wpedantic -Wno-deprecated-declarations

audio: audio/dwm-audio

audio/dwm-audio: ${AUDIO_SRC} audio/audio.h
	pkg-config --exists ${AUDIO_PKGS}
	${CC} ${AUDIO_FLAGS} -O2 $$(pkg-config --cflags ${AUDIO_PKGS}) ${AUDIO_SRC} -o $@ $$(pkg-config --libs ${AUDIO_PKGS}) -lm

.c.o:
	${CC} -c ${CFLAGS} $<

${OBJ}: config.h config.mk

config.h:
	cp config.def.h $@

dwm: ${OBJ}
	${CC} -o $@ ${OBJ} ${LDFLAGS}

clean:
	rm -f dwm ${OBJ} dwm-${VERSION}.tar.gz

dist: clean
	mkdir -p dwm-${VERSION}/audio
	cp ${AUDIO_SRC} audio/audio.h dwm-${VERSION}/audio
	cp -R LICENSE Makefile README config.h config.mk\
		dwm.1 drw.h util.h ${SRC} dwm.png transient.c docs rice scripts dwm-${VERSION}
	tar -cf dwm-${VERSION}.tar dwm-${VERSION}
	gzip dwm-${VERSION}.tar
	rm -rf dwm-${VERSION}

install: all
	mkdir -p ${DESTDIR}${PREFIX}/bin
	cp -f dwm ${DESTDIR}${PREFIX}/bin
	chmod 755 ${DESTDIR}${PREFIX}/bin/dwm
	mkdir -p ${DESTDIR}${MANPREFIX}/man1
	sed "s/VERSION/${VERSION}/g" < dwm.1 > ${DESTDIR}${MANPREFIX}/man1/dwm.1
	chmod 644 ${DESTDIR}${MANPREFIX}/man1/dwm.1

uninstall:
	rm -f ${DESTDIR}${PREFIX}/bin/dwm\
		${DESTDIR}${MANPREFIX}/man1/dwm.1

.PHONY: all audio clean dist install uninstall
