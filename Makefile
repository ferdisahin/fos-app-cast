# Builds inside a container of Debian sid for arm64, see Dockerfile. The headers of FOS TV: https://github.com/ferdisahin/fos-tv
SDK ?= ../fos-tv/sdk
UXPLAY ?= ../UxPlay
CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror
OUT ?= build

all: $(OUT)/fos-screen $(OUT)/fos-miracast $(OUT)/libgstfos.so $(OUT)/uxplay

$(OUT)/fos-screen: main.c cast.h $(SDK)/fos_screen.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -std=gnu11 -I$(SDK) -o $@ main.c $$(pkg-config --cflags --libs gstreamer-app-1.0 gstreamer-video-1.0)

$(OUT)/fos-miracast: miracast.c
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -std=gnu11 -o $@ miracast.c $$(pkg-config --cflags --libs gstreamer-1.0)

$(OUT)/libgstfos.so: audio.c video.c cast.h $(SDK)/fos_screen.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -std=gnu11 -I$(SDK) -shared -fPIC -o $@ audio.c video.c $$(pkg-config --cflags --libs gstreamer-audio-1.0 gstreamer-video-1.0 gstreamer-allocators-1.0)

# UxPlay is used as it is. The version is in UXPLAY_VERSION.
$(OUT)/uxplay:
	mkdir -p $(OUT)/tree
	cd $(OUT)/tree && cmake -DNO_X11_DEPS=ON -DCMAKE_BUILD_TYPE=Release $(abspath $(UXPLAY)) && $(MAKE)
	cp $(OUT)/tree/uxplay $@

# Everything in one file that is read without unpacking it.
$(OUT)/system.img: all bundle.py
	rm -rf /tmp/system
	python3 -I bundle.py /tmp/system $(OUT)/fos-screen $(OUT)/uxplay $(OUT)/fos-miracast $(OUT)/libgstfos.so
	mksquashfs /tmp/system $@ -comp zstd -Xcompression-level 19 -b 256K -all-root -noappend -quiet -no-progress

# The same for kernels without zstd, such as those of test machines.
$(OUT)/test.img: all bundle.py
	rm -rf /tmp/system
	python3 -I bundle.py /tmp/system $(OUT)/fos-screen $(OUT)/uxplay $(OUT)/fos-miracast $(OUT)/libgstfos.so
	mksquashfs /tmp/system $@ -comp gzip -Xcompression-level 1 -b 256K -all-root -noappend -quiet -no-progress

clean:
	rm -rf $(OUT)

.PHONY: all clean
