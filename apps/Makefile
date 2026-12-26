# MacJr programs for the SD card.
#
# Every directory here with .c files is one program: apps/<name>/*.c is
# built into build/<NAME>.ELF, a position-independent ELF that the firmware
# loads from /bin, the board's flash partition for programs (components/exec,
# espressif/elf_loader).
# Programs see the firmware's headers with its build flags, so build the
# firmware (idf.py build) before them.
#
#   make                          build all programs
#   make install CARD=/Volumes/X  copy the cc headers and examples to X/SRC
#   make flash-apps PORT=<port>   write all programs over the USB cable
#   make clean
#
# Needs the ESP-IDF environment (export.sh) for the Xtensa toolchain.

FIRMWARE_BUILD ?= ../build
CROSS          ?= xtensa-esp32s3-elf-
CC             := $(CROSS)gcc
STRIP          := $(CROSS)strip
OUT            := build

lower = $(shell echo $(1) | tr A-Z a-z)
upper = $(shell echo $(1) | tr a-z A-Z)

# upython has extra sources (the micropython_embed package); handle it
# separately so the generic pattern rule doesn't apply to it.
APPS := $(sort $(filter-out upython,$(patsubst %/,%,$(dir $(wildcard */*.c)))))
ELFS := $(foreach a,$(APPS),$(OUT)/$(call upper,$(a)).ELF)

# upython: include in the build only if the embed package has been generated.
# To generate it once: cd apps/upython && make -f Makefile.embed
EMBED_DIR      := upython/micropython_embed
EMBED_SENTINEL := $(EMBED_DIR)/py/objstr.c
ifneq ($(wildcard $(EMBED_SENTINEL)),)
  ELFS += $(OUT)/UPYTHON.ELF
else
  $(info upython: embed package not found — skipping UPYTHON.ELF)
  $(info         Run: cd apps/upython && make -f Makefile.embed)
endif

# Prebuilt programs from the esp-sdr branch that master can't build but must
# stay in /bin: flash-apps rewrites the whole partition, so name them here to
# carry them along as-is. Only the ones actually present in $(OUT) are sent.
KEEP_ELFS := $(wildcard $(OUT)/ESPSDR_NOISETX.ELF $(OUT)/ESPSDR_SPECTROGRAM.ELF $(OUT)/ESPSDR_TX_CW.ELF)

# Objects of program NAME (directory name in lower case)
app_objs = $(patsubst %.c,$(OUT)/obj/%.o,$(wildcard $(call lower,$(1))/*.c))

# Include dirs, defines and toolchain options of the firmware build
FW_FLAGS := $(shell python3 tools/appflags.py $(FIRMWARE_BUILD)/compile_commands.json)

# The SDK's headers come first: its <termios.h> and <sys/ioctl.h> are Linux's.
# errno: see homekit, below.
CFLAGS := -I../sdk/include $(FW_FLAGS) -D__PICOLIBC_ERRNO_FUNCTION=__errno \
          -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
          -ffunction-sections -fdata-sections -fvisibility=hidden -fPIC \
          -Dmain=app_main

# What espressif/elf_loader's project_elf() does: a shared object without
# startup files or libc (those come from the firmware), entry app_main.
# libgcc is linked in for the compiler's helpers (double arithmetic,
# 64-bit division etc.), from a copy without .eh_frame: the loader doesn't
# map unwind tables, and their relocations would make it reject the image.
LDFLAGS := -nostartfiles -nostdlib -shared -e app_main \
           -Wl,--gc-sections -Wl,--strip-all -Wl,--strip-debug -Wl,--strip-discarded
LIBGCC  := $(OUT)/libgcc.a
LDLIBS  := $(LIBGCC)

# What the firmware exports to programs: checked against every program's
# imports (tools/checkelf.py, with the loader's other rules), so a program
# the loader would reject fails here and not on the board.
EXPORTS := ../components/exec/exports.c ../managed_components/espressif__elf_loader/src/esp_elf_symbol.c

STRIPFLAGS := --strip-unneeded --remove-section=.comment --remove-section=.got.loc \
              --remove-section=.dynamic --remove-section=.xt.lit \
              --remove-section=.xt.prop --remove-section=.xtensa.info

all: $(ELFS)

.SECONDEXPANSION:

# The MicroPython package sources, with their own flags (EMBED_CFLAGS,
# below). This rule must come before the generic one: make 3.81 (macOS)
# takes the first pattern rule that matches, not the most specific.
$(OUT)/obj/upython/micropython_embed/%.o: upython/micropython_embed/%.c
	@mkdir -p $(dir $@)
	$(CC) $(EMBED_CFLAGS) -c $< -o $@

# ---- homekit: an Apple HomeKit accessory (esp-homekit-sdk) ----
#
# HOMEKIT.ELF carries the whole HomeKit stack, none of it is firmware:
# the SDK (vendor/esp-homekit-sdk), libsodium (vendor/libsodium: ed25519,
# x25519, chacha20-poly1305), JSON and QR code (vendor/hapdeps) and
# ESP-IDF's HTTP server, compiled from $(IDF_PATH) as it is. The firmware
# gives the generic calls (sockets, FreeRTOS, NVS, bignum, hashes).
# homekit/port holds what Kconfig and the IDF component would give
# (hap_port.h, included first everywhere); homekit/*.c replace the SDK's
# mDNS (an own responder), Wi-Fi (MacJr's net HAL) and keystore (NVS on
# a task with an internal stack) parts; the rest of the heap and the task
# stacks are PSRAM (homekit/memory.c, homekit/port.c).
# errno is per task in picolibc and a program can't reach it as a
# variable: -D__PICOLIBC_ERRNO_FUNCTION makes errno a call to the loader's
# __errno(), the task's own errno, the one lwIP sets.
HK_SDK    := ../vendor/esp-homekit-sdk/components/homekit
HK_SODIUM := ../vendor/libsodium/src/libsodium
HK_DEPS   := ../vendor/hapdeps
HK_HTTPD  := $(IDF_PATH)/components/esp_http_server
HK_HTTPP  := $(IDF_PATH)/components/http_parser

HK_FLAGS := -include homekit/port/hap_port.h -D__PICOLIBC_ERRNO_FUNCTION=__errno -DSODIUM_STATIC \
  -I homekit/port -I $(HK_SODIUM)/include -I $(HK_SODIUM)/include/sodium \
  -I $(HK_SDK)/esp_hap_core/include -I $(HK_SDK)/esp_hap_core/src/priv_includes \
  -I $(HK_SDK)/esp_hap_platform/include -I $(HK_SDK)/esp_hap_apple_profiles/include \
  -I $(HK_SDK)/mu_srp -I $(HK_SDK)/hkdf-sha/include \
  -I $(HK_DEPS)/json_parser -I $(HK_DEPS)/json_generator -I $(HK_DEPS)/jsmn -I $(HK_DEPS)/qrcode \
  -I $(HK_HTTPD)/include -I $(HK_HTTPD)/src -I $(HK_HTTPD)/src/port/esp32 -I $(HK_HTTPD)/src/util \
  -I $(HK_HTTPP)

# The SDK without its mDNS and Wi-Fi files (homekit/mdns.c, homekit/wifi.c)
# and without MFi (the authentication chip, Wi-Fi setup from the Home app)
HK_SDK_SRCS := $(filter-out %/esp_hap_mdns.c %/esp_hap_wifi.c %/esp_hap_bct.c, $(wildcard $(HK_SDK)/esp_hap_core/src/*.c)) \
  $(filter-out %/esp_mfi_i2c.c %/hap_platform_keystore.c, $(wildcard $(HK_SDK)/esp_hap_platform/src/*.c)) \
  $(wildcard $(HK_SDK)/esp_hap_apple_profiles/src/*.c) \
  $(HK_SDK)/mu_srp/mu_srp.c \
  $(addprefix $(HK_SDK)/hkdf-sha/upstream/,hkdf.c hmac.c sha1.c sha224-256.c sha384-512.c usha.c)
HK_SODIUM_SRCS := $(addprefix $(HK_SODIUM)/, \
  crypto_aead/chacha20poly1305/aead_chacha20poly1305.c \
  crypto_core/ed25519/ref10/ed25519_ref10.c \
  crypto_hash/sha512/hash_sha512.c crypto_hash/sha512/cp/hash_sha512_cp.c \
  crypto_onetimeauth/poly1305/onetimeauth_poly1305.c crypto_onetimeauth/poly1305/donna/poly1305_donna.c \
  crypto_scalarmult/curve25519/scalarmult_curve25519.c crypto_scalarmult/curve25519/ref10/x25519_ref10.c \
  crypto_sign/ed25519/sign_ed25519.c crypto_sign/ed25519/ref10/keypair.c \
  crypto_sign/ed25519/ref10/open.c crypto_sign/ed25519/ref10/sign.c \
  crypto_stream/chacha20/stream_chacha20.c crypto_stream/chacha20/ref/chacha20_ref.c \
  crypto_verify/verify.c randombytes/randombytes.c \
  sodium/runtime.c sodium/utils.c)
HK_DEPS_SRCS  := $(HK_DEPS)/json_parser/json_parser.c $(HK_DEPS)/json_generator/json_generator.c \
  $(HK_DEPS)/qrcode/qrcodegen.c
HK_HTTPD_SRCS := $(addprefix $(HK_HTTPD)/src/,httpd_main.c httpd_parse.c httpd_sess.c httpd_txrx.c httpd_uri.c \
  util/ctrl_sock.c)
HK_HTTPP_SRCS := $(HK_HTTPP)/http_parser.c
HK_BN      := $(IDF_PATH)/components/mbedtls/mbedtls/tf-psa-crypto/drivers/builtin/src
HK_BN_SRCS := $(addprefix $(HK_BN)/,bignum.c bignum_core.c constant_time.c)

HK_OBJS := $(patsubst $(HK_SDK)/%.c,$(OUT)/obj/homekit/sdk/%.o,$(HK_SDK_SRCS)) \
  $(patsubst $(HK_SODIUM)/%.c,$(OUT)/obj/homekit/sodium/%.o,$(HK_SODIUM_SRCS)) \
  $(patsubst $(HK_DEPS)/%.c,$(OUT)/obj/homekit/deps/%.o,$(HK_DEPS_SRCS)) \
  $(patsubst $(HK_HTTPD)/%.c,$(OUT)/obj/homekit/httpd/%.o,$(HK_HTTPD_SRCS)) \
  $(patsubst $(HK_HTTPP)/%.c,$(OUT)/obj/homekit/httpp/%.o,$(HK_HTTPP_SRCS)) \
  $(patsubst $(HK_BN)/%.c,$(OUT)/obj/homekit/bn/%.o,$(HK_BN_SRCS))

$(OUT)/HOMEKIT.ELF: $(HK_OBJS)
$(OUT)/obj/homekit/%.o: CFLAGS += $(HK_FLAGS)
$(HK_OBJS): homekit/port/hap_port.h Makefile # flags and port settings: rebuild all
$(OUT)/obj/homekit/sodium/randombytes/randombytes.o: CFLAGS += -DRANDOMBYTES_DEFAULT_IMPLEMENTATION
# the SDK's messages go to the system log, not over the screen (homekit.c)
$(OUT)/obj/homekit/sdk/%.o: CFLAGS += -Dprintf=hk_printf
# their heap is PSRAM (homekit/memory.c)
HK_MEM := -Dmalloc=hk_malloc -Dcalloc=hk_calloc -Drealloc=hk_realloc
$(foreach d,sdk sodium deps httpd httpp,$(eval $(OUT)/obj/homekit/$(d)/%.o: CFLAGS += $(HK_MEM)))
# the SDK's tasks with stacks in PSRAM, its flash work on a task of ours
# (homekit/port.c, homekit/keystore.c)
$(OUT)/obj/homekit/sdk/esp_hap_core/src/esp_hap_main.o: CFLAGS += -DxTaskCreatePinnedToCore=hk_task_create -DvTaskDelete=hk_task_delete
$(OUT)/obj/homekit/sdk/esp_hap_platform/src/hap_platform_httpd.o: CFLAGS += -Dhttpd_start=hk_httpd_start
# SRP on HomeKit's own bignum, in PSRAM (homekit/port/hk_bn_config.h)
$(OUT)/obj/homekit/sdk/mu_srp/mu_srp.o: CFLAGS += -Desp_mpi_mul_mpi_mod=hk_mpi_mul_mod
$(OUT)/obj/homekit/bn/%.o: CFLAGS += '-DTF_PSA_CRYPTO_USER_CONFIG_FILE="hk_bn_config.h"' -Dmbedtls_calloc=hk_calloc -Dmbedtls_free=free

# Other people's code: their style, so no warnings
$(OUT)/obj/homekit/sdk/%.o: $(HK_SDK)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@
$(OUT)/obj/homekit/sodium/%.o: $(HK_SODIUM)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@
$(OUT)/obj/homekit/deps/%.o: $(HK_DEPS)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@
$(OUT)/obj/homekit/httpd/%.o: $(HK_HTTPD)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@
$(OUT)/obj/homekit/httpp/%.o: $(HK_HTTPP)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@
$(OUT)/obj/homekit/bn/%.o: $(HK_BN)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@

# Compile and link are separate steps: the firmware flags carry the
# picolibc specs, which must not reach the shared-object link.
$(OUT)/obj/%.o: %.c $$(wildcard $$(dir $$*)*.h) ../sdk/include/macjr.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# cc: TinyCC (vendor/tinycc) is compiled into cc.c as one source, with its
# own style, so its warnings are off.
TINYCC := ../vendor/tinycc
$(OUT)/obj/cc/cc.o: CFLAGS += -w -I$(TINYCC)
$(OUT)/obj/cc/cc.o: $(wildcard $(TINYCC)/*.c $(TINYCC)/*.h)

# ccbench: the cc benchmark built by GCC, for comparison. -fno-builtin: it
# calls the same firmware string functions as the cc build (GCC would
# otherwise turn strcpy + strcat into stpcpy, which the firmware lacks).
$(OUT)/obj/ccbench/ccbench.o: CFLAGS += -fno-builtin
$(OUT)/obj/ccbench/ccbench.o: cc/sd/SRC/bench.c

# $(OUT)/NAME.ELF from the sources of the directory name (lower case)
$(LIBGCC):
	@mkdir -p $(OUT)
	$(CROSS)objcopy --remove-section=.eh_frame --remove-section=.rela.eh_frame $$($(CC) -print-libgcc-file-name) $@

$(OUT)/%.ELF: $$(call app_objs,$$*) $(LIBGCC) $(EXPORTS)
	$(CC) $(LDFLAGS) $(filter %.o,$^) $(LDLIBS) -o $@
	$(STRIP) $(STRIPFLAGS) $@
	@python3 tools/checkelf.py $(CROSS)readelf $@ $(EXPORTS) || { rm -f $@; exit 1; }
	@echo "$@: $$(wc -c < $@) bytes"

# ---- doom: DOOM (vendor/doomgeneric, GPL-2) ----
#
# The engine's sources as doomgeneric's own Makefile lists them, without
# its platform files (doomgeneric_*.c, doomgeneric.c, i_video.c):
# doom/doom.c and doom/i_video.c are MacJr's. CMAP256 at 320x200: the
# engine hands over 8-bit pixels and its palette. Old C (an enum named
# boolean with false/true), so gnu99 and no warnings.
# errno: see homekit. doom/compat.h (included first) turns the C library
# calls the firmware lacks into doom/libc.c's.
DOOM_DIR  := ../vendor/doomgeneric/doomgeneric
DOOM_SRCS := $(addprefix $(DOOM_DIR)/, dummy.c am_map.c doomdef.c doomstat.c dstrings.c \
  d_event.c d_items.c d_iwad.c d_loop.c d_main.c d_mode.c d_net.c f_finale.c f_wipe.c \
  g_game.c hu_lib.c hu_stuff.c info.c i_cdmus.c i_endoom.c i_joystick.c i_scale.c \
  i_sound.c i_system.c i_timer.c memio.c m_argv.c m_bbox.c m_cheat.c m_config.c \
  m_controls.c m_fixed.c m_menu.c m_misc.c m_random.c p_ceilng.c p_doors.c p_enemy.c \
  p_floor.c p_inter.c p_lights.c p_map.c p_maputl.c p_mobj.c p_plats.c p_pspr.c \
  p_saveg.c p_setup.c p_sight.c p_spec.c p_switch.c p_telept.c p_tick.c p_user.c \
  r_bsp.c r_data.c r_draw.c r_main.c r_plane.c r_segs.c r_sky.c r_things.c sha1.c \
  sounds.c statdump.c st_lib.c st_stuff.c s_sound.c mus2mid.c tables.c v_video.c wi_stuff.c \
  w_checksum.c w_file.c w_main.c w_wad.c z_zone.c w_file_stdc.c i_input.c)
DOOM_OBJS := $(patsubst $(DOOM_DIR)/%.c,$(OUT)/obj/doom/engine/%.o,$(DOOM_SRCS))
DOOM_DEFS := -DCMAP256 -DFEATURE_SOUND -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 -D__PICOLIBC_ERRNO_FUNCTION=__errno

$(OUT)/obj/doom/engine/%.o: $(DOOM_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -std=gnu99 -w $(DOOM_DEFS) -I $(DOOM_DIR) -I doom -include doom/compat.h -c $< -o $@

$(OUT)/obj/doom/doom.o $(OUT)/obj/doom/libc.o: CFLAGS += $(DOOM_DEFS) -I $(DOOM_DIR)
# These are the engine's (its headers, its C library calls)
DOOM_OWN := $(addprefix $(OUT)/obj/doom/,i_video.o sound.o r_index.o)
$(DOOM_OWN): CFLAGS += -std=gnu99 $(DOOM_DEFS) -I $(DOOM_DIR) -include doom/compat.h
$(DOOM_OBJS) $(DOOM_OWN): doom/compat.h
# doom/r_index.c's R_GenerateLookup() and R_InitSpriteLumps() win over its own
$(OUT)/obj/doom/engine/r_data.o: CFLAGS += -DWEAK_LOOKUPS
$(OUT)/DOOM.ELF: $(DOOM_OBJS)

# ---- prince_of_persia: Prince of Persia (vendor/SDLPoP, GPL-3) ----
#
# The game's sources as they are, without main.c (prince_of_persia/prince_of_persia.c starts it)
# and what prince_of_persia/compat.h switches off (replays, screenshots, lighting) or
# prince_of_persia/sound.c does instead (midi.c, opl3.c, stb_vorbis.c). prince_of_persia/ comes
# first in the include path: its SDL2/SDL.h is the game's SDL. errno: see
# homekit. No warnings: other people's code.
POP_DIR  := ../vendor/SDLPoP/src
POP_SRCS := $(addprefix $(POP_DIR)/, data.c menu.c options.c seg000.c seg001.c seg002.c \
  seg003.c seg004.c seg005.c seg006.c seg007.c seg008.c seg009.c seqtbl.c)
POP_OBJS := $(patsubst $(POP_DIR)/%.c,$(OUT)/obj/prince_of_persia/game/%.o,$(POP_SRCS))
PRINCE_H := $(wildcard prince_of_persia/*.h prince_of_persia/SDL2/*.h)

$(OUT)/obj/prince_of_persia/game/%.o: $(POP_DIR)/%.c $(PRINCE_H)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -std=gnu99 -w -D__PICOLIBC_ERRNO_FUNCTION=__errno -I prince_of_persia -I $(POP_DIR) -include prince_of_persia/compat.h -c $< -o $@

# The defaults (options.c) turn the info screen on; prince_of_persia.c has it off
$(OUT)/obj/prince_of_persia/game/options.o: CFLAGS += -Denable_info_screen=g_info_screen_default

# The game's own sound code is in the middle of seg009.c: out of the way of
# prince_of_persia/sound.c's functions of the same names, and dropped by the linker
$(OUT)/obj/prince_of_persia/game/seg009.o: CFLAGS += $(foreach f,load_sound free_sound play_sound_from_buffer \
  stop_sounds check_sound_playing,-D$(f)=unused_$(f))
# and prince_of_persia/fade.c's fade steps win over its own
$(OUT)/obj/prince_of_persia/game/seg009.o: CFLAGS += -DWEAK_FADES

$(call app_objs,prince_of_persia): CFLAGS += -D__PICOLIBC_ERRNO_FUNCTION=__errno
$(call app_objs,prince_of_persia): $(PRINCE_H)
# The one file of the port that works with the game's own types
$(OUT)/obj/prince_of_persia/fade.o: CFLAGS += -std=gnu99 -w -I prince_of_persia -I $(POP_DIR) -include prince_of_persia/compat.h
$(OUT)/PRINCE_OF_PERSIA.ELF: $(POP_OBJS)

# The game's data as one file, for PRINCE/prince.pak on the card
$(OUT)/prince.pak: prince_of_persia/tools/pack.py
	python3 prince_of_persia/tools/pack.py ../vendor/SDLPoP/data $@

# Its music, played on the PC, for PRINCE/prince.mus on the card
$(OUT)/prince.mus: prince_of_persia/tools/music.c $(POP_DIR)/midi.c $(POP_DIR)/opl3.c
	cc -O2 -w -std=gnu99 -I prince_of_persia -I $(POP_DIR) $^ -lm -o $(OUT)/popmusic
	$(OUT)/popmusic ../vendor/SDLPoP/data $@

# ---- upython: MicroPython REPL ----
#
# The embed package (micropython_embed/) is compiled with its own flags:
#   - GNU C99 (ESP-IDF headers use asm), and the firmware's include paths and defines only after the
#     package's own (the machine module and mphalport.h use ESP-IDF
#     headers; upython/idf6 holds paths ESP-IDF 6 moved)
#   - -fno-math-errno so libm never touches errno
#   - warnings relaxed (upstream code has intentional patterns)
#
# The app glue (main.c, mphalport.c) uses the standard firmware CFLAGS.

EMBED_CFLAGS := -std=gnu99 -O2 \
  -Wall -Wno-unused-variable -Wno-sign-compare \
  -Wno-missing-field-initializers -Wno-unused-function \
  -ffunction-sections -fdata-sections -fvisibility=hidden -fPIC \
  -fno-math-errno \
  -I upython \
  -I $(EMBED_DIR) \
  -I $(EMBED_DIR)/port \
  -I upython/idf6 \
  -I $(EMBED_DIR)/ulab \
  $(filter -I% -D% '-D% @%,$(FW_FLAGS))

UPHY_SRCS  := upython/main.c upython/mphalport.c upython/modfile.c upython/modmacjr.c
UPHY_OBJS  := $(patsubst %.c,$(OUT)/obj/%.o,$(UPHY_SRCS))
# port/mphalport.c is the package's printf stub; upython/mphalport.c
# replaces it with the tty. py/vm.c is replaced by upython/vm.c, the same
# file with a call into the assembly fast path (upython/vm_xtensa.S).
# machine: ports/esp32/machine_pwm.c, machine_adc.c and machine_adc_block.c
# are compiled inside the extmod files of the same names (their
# INCLUDEFILE); Pin is
# upython/machine_pin.c (the esp32 port's, without irq for now).
# ulab (numpy, scipy) is micropython_embed/ulab, up to four levels deep;
# upython/modnumpy.c names its modules numpy and scipy; upython/ulab_fast.c
# has the esp-dsp fast paths ulab.patch hooks in. Its numpy/io/io.c
# is only load/save (off: they need MicroPython's VFS, which this port
# doesn't have -- its open() is upython/modfile.c) and wants the VFS headers.
EMBED_SRCS := $(filter-out $(EMBED_DIR)/port/mphalport.c $(EMBED_DIR)/py/vm.c \
                $(EMBED_DIR)/ports/esp32/machine_pwm.c $(EMBED_DIR)/ports/esp32/machine_adc.c \
                $(EMBED_DIR)/ports/esp32/machine_adc_block.c $(EMBED_DIR)/ulab/numpy/io/io.c, \
                $(wildcard $(EMBED_DIR)/*/*.c $(EMBED_DIR)/*/*/*.c $(EMBED_DIR)/*/*/*/*.c \
                           $(EMBED_DIR)/*/*/*/*/*.c))
EMBED_OBJS := $(patsubst %.c,$(OUT)/obj/%.o,$(EMBED_SRCS)) $(OUT)/obj/upython/vm.o $(OUT)/obj/upython/vm_xtensa.o \
              $(OUT)/obj/upython/machine_pin.o $(OUT)/obj/upython/modnumpy.o $(OUT)/obj/upython/ulab_fast.o

# Every object of the package knows qstrs by number (genhdr) and sees the
# port's settings: a new package or setting rebuilds them all, even files
# whose own source didn't change.
$(EMBED_OBJS) $(UPHY_OBJS): $(EMBED_DIR)/genhdr/qstrdefs.generated.h upython/mpconfigport.h

$(OUT)/obj/upython/machine_pin.o $(OUT)/obj/upython/modnumpy.o $(OUT)/obj/upython/ulab_fast.o: $(OUT)/obj/upython/%.o: upython/%.c $(EMBED_SENTINEL)
	@mkdir -p $(dir $@)
	$(CC) $(EMBED_CFLAGS) -c $< -o $@

# extmod/modmachine.c includes upython/modmachine_port.c
$(OUT)/obj/upython/micropython_embed/extmod/modmachine.o: upython/modmachine_port.c
# extmod/machine_uart.c includes upython/machine_uart_port.c (UART0-2)
$(OUT)/obj/upython/micropython_embed/extmod/machine_uart.o: upython/machine_uart_port.c

# The VM with the assembly fast path: package flags, like the py/vm.c it replaces
$(OUT)/obj/upython/vm.o: upython/vm.c $(EMBED_SENTINEL)
	@mkdir -p $(dir $@)
	$(CC) $(EMBED_CFLAGS) -c $< -o $@

$(OUT)/obj/upython/vm_xtensa.o: upython/vm_xtensa.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

# upython glue: compiled with firmware flags + embed includes. main.c and
# mphalport.c are the interpreter's ends (the tty, the keys); modfile.c is
# open(), os and import from the card; modmacjr.c the macjr module.
$(UPHY_OBJS): $(OUT)/obj/upython/%.o: upython/%.c $(EMBED_SENTINEL) ../sdk/include/macjr.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I upython -I $(EMBED_DIR) -I $(EMBED_DIR)/port -I $(OUT)/gen \
	      -Wno-unused-function -c $< -o $@

# The Python library built into the interpreter (upython/lib/*.py:
# multiprocessing), as C strings for modfile.c's import.
PYLIB := $(wildcard upython/lib/*.py)
$(OUT)/gen/pylib.h: upython/pylib.py $(PYLIB)
	python3 upython/pylib.py $@ $(PYLIB)
$(OUT)/obj/upython/modfile.o: $(OUT)/gen/pylib.h

$(OUT)/UPYTHON.ELF: $(UPHY_OBJS) $(EMBED_OBJS) $(LIBGCC) $(EXPORTS)
	$(CC) $(LDFLAGS) $(filter %.o,$^) $(LDLIBS) -o $@
	$(STRIP) $(STRIPFLAGS) $@
	@python3 tools/checkelf.py $(CROSS)readelf $@ $(EXPORTS) || { rm -f $@; exit 1; }
	@echo "$@: $$(wc -c < $@) bytes"

# Over the USB cable: an image of the whole apps flash partition with every
# program, written with esptool (replaces what the partition held). Needs
# the ESP-IDF Python (esptool); ESPPY points to it.
#   make flash-apps PORT=/dev/cu.usbmodem1101
ESPPY ?= $(HOME)/.espressif/tools/python/v6.0.1/venv/bin/python
flash-apps: all
	@test -n "$(PORT)" || { echo "usage: make flash-apps PORT=<serial port>"; exit 1; }
	$(ESPPY) tools/flashapps.py --port $(PORT) $(ELFS) $(KEEP_ELFS)

install: all
	@test -n "$(CARD)" || { echo "usage: make install CARD=/Volumes/<card>"; exit 1; }
	mkdir -p "$(CARD)/SRC/INCLUDE"
	cp -R cc/sd/SRC/INCLUDE/ "$(CARD)/SRC/INCLUDE/"
	cp -R $(addprefix ../sdk/include/,termios.h sys asm linux i2c) "$(CARD)/SRC/INCLUDE/" # the Linux ones
	cp -n cc/sd/SRC/*.c "$(CARD)/SRC/" || true # the examples, unless already there
	-command -v dot_clean >/dev/null && dot_clean -m "$(CARD)/SRC" # macOS ._ metadata files

install-demo:
	@test -n "$(CARD)" || { echo "usage: make install-demo CARD=/Volumes/<card>"; exit 1; }
	mkdir -p "$(CARD)/PY"
	cp upython/demo.py upython/bench.py upython/bench_np.py upython/numpy_test.py upython/on_time.py "$(CARD)/PY/"
	mkdir -p "$(CARD)/PY/MP"
	cp upython/mp/*.py "$(CARD)/PY/MP/" # pipes and multiprocessing tests
	-command -v dot_clean >/dev/null && dot_clean -m "$(CARD)/PY"

clean:
	rm -rf $(OUT)
	rm -rf upython/build-embed

.PHONY: all install install-demo flash-apps clean

# keep the objects for incremental rebuilds
.SECONDARY:
