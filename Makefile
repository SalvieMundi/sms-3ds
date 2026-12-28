#---------------------------------------------------------------------------------
# Super Mario Sunshine 3DS port - devkitARM / libctru / citro3d build
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

TARGET      := sms3ds
BUILD       := build3ds
# MODE=stage0 (default): disc/pad bring-up screen. MODE=game: link the real game
# (needs scripts/build_game_lib.sh, build_platform_lib.sh, build_gx_lib.sh, link_test.sh first).
MODE        ?= stage0
ifeq ($(MODE),game)
SOURCES     := source_game platform/3ds/pica platform/3ds/pack platform/3ds/texprep platform/3ds/mapprep
else
SOURCES     := source platform/3ds
endif
DATA        := data
INCLUDES    := include platform/3ds
GRAPHICS    := gfx
ROMFS       := romfs
GFXBUILD    := $(ROMFS)/gfx

APP_TITLE       := Super Mario Sunshine
# DEMO=slide: a separate demo app (sms3ds-slide.3dsx) that boots past the intro straight into
# Delfino Plaza's secret slide and returns there on every scene change (decomp patch 0008).
# DEMO=test11: the same for the game's leftover test level test11 (stage 12, scenario 1 in
# data/stageArc.bin).
DEMO_STAGE_slide := 21
DEMO_STAGE_test11 := 12
DEMO_SCENARIO_test11 := 1
ifneq ($(strip $(DEMO)),)
DEMO_STAGE  := $(DEMO_STAGE_$(DEMO))
DEMO_SCENARIO := $(or $(DEMO_SCENARIO_$(DEMO)),0)
ifeq ($(DEMO_STAGE),)
$(error unknown DEMO=$(DEMO); known: slide, test11)
endif
TARGET      := sms3ds-$(DEMO)
BUILD       := build3ds-$(DEMO)
APP_TITLE   := Super Mario Sunshine ($(DEMO) demo)
endif
APP_DESCRIPTION := Native 3DS port (WIP) - requires your own GMSE01 disc image
APP_AUTHOR      := ikevik
# A local build's icon (48x48): meta/icon.png, when present (not in the repository). The release's
# .3dsx keeps the default icon (scripts/cia/package.sh: ICON=); the CIA builder gives the player's
# copy one made from their own disc.
ICON := $(if $(wildcard meta/icon.png),meta/icon.png,)

