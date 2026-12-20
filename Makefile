# Run inside the dev shell (direnv loads it automatically, or `nix develop`).
# On Linux this builds the server; on macOS the client. grabkvm-dump builds on both.

UNAME   := $(shell uname -s)
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wshadow -D_DEFAULT_SOURCE $(shell pkg-config --cflags monocypher)
LDLIBS  += $(shell pkg-config --libs monocypher)
BUILD   := build
PREFIX  ?= /usr/local

# Version reported by `grabkvm-* version` and logged at startup. VERSION is the
# release number; GIT_REV is the commit, passed in by the Nix build (which has
# no .git) and otherwise taken from git, "-dirty" if there are local changes.
VERSION := $(shell cat VERSION)
GIT_REV ?= $(shell git describe --always --dirty --abbrev=7 --exclude='*' 2>/dev/null || echo unknown)
CFLAGS  += -I$(BUILD)

ifeq ($(UNAME),Darwin)
  TARGETS := $(BUILD)/grabkvm-client $(BUILD)/grabkvm-dump
  SRCS    := src/client_macos.c src/service.c src/proto.c src/dump.c
  CFLAGS  += -D_DARWIN_C_SOURCE
else
  TARGETS := $(BUILD)/grabkvm-server $(BUILD)/grabkvm-dump
  SRCS    := src/server_linux.c src/service.c src/proto.c src/dump.c
  # Helper programs the server runs; the Nix package passes absolute paths.
  WL_PASTE ?= wl-paste
  WL_COPY  ?= wl-copy
  BASE64   ?= base64
  CFLAGS   += -DWL_PASTE='"$(WL_PASTE)"' -DWL_COPY='"$(WL_COPY)"' -DBASE64='"$(BASE64)"'
endif

all: $(TARGETS)

# Development build with sanitizers.
asan: CFLAGS += -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
asan: LDFLAGS += -fsanitize=address,undefined
asan: clean all

$(BUILD):
	mkdir -p $@

HEADERS := $(wildcard src/*.h)

# Rewritten on every build, but only touched when the version changes, so a new
# commit rebuilds proto.o and nothing else.
$(BUILD)/version.h: FORCE | $(BUILD)
	@printf '#define GRABKVM_VERSION "%s"\n#define GRABKVM_REV "%s"\n' '$(VERSION)' '$(GIT_REV)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(BUILD)/proto.o: $(BUILD)/version.h

$(BUILD)/%.o: src/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/%.o: src/%.m $(HEADERS) | $(BUILD)
	$(CC) $(filter-out -std=%,$(CFLAGS)) -fobjc-arc -c -o $@ $<

$(BUILD)/grabkvm-server: $(BUILD)/server_linux.o $(BUILD)/service.o $(BUILD)/proto.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/grabkvm-dump: $(BUILD)/dump.o $(BUILD)/proto.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/grabkvm-client: $(BUILD)/client_macos.o $(BUILD)/clipboard_macos.o $(BUILD)/service.o $(BUILD)/proto.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS) \
	  -framework ApplicationServices -framework AppKit -framework CoreFoundation

# Static analysis: cppcheck, the clang analyzer (scan-build), and GCC's
# -fanalyzer when the compiler is GCC. Fails on any finding.
analyze: $(BUILD)/version.h
	cppcheck --quiet --error-exitcode=1 --enable=warning,performance,portability \
	  --inline-suppr --language=c --std=c11 -U__cplusplus -UMONOCYPHER_CPP_NAMESPACE -Isrc -I$(BUILD) $(shell pkg-config --cflags monocypher) $(SRCS)
	$(MAKE) clean
	scan-build --status-bugs $(MAKE) all
	@if $(CC) --version | grep -q GCC; then \
	  for f in $(SRCS); do $(CC) $(CFLAGS) -fanalyzer -Werror -c -o /dev/null $$f || exit 1; done; \
	  echo "gcc -fanalyzer: clean"; fi

# The program must not call the allocator itself. (libc and the macOS
# frameworks still allocate internally; see README.)
ALLOC_FUNCS := malloc|calloc|realloc|reallocarray|free|strdup|strndup|aligned_alloc|posix_memalign|asprintf|vasprintf|getline|getdelim
check-alloc: all
	@if nm -u $(BUILD)/*.o | grep -E '(^| )_?($(ALLOC_FUNCS))$$'; then \
	  echo "check-alloc: allocator calls found (above)"; exit 1; fi
	@echo "check-alloc: no allocator calls in our objects"

# Style (see CLAUDE.md): clang-format for layout, clang-tidy for naming.
STYLE_FILES := $(wildcard src/*.c src/*.h src/*.m)
format:
	clang-format -i $(STYLE_FILES)

format-check:
	clang-format --dry-run --Werror $(STYLE_FILES)

lint: $(BUILD)/version.h
	clang-tidy --quiet $(SRCS) -- $(CFLAGS)

install: all
	mkdir -p $(DESTDIR)$(PREFIX)/bin
	cp $(TARGETS) $(DESTDIR)$(PREFIX)/bin/

clean:
	rm -rf $(BUILD)

FORCE:

.PHONY: FORCE all asan analyze check-alloc format format-check lint install clean
