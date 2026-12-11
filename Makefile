CC      ?= clang
CFLAGS  ?= -O2 -Wall -Wextra -Werror
ARCH    := -arch x86_64 -mmacosx-version-min=11.0
LIBS    := -framework IOKit -framework CoreFoundation

BIN := build/mac-turbo-thermostatd
MENU := build/mac-turbo-thermostat-menu
SWIFTC ?= swiftc

all: $(BIN) $(MENU)

$(BIN): src/mac-turbo-thermostatd.c src/smc.c src/smc.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(ARCH) -o $@ src/mac-turbo-thermostatd.c src/smc.c $(LIBS)
	codesign --force --sign - $@

# Menu bar icon (read-only; shows what the daemon is doing).
$(MENU): src/menu/main.swift
	@mkdir -p build
	$(SWIFTC) -O -swift-version 5 -target x86_64-apple-macos11.0 -o $@ src/menu/main.swift
	codesign --force --sign - $@

install: $(BIN) $(MENU)
	sudo ./scripts/install.sh

uninstall:
	sudo ./scripts/uninstall.sh

status:
	./scripts/status.sh

build/sim: tests/sim.c src/mac-turbo-thermostatd.c
	@mkdir -p build
	$(CC) $(CFLAGS) -Wno-unused-function $(ARCH) -o $@ tests/sim.c src/smc.c $(LIBS)

test: build/sim $(BIN)
	./build/sim
	./tests/config_test.sh $(BIN)

clean:
	rm -rf build

.PHONY: all install uninstall status test clean