# New 3DS strongly recommended: see docs/PORTING.md
ARCH     := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS   := -g -Wall -O2 -mword-relocations -ffunction-sections $(ARCH)
# Source paths as relative to the repository (__FILE__, debug info): no build machine's paths in the binary.
CFLAGS   += -ffile-prefix-map=$(TOPDIR)/=
CFLAGS   += $(INCLUDE) -D__3DS__ -DSMS_PLATFORM_3DS=1
ifneq ($(strip $(DEMO_STAGE)),)
CFLAGS   += -DSMS_DEMO_STAGE=$(DEMO_STAGE) -DSMS_DEMO_SCENARIO=$(DEMO_SCENARIO)
endif
# HEAPCHECK=1: freed blocks are poisoned and held back, and writes into them after the free are
# logged (source_game/heapcheck_3ds.cpp). A debugging build: it costs memory and time.
ifeq ($(HEAPCHECK),1)
CFLAGS   += -DSMS3DS_HEAPCHECK=1
endif
# HEAPMAP=1: each growth of the heap's arena logged with the request and its caller
# (source_game/heapmap_3ds.cpp). A debugging build.
ifeq ($(HEAPMAP),1)
CFLAGS   += -DSMS3DS_HEAPMAP=1
endif
# ZONES=1: pica_draw.c marks the render thread's zones inside submit and present (pica_draw.h's
# PicaRenderZone), for autorun.txt gx_zones in a profile build; pair it with a GX library built
# with GX_ZONES=1 (scripts/build_gx_lib.sh's OPT), which marks the rest.
ifeq ($(ZONES),1)
CFLAGS   += -DGX_ZONES=1
endif
CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++17
ASFLAGS  := -g $(ARCH)
LDFLAGS   = -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
ifeq ($(MODE),game)
# Route the game's renamed operator new/new[] through platform/3ds/game_new_3ds.cpp,
# which logs allocations the game heap could not satisfy.
SMSLIBS  := -Wl,--wrap=__sms_game_new -Wl,--wrap=__sms_game_new_array
# Movie frames decode on core 2 (platform/3ds/thp_3ds.cpp).
SMSLIBS  += -Wl,--wrap=THPVideoDecode
# Files opened, read, written and closed timed on every thread, for settings.txt long_frame_ms
# (source_game/main.cpp).
SMSLIBS  += -Wl,--wrap=fread -Wl,--wrap=fwrite -Wl,--wrap=fopen -Wl,--wrap=fclose
# #169: the disc files the game opens, so the texture pack can read their textures ahead.
SMSLIBS  += -Wl,--wrap=DVDConvertPathToEntrynum -Wl,--wrap=DVDOpen
# Before the game rewrites a display list in place, wait while the GX thread has yet to read it
# (platform/3ds/gx/gx3ds_backend.cpp).
SMSLIBS  += -Wl,--wrap=GDInitGDLObj
# The game thread's sound work each frame, MSound::mainLoop, timed for the [audio] lines
# (platform/3ds/audio_3ds.cpp).
SMSLIBS  += -Wl,--wrap=_ZN6MSound8mainLoopEv
# ... and the audio thread's sequencer and channel updates.
SMSLIBS  += -Wl,--wrap=_ZN8JASystem6Kernel16subframeCallbackEv -Wl,--wrap=_ZN8JASystem11TDSPChannel9updateAllEv
# With audio_thread = core2: streams' and movies' callbacks seen as they register, to hand their blocks
# back to JAudio's audio thread.
SMSLIBS  += -Wl,--wrap=_ZN8JASystem6Kernel24registerSubframeCallbackEPFlPvES1_
SMSLIBS  += -Wl,--wrap=_ZN8JASystem6Kernel19registerMixCallbackEPFPslEh
# Every GPU command through platform/3ds/pica/gpucmd_add.c's GPUCMD_Add (libctru's, in fewer
# instructions: the same words).
SMSLIBS  += -Wl,--wrap=GPUCMD_Add
# The game, GX and pc-port platform units use 4-byte enums (GameCube ABI); libctru, newlib
# and libstdc++ use variable-size ones. Expected, and checked where structs cross over.
SMSLIBS  += -Wl,--no-enum-size-warning
ifeq ($(HEAPMAP),1)
ifeq ($(HEAPCHECK),1)
$(error HEAPMAP=1 and HEAPCHECK=1 both wrap free: build one at a time)
endif
SMSLIBS  += -Wl,--wrap=malloc -Wl,--wrap=realloc -Wl,--wrap=calloc -Wl,--wrap=memalign -Wl,--wrap=_Znwj -Wl,--wrap=_Znaj
SMSLIBS  += -Wl,--wrap=_sbrk_r -Wl,--wrap=free
SMSLIBS  += -Wl,--wrap=linearAlloc -Wl,--wrap=linearMemAlign -Wl,--wrap=linearFree
endif
# Blocks of up to 512 bytes from a region of their own (source_game/smallheap_3ds.cpp, #222); HEAPMAP=1
# builds wrap these already (their wrappers call the region first), HEAPCHECK=1 builds go without it.
ifneq ($(HEAPMAP),1)
ifneq ($(HEAPCHECK),1)
SMSLIBS  += -Wl,--wrap=malloc -Wl,--wrap=free -Wl,--wrap=realloc -Wl,--wrap=calloc
endif
endif
ifeq ($(HEAPCHECK),1)
SMSLIBS  += -Wl,--wrap=free -Wl,--wrap=_ZdlPv -Wl,--wrap=_ZdaPv -Wl,--wrap=_ZdlPvj -Wl,--wrap=_ZdaPvj
endif
SMSLIBS  += -Wl,--whole-archive $(TOPDIR)/build/libsms_game.a $(TOPDIR)/build/libsms_platform.a $(TOPDIR)/build/libsms_gx.a -Wl,--no-whole-archive $(TOPDIR)/build/linktest/gx_stubs.o
endif
# citro3d: our build of the pinned submodule (scripts/build_citro3d.sh), not the system's.
C3DLIB   := $(TOPDIR)/build/citro3d/lib/libcitro3d.a
ifeq ($(wildcard $(C3DLIB)),)
$(error $(C3DLIB) missing: run scripts/build_citro3d.sh)
endif
LIBS     := $(SMSLIBS) $(C3DLIB) -lctru -lm
# PGO=gen (scripts/build_game_lib.sh): the profile's run time, which writes the counts at the quit.
ifeq ($(PGO),gen)
LIBS     := $(SMSLIBS) -lgcov $(C3DLIB) -lctru -lm
endif
LIBDIRS  := $(TOPDIR)/build/citro3d $(PORTLIBS) $(CTRULIB)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
export OUTPUT := $(CURDIR)/$(TARGET)
export TOPDIR := $(CURDIR)
export VPATH  := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                 $(foreach dir,$(GRAPHICS),$(CURDIR)/$(dir)) \
                 $(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR := $(CURDIR)/$(BUILD)

# The version the game logs and its settings panel shows: on a release tag "v0.2.0a" (-alpha shown as
# a, -beta as b, as in the release's title), on any other build git's description as it is
# ("v0.2.0-alpha-5-gabc1234": 5 commits after that tag; a commit id before the first tag; "-dirty" with
# uncommitted changes). VERSION=v0.2.0-alpha sets it by hand. In $(BUILD)/sms3ds_version.h, rewritten
# only when it changes, so that main.cpp is compiled again exactly then.
VERSION ?= $(shell git describe --tags --exact-match 2>/dev/null)
VERSION_TEXT := $(if $(strip $(VERSION)),v$(shell echo '$(VERSION)' | sed -e 's/^v//' -e 's/-*alpha$$/a/' -e 's/-*beta$$/b/'),$(shell git describe --tags --always --dirty 2>/dev/null || echo unknown))
$(shell mkdir -p $(BUILD); l='#define SMS3DS_VERSION "$(VERSION_TEXT)"'; [ "$$(cat $(BUILD)/sms3ds_version.h 2>/dev/null)" = "$$l" ] || echo "$$l" > $(BUILD)/sms3ds_version.h)

CFILES    := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES  := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
PICAFILES := $(foreach dir,shaders,$(notdir $(wildcard $(dir)/*.v.pica)))
export VPATH += $(CURDIR)/shaders

# platform/3ds/*.cpp belong to the game build (libsms_platform.a), not the bring-up screen.
ifneq ($(MODE),game)
CPPFILES :=
endif

export LD := $(if $(CPPFILES),$(CXX),$(CC))
export OFILES_SOURCES := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o)
export OFILES_BIN := $(addsuffix .o,$(PICAFILES:.v.pica=.shbin))
export OFILES := $(OFILES_BIN) $(OFILES_SOURCES)
export HFILES := $(PICAFILES:.v.pica=_shbin.h)
export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                  -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

ifeq ($(strip $(ICON)),)
	icons := $(wildcard *.png)
	ifneq (,$(findstring $(TARGET).png,$(icons)))
		export APP_ICON := $(TOPDIR)/$(TARGET).png
	else
		ifneq (,$(findstring icon.png,$(icons)))
			export APP_ICON := $(TOPDIR)/icon.png
		endif
	endif
else
	export APP_ICON := $(TOPDIR)/$(ICON)
endif

ifeq ($(strip $(NO_SMDH)),)
	export _3DSXFLAGS += --smdh=$(CURDIR)/$(TARGET).smdh
endif

.PHONY: all clean cia
all: $(BUILD) $(if $(filter game,$(MODE)),$(BUILD)/mapobj_table.inc)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
# The map objects' table platform/3ds/mapprep builds in (#89), from the decompilation's MapObjInit.cpp, by a
# generator built for this machine (HOSTCXX) with the same parser the PC tool uses.
HOSTCXX ?= g++
$(BUILD)/mapobj_table.inc: decomp/src/MoveBG/MapObjInit.cpp tools/mapprep/objtable_gen.cpp platform/3ds/mapprep/mapobjtable.h | $(BUILD)
	@$(HOSTCXX) -O1 -std=c++17 -o $(BUILD)/objtable_gen tools/mapprep/objtable_gen.cpp
	@$(BUILD)/objtable_gen $< $@
clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).3dsx $(OUTPUT).smdh $(TARGET).elf
# make MODE=game cia ISO=<GMSE01.iso>: build/cia/$(TARGET).cia, its icon, banner and banner sound made
# from that disc (scripts/cia/build_cia.py; makerom and bannertool from scripts/cia/build_tools.sh).
cia: all
	@python3 -I scripts/cia/build_cia.py $(if $(ISO),"$(ISO)") --elf $(TARGET).elf --3dsx $(TARGET).3dsx \
		--tools build/tools/dist --out build/cia
$(BUILD):
	@mkdir -p $@
else
DEPENDS := $(OFILES:.o=.d)
$(OUTPUT).3dsx : $(OUTPUT).elf $(OUTPUT).smdh
$(OUTPUT).elf  : $(OFILES)

# Sources include generated shader headers (e.g. gx_pass_shbin.h): build those first, or a
# parallel make can compile a source before its header exists.
$(OFILES_SOURCES) : $(HFILES)

# main.cpp shows the build's date and time (__DATE__/__TIME__): rebuild it every time, so the stamp
# names this build and not the last one that happened to change main.cpp.
ifneq ($(filter main.o,$(OFILES_SOURCES)),)
main.o : FORCE
FORCE:
.PHONY: FORCE
endif

# Compile .v.pica vertex shaders to embeddable .shbin objects
%.shbin.o %_shbin.h : %.shbin
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)
endif
