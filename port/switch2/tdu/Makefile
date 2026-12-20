#---------------------------------------------------------------------------------
# tdu.nro: the Test Drive Unlimited (PC, 1.66A) recompile for the Switch 2 (kaiHEN, libounce, OunceVK). Inputs: the lifted shards
# (out/recomp, tools/recomp.py), the platform layer (port/recomp), the Vulkan renderer (port/vk), this folder's host_switch2.cpp,
# vkd3d-shader cross-built (third_party/vkd3d-switch2) and OunceVK. Output: out/switch2/tdu.nro (game-derived: never commit).
#
# SD card: sdmc:/switch/tdu/tdu.nro next to TestDriveUnlimited.exe and the Euro folder (the game files are not inside the NRO).
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libounce/switch2_rules

APP_TITLE	:=	Test Drive Unlimited
APP_AUTHOR	:=	Stef-ZT
APP_VERSION	:=	0.2.0
TARGET		:=	tdu

REPO	:=	$(abspath $(TOPDIR)/../../..)
BUILD	:=	$(REPO)/out/switch2/build_tdu
RECOMP	:=	$(REPO)/out/recomp
PORTSRC	:=	$(REPO)/port/recomp
VKSRC	:=	$(REPO)/port/vk
VKD3D	?=	$(REPO)/third_party/vkd3d-switch2
VKD3D_INC	?=	$(REPO)/third_party/vkd3d-1.19/include
OUNCEVK	:=	$(DEVKITPRO)/portlibs/switch2/lib/libouncevk.a

SOURCES	:=	$(RECOMP) $(PORTSRC) $(VKSRC) $(TOPDIR) $(REPO)/third_party/tlsf
SHARDS	:=	$(notdir $(wildcard $(RECOMP)/recomp_[0-9][0-9].cpp))
PORT	:=	fnv_recomp_rt.cpp fnv_intrinsics.cpp guest_mem.cpp pal_com.cpp pal_crt.cpp pal_d3d9.cpp pal_d3dx.cpp pal_dshow.cpp pal_media.cpp \
			pal_dsound.cpp pal_fs_std.cpp pal_input.cpp pal_kernel.cpp pal_start.cpp pal_user.cpp \
			host_posix.cpp d3d_vk.cpp host_switch2.cpp
CPORT	:=	tlsf.c

OPT		?=	-O2
ARCH	:=	$(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS	:=	$(OPT) -g1 -ffunction-sections -fdata-sections $(ARCH) -w \
			-fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -DFNV_GUEST_BASE_RUNTIME \
			-DFNV_HAVE_MPG123 -DFNV_HAVE_VORBIS -DFNV_HAVE_FFMPEG
CFLAGS	+=	$(INCLUDE) -D__SWITCH__ -D__SWITCH2__ -I$(PORTSRC) -I$(REPO)/port/runtime -I$(RECOMP) -I$(VKSRC) -I$(VKD3D_INC)
CXXFLAGS	:= $(CFLAGS) -std=gnu++17
ASFLAGS	:=	$(ARCH)
LDFLAGS	=	-specs=$(LIBNX)/switch.specs $(ARCH) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map) -Wl,--wrap=pthread_detach -pthread
# LTO=1 (default): GCC link-time optimisation across the shards and the platform layer (about +6%). The link then
# compiles in LTO_JOBS parallel parts; the code-generation flags go with it.
LTO	?=	1
LTO_JOBS	?=	4
ifeq ($(LTO),1)
CFLAGS	+=	-flto
CXXFLAGS	+=	-flto
LDFLAGS	+=	-flto=$(LTO_JOBS) $(OPT) -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks
endif
# PGO (profile-guided optimisation; 2026-12-20): PGO=gen builds an instrumented nro that writes one .gcda per object to
# sdmc:/switch/tdu/pgo/ when the app closes (host_platform_exit). Copy that folder to out/pgo, then PGO=use builds with
# it (functions without data are compiled as usual). Each mode wants its own BUILD folder: the names are relative to it.
PGO	?=
PGO_DIR	?=	$(REPO)/out/pgo
# Only the lifted shards are instrumented, with edge counters only (no value profiling: it put a profiler call at every
# indirect call, and the first instrumented build, 77 MB of code, crashed at start, likely out of memory).
PGO_GEN	:=	-fprofile-arcs -fprofile-dir=pgo -fprofile-update=atomic -fprofile-prefix-path=$(BUILD)
ifeq ($(PGO),gen)
CFLAGS	+=	-DFNV_PGO
CXXFLAGS	+=	-DFNV_PGO
LDFLAGS	+=	-fprofile-arcs
recomp_%.o: CXXFLAGS += $(PGO_GEN)
endif
# use: the same files as gen (the lifted shards), only the edge counts gen recorded (no value profiling); -fprofile-correction:
# the game quits with threads still inside functions, so some counts do not add up (2026-12-20: "not flow-consistent")
ifeq ($(PGO),use)
recomp_%.o: CXXFLAGS += -fprofile-use=$(PGO_DIR) -fno-profile-values -fprofile-correction -fprofile-partial-training -Wno-missing-profile -fprofile-prefix-path=$(BUILD)
endif
LIBS	:=	$(VKD3D)/.libs/libvkd3d-shader.a $(OUNCEVK) -lmpg123 -lvorbisfile -lvorbis -logg -lavcodec -lswresample -ldav1d -lavutil -lz -lnx -lstdc++ -lm
LIBDIRS	:=	$(PORTLIBS) $(LIBNX)

ifneq ($(notdir $(BUILD)),$(notdir $(CURDIR)))
export OUTPUT	:=	$(REPO)/out/switch2/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(SOURCES)
export DEPSDIR	:=	$(BUILD)
export LD	:=	$(CXX)
export OFILES	:=	$(SHARDS:.cpp=.o) $(PORT:.cpp=.o) $(CPORT:.c=.o)
export INCLUDE	:=	$(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON	:=	$(TOPDIR)/res/icon.jpg
export NROFLAGS	+=	--icon=$(APP_ICON) --nacp=$(OUTPUT).nacp

.PHONY: $(BUILD) clean all port-check
all: $(BUILD)
$(BUILD):
	@[ -n "$(SHARDS)" ] || { echo "no lifted shards in $(RECOMP): run tools/recomp.py first"; exit 1; }
	@mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
# only the platform layer, renderer and host (minutes, not the shards): make port-check
port-check:
	@mkdir -p $(BUILD)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile $(PORT:.cpp=.o) $(CPORT:.c=.o)
clean:
	@rm -fr $(BUILD) $(OUTPUT).nro $(OUTPUT).nacp $(OUTPUT).elf
else
DEPENDS	:=	$(OFILES:.o=.d)
all	:	$(OUTPUT).nro
$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf	:	$(OFILES)
-include $(DEPENDS)
endif
