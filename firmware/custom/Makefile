FX3_INSTALL_PATH ?= $(HOME)/opt/fx3-sdk
TEST_ROLLBACK    ?= 1
FX3FWROOT        := $(FX3_INSTALL_PATH)/firmware
FX3INC           := $(FX3FWROOT)/u3p_firmware/inc
FX3LIB           := $(FX3FWROOT)/u3p_firmware/lib/fx3_release
ELF2IMG          := $(FX3_INSTALL_PATH)/util/elf2img/elf2img

CC      := arm-none-eabi-gcc
SIZE    := arm-none-eabi-size

CFLAGS  := -mcpu=arm926ej-s -mthumb-interwork -O2 -Wall -Wextra \
           -ffunction-sections -fdata-sections -DCYU3P_FX3=1 -D__CYU3P_TX__=1 \
           -DTEST_ROLLBACK=$(TEST_ROLLBACK) \
           -I. -I$(FX3INC)

# --undefined keeps SpiFlashEraseSlot/WriteStreamWord linked although nothing calls them any more:
# spi_flash.c must stay identical to the Gate A reference (spec 2026-12-01-resident-fw §5.1).
LDFLAGS := -mcpu=arm926ej-s -mthumb-interwork -nostartfiles \
           -T $(FX3FWROOT)/common/fx3_512k.ld \
           -Wl,--gc-sections -Wl,--entry,CyU3PFirmwareEntry \
           -Wl,--undefined=SpiFlashEraseSlot -Wl,--undefined=SpiFlashWriteStreamWord \
           -Wl,--no-wchar-size-warning -Wl,-Map,build/lmc1_fw.map

SRCS    := main.c sensor_mt9v024.c spi_flash.c spi_flash_fast.c usb_desc.c \
           $(FX3FWROOT)/common/cyfxtx.c
ASMS    := $(FX3FWROOT)/common/cyfx_gcc_startup.S

OBJS    := $(patsubst %.c,build/%.o,$(notdir $(SRCS))) \
           $(patsubst %.S,build/%.o,$(notdir $(ASMS)))

LIBS    := $(FX3LIB)/cyu3lpp.a $(FX3LIB)/cyfxapi.a $(FX3LIB)/cyu3threadx.a

.PHONY: all clean

all: build/lmc1_fw.img

build:
	mkdir -p build

build/%.o: %.c | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/cyfxtx.o: $(FX3FWROOT)/common/cyfxtx.c | build
	$(CC) $(CFLAGS) -Wno-unused-parameter -c -o $@ $<

build/cyfx_gcc_startup.o: $(FX3FWROOT)/common/cyfx_gcc_startup.S | build
	$(CC) -mcpu=arm926ej-s -mthumb-interwork -c -o $@ $<

build/lmc1_fw.elf: $(OBJS)
	$(CC) $(OBJS) -Wl,--start-group $(LIBS) -lc -lgcc -Wl,--end-group $(LDFLAGS) -o $@
	$(SIZE) $@

build/lmc1_fw.img: build/lmc1_fw.elf
	$(ELF2IMG) -i $< -o $@ -v

clean:
	rm -rf build
