# velloreg - pinned clipboard registers for KDE Plasma
#
#   make            build ./velloreg (release, hardened)
#   make help       list every target

PROJECT  := velloreg
VERSION  := 1.0.0
SRC      := main.c
BIN      := $(PROJECT)

CC       ?= clang
ifeq ($(origin CC),default)
CC       := clang
endif
PKG_CONFIG ?= pkg-config

PKGS     := gtk+-3.0 gtk-layer-shell-0 json-glib-1.0 wayland-client
DEB_DEPS := clang clang-format make pkg-config libgtk-3-dev \
            libgtk-layer-shell-dev libjson-glib-dev libwayland-dev

PREFIX    ?= $(HOME)/.local
BINDIR    ?= $(PREFIX)/bin
ICONDIR   ?= $(PREFIX)/share/icons/hicolor/scalable/apps
AUTOSTART ?= $(HOME)/.config/autostart
ICONS     := assets/velloreg.svg assets/velloreg-tray.svg \
             assets/velloreg-tray-purple.svg assets/velloreg-tray-dark.svg

WARN     := -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes
HARDEN   := -D_FORTIFY_SOURCE=3 -fstack-protector-strong -fstack-clash-protection \
            -fPIE -fcf-protection
CFLAGS   ?= -O2 -g
CFLAGS   += -std=c17 $(WARN)
LDFLAGS  += -pie -Wl,-z,relro,-z,now,-z,noexecstack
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
.PHONY: all debug run check-deps deps install link icons autostart uninstall \
        format format-check lint clean help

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

## Install: copy the binary to ~/.local/bin, icons, autostart at login
install: all icons autostart
	$(call say,INSTALL,$(BINDIR)/$(BIN))
	$(Q)install -d $(BINDIR)
	$(Q)rm -f $(BINDIR)/$(BIN)
	$(Q)install -m 755 $(BIN) $(BINDIR)/$(BIN)

## Install: symlink ~/.local/bin/velloreg to this checkout (for development)
link: all icons autostart
	$(call say,LINK,$(BINDIR)/$(BIN) -> $(CURDIR)/$(BIN))
	$(Q)install -d $(BINDIR)
	$(Q)ln -sfn $(CURDIR)/$(BIN) $(BINDIR)/$(BIN)

## Install the app and tray icons into the hicolor theme
icons:
	$(call say,ICONS,$(ICONDIR))
	$(Q)install -d $(ICONDIR)
	$(Q)install -m 644 $(ICONS) $(ICONDIR)/

## Start velloreg at login (~/.config/autostart/velloreg.desktop)
autostart: velloreg.desktop
	$(call say,AUTOSTART,$(AUTOSTART)/velloreg.desktop)
	$(Q)install -d $(AUTOSTART)
	$(Q)sed 's|@BINDIR@|$(BINDIR)|g' velloreg.desktop > $(AUTOSTART)/velloreg.desktop

## Remove binary, icons and autostart entry (keeps ~/.velloreg and settings)
uninstall:
	$(call say,RM,$(BINDIR)/$(BIN) + icons + autostart)
	$(Q)-$(BINDIR)/$(BIN) --quit 2>/dev/null || true
	$(Q)rm -f $(BINDIR)/$(BIN) $(AUTOSTART)/velloreg.desktop \
		$(addprefix $(ICONDIR)/,$(notdir $(ICONS)))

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
	$(Q)rm -f $(BIN) $(BIN)-debug *.plist

## Show this help
help:
	@printf '\n  \033[1;35mvello\033[0;1mreg\033[0m $(VERSION) - make targets\n\n'
	@awk '/^## /{d=substr($$0,4); next} /^[a-z-]+:/{ if (d) { split($$1,t,":"); printf "  \033[1;35m%-14s\033[0m %s\n", t[1], d; d="" } }' $(MAKEFILE_LIST)
	@printf '\n  Variables: CC=$(CC)  PREFIX=$(PREFIX)  V=1 (verbose)\n\n'
