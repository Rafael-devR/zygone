# Zygone build system
# Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

OUT := output
NPROC := $(shell nproc 2>/dev/null || echo 4)
# scripts/setup-debian.sh puts the SDK in /opt/android-sdk
ANDROID_HOME ?= $(firstword $(wildcard $(HOME)/Android/Sdk /opt/android-sdk))
NDK ?= $(lastword $(sort $(wildcard $(ANDROID_HOME)/ndk/*)))
NDK_BIN := $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin
MUSL_CC ?= $(firstword $(shell command -v aarch64-linux-musl-gcc) $(HOME)/toolchains/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc)
MUSL_CC32 ?= $(firstword $(shell command -v arm-linux-musleabihf-gcc) $(HOME)/toolchains/arm-linux-musleabihf-cross/bin/arm-linux-musleabihf-gcc)
# ZG_VERSION in zygone.h is the one place the version lives; `make bump` rewrites it
VERSION := $(shell sed -n 's/^\#define ZG_VERSION "\(.*\)"/\1/p' src/include/zygone.h)

# The commit the build came from, for `zygone help`, as Droidspaces has it. A fixed length, because
# git's default grows with the object count.
GIT_REV := $(or $(shell git rev-parse --short=12 HEAD 2>/dev/null),unknown)
# The help's "Built on" is __DATE__ and __TIME__, which the compilers take from SOURCE_DATE_EPOCH, in
# UTC, when it is set. The commit's time makes one commit always give the same file.
SOURCE_DATE_EPOCH ?= $(shell git log -1 --format=%ct 2>/dev/null)
ifneq ($(SOURCE_DATE_EPOCH),)
  export SOURCE_DATE_EPOCH
endif

WARN := -Wall -Wextra -Werror
CFLAGS ?= -O2 -g

# Where each part runs. host: this machine, for the tests. static64: the zygone program, the same
# file on the phone and in the guest. static32: the same for a phone whose kernel is 32-bit ARM.
# android64 and android32: the library app_process loads.
PLATFORMS := host static64 static32 android64 android32
CC_host := cc
CC_static64 := $(MUSL_CC)
CC_static32 := $(MUSL_CC32)
CC_android64 := $(NDK_BIN)/aarch64-linux-android30-clang
CC_android32 := $(NDK_BIN)/armv7a-linux-androideabi30-clang
TRIPLET_static64 := aarch64-linux-musl
TRIPLET_static32 := arm-linux-musleabihf
TRIPLET_android64 := aarch64-linux-android
TRIPLET_android32 := armv7a-linux-androideabi
AR_host := ar
AR_static64 := $(patsubst %gcc,%ar,$(MUSL_CC))
AR_static32 := $(patsubst %gcc,%ar,$(MUSL_CC32))
AR_android64 := $(NDK_BIN)/llvm-ar
AR_android32 := $(NDK_BIN)/llvm-ar
PIC_android64 := -fPIC
PIC_android32 := -fPIC
FLAGS_android64 = $(PIC_android64)
FLAGS_android32 = $(PIC_android32)
# What payload.c packs in
FLAGS_static64 = -DZG_JAR='"$(OUT)/zygone.jar"' -DZG_LIB64='"$(OUT)/android64/libzygone.so"' \
	-DZG_LIB32='"$(OUT)/android32/libzygone.so"'
# Both libraries here too: a 64-bit kernel runs this program as well, under a 64-bit Android
FLAGS_static32 = $(FLAGS_static64)

WAYLAND := external/wayland
WAYLAND_VERSION := $(shell sed -n "s/^\tversion: '\(.*\)',/\1/p" $(WAYLAND)/meson.build)
GEN := $(OUT)/gen
XDG_SHELL := external/wayland-protocols/stable/xdg-shell/xdg-shell.xml
DMABUF := external/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml
PRESENTATION := external/wayland-protocols/stable/presentation-time/presentation-time.xml
VIEWPORTER := external/wayland-protocols/stable/viewporter/viewporter.xml
SINGLE_PIXEL := external/wayland-protocols/staging/single-pixel-buffer/single-pixel-buffer-v1.xml
CONSTRAINTS := external/wayland-protocols/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
WAYLAND_XML := $(WAYLAND)/protocol/wayland.xml
GENERATED := $(addprefix $(GEN)/,config.h wayland-version.h wayland-protocol.c wayland-client-protocol.h \
	wayland-server-protocol.h xdg-shell-protocol.c xdg-shell-client-protocol.h xdg-shell-server-protocol.h \
	linux-dmabuf-protocol.c linux-dmabuf-client-protocol.h linux-dmabuf-server-protocol.h \
	presentation-time-protocol.c presentation-time-client-protocol.h presentation-time-server-protocol.h \
	viewporter-protocol.c viewporter-client-protocol.h viewporter-server-protocol.h \
	single-pixel-buffer-v1-protocol.c single-pixel-buffer-v1-client-protocol.h single-pixel-buffer-v1-server-protocol.h \
	pointer-constraints-unstable-v1-protocol.c pointer-constraints-unstable-v1-client-protocol.h \
	pointer-constraints-unstable-v1-server-protocol.h)

SERVER_SRCS := $(addprefix src/server/,server.c surface.c shell.c seat.c pointer.c touchpad.c keyboard.c output.c dmabuf.c kgsl.c direct.c presentation.c viewporter.c single_pixel.c constraints.c data.c settings.c draw.c menu.c osk.c render.c ring.c) src/clawd/splash.c
SERVER_LIB := $(addprefix $(WAYLAND)/src/,wayland-server.c wayland-shm.c event-loop.c connection.c \
	wayland-os.c wayland-util.c) $(GEN)/wayland-protocol.c $(GEN)/xdg-shell-protocol.c $(GEN)/linux-dmabuf-protocol.c $(GEN)/presentation-time-protocol.c \
	$(GEN)/viewporter-protocol.c $(GEN)/single-pixel-buffer-v1-protocol.c $(GEN)/pointer-constraints-unstable-v1-protocol.c
CLIENT_LIB := $(addprefix $(WAYLAND)/src/,wayland-client.c connection.c wayland-os.c wayland-util.c) \
	$(GEN)/wayland-protocol.c $(GEN)/xdg-shell-protocol.c $(GEN)/linux-dmabuf-protocol.c $(GEN)/presentation-time-protocol.c \
	$(GEN)/viewporter-protocol.c $(GEN)/single-pixel-buffer-v1-protocol.c $(GEN)/pointer-constraints-unstable-v1-protocol.c

.PHONY: all help check check-asan clean format bump
all: zygone

help:
	@echo "Zygone v$(VERSION)"
	@echo "make          build output/zygone, the one file for the phone"
	@echo "make armhf    build output/zygone-armhf, for a phone with a 32-bit ARM kernel"
	@echo "make module        both, as a Magisk/KernelSU zip, output/zygone-v$(VERSION)-COMMIT.zip"
	@echo "make host     build the tests for this machine"
	@echo "make check    build and run the tests"
	@echo "make check-asan   the same with the sanitizers"
	@echo "make format   clang-format over our sources"
	@echo "make bump NEW=x.y.z   set the version (zygone.h)"
	@echo "make clean"

# Generated sources

$(GEN)/config.h: src/include/wayland_config.h | $(GEN)/up
	cp $< $@
$(GEN)/wayland-version.h: $(WAYLAND)/src/wayland-version.h.in $(WAYLAND)/meson.build | $(GEN)/up
	sed -e 's/@WAYLAND_VERSION@/$(WAYLAND_VERSION)/' \
		-e 's/@WAYLAND_VERSION_MAJOR@/$(word 1,$(subst ., ,$(WAYLAND_VERSION)))/' \
		-e 's/@WAYLAND_VERSION_MINOR@/$(word 2,$(subst ., ,$(WAYLAND_VERSION)))/' \
		-e 's/@WAYLAND_VERSION_MICRO@/$(word 3,$(subst ., ,$(WAYLAND_VERSION)))/' $< > $@
$(GEN)/wayland-protocol.c: $(WAYLAND_XML) | $(GEN)/up
	wayland-scanner private-code $< $@
$(GEN)/wayland-%-protocol.h: $(WAYLAND_XML) | $(GEN)/up
	wayland-scanner $*-header $< $@
$(GEN)/xdg-shell-protocol.c: $(XDG_SHELL) | $(GEN)/up
	wayland-scanner private-code $< $@
$(GEN)/xdg-shell-%-protocol.h: $(XDG_SHELL) | $(GEN)/up
	wayland-scanner $*-header $< $@
$(GEN)/linux-dmabuf-protocol.c: $(DMABUF) | $(GEN)/up
	wayland-scanner private-code $< $@
$(GEN)/linux-dmabuf-%-protocol.h: $(DMABUF) | $(GEN)/up
	wayland-scanner $*-header $< $@
$(GEN)/presentation-time-protocol.c: $(PRESENTATION) | $(GEN)/up
	wayland-scanner private-code $< $@
$(GEN)/presentation-time-%-protocol.h: $(PRESENTATION) | $(GEN)/up
	wayland-scanner $*-header $< $@
$(GEN)/viewporter-protocol.c: $(VIEWPORTER) | $(GEN)/up
	wayland-scanner private-code $< $@
$(GEN)/viewporter-%-protocol.h: $(VIEWPORTER) | $(GEN)/up
	wayland-scanner $*-header $< $@
$(GEN)/single-pixel-buffer-v1-protocol.c: $(SINGLE_PIXEL) | $(GEN)/up
	wayland-scanner private-code $< $@
$(GEN)/single-pixel-buffer-v1-%-protocol.h: $(SINGLE_PIXEL) | $(GEN)/up
	wayland-scanner $*-header $< $@
$(GEN)/pointer-constraints-unstable-v1-protocol.c: $(CONSTRAINTS) | $(GEN)/up
	wayland-scanner private-code $< $@
$(GEN)/pointer-constraints-unstable-v1-%-protocol.h: $(CONSTRAINTS) | $(GEN)/up
	wayland-scanner $*-header $< $@
$(GEN)/up:
	mkdir -p $@

# libffi's own build system, once per platform. Its configure comes from autotools.

$(OUT)/libffi-src/configure:
	mkdir -p $(OUT)
	rm -rf $(OUT)/libffi-src
	cp -r external/libffi $(OUT)/libffi-src
	cd $(OUT)/libffi-src && rm -f .git && ./autogen.sh >/dev/null 2>&1

define platform
$(OUT)/$(1)/libffi.a: $(OUT)/libffi-src/configure
	rm -rf $(OUT)/$(1)/ffi && mkdir -p $(OUT)/$(1)/ffi
	cd $(OUT)/$(1)/ffi && $(CURDIR)/$(OUT)/libffi-src/configure $$(if $(TRIPLET_$(1)),--host=$(TRIPLET_$(1))) \
		--disable-shared --enable-static --disable-docs --disable-multi-os-directory \
		CC="$(CC_$(1))" AR="$(AR_$(1))" CFLAGS="-O2 $(PIC_$(1))" >configure.log 2>&1 || \
		{ tail -20 configure.log; false; }
	$(MAKE) -C $(OUT)/$(1)/ffi -j$(NPROC) libffi.la >$(OUT)/$(1)/ffi/make.log 2>&1 || \
		{ tail -20 $(OUT)/$(1)/ffi/make.log; false; }
	cp $(OUT)/$(1)/ffi/.libs/libffi.a $$@

# $(GEN)/up: wayland includes ../config.h
INC_$(1) := -I$(GEN) -I$(GEN)/up -I$(WAYLAND)/src -I$(OUT)/$(1)/ffi/include -Isrc/include

# Not ours, so no -Werror
$(OUT)/$(1)/ext/%.o: %.c $(GENERATED) $(OUT)/$(1)/libffi.a
	@mkdir -p $$(dir $$@)
	$(CC_$(1)) $(CFLAGS) $(FLAGS_$(1)) -DZG_WAYLAND_VERSION='"$(WAYLAND_VERSION)"' $$(INC_$(1)) -c $$< -o $$@

$(OUT)/$(1)/our/%.o: %.c $(GENERATED) $(OUT)/$(1)/libffi.a
	@mkdir -p $$(dir $$@)
	$(CC_$(1)) $(CFLAGS) $(WARN) $(FLAGS_$(1)) -MMD -MP -D_GNU_SOURCE -DZG_GIT_REV='"$(GIT_REV)"' $$(INC_$(1)) -c $$< -o $$@

-include $(shell find $(OUT)/$(1)/our -name '*.d' 2>/dev/null)
endef
$(foreach p,$(PLATFORMS),$(eval $(call platform,$(p))))

ext = $(patsubst %.c,$(OUT)/$(1)/ext/%.o,$(2))
our = $(patsubst %.c,$(OUT)/$(1)/our/%.o,$(2))

# The phone's side: the layer and the server, which app_process loads

BUILD_TOOLS := $(lastword $(sort $(wildcard $(ANDROID_HOME)/build-tools/*)))
ANDROID_JAR := $(ANDROID_HOME)/platforms/android-36/android.jar

$(OUT)/zygone.jar: $(wildcard java/zygone/*.java)
	rm -rf $(OUT)/classes && mkdir -p $(OUT)/classes
	javac -source 8 -target 8 -Xlint:-options -cp $(ANDROID_JAR) -d $(OUT)/classes $^
	$(BUILD_TOOLS)/d8 --release --min-api 29 --lib $(ANDROID_JAR) --output $@ $(OUT)/classes/zygone/*.class

define android_lib
$(OUT)/$(1)/libzygone.so: $(call our,$(1),$(SERVER_SRCS) src/server/android.c src/server/layer.c src/server/speaker.c src/server/mic.c) $(call ext,$(1),$(SERVER_LIB))
	$(CC_$(1)) $(CFLAGS) -shared $$^ $(OUT)/$(1)/libffi.a -landroid -lnativewindow -lEGL -lGLESv2 -laaudio -llog -lm -Wl,--no-undefined -o $$@
	$(NDK_BIN)/llvm-strip $$@
endef
$(foreach p,android64 android32,$(eval $(call android_lib,$(p))))

.PHONY: android
android: $(OUT)/zygone.jar $(OUT)/android64/libzygone.so $(OUT)/android32/libzygone.so

# The zygone program, with the phone's side packed into it

ZYGONE_SRCS := src/main.c src/cli/check.c src/cli/options.c src/core/proc.c src/core/payload.c src/target/target.c \
	src/android/screen.c src/android/takeover.c src/android/floor.c src/input/input.c src/session/session.c src/clawd/clawd.c src/clawd/splash.c

# A change of flags is not tracked, so a stamp that is written only when the commit changes makes
# main.o, the one that prints GIT_REV, build again
$(OUT)/git-rev: FORCE
	@mkdir -p $(OUT) && echo $(GIT_REV) | cmp -s - $@ || echo $(GIT_REV) > $@
FORCE:

define zygone
$(call our,$(1),src/main.c): $(OUT)/git-rev
$(call our,$(1),src/core/payload.c): $(OUT)/zygone.jar $(OUT)/android64/libzygone.so $(OUT)/android32/libzygone.so
$(2): $(call our,$(1),$(ZYGONE_SRCS)) $(call ext,$(1),$(CLIENT_LIB))
	$(CC_$(1)) $(CFLAGS) -static $$^ $(OUT)/$(1)/libffi.a -lm -o $$@
	$(patsubst %gcc,%strip,$(CC_$(1))) $$@
endef
$(eval $(call zygone,static64,$(OUT)/zygone))
$(eval $(call zygone,static32,$(OUT)/zygone-armhf))

.PHONY: zygone armhf module FORCE
zygone: $(OUT)/zygone
armhf: $(OUT)/zygone-armhf

# A Magisk and KernelSU module with both programs: customize.sh keeps the one
# the kernel runs. Unzipped, either is the program for a phone without one.
VERSION_CODE := $(shell echo $(VERSION) | awk -F. '{print $$1 * 10000 + $$2 * 100 + $$3}')
MODULE := zygone-v$(VERSION)-$(shell git rev-parse --short HEAD).zip
module: zygone armhf
	rm -rf $(OUT)/module && mkdir -p $(OUT)/module/bin
	cp $(OUT)/zygone $(OUT)/zygone-armhf $(OUT)/module/bin/
	cp module/module.prop module/customize.sh module/uninstall.sh $(OUT)/module/
	sed -i 's/^version=.*/version=v$(VERSION)/; s/^versionCode=.*/versionCode=$(VERSION_CODE)/' $(OUT)/module/module.prop
	rm -f $(OUT)/$(MODULE) && cd $(OUT)/module && zip -qr9 ../$(MODULE) .

# Tests, on this machine

$(OUT)/host/fake-panel: $(call our,host,$(SERVER_SRCS) tests/fake_panel.c) $(call ext,host,$(SERVER_LIB))
	$(CC_host) $(CFLAGS) $^ $(OUT)/host/libffi.a -pthread -lm -o $@
$(OUT)/host/clawd: $(call our,host,src/clawd/clawd.c src/clawd/splash.c tests/clawd_main.c) $(call ext,host,$(CLIENT_LIB))
	$(CC_host) $(CFLAGS) $^ $(OUT)/host/libffi.a -pthread -lm -o $@

$(OUT)/host/hostile: $(call our,host,tests/hostile.c) $(call ext,host,$(CLIENT_LIB))
	$(CC_host) $(CFLAGS) $^ $(OUT)/host/libffi.a -pthread -lm -o $@

$(OUT)/host/scaled: $(call our,host,tests/scaled.c) $(call ext,host,$(CLIENT_LIB))
	$(CC_host) $(CFLAGS) $^ $(OUT)/host/libffi.a -pthread -lm -o $@

$(OUT)/host/clipboard: $(call our,host,tests/clipboard.c) $(call ext,host,$(CLIENT_LIB))
	$(CC_host) $(CFLAGS) $^ $(OUT)/host/libffi.a -pthread -lm -o $@

$(OUT)/host/floor: $(call our,host,src/android/floor.c tests/floor.c)
	$(CC_host) $(CFLAGS) $^ -o $@

$(OUT)/host/glyphs: $(call our,host,src/clawd/splash.c tests/glyphs.c)
	$(CC_host) $(CFLAGS) $^ -lm -o $@

.PHONY: host
host: $(addprefix $(OUT)/host/,fake-panel clawd hostile scaled clipboard floor glyphs)

# For a phone, never released: a client whose picture is in a dma-heap's memory
$(OUT)/phone/heap-client: $(call our,static64,tests/heap_client.c) $(call ext,static64,$(CLIENT_LIB))
	@mkdir -p $(dir $@)
	$(CC_static64) $(CFLAGS) -static $^ $(OUT)/static64/libffi.a -o $@

.PHONY: phone-tests
phone-tests: $(OUT)/phone/heap-client

check: host
	tests/run.sh $(OUT)/host

# The same with ASan and UBSan. Slower, and it finds what merely looks fine.
check-asan:
	$(MAKE) check OUT=$(OUT)/asan CFLAGS="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"

bump:
	@echo "$(NEW)" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$$' || { echo "Usage: make bump NEW=x.y.z"; exit 1; }
	@sed -i 's/define ZG_VERSION ".*"/define ZG_VERSION "$(NEW)"/' src/include/zygone.h
	@echo "[+] Version $(VERSION) -> $(NEW). Commit zygone.h, then tag v$(NEW) to release."

format:
	clang-format -i $(shell find src tests -name '*.c' -o -name '*.h' | grep -vE 'wayland_config|cantarell')

clean:
	rm -rf $(OUT)
