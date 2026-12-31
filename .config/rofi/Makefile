CC ?= cc
CFLAGS ?= -Os -Wall -Wextra

.DEFAULT_GOAL := all

TARGETS := bin/rofi-polkit-agent \
           bin/rofi-iwd \
           bin/rofi-bluetooth

bin/rofi-polkit-agent: PKGS := polkit-agent-1 gio-2.0
bin/rofi-iwd: PKGS := gio-2.0
bin/rofi-bluetooth: PKGS := gio-2.0

all: $(TARGETS)

bin:
	mkdir -p $@

bin/%: src/%.c Makefile | bin
	$(CC) $(CPPFLAGS) $(CFLAGS) \
		$(shell pkg-config --cflags $(PKGS)) \
		$< -o $@ $(LDFLAGS) \
		$(shell pkg-config --libs $(PKGS))

clean:
	rm -f $(TARGETS)

.PHONY: all clean
