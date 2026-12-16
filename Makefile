CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra $(shell pkg-config --cflags sdl3 sdl3-ttf fontconfig alsa libturbojpeg)
LDLIBS  = $(shell pkg-config --libs sdl3 sdl3-ttf fontconfig alsa libturbojpeg)
PREFIX ?= $(HOME)/.local

porthole: main.c menu.c menu.h
	$(CC) $(CFLAGS) main.c menu.c -o $@ $(LDLIBS)

install: porthole
	install -Dm755 porthole $(PREFIX)/bin/porthole
	mkdir -p $(PREFIX)/share/applications
	printf '[Desktop Entry]\nType=Application\nName=Porthole\nComment=HDMI capture viewer\nExec=%s\nIcon=input-gaming\nCategories=AudioVideo;Player;\nStartupWMClass=porthole\n' "$(PREFIX)/bin/porthole" > $(PREFIX)/share/applications/porthole.desktop
	rm -f $(PREFIX)/bin/hdmi-view $(PREFIX)/share/applications/hdmi-view.desktop $(PREFIX)/bin/xbox-view $(PREFIX)/share/applications/xbox-view.desktop

uninstall:
	rm -f $(PREFIX)/bin/porthole $(PREFIX)/share/applications/porthole.desktop

clean:
	rm -f porthole hdmi-view xbox-view

.PHONY: install uninstall clean
