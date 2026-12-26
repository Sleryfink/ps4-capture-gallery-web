# PS4 Capture Gallery Web — build.
#
#   make ps4        payload/ps4-gallery.elf       (port 8880, for the console)
#   make ps4-test   payload/ps4-gallery-test.elf  (port 7779, smoke test)
#   make page       regenerate src/gallery_page.h from webroot/index.html
#   make host       desktop test binary (port 18880, reads ./fixtures/)
#   make sdk        download ps4-payload-dev SDK v0.9 into .sdk/ (gitignored)
#   make release     build payload + SHA256SUMS.txt for the elf-v* GitHub Release
#   make clean
#
# Requires: LLVM (brew install llvm@21; LLVM_CONFIG env or found in PATH),
# xxd, ffmpeg (host fixtures only).

PS4_PAYLOAD_SDK ?= $(CURDIR)/.sdk/ps4-payload-sdk
LLVM_CONFIG     ?= $(shell command -v llvm-config || echo /opt/homebrew/opt/llvm@21/bin/llvm-config)
PORT_TEST       ?= 7779
PORT_MAIN       ?= 8880
GALLERY_VERSION ?= 1.0.0

SDK_ZIP_URL := https://github.com/ps4-payload-dev/sdk/releases/download/v0.9/ps4-payload-sdk.zip

.PHONY: all ps4 ps4-test page host sdk release pkg clean

all: ps4

sdk:
	mkdir -p .sdk
	curl -fL -o .sdk/sdk.zip "$(SDK_ZIP_URL)"
	unzip -q -o .sdk/sdk.zip -d .sdk
	rm -f .sdk/sdk.zip

page: src/gallery_page.h

src/gallery_page.h: webroot/index.html
	xxd -i webroot/index.html > src/gallery_page.h.tmp
	sed 's/webroot_index/gallery_page/g; s/gallery_page_html/gallery_page/g' src/gallery_page.h.tmp > src/gallery_page.h
	rm -f src/gallery_page.h.tmp

ps4: payload/ps4-gallery.elf

payload/ps4-gallery.elf: src/main.c src/gallery_page.h
	mkdir -p payload
	PS4_PAYLOAD_SDK=$(PS4_PAYLOAD_SDK) LLVM_CONFIG=$(LLVM_CONFIG) \
	$(PS4_PAYLOAD_SDK)/bin/orbis-clang -Wall -Wextra -O2 -DGALLERY_PORT=$(PORT_MAIN) \
		-DGALLERY_VERSION='"$(GALLERY_VERSION)"' src/main.c -o $@

ps4-test: payload/ps4-gallery-test.elf

payload/ps4-gallery-test.elf: src/main.c src/gallery_page.h
	mkdir -p payload
	PS4_PAYLOAD_SDK=$(PS4_PAYLOAD_SDK) LLVM_CONFIG=$(LLVM_CONFIG) \
	$(PS4_PAYLOAD_SDK)/bin/orbis-clang -Wall -Wextra -O2 -DGALLERY_PORT=$(PORT_TEST) \
		-DGALLERY_VERSION='"$(GALLERY_VERSION)"' src/main.c -o $@

host: /tmp/gallery_host

/tmp/gallery_host: src/main.c src/gallery_page.h fixtures
	/usr/bin/clang -Wall -Wextra -DHOST_TEST -DGALLERY_PORT=18880 \
		-DPS4_FS_PREFIX='"$(CURDIR)/fixtures"' src/main.c -I src -o $@ -lpthread

fixtures:
	mkdir -p fixtures/user/av_contents/photo/NPXS20001/CUSA00001/aaa \
	         fixtures/user/av_contents/video/NPXS20001/CUSA00001/aaa \
	         fixtures/user/av_contents/thumbnails/photo/NPXS20001/CUSA00001/aaa \
	         fixtures/user/av_contents/thumbnails/video/NPXS20001/CUSA00001/aaa
	ffmpeg -y -loglevel error -f lavfi -i testsrc=size=320x180:rate=10:duration=2 \
		-c:v libx264 -pix_fmt yuv420p fixtures/user/av_contents/video/NPXS20001/CUSA00001/aaa/20260101_120000_00000001.mp4
	ffmpeg -y -loglevel error -f lavfi -i testsrc=size=320x180:rate=1:duration=0.1 -frames:v 1 \
		fixtures/user/av_contents/photo/NPXS20001/CUSA00001/aaa/20260101_120001_00000002.jpg
	ffmpeg -y -loglevel error -f lavfi -i testsrc=size=160x90:rate=1:duration=0.1 -frames:v 1 \
		fixtures/user/av_contents/thumbnails/photo/NPXS20001/CUSA00001/aaa/20260101_120001_00000002.jpg.jpg
	ffmpeg -y -loglevel error -f lavfi -i testsrc=size=160x90:rate=1:duration=0.1 -frames:v 1 \
		fixtures/user/av_contents/thumbnails/video/NPXS20001/CUSA00001/aaa/20260101_120000_00000001.mp4.jpg

release: ps4
	python3 -c "import hashlib,pathlib; d=pathlib.Path('payload/ps4-gallery.elf').read_bytes(); pathlib.Path('SHA256SUMS.txt').write_text(hashlib.sha256(d).hexdigest()+'  ps4-gallery.elf\n')"
	@echo "Release assets ready: payload/ps4-gallery.elf + SHA256SUMS.txt (upload both to the elf-v* GitHub Release)"

pkg:
	$(MAKE) -C pkg

clean:
	rm -f payload/ps4-gallery.elf payload/ps4-gallery-test.elf /tmp/gallery_host
