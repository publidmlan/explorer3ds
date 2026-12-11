#---------------------------------------------------------------------------------
# Explorer3DS - homebrew para recibir archivos y explorar la SD por WiFi
#
# Makefile de una sola pasada: funciona aunque la ruta del proyecto tenga
# espacios (los Makefiles tipicos de devkitPro usan VPATH recursivo y fallan).
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Configura DEVKITPRO (ruta a devkitPro). https://devkitpro.org/wiki/Getting_Started/devkitARM")
endif
ifeq ($(strip $(DEVKITARM)),)
$(error "Configura DEVKITARM (ruta a devkitARM).")
endif

TOPDIR   ?= $(CURDIR)
CTRULIB  ?= $(DEVKITPRO)/libctru

export PATH := $(DEVKITPRO)/tools/bin:$(DEVKITPRO)/portlibs/3ds/bin:$(DEVKITARM)/bin:$(PATH)

CC   := $(DEVKITARM)/bin/arm-none-eabi-gcc
CXX  := $(DEVKITARM)/bin/arm-none-eabi-g++
LD   := $(CC)
NM   := $(DEVKITARM)/bin/arm-none-eabi-nm

#---------------------------------------------------------------------------------
# Configuracion de la aplicacion
#---------------------------------------------------------------------------------
TARGET          := Explorer3DS
BUILD           := build
SOURCES         := source

APP_TITLE       := Explorer3DS - Archivos y SD
APP_DESCRIPTION := Recibe archivos y explora la SD desde el PC por WiFi
APP_AUTHOR      := dmlan

ARCH    := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

CFLAGS  := -g -Wall -Wextra -O2 -mword-relocations -ffunction-sections \
           $(ARCH) -D__3DS__ -I"$(CTRULIB)/include" \
           -I"$(DEVKITPRO)/portlibs/3ds/include" -I"$(CURDIR)/include"

CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++11
LDFLAGS  := -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(TARGET).map
LIBS     := -lctru -lminizip -lz -lm

ROMFS_FILES := $(wildcard romfs/*)
OBJS        := $(patsubst $(SOURCES)/%.c,$(BUILD)/%.o,$(wildcard $(SOURCES)/*.c))

.PHONY: all clean

all: $(TARGET).3dsx $(TARGET).smdh

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/%.o: $(SOURCES)/%.c | $(BUILD)
	@echo compiling $<
	@$(CC) $(CFLAGS) -c $< -o $@

$(TARGET).elf: $(OBJS)
	@echo linking $@
	@$(LD) $(LDFLAGS) $(OBJS) -L"$(CTRULIB)/lib" \
	   -L"$(DEVKITPRO)/portlibs/3ds/lib" $(LIBS) -o $@
	@$(NM) -CSn $@ > $(TARGET).lst

$(TARGET).smdh: icon.png
	@echo building $@
	@smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" icon.png $@

$(TARGET).3dsx: $(TARGET).elf $(TARGET).smdh $(ROMFS_FILES)
	@echo building $@
	@3dsxtool $(TARGET).elf $@ --smdh=$(TARGET).smdh --romfs=romfs

clean:
	@echo clean ...
	@rm -rf $(BUILD) $(TARGET).3dsx $(TARGET).smdh $(TARGET).elf \
	       $(TARGET).map $(TARGET).lst
