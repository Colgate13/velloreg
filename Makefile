# velloreg - pinned clipboard registers for KDE Plasma and GNOME
#
#   make            build ./velloreg (release, hardened)
#   make help       list every target

PROJECT  := velloreg
VERSION  := 1.1.0
SRC      := main.c
BIN      := $(PROJECT)

CC       ?= clang
ifeq ($(origin CC),default)
CC       := clang
endif
PKG_CONFIG ?= pkg-config

PKGS     := gtk+-3.0 gtk-layer-shell-0 json-glib-1.0 wayland-client
DEB_DEPS := clang clang-format libclang-rt-dev make pkg-config libgtk-3-dev \
            libgtk-layer-shell-dev libjson-glib-dev libwayland-dev

PREFIX    ?= $(HOME)/.local
LICENSE_DIR ?= $(PREFIX)/share/licenses/$(PROJECT)
BINDIR    ?= $(PREFIX)/bin
ICONDIR   ?= $(PREFIX)/share/icons/hicolor/scalable/apps
AUTOSTART ?= $(HOME)/.config/autostart
APPDIR    ?= $(PREFIX)/share/applications
# The menu entry is named after the app ID, so desktops (GNOME) tie the
# window and the shortcuts portal to it. Launching it opens the popup.
MENU_ENTRY := com.velloware.velloreg.desktop
ICONS     := assets/velloreg.svg assets/velloreg-tray.svg \
             assets/velloreg-tray-purple.svg assets/velloreg-tray-dark.svg

WARN     := -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes
HARDEN   := -D_FORTIFY_SOURCE=3 -fstack-protector-strong -fstack-clash-protection \
            -fPIE -fcf-protection
CFLAGS   ?= -O2 -g
CFLAGS   += -std=c17 $(WARN)
LDFLAGS  += -pie -Wl,-z,relro,-z,now,-z,noexecstack -Wl,--as-needed
LDLIBS   += -lm

PKG_CFLAGS = $(shell $(PKG_CONFIG) --cflags $(PKGS) 2>/dev/null)
PKG_LIBS   = $(shell $(PKG_CONFIG) --libs $(PKGS) 2>/dev/null)

# Pretty output: `make V=1` shows the full commands.
ifeq ($(V),1)
Q :=
else
Q := @
endif
say = @printf '  \033[1;35m%-9s\033[0m %s\n' "$(1)" "$(2)"

.DEFAULT_GOAL := all
.PHONY: all debug run check-deps deps install link icons menu autostart uninstall \
        pkg-install deb format format-check lint clean help

## Build: release binary ./velloreg
all: check-deps $(BIN)

$(BIN): $(SRC) Makefile
	$(call say,CC,$@)
	$(Q)$(CC) $(CFLAGS) $(HARDEN) $(PKG_CFLAGS) -o $@ $(SRC) $(LDFLAGS) $(PKG_LIBS) $(LDLIBS)

## Build: ./velloreg-debug with AddressSanitizer + UBSan and test hooks
debug: check-deps
	$(call say,CC,$(BIN)-debug)
	$(Q)$(CC) -std=c17 $(WARN) -O1 -g -fno-omit-frame-pointer -DVELLOREG_TEST \
		-fsanitize=address,undefined $(PKG_CFLAGS) -o $(BIN)-debug $(SRC) \
		$(PKG_LIBS) $(LDLIBS)

## Build and run in the foreground (Ctrl+C to quit)
run: all
	$(call say,RUN,./$(BIN))
	$(Q)./$(BIN)

## Check that every build dependency is installed
check-deps:
	@command -v $(CC) >/dev/null || { echo "error: $(CC) not found. Run: make deps"; exit 1; }
	@command -v $(PKG_CONFIG) >/dev/null || { echo "error: pkg-config not found. Run: make deps"; exit 1; }
	@for p in $(PKGS); do \
		$(PKG_CONFIG) --exists $$p || { echo "error: missing $$p. Run: make deps"; exit 1; }; \
	done

