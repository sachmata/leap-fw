# OpenLMC1 RAM-only test loader (f182:0b00), built on the FX3 SDK boot library.
FX3_INSTALL_PATH ?= $(HOME)/opt/fx3-sdk
BOOTFW           := $(FX3_INSTALL_PATH)/firmware/boot_fw
ELF2IMG          := $(FX3_INSTALL_PATH)/util/elf2img/elf2img

CC      := arm-none-eabi-gcc
SIZE    := arm-none-eabi-size

CFLAGS  := -mcpu=arm926ej-s -marm -O2 -Wall -Wextra -ffunction-sections -fdata-sections \
           -fno-builtin -I. -I../common -I$(BOOTFW)/include
LDFLAGS := -mcpu=arm926ej-s -nostartfiles -nostdlib -T loader.ld -Wl,--gc-sections \
           -Wl,--no-wchar-size-warning -Wl,-Map,build/loader.map

OBJS    := build/loader.o build/loader_desc.o build/cyfx_gcc_startup.o

.PHONY: all clean

all: build/loader.img

build:
	mkdir -p build

build/%.o: %.c ../common/ram_window.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/cyfx_gcc_startup.o: $(BOOTFW)/src/cyfx_gcc_startup.S | build
	$(CC) -mcpu=arm926ej-s -c -o $@ $<

build/loader.elf: $(OBJS) loader.ld
	$(CC) $(OBJS) $(BOOTFW)/lib/cyfx3_boot.a -lgcc $(LDFLAGS) -o $@
	$(SIZE) $@

build/loader.img: build/loader.elf
	$(ELF2IMG) -i $< -o $@ -v

clean:
	rm -rf build
