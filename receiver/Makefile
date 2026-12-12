PKGS = sdl3 libavcodec libavutil srt
TOOLPKGS = libavutil srt
# Homebrew on this Mac has no pkg-config, so fall back to its fixed paths.
CFLAGS += -O2 -Wall $(shell pkg-config --cflags $(PKGS) 2>/dev/null || echo -I/opt/homebrew/include)
LDLIBS += $(shell pkg-config --libs $(PKGS) 2>/dev/null || echo -L/opt/homebrew/lib -lSDL3 -lavcodec -lavutil -lsrt)
TOOLLIBS = $(shell pkg-config --libs $(TOOLPKGS) 2>/dev/null || echo -L/opt/homebrew/lib -lavutil -lsrt)
# Extra Windows libraries the receiver needs go on the WINLIBS line.
WINLIBS = -lws2_32
ifeq ($(OS),Windows_NT)
# SDL's pkg-config asks for a windowed program, which has no console and so no status
# lines. The receiver needs its console.
LDLIBS := $(filter-out -mwindows,$(LDLIBS)) $(WINLIBS) -mconsole
TOOLLIBS += -lws2_32
endif

all: airfeed tssend

airfeed: airfeed.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

# Test sender used by test.sh. Not part of the receiver bundle.
tssend: tssend.c
	$(CC) $(CFLAGS) -o $@ $< $(TOOLLIBS)

test: airfeed tssend
	./test.sh

.PHONY: all test