## Install build dependencies (Debian/Ubuntu, asks for sudo)
deps:
	sudo apt-get install -y $(DEB_DEPS)

## Install: copy the binary to ~/.local/bin, icons, menu entry, autostart
install: all icons menu autostart
	$(call say,INSTALL,$(BINDIR)/$(BIN))
	$(Q)install -d $(BINDIR)
	$(Q)rm -f $(BINDIR)/$(BIN)
	$(Q)install -m 755 $(BIN) $(BINDIR)/$(BIN)

## Install: symlink ~/.local/bin/velloreg to this checkout (for development)
link: all icons menu autostart
	$(call say,LINK,$(BINDIR)/$(BIN) -> $(CURDIR)/$(BIN))
	$(Q)install -d $(BINDIR)
	$(Q)ln -sfn $(CURDIR)/$(BIN) $(BINDIR)/$(BIN)

## Install the app and tray icons into the hicolor theme
icons:
	$(call say,ICONS,$(ICONDIR))
	$(Q)install -d $(ICONDIR)
	$(Q)install -m 644 $(ICONS) $(ICONDIR)/

# $(call menu_entry,bindir,file): the app-menu entry, from velloreg.desktop
define menu_entry
	$(Q)sed -e 's|@BINDIR@|$(1)|g' -e '/^NoDisplay=/d' \
		-e '/^X-KDE-autostart/d' -e '/^Exec=/s|$$| --toggle|' velloreg.desktop > $(2)
	$(Q)printf 'Categories=Utility;\nKeywords=clipboard;klipper;pin;paste;\n' >> $(2)
	$(Q)chmod 644 $(2)
endef

## Add velloreg to the app menu (GNOME needs it for global shortcuts)
menu: velloreg.desktop
	$(call say,MENU,$(APPDIR)/$(MENU_ENTRY))
	$(Q)install -d $(APPDIR)
	$(call menu_entry,$(BINDIR),$(APPDIR)/$(MENU_ENTRY))

## Start velloreg at login (~/.config/autostart/velloreg.desktop)
autostart: velloreg.desktop
	$(call say,AUTOSTART,$(AUTOSTART)/velloreg.desktop)
	$(Q)install -d $(AUTOSTART)
	$(Q)sed 's|@BINDIR@|$(BINDIR)|g' velloreg.desktop > $(AUTOSTART)/velloreg.desktop

## Remove binary, icons, menu entry and autostart (keeps ~/.velloreg and settings)
uninstall:
	$(call say,RM,$(BINDIR)/$(BIN) + icons + autostart)
	$(Q)-$(BINDIR)/$(BIN) --quit 2>/dev/null || true
	$(Q)rm -f $(BINDIR)/$(BIN) $(AUTOSTART)/velloreg.desktop \
		$(APPDIR)/$(MENU_ENTRY) $(addprefix $(ICONDIR)/,$(notdir $(ICONS)))


