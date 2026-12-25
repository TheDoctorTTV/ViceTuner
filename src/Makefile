# Build the PS5 payload (ps5-payload-sdk)
#   export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
#   make                             -> "ViceTuner_v<version>.elf"
#   make send PS5_HOST=192.168.x.x   -> push to elfldr (port 9021)
PS5_HOST ?= ps5
PS5_PORT ?= 9021

ifeq ($(PS5_PAYLOAD_SDK),)
    ifneq ($(MAKECMDGOALS),clean)
        $(error PS5_PAYLOAD_SDK is undefined)
    endif
else
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
endif

TOOL_VERSION := $(shell sed -n 's/^\#define TOOL_VERSION "\(.*\)"/\1/p' gtavi-unlockfps.c)
ELF := ViceTuner_v$(TOOL_VERSION).elf

CFLAGS := -Wall -Wextra -Werror -Os -I. -Icore -Ifg -Ilfc -Ivt
CORE_SRCS := gtavi-unlockfps.c core/build_profile.c core/ps5_sys.c core/ptwalk.c core/data_mem.c core/data_fg.c core/force120_host.c core/heap_patch.c fg/fg_host.c lfc/lfc_host.c
VT_SRCS := vt/vt_bridge.c vt/vt_config.c vt/vt_web.c vt/vt_timecycle.c vt/vt_camera.c vt/vt_antidowngrade.c vt/vt_mediatile.c
VT_LIBS := -lSceIpmi -lSceAppInstUtil -lSceUserService -lSceSystemService -lSceVideoOut -lSceRegMgr
FG_CFLAGS := -Oz -fPIE -ffreestanding -fno-stack-protector -fomit-frame-pointer \
             -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-plt -fno-jump-tables \
             -fmerge-all-constants -falign-functions=1 -fvisibility=hidden -mno-sse -Wall -Wextra -Werror -I. -Ifg
GPU_AS := $(shell command -v clang-18 || command -v clang)
GPU_OBJCOPY := $(shell command -v llvm-objcopy-18 || command -v llvm-objcopy || echo $(OBJCOPY))

all: gtavi

fg_runtime_blob.h: fg/fg_runtime.c fg/fg_runtime.h fg/fg_sched.h fg/fg_runtime.ld offsets.h
	$(CC) $(FG_CFLAGS) -c fg/fg_runtime.c -o fg_runtime.o
	$(LD) -T fg/fg_runtime.ld --build-id=none -o fg_runtime.elf fg_runtime.o
	$(OBJCOPY) -O binary -j .text fg_runtime.elf fg_runtime.bin
	@sz=$$(wc -c < fg_runtime.bin | tr -d ' '); echo "FG_RUNTIME_BLOB size: $$sz / 9216 B (libc.prx 9232 B tail - 16 B guard)"; test $$sz -le 9216
	{ echo '/* Auto-generated from fg/fg_runtime.c */'; \
	  echo 'static const uint8_t FG_RUNTIME_BLOB[] = {'; \
	  od -An -tx1 -v fg_runtime.bin | awk '{ for (i=1; i<=NF; i++) printf "0x%s,", $$i; printf "\n"; }'; \
	  echo '};'; } > $@
	rm -f fg_runtime.o fg_runtime.elf fg_runtime.bin

lfc_runtime_blob.h: lfc/lfc_runtime.c lfc/lfc_runtime.h lfc/lfc_sched.h fg/fg_runtime.ld fg/fg_runtime.h offsets.h
	$(CC) $(FG_CFLAGS) -c lfc/lfc_runtime.c -o lfc_runtime.o
	$(LD) -T fg/fg_runtime.ld --build-id=none -o lfc_runtime.elf lfc_runtime.o
	$(OBJCOPY) -O binary -j .text lfc_runtime.elf lfc_runtime.bin
	@sz=$$(wc -c < lfc_runtime.bin); echo "LFC_RUNTIME_BLOB size: $$sz B"
	{ echo '/* Auto-generated from lfc/lfc_runtime.c */'; \
	  echo 'static const uint8_t LFC_RUNTIME_BLOB[] = {'; \
	  od -An -tx1 -v lfc_runtime.bin | awk '{ for (i=1; i<=NF; i++) printf "0x%s,", $$i; printf "\n"; }'; \
	  echo '};'; } > $@
	rm -f lfc_runtime.o lfc_runtime.elf lfc_runtime.bin

fg_shader_blob.h: fg/fg_blend.s
	$(GPU_AS) -x assembler --target=amdgcn-amd-amdhsa -mcpu=gfx1013 -mwavefrontsize64 -c fg/fg_blend.s -o fg_blend.o
	$(GPU_OBJCOPY) -O binary -j .text fg_blend.o fg_blend.bin
	{ echo '/* Auto-generated from fg/fg_blend.s (PS5 Oberon gfx1013) */'; \
	  echo 'static const uint8_t FG_SHADER_BLOB[] = {'; \
	  od -An -tx1 -v fg_blend.bin | awk '{ for (i=1; i<=NF; i++) printf "0x%s,", $$i; printf "\n"; }'; \
	  echo '};'; } > $@
	rm -f fg_blend.o fg_blend.bin

vt_ui_blob.h: ../ui/index.html
	{ echo '/* Auto-generated from ui/index.html */'; \
	  echo 'static const uint8_t VT_UI_HTML[] = {'; \
	  od -An -tx1 -v ../ui/index.html | awk '{ for (i=1; i<=NF; i++) printf "0x%s,", $$i; printf "\n"; }'; \
	  echo '};'; } > $@

vt_icon_data.h: ../assets/icon0.png
	{ echo '/* Auto-generated from assets/icon0.png */'; \
	  echo 'static const uint8_t VT_ICON_PNG[] = {'; \
	  od -An -tx1 -v ../assets/icon0.png | awk '{ for (i=1; i<=NF; i++) printf "0x%s,", $$i; printf "\n"; }'; \
	  echo '};'; } > $@

gtavi: fg_runtime_blob.h lfc_runtime_blob.h fg_shader_blob.h vt_ui_blob.h vt_icon_data.h
	$(CC) $(CFLAGS) -o "$(ELF)" $(CORE_SRCS) $(VT_SRCS) $(VT_LIBS)

send: gtavi
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) "$(ELF)"

clean:
	rm -f "$(ELF)" gtavi-unlockfps.elf fg_runtime.o fg_runtime.elf fg_runtime.bin fg_runtime_blob.h fg_blend.o fg_blend.bin fg_shader_blob.h vt_ui_blob.h vt_icon_data.h lfc_runtime.o lfc_runtime.elf lfc_runtime.bin lfc_runtime_blob.h

.PHONY: all gtavi send clean
