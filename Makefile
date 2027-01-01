ifeq ($(OS),Windows_NT)
$(error Build must run inside Linux/WSL2/Docker or GitHub Actions)
endif

SDK_ROOT ?= ../snowsky_disc_third_party_application
CROSS := $(SDK_ROOT)/toolchain/bin/mips-linux-gnu-
CC := $(CROSS)gcc
GO ?= go
VERSION := 0.2.0

THIRD := $(SDK_ROOT)/third_party
LV := $(THIRD)/lvgl
FT := $(THIRD)/freetype
DR := $(THIRD)/lv_drivers
TINYALSA := $(THIRD)/tinyalsa
FIIO_DEC := $(THIRD)/fiio_decoder

CPPFLAGS := -I$(SDK_ROOT)/include -I$(LV)/include -I$(LV)/include/lvgl/src \
    -I$(FT)/include/freetype2 -I$(DR) -I$(DR)/display -I$(DR)/indev \
    -I$(TINYALSA)/include/tinyalsa -I$(FIIO_DEC)/include -Isrc \
    -DBITDISC_VERSION='"$(VERSION)"' -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 \
    -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE \
    -DMAKE_SCREEN_RESOLUTION=2 -DMAKE_FBIO_WAITFORVSYNC -DLV_MAKE_BY_MIPS

CFLAGS := -O2 -Wall -Wextra -Werror -pthread -MMD -MP -ffunction-sections -fdata-sections
LDFLAGS := -no-pie -Wl,--dynamic-linker=/lib/ld-linux-mipsn8.so.1,--gc-sections,-rpath,'$$ORIGIN'

DISC_HW_LIB := $(SDK_ROOT)/lib/libdisc_hw.so.1
TINYALSA_LIB := $(TINYALSA)/lib/libtinyalsa.so
LIBS := $(LV)/lib/liblvgl.a $(FT)/lib/libfreetype.a $(DISC_HW_LIB) $(TINYALSA_LIB)
LDLIBS := -pthread -lm -ldl

OBJS := build/main.o build/ui.o build/rk_draw.o build/fonts_data.o build/player.o build/audio_out.o \
        build/backend.o build/wifi.o build/process.o build/screen_control.o \
        build/fbdev.o build/evdev.o

DEST := build/tfcard/apps/bitdisc
GOENV := CGO_ENABLED=0 GOOS=linux GOARCH=mipsle GOMIPS=softfloat

.PHONY: all ui backend test check package clean

all: ui backend
ui: build/bitdisc

build:
	mkdir -p $@

build/%.o: src/%.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/fonts_data.o: src/fonts_data.S $(wildcard assets/fonts/*) | build
	$(CC) -c $< -o $@

build/fbdev.o: $(DR)/display/fbdev.c | build
	$(CC) $(CPPFLAGS) $(filter-out -Wextra -Werror,$(CFLAGS)) -c $< -o $@

build/evdev.o: $(DR)/indev/evdev.c | build
	$(CC) $(CPPFLAGS) $(filter-out -Wextra -Werror,$(CFLAGS)) -c $< -o $@

build/bitdisc: $(OBJS) $(LIBS) Makefile
	$(CC) $(LDFLAGS) $(OBJS) $(LIBS) $(LDLIBS) -o $@
	$(CROSS)strip --strip-unneeded $@

backend: | build
	cd backend && $(GOENV) $(GO) build -buildvcs=false -trimpath -ldflags="-s -w" -o ../build/bitdisc-backend .

check:
	sh -n wifi.sh
	@if LC_ALL=C grep -q "$$(printf '\r')" wifi.sh; then echo "wifi.sh must use LF"; exit 1; fi

test: check
	cd backend && $(GO) test -v ./...

package: all check
	mkdir -p $(DEST)
	install -m 0755 build/bitdisc build/bitdisc-backend $(DEST)/
	install -m 0755 $(DISC_HW_LIB) $(DEST)/libdisc_hw.so.1
	install -m 0644 app.json config.json icon.png wifi.sh $(DEST)/
	@if [ -f /etc/ssl/certs/ca-certificates.crt ]; then \
		install -m 0644 /etc/ssl/certs/ca-certificates.crt $(DEST)/cacert.pem; \
	fi

clean:
	rm -rf build

-include $(OBJS:.o=.d)
