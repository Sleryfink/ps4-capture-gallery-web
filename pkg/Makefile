# PS4 Capture Gallery Web — PKG installer app (OpenOrbis, macOS).
#
#   make        build SLER00001-ps4-gallery-web-installer.pkg into ../payload/
#   make clean  remove build artifacts
#
# Resolves the toolchain from: $OO_PS4_TOOLCHAIN, else
# ../.toolchains/oo/OpenOrbis/PS4Toolchain (see docs/build.md).

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
CDIR := macos
else
CDIR := linux
endif

OO ?= $(OO_PS4_TOOLCHAIN)
ifeq ($(OO),)
OO := $(CURDIR)/../.toolchains/oo/OpenOrbis/PS4Toolchain
endif
export OO_PS4_TOOLCHAIN := $(OO)

CC      := /opt/homebrew/opt/llvm@21/bin/clang
LD      := /opt/homebrew/opt/llvm@21/bin/ld.lld
CREATOR := $(OO)/bin/$(CDIR)/create-gp4
FSELF   := $(OO)/bin/$(CDIR)/create-fself$(if $(filter Darwin,$(UNAME_S)),-macos)
PKGTOOL := $(OO)/bin/$(CDIR)/PkgTool.Core

TITLE_ID    := SLER00001
CONTENT_ID  := IV0000-$(TITLE_ID)_00-SLERINSTALLER000
TITLE       := PS4 Capture Gallery Web Installer
VERSION     ?= 1.20
APP_VERSION ?= 2.7.0

LIBS    := -lc -lkernel -lSceNet -lSceSsl -lSceHttp -lSceSysmodule \
           -lSceCommonDialog -lSceMsgDialog -lSceSystemService
CFLAGS  := --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -O2 -Wall -Wextra \
           -Wno-unused-parameter -isysroot $(OO) -isystem $(OO)/include \
           -DAPP_VERSION='"$(APP_VERSION)"'
LDFLAGS := -m elf_x86_64 -pie --script $(OO)/link.x --eh-frame-hdr -L$(OO)/lib $(LIBS) $(OO)/lib/crt1.o

BUILD := build
OUT   := ../payload/SLER00001-ps4-gallery-web-installer.pkg

.PHONY: all clean
all: $(OUT)

$(BUILD)/launcher.o: launcher.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/launcher.elf: $(BUILD)/launcher.o
	$(LD) $(BUILD)/launcher.o -o $@ $(LDFLAGS)

# The payload .bin built into this PKG as the offline fallback copy
# (installed to /data/payloads when GitHub is unreachable). Build it
# via the top-level Makefile if it is missing.
../payload/ps4-gallery.bin:
	$(MAKE) -C .. bin

$(BUILD)/pkg/eboot.bin: $(BUILD)/launcher.elf ../payload/ps4-gallery.bin
	@mkdir -p $(BUILD)/pkg/sce_sys/about $(BUILD)/pkg/sce_module
	$(FSELF) -in=$(BUILD)/launcher.elf -out=$(BUILD)/pkg/launcher.oelf --eboot $@ --paid 0x3800000000000011
	rm -f $(BUILD)/pkg/launcher.oelf
	cp sce_sys/icon0.png $(BUILD)/pkg/sce_sys/icon0.png
	cp ../payload/ps4-gallery.bin $(BUILD)/pkg/ps4-gallery.bin
	cp $(OO)/samples/hello_world/sce_sys/about/right.sprx $(BUILD)/pkg/sce_sys/about/right.sprx
	cp $(OO)/samples/net_http/sce_module/libc.prx $(OO)/samples/net_http/sce_module/libSceFios2.prx $(BUILD)/pkg/sce_module/

$(BUILD)/pkg/sce_sys/param.sfo: Makefile
	@mkdir -p $(dir $@)
	$(PKGTOOL) sfo_new $@
	$(PKGTOOL) sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1
	$(PKGTOOL) sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value '$(VERSION)'
	$(PKGTOOL) sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 32 # 0x20: common-dialog button layout follows system setting (fixes JP layout on EU consoles)
	$(PKGTOOL) sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value 'gd'
	$(PKGTOOL) sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)'
	$(PKGTOOL) sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
	$(PKGTOOL) sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 0
	$(PKGTOOL) sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value '$(TITLE)'
	$(PKGTOOL) sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)'
	$(PKGTOOL) sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value '$(VERSION)'

$(OUT): $(BUILD)/pkg/eboot.bin $(BUILD)/pkg/sce_sys/param.sfo
	@mkdir -p ../payload
	cd $(BUILD)/pkg && $(CREATOR) -out pkg.gp4 --content-id=$(CONTENT_ID) \
		--files "eboot.bin ps4-gallery.bin sce_sys/param.sfo sce_sys/icon0.png sce_sys/about/right.sprx sce_module/libc.prx sce_module/libSceFios2.prx"
	cd $(BUILD)/pkg && $(PKGTOOL) pkg_build pkg.gp4 .
	mv $(BUILD)/pkg/$(CONTENT_ID).pkg $@
	@echo "Built $@"

clean:
	rm -rf $(BUILD) $(OUT) pkg.gp4
