# Run inside the dev shell (direnv loads it automatically, or `nix develop`).
# On Linux this builds the server; on macOS the client. grabkvm-dump builds on both.

UNAME   := $(shell uname -s)
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wshadow -D_DEFAULT_SOURCE $(shell pkg-config --cflags monocypher)
LDLIBS  += $(shell pkg-config --libs monocypher)
BUILD   := build

ifeq ($(UNAME),Darwin)
  TARGETS := $(BUILD)/grabkvm-client $(BUILD)/grabkvm-dump
  CFLAGS  += -D_DARWIN_C_SOURCE
else
  TARGETS := $(BUILD)/grabkvm-server $(BUILD)/grabkvm-dump
endif

all: $(TARGETS)

# Development build with sanitizers.
asan: CFLAGS += -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
asan: LDFLAGS += -fsanitize=address,undefined
asan: clean all

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c src/proto.h | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/%.o: src/%.m | $(BUILD)
	$(CC) $(filter-out -std=%,$(CFLAGS)) -fobjc-arc -c -o $@ $<

$(BUILD)/grabkvm-server: $(BUILD)/server_linux.o $(BUILD)/proto.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/grabkvm-dump: $(BUILD)/dump.o $(BUILD)/proto.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/grabkvm-client: $(BUILD)/client_macos.o $(BUILD)/clipboard_macos.o $(BUILD)/proto.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS) \
	  -framework ApplicationServices -framework AppKit -framework CoreFoundation

clean:
	rm -rf $(BUILD)

.PHONY: all asan clean
