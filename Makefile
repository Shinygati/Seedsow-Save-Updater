TARGET := seedsow-save-injector
SOURCES := source
BUILD := build
include $(DEVKITPRO)/libounce/switch2_rules
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIE
ELF2NRO := $(DEVKITPRO)/tools/bin/elf2nro
NACPTOOL := $(DEVKITPRO)/tools/bin/nacptool

APP_TITLE := Seedsow Save Updater
APP_AUTHOR := Shinygati
APP_VERSION := 1.0.0

INCLUDE := $(PORTLIBS)/include
LIBDIRS := $(PORTLIBS)/lib
LIBS := -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lounce -lm

export OUTPUT := $(CURDIR)/$(TARGET)
export TOPDIR := $(CURDIR)
export APP_TITLE APP_AUTHOR APP_VERSION
export LIBPATHS := -L$(PORTLIBS)/lib -L$(LIBNX)/lib
export INCLUDE := -I$(PORTLIBS)/include -I$(LIBNX)/include
export CFLAGS := -g -Wall -O2 -D__SWITCH__ -D__SWITCH2__ -ffunction-sections -fdata-sections $(ARCH) $(INCLUDE)
export LDFLAGS := $(ARCH) -specs=$(LIBNX)/switch.specs -Wl,--gc-sections

SFILES :=
CFILES := $(SOURCES)/main.c $(SOURCES)/gui.c $(SOURCES)/cache.c $(SOURCES)/installed.c
OFILES := $(patsubst $(SOURCES)/%.c,$(BUILD)/%.o,$(CFILES))

.PHONY: all clean
all: $(TARGET).nro

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/%.o: $(SOURCES)/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET).elf: $(OFILES)
	$(CC) $(LDFLAGS) $(OFILES) $(LIBPATHS) $(LIBS) -o $@

$(TARGET).nro: $(TARGET).elf $(TARGET).nacp
	$(ELF2NRO) $< $@ --nacp=$(TARGET).nacp --icon=icon.jpg

$(TARGET).nacp:
	$(NACPTOOL) --create "$(APP_TITLE)" "$(APP_AUTHOR)" "$(APP_VERSION)" $@

clean:
	rm -rf $(BUILD) $(TARGET).elf $(TARGET).nro $(TARGET).nacp
