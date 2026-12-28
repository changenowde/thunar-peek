PREFIX  ?= /usr
CC      ?= cc
CFLAGS  ?= -O2 -g
PC      := pkg-config
PEEK    := gtk+-3.0 gtk-layer-shell-0 gtksourceview-4 poppler-glib libarchive epoxy gio-unix-2.0
PLUGIN  := gtk+-3.0 thunarx-3 gmodule-2.0
EXTDIR  ?= $(shell $(PC) --variable=extensionsdir thunarx-3)
WARN    := -Wall -Wno-unused-parameter -Wno-deprecated-declarations

all: thunar-peek thunar-peek-plugin.so

thunar-peek: src/peek.c src/pdf.c src/media.c src/peek.h
	$(CC) $(CFLAGS) $(WARN) -DDATADIR='"$(PREFIX)/share/thunar-peek"' $(filter %.c,$^) -o $@ \
	  `$(PC) --cflags --libs $(PEEK)` $(LDFLAGS) -ldl -lm

thunar-peek-plugin.so: src/plugin.c src/split.c src/jump.c src/split.h src/jump.h
	$(CC) $(CFLAGS) $(WARN) -fPIC -shared -DPEEK_BIN='"$(PREFIX)/bin/thunar-peek"' $(filter %.c,$^) -o $@ \
	  `$(PC) --cflags --libs $(PLUGIN)` $(LDFLAGS)

install: all
	install -Dm755 thunar-peek $(DESTDIR)$(PREFIX)/bin/thunar-peek
	install -Dm755 thunar-peek-plugin.so $(DESTDIR)$(EXTDIR)/thunar-peek-plugin.so
	install -Dm644 -t $(DESTDIR)$(PREFIX)/share/thunar-peek data/*.xml

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/thunar-peek $(DESTDIR)$(EXTDIR)/thunar-peek-plugin.so
	rm -rf $(DESTDIR)$(PREFIX)/share/thunar-peek

clean:
	rm -f thunar-peek thunar-peek-plugin.so

.PHONY: all install uninstall clean