## Packaging: install under $(DESTDIR)$(PREFIX) (make pkg-install PREFIX=/usr)
# Used by the .deb and by distro packages: binary, icons, a menu entry and the
# license. No autostart entry: "start at login" is a switch in the settings.
pkg-install: all
	$(call say,INSTALL,$(DESTDIR)$(PREFIX))
	$(Q)install -Dm 755 $(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	$(Q)install -d $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps
	$(Q)install -m 644 $(ICONS) $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/
	$(Q)install -d $(DESTDIR)$(PREFIX)/share/applications
	$(call menu_entry,$(PREFIX)/bin,$(DESTDIR)$(PREFIX)/share/applications/$(MENU_ENTRY))
	$(if $(LICENSE_DIR),$(Q)install -Dm 644 LICENSE $(DESTDIR)$(LICENSE_DIR)/LICENSE)

DEB_ARCH = $(shell dpkg --print-architecture 2>/dev/null)
DEB_ROOT = build/deb-$(VERSION)
DEB_FILE = $(PROJECT)_$(VERSION)_$(DEB_ARCH).deb

## Packaging: build ./velloreg_<version>_<arch>.deb (needs dpkg-dev)
deb: all
	$(call say,DEB,$(DEB_FILE))
	$(Q)test ! -e $(DEB_ROOT) || { echo "error: $(DEB_ROOT) exists, run: make clean"; exit 1; }
	$(Q)install -d -m 755 $(DEB_ROOT) $(DEB_ROOT)/DEBIAN build/shlibs/debian
	$(Q)$(MAKE) --no-print-directory pkg-install DESTDIR=$(CURDIR)/$(DEB_ROOT) \
		PREFIX=/usr LICENSE_DIR=
	$(Q)install -Dm 644 LICENSE $(DEB_ROOT)/usr/share/doc/$(PROJECT)/copyright
	$(Q)printf 'Source: $(PROJECT)\n\nPackage: $(PROJECT)\nArchitecture: any\n' \
		> build/shlibs/debian/control
	$(Q)cd build/shlibs && dpkg-shlibdeps -O $(CURDIR)/$(DEB_ROOT)/usr/bin/$(BIN) \
		| sed 's/^shlibs:Depends=//' > ../depends
	$(Q){ echo 'Package: $(PROJECT)'; \
	  echo 'Version: $(VERSION)'; \
	  echo 'Architecture: $(DEB_ARCH)'; \
	  echo 'Maintainer: Velloware <54006467+Colgate13@users.noreply.github.com>'; \
	  echo "Installed-Size: $$(du -sk $(DEB_ROOT)/usr | cut -f1)"; \
	  echo "Depends: $$(cat build/depends)"; \
	  echo 'Suggests: gnome-shell-extension-appindicator'; \
	  echo 'Section: utils'; \
	  echo 'Priority: optional'; \
	  echo 'Homepage: https://github.com/Colgate13/velloreg'; \
	  echo 'Description: pinned clipboard registers for KDE Plasma and GNOME'; \
	  echo ' A tray icon and a shortcut that keep what you always need: text,'; \
	  echo ' images, files and secrets that stay out of the clipboard history.'; \
	  echo ' On KDE Plasma it opens next to the tray or at the mouse, with KWin'; \
	  echo ' blur. On GNOME it opens as a window, with shortcuts through the'; \
	  echo ' desktop portal and a tray menu through the AppIndicator extension.'; \
	} > $(DEB_ROOT)/DEBIAN/control
	$(Q)dpkg-deb --root-owner-group -Zxz --build $(DEB_ROOT) $(DEB_FILE) >/dev/null

## Format main.c with clang-format (LLVM style, see .clang-format)
format:
	$(call say,FORMAT,$(SRC))
	$(Q)clang-format -i $(SRC)

## Fail if main.c is not clang-formatted
format-check:
	$(Q)clang-format --dry-run --Werror $(SRC) && echo "  format ok"

## Static analysis with clang --analyze
lint: check-deps
	$(call say,ANALYZE,$(SRC))
	$(Q)$(CC) --analyze -Xanalyzer -analyzer-output=text -std=c17 $(PKG_CFLAGS) $(SRC)

## Remove build outputs
clean:
	$(call say,CLEAN,$(BIN) $(BIN)-debug)
	$(Q)rm -f $(BIN) $(BIN)-debug *.plist *.deb
	$(Q)rm -rf build

## Show this help
help:
	@printf '\n  \033[1;35mvello\033[0;1mreg\033[0m $(VERSION) - make targets\n\n'
	@awk '/^## /{d=substr($$0,4); next} /^[a-z-]+:/{ if (d) { split($$1,t,":"); printf "  \033[1;35m%-14s\033[0m %s\n", t[1], d; d="" } }' $(MAKEFILE_LIST)
	@printf '\n  Variables: CC=$(CC)  PREFIX=$(PREFIX)  V=1 (verbose)\n\n'
