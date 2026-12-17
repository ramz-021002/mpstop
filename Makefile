# mpstop - GPU monitor for Apple Silicon
VERSION  ?= 0.1.0
PREFIX   ?= /usr/local
BINDIR   ?= $(PREFIX)/bin
MANDIR   ?= $(PREFIX)/share/man/man1

CC       ?= cc
CFLAGS   ?= -O2
# Flags mpstop needs regardless of what CFLAGS/LDFLAGS the caller passes.
MPSTOP_CFLAGS  = -std=c11 -Wall -Wextra -Wno-unused-parameter -D_DARWIN_C_SOURCE \
                 -DMPSTOP_VERSION=\"$(VERSION)\" -mmacosx-version-min=12.0
MPSTOP_LDFLAGS = -framework CoreFoundation -framework IOKit

SRC := $(wildcard src/*.c)
OBJ := $(SRC:src/%.c=build/%.o)

all: mpstop

mpstop: $(OBJ)
	$(CC) $(MPSTOP_CFLAGS) $(CFLAGS) -o $@ $(OBJ) $(MPSTOP_LDFLAGS) $(LDFLAGS)

build/%.o: src/%.c src/*.h | build
	$(CC) $(MPSTOP_CFLAGS) $(CFLAGS) -c -o $@ $<

build:
	@mkdir -p build

install: mpstop
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(MANDIR)
	install -m 755 mpstop $(DESTDIR)$(BINDIR)/mpstop
	install -m 644 mpstop.1 $(DESTDIR)$(MANDIR)/mpstop.1

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/mpstop $(DESTDIR)$(MANDIR)/mpstop.1

clean:
	rm -rf build mpstop

.PHONY: all install uninstall clean
