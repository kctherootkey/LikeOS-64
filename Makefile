# LikeOS UEFI Build System
# Professional UEFI kernel build with modular directory structure
#
# Copyright (C) 2026 The LikeOS Project

# Pass DEBUG=1 on the command line to enable verbose stack-smash output in libc
# and kernel memory poisoning (freed slabs, freed pages, uninitialized allocs).
# DEBUG=1 also implies NO_STRIP=1 and adds -g3 so RIP-around-fault byte dumps
# can be disassembled post-mortem (objdump -d build/kernel.elf).
DEBUG ?= 0

# Pass CRASH_VERBOSE=1 to enable the detailed userspace + kernel crash reports
# (full register dump, decoded fault reason, page-table walk of the faulting
# VA, mmap region list, segment/MSR state, ...) in a build that is otherwise
# stripped and has NO memory poisoning — i.e. a production-like build.  This
# is the knob for debugging crashes that only reproduce in production.
#
# It deliberately does NOT enable the "bytes around RIP" hexdumps: those are
# only useful alongside the DWARF symbols and unstripped ELF that DEBUG=1
# provides, so they stay gated behind DEBUG.
#
# DEBUG=1 implies CRASH_VERBOSE=1 (a debug build is a superset).
CRASH_VERBOSE ?= 0
ifeq ($(DEBUG),1)
  override CRASH_VERBOSE := 1
endif
# Pass I915_DEBUG=1 for the Intel graphics driver's detailed log (every
# register it programs, every mode set and flip); without it the driver
# prints what it found and any error.  Not part of the build-mode stamp:
# touch the driver's sources or clean to change it.
I915_DEBUG ?= 0

ifeq ($(DEBUG),1)
  KERNEL_DEBUG_CFLAGS = -DDEBUG=1 -DCRASH_VERBOSE=1 -g3 -gdwarf-4
  # Force preservation of the symbol table when DEBUG is set.  Without this
  # the post-mortem byte dump emitted by the oops handler is useless because
  # we cannot resolve RIP back to a function name.  Use `override` so a
  # stray `NO_STRIP=` on the command line cannot quietly turn symbols off.
  override NO_STRIP := 1
else ifeq ($(CRASH_VERBOSE),1)
  # Production-like build: verbose crash reports, but stripped, no -g3, no
  # symbol-table preservation and no memory poisoning.
  KERNEL_DEBUG_CFLAGS = -DCRASH_VERBOSE=1
else
  KERNEL_DEBUG_CFLAGS =
endif
KERNEL_DEBUG_CFLAGS += -DI915_DEBUG=$(I915_DEBUG)

# Codename for this release: in /etc/likeos-release, and the name of the
# directory this release takes its packages from (host/stage-packages.sh).
# One word in small letters.
CODENAME = potato

# Version string: override on command line with LIKEOS_VERSION=x.y.z
LIKEOS_VERSION ?= 0.2.10-HEAD

# Tools
GCC = gcc
LD = ld
OBJCOPY = objcopy
STRIP = strip

# Symbol retention for USERSPACE binaries, separate from the kernel's NO_STRIP.
#
# Every userspace program and library is stripped by default, which keeps the
# image small but leaves a debugger with nothing to work from: no function
# names, no line numbers, no way to place a breakpoint by anything but an
# address.  Building with NO_STRIP_USER=1 keeps the symbol tables.
#
# Implied by DEBUG=1, for the same reason it implies the kernel's NO_STRIP: a
# debug build that cannot be debugged is not one.
#
# One exemption: gdb itself is always stripped, because its own symbols cannot
# help it debug anything else and they cost 148M.  See $(BUILD_DIR)/gdb.
#
# Either way the debug information goes to symbols/ first, by build ID, for
# host/symbolize.py and gdb (host/install-debug.sh): USER_STRIP takes the
# arguments of strip, with NO_STRIP_USER=1 it takes the debug information only.
ifeq ($(DEBUG),1)
  override NO_STRIP_USER := 1
endif
ifdef NO_STRIP_USER
  USER_STRIP = host/install-debug.sh --keep
else
  USER_STRIP = host/install-debug.sh --strip
endif
DD = dd
XORRISO = xorriso

# Serial console: pass SERIAL=1 on the command line to enable kprintf mirroring
# to COM1.  Default is off (no serial output).
ifdef SERIAL
  SERIAL_CFLAGS = -DSERIAL_ENABLED
else
  SERIAL_CFLAGS =
endif

# USB serial logging: pass USB_SERIAL=1 on the command line to enable
# USB CDC ACM serial detection and log mirroring on real USB boots.
ifeq ($(USB_SERIAL),1)
	USB_SERIAL_CFLAGS = -DUSB_SERIAL_ENABLED
else
	USB_SERIAL_CFLAGS =
endif

# Screen size: the resolution real hardware starts in when no size has been
# saved in Display settings.  By DEFAULT the bootloader tries every standard
# size above 1920x1200 that the firmware offers, then 1920x1200, 1920x1080,
# 1280x800, 1280x768 and 1024x768; pass SCREEN_SIZE=medium to start the list
# at 1280x800.
#
# The order in which the size is decided (boot/bootloader.c):
#   1. the size saved in Display settings (/etc/likeos/display.conf), on any
#      machine, when the firmware offers it;
#   2. under a hypervisor, a fixed 1280x800 (SCREEN_VM_WIDTH/HEIGHT in
#      kernel/dev/video/screen_modes.h): nothing an emulated adapter reports
#      says how large the host's screen is, so the guest starts in a size its
#      window is expected to hold, and the VMware display drivers
#      (kernel/dev/video/vmsvga2.c, gpu/vmwgfx/vmw_drv.c) come up in the same;
#   3. on real hardware, this table.
#
# Large is the default because the list is a preference rather than a demand:
# the bootloader walks it down to 1024x768, so asking for a size the display
# cannot do costs nothing, while starting at 1280x800 on one that can do
# better caps it there.  It also matches the shipped wallpaper, which is
# 1920x1200.
ifeq ($(SCREEN_SIZE),medium)
  SCREEN_PREF_CFLAGS =
else
  SCREEN_PREF_CFLAGS = -DSCREEN_LARGE
endif

# Maximum screen size: pass MAX_SCREEN_SIZE=WIDTHxHEIGHT (for example
# MAX_SCREEN_SIZE=1920x1080) to put a ceiling on the size the machine starts
# in on its own.  In the bootloader, entries of the SCREEN_SIZE list above the
# ceiling are skipped, so the chosen mode is the largest one that both the
# list offers and the ceiling allows -- 1920x1080 rather than 1920x1200 for
# that example.  The VMware display drivers apply the same ceiling to the size
# they come up in.  Unset means no ceiling.
#
# A size the user saved in Display settings is not held to it: that was asked
# for, and the mode list the drivers offer is not bounded by it either.
ifdef MAX_SCREEN_SIZE
  MAX_SCREEN_W := $(word 1,$(subst x, ,$(subst X,x,$(strip $(MAX_SCREEN_SIZE)))))
  MAX_SCREEN_H := $(word 2,$(subst x, ,$(subst X,x,$(strip $(MAX_SCREEN_SIZE)))))
  ifneq ($(shell printf '%s' '$(strip $(MAX_SCREEN_SIZE))' | grep -Eqi '^[0-9]+x[0-9]+$$' && echo ok),ok)
    $(error MAX_SCREEN_SIZE must be WIDTHxHEIGHT, e.g. MAX_SCREEN_SIZE=1920x1080)
  endif
  # Below the smallest entry of either table nothing is selectable, and the
  # firmware default -- which may well be larger -- is what you get instead.
  ifneq ($(shell test $(MAX_SCREEN_W) -ge 1024 && test $(MAX_SCREEN_H) -ge 768 && echo ok),ok)
    $(warning MAX_SCREEN_SIZE=$(MAX_SCREEN_SIZE) is below 1024x768, the smallest preferred mode: no mode will be selected and the firmware default is kept)
  endif
  SCREEN_MAX_CFLAGS = -DSCREEN_MAX_WIDTH=$(MAX_SCREEN_W)U -DSCREEN_MAX_HEIGHT=$(MAX_SCREEN_H)U
else
  SCREEN_MAX_CFLAGS =
endif

UEFI_SCREEN_CFLAGS = $(SCREEN_PREF_CFLAGS) $(SCREEN_MAX_CFLAGS)
KERNEL_SCREEN_CFLAGS = $(SCREEN_PREF_CFLAGS) $(SCREEN_MAX_CFLAGS)

MKFS_FAT = mkfs.fat
MTOOLS = mcopy

# Directories
BUILD_DIR = build

# ---------------------------------------------------------------------------
# `make packages' builds the packages that are not on the image and `make
# packages clean' removes them; the ones on the image belong to `make' and
# `make distclean' (packages/packages.mk).  The two words of the second are one
# command: `clean' then means those packages and not build/.  Any other mix of
# the two is refused, for it could be meant either way.
# ---------------------------------------------------------------------------
PACKAGES_ONLY :=
ifeq ($(strip $(MAKECMDGOALS)),packages)
  PACKAGES_ONLY := build
else ifeq ($(strip $(MAKECMDGOALS)),packages clean)
  PACKAGES_ONLY := clean
else ifneq ($(and $(filter packages,$(MAKECMDGOALS)),$(filter clean distclean,$(MAKECMDGOALS))),)
  $(error "make packages clean" removes packages, "make clean" the build files: run the others by themselves)
endif

# ---------------------------------------------------------------------------
# Build-mode stamp: a kernel must be linked from objects that were ALL
# compiled with the same DEBUG/CRASH_VERBOSE flags.  Nothing here tracks
# header or flag dependencies, so switching modes (or two people building in
# the same tree with different flags -- observed: DEBUG=1 from the terminal
# and plain builds from tooling) quietly produced kernels linked from a MIX
# of debug and non-debug objects.  That is not cosmetic: DEBUG memory.c
# poisons freed pages where non-DEBUG code assumes the allocator zeroes
# them, and the resulting kernels failed in ways no single-mode build does.
# The stamp records the mode of the objects in $(BUILD_DIR); when the
# requested mode differs, every kernel object is removed first.  Not when only
# packages are built or removed: no kernel comes of that.
# ---------------------------------------------------------------------------
BUILD_MODE := DEBUG=$(DEBUG)/CRASH_VERBOSE=$(CRASH_VERBOSE)
MODE_STAMP := $(BUILD_DIR)/.build-mode
ifeq ($(PACKAGES_ONLY),)
$(shell mkdir -p $(BUILD_DIR);   if [ ! -f $(MODE_STAMP) ] || [ "$$(cat $(MODE_STAMP) 2>/dev/null)" != "$(BUILD_MODE)" ]; then     if ls $(BUILD_DIR)/*.o >/dev/null 2>&1; then       echo "build mode changed to $(BUILD_MODE): cleaning kernel objects" >&2;       rm -f $(BUILD_DIR)/*.o; rm -rf $(BUILD_DIR)/acpica; rm -rf $(BUILD_DIR)/fs; rm -rf $(BUILD_DIR)/w;     fi;     printf '%s' "$(BUILD_MODE)" > $(MODE_STAMP);   fi)
endif

KERNEL_DIR = kernel
BOOT_DIR = boot
USER_DIR = user/bin

# UEFI/GNU-EFI paths
EFI_INCLUDES = -I/usr/include/efi -I/usr/include/efi/x86_64
EFI_LIBS = /usr/lib/crt0-efi-x86_64.o
EFI_LDS = /usr/lib/elf_x86_64_efi.lds

# Compiler flags for kernel
BUILD_DATE := $(shell LC_ALL=C date -u '+%a %b %-d %H:%M:%S UTC %Y')
# The kernel runs on the CURRENT task's FPU register file, and that file only
# reaches the task's save area at the next context switch -- so one
# compiler-generated XMM move in kernel code silently rewrites a running
# program's floating-point state, and the corrupted values are what get saved.
# Interrupt entry already saves XMM0-15, but the syscall path does not, so
# codegen is kept integer-only here.  fb.c is the one deliberate exception (see
# its per-file flags below): it uses SSE for the framebuffer blits and brackets
# them with kernel_fpu_begin()/kernel_fpu_end().
# Header dependencies.
#
# Every kernel object has a rule naming only its .c file, so a change to a
# HEADER rebuilt nothing at all: the objects whose .c happened to be touched
# picked up the new definitions and the rest kept the old ones.  Where the
# header describes a layout -- task_t and everything reachable from it, which
# is most of them -- that is not a stale build, it is one kernel compiled
# against two different structure layouts, reading each other's fields at the
# wrong offsets.  It presents as corruption with no bad code anywhere in it,
# and the only way back is to remember to rebuild by hand.
#
# -MMD writes the list of headers each object really used next to it, -MP adds
# a do-nothing rule for each so that DELETING or renaming a header is not an
# error, and the -include below feeds them back to make.  System headers are
# excluded (-MMD rather than -MD); with -nostdinc there are none anyway.
DEPFLAGS = -MMD -MP

# -fno-strict-aliasing: the kernel and our userland read structures through
# other pointer types (checksums sum headers as 16-bit words, and more).  With
# -O2's type-based alias analysis GCC is free to drop the stores before such
# reads -- the UDP pseudo-header lost its addresses and every DHCP packet
# carried a wrong checksum.  -O0 never did this, so the code was written
# against these semantics.
#
# -mcmodel=kernel: the image is linked into the top 2 GB of the address
# space, so every symbol is reached by a direct call or a sign-extended
# 32-bit address instead of a 64-bit constant and an indirect call.
# -g and the unwind tables cost nothing at run time: both end up in files
# beside the kernel (the debug file, and the compact table made from
# .eh_frame that kernel/ke/unwind.c reads).
#
# __LIKEOS_KERNEL_IMAGE__: this is the kernel itself, not a piece of it in a
# host test, where neither the per-CPU area nor the handler of a BUG() exists
# (kernel/ke/preempt.h, kernel/uapi/bug.h).
KERNEL_CFLAGS = $(DEPFLAGS) \
			-O2 -fno-strict-aliasing -m64 -ffreestanding -nostdlib -nostdinc -fno-builtin \
			-mno-sse -mno-sse2 -mno-mmx -mno-80387 \
			-fstack-protector-strong -mstack-protector-guard=tls \
			-mstack-protector-guard-reg=gs -mstack-protector-guard-offset=104 \
			-mno-red-zone -mcmodel=kernel -fno-pic -Wall -Wextra \
			-g -fasynchronous-unwind-tables \
			-Werror=implicit-function-declaration \
			-Werror=misleading-indentation \
			-I. -I$(KERNEL_DIR)/hal/acpica/include \
			-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DACPI_USE_BUILTIN_STDARG \
			-D__LIKEOS_KERNEL_IMAGE__ \
			-U__linux__ -U_LINUX -Ulinux \
			-DXHCI_USE_INTERRUPTS=1 $(SERIAL_CFLAGS) $(USB_SERIAL_CFLAGS) \
			$(KERNEL_SCREEN_CFLAGS) \
			-DBUILD_DATE='"$(BUILD_DATE)"' \
			-DLIKEOS_VERSION='"$(LIKEOS_VERSION)"' \
			$(KERNEL_DEBUG_CFLAGS)

# Extra flags for ACPICA sources (suppress upstream warnings)
# -U__linux__ -U_LINUX: prevent ACPICA from selecting aclinux.h (GCC defines
#   __linux__ even with -ffreestanding; we want our aclikeos.h instead).
ACPICA_CFLAGS = $(KERNEL_CFLAGS) -DACPI_USE_BUILTIN_STDARG \
			-U__linux__ -U_LINUX -Ulinux \
			-Wno-unused-parameter -Wno-unused-variable \
			-Wno-implicit-fallthrough -Wno-sign-compare -Wno-missing-field-initializers \
			-Wno-type-limits -Wno-override-init

# ACPICA source files (auto-discovered, excluding debugger/disassembler/dump)
ACPICA_DIR = $(KERNEL_DIR)/hal/acpica
ACPICA_SRCS = $(shell find $(ACPICA_DIR) -name '*.c' \
			-not -path '*/debugger/*' -not -path '*/disassembler/*' \
			-not -name 'rsdump.c' -not -name 'rsdumpinfo.c' | sort)
ACPICA_OBJS = $(patsubst $(ACPICA_DIR)/%.c,$(BUILD_DIR)/acpica/%.o,$(ACPICA_SRCS))

# Filesystem drivers made of several files: kernel/fs/<driver>/*.c, objects
# in $(BUILD_DIR)/fs/<driver>/ (same-named files of two drivers never clash).
EXT4_OBJS = $(addprefix $(BUILD_DIR)/fs/ext4/, \
	super.o csum.o lock.o buffer.o balloc.o ialloc.o mballoc.o inode.o \
	extents.o indirect.o namei.o hash.o dir.o file.o symlink.o xattr.o \
	ops.o journal.o resize.o)
FAT32_OBJS = $(addprefix $(BUILD_DIR)/fs/fat32/, \
	misc.o lock.o devio.o cache.o fatent.o nls.o namei.o inode.o dir.o \
	commit.o file.o xattr.o)
NTFS_OBJS = $(addprefix $(BUILD_DIR)/fs/ntfs/, \
	super.o misc.o bdev.o mft.o attrib.o runlist.o inode.o aops.o \
	compress.o unistr.o index.o dir.o ea.o xattr.o reparse.o security.o \
	lcnalloc.o file.o namei.o logfile.o)
EXFAT_OBJS = $(addprefix $(BUILD_DIR)/fs/exfat/, \
	super.o misc.o cache.o fatent.o balloc.o nls.o inode.o dir.o namei.o \
	file.o)

# Compiler flags for userspace programs
USER_CFLAGS = -O2 -fno-strict-aliasing -m64 -ffreestanding -nostdlib -nostdinc -fno-builtin \
			-fstack-protector-strong -mno-red-zone -mcmodel=small -fno-pic -Wall -Wextra \
			-I$(USER_DIR)

# Compiler flags for UEFI bootloader
UEFI_CFLAGS = -fstack-protector-strong -mstack-protector-guard=global -fpic -fshort-wchar -mno-red-zone \
              -maccumulate-outgoing-args $(EFI_INCLUDES) -DEFI_FUNCTION_WRAPPER \
              $(UEFI_SCREEN_CFLAGS)

# Linker flags
# --orphan-handling=error: every section has its place in kernel.lds.
KERNEL_LDFLAGS = -nostdlib -static --build-id=sha1 --orphan-handling=error \
	-z max-page-size=0x1000 -z noexecstack

# The kernel's nasm sources.  The hints for stack traces in them
# (kernel/ke/orc.inc) mark their places with labels named ..@N.here, which
# nasm writes into the symbol table; nobody wants to see those.
KERNEL_NASM = nasm -f elf64 $< -o $@ && $(OBJCOPY) -w -N '..@*' $@
UEFI_LDFLAGS = -nostdlib -znocombreloc -T $(EFI_LDS) -shared -Bsymbolic

# Kernel object files
KERNEL_OBJS = $(BUILD_DIR)/init.o \
			  $(BUILD_DIR)/userinit.o \
			  $(BUILD_DIR)/xhci_boot.o \
			  $(BUILD_DIR)/storage.o \
              $(BUILD_DIR)/console.o \
              $(BUILD_DIR)/sysfont.o \
              $(BUILD_DIR)/unicode.o \
              $(BUILD_DIR)/cursor.o \
              $(BUILD_DIR)/fb.o \
              $(BUILD_DIR)/vmsvga2.o \
              $(BUILD_DIR)/vmsvga2_hw.o \
              $(BUILD_DIR)/vmsvga2_fifo.o \
              $(BUILD_DIR)/vmsvga2_irq.o \
              $(BUILD_DIR)/vmsvga2_gmr.o \
              $(BUILD_DIR)/vmsvga2_cursor.o \
              $(BUILD_DIR)/fbdev.o \
              $(BUILD_DIR)/drm_drv.o \
              $(BUILD_DIR)/drm_console.o \
              $(BUILD_DIR)/drm_gem.o \
              $(BUILD_DIR)/drm_dirty.o \
              $(BUILD_DIR)/drm_fence.o \
              $(BUILD_DIR)/drm_kms.o \
              $(BUILD_DIR)/drm_syncobj.o \
              $(BUILD_DIR)/drm_edid.o \
              $(BUILD_DIR)/drm_edid_parse.o \
              $(BUILD_DIR)/drm_modes.o \
              $(BUILD_DIR)/drm_mode_object.o \
              $(BUILD_DIR)/drm_property.o \
              $(BUILD_DIR)/drm_plane.o \
              $(BUILD_DIR)/drm_framebuffer.o \
              $(BUILD_DIR)/drm_connector.o \
              $(BUILD_DIR)/drm_probe_helper.o \
              $(BUILD_DIR)/drm_crtc.o \
              $(BUILD_DIR)/drm_vblank.o \
              $(BUILD_DIR)/drm_vblank_work.o \
              $(BUILD_DIR)/drm_dumb_buffers.o \
              $(BUILD_DIR)/drm_lease.o \
              $(BUILD_DIR)/drm_edid_core.o \
              $(BUILD_DIR)/drm_displayid.o \
              $(BUILD_DIR)/drm_eld.o \
              $(BUILD_DIR)/drm_edid_tables.o \
              $(BUILD_DIR)/drm_fourcc.o \
              $(BUILD_DIR)/drm_rect.o \
              $(BUILD_DIR)/drm_damage_helper.o \
              $(BUILD_DIR)/drm_atomic_helper.o \
              $(BUILD_DIR)/drm_fence_array.o \
              $(BUILD_DIR)/drm_fence_chain.o \
              $(BUILD_DIR)/drm_fence_unwrap.o \
              $(BUILD_DIR)/drm_sync_file.o \
              $(BUILD_DIR)/drm_resv.o \
              $(BUILD_DIR)/drm_blend.o \
              $(BUILD_DIR)/drm_color_mgmt.o \
              $(BUILD_DIR)/drm_hdmi_infoframe.o \
              $(BUILD_DIR)/drm_hdmi_helper.o \
              $(BUILD_DIR)/drm_scdc_helper.o \
              $(BUILD_DIR)/drm_dp_dual_mode_helper.o \
              $(BUILD_DIR)/drm_dp_helper.o \
              $(BUILD_DIR)/drm_dsc_helper.o \
              $(BUILD_DIR)/i915_pci.o \
              $(BUILD_DIR)/i915_drv.o \
              $(BUILD_DIR)/i915_uncore.o \
              $(BUILD_DIR)/i915_gtt.o \
              $(BUILD_DIR)/i915_ggtt_view.o \
              $(BUILD_DIR)/i915_irq.o \
              $(BUILD_DIR)/intel_vbt_parse.o \
              $(BUILD_DIR)/intel_opregion.o \
              $(BUILD_DIR)/intel_dp_aux.o \
              $(BUILD_DIR)/intel_power.o \
              $(BUILD_DIR)/intel_cdclk.o \
              $(BUILD_DIR)/intel_dpll.o \
              $(BUILD_DIR)/intel_ddi.o \
              $(BUILD_DIR)/intel_dp.o \
              $(BUILD_DIR)/intel_pps.o \
              $(BUILD_DIR)/intel_backlight.o \
              $(BUILD_DIR)/intel_gmbus.o \
              $(BUILD_DIR)/intel_infoframe.o \
              $(BUILD_DIR)/intel_audio.o \
              $(BUILD_DIR)/intel_hdmi.o \
              $(BUILD_DIR)/intel_hotplug.o \
              $(BUILD_DIR)/intel_pmdemand.o \
              $(BUILD_DIR)/intel_dmc_parse.o \
              $(BUILD_DIR)/intel_dmc.o \
              $(BUILD_DIR)/intel_skl_wm.o \
              $(BUILD_DIR)/intel_hsw_wm.o \
              $(BUILD_DIR)/intel_cdclk_set.o \
              $(BUILD_DIR)/intel_bw.o \
              $(BUILD_DIR)/i915_firmware.o \
              $(BUILD_DIR)/i915_workarounds.o \
              $(BUILD_DIR)/i915_mocs.o \
              $(BUILD_DIR)/i915_vma.o \
              $(BUILD_DIR)/intel_display.o \
              $(BUILD_DIR)/intel_display_driver.o \
              $(BUILD_DIR)/intel_plane.o \
              $(BUILD_DIR)/intel_plane_props.o \
              $(BUILD_DIR)/intel_dp_link_training.o \
              $(BUILD_DIR)/intel_legacy_color.o \
              $(BUILD_DIR)/intel_connector.o \
              $(BUILD_DIR)/intel_vrr.o \
              $(BUILD_DIR)/intel_color.o \
              $(BUILD_DIR)/intel_vblank.o \
              $(BUILD_DIR)/intel_hdmi_feat.o \
              $(BUILD_DIR)/intel_vdsc.o \
              $(BUILD_DIR)/intel_qp_tables.o \
              $(BUILD_DIR)/intel_dsc_caps.o \
              $(BUILD_DIR)/intel_dp_dsc.o \
              $(BUILD_DIR)/drm_atomic.o \
              $(BUILD_DIR)/i915_rps.o \
              $(BUILD_DIR)/i915_guc.o \
              $(BUILD_DIR)/intel_dpll_calc.o \
              $(BUILD_DIR)/intel_dpll_icl.o \
              $(BUILD_DIR)/intel_dpll_bxt.o \
              $(BUILD_DIR)/intel_dpll_hsw.o \
              $(BUILD_DIR)/intel_snps_phy.o \
              $(BUILD_DIR)/i915_lmem.o \
              $(BUILD_DIR)/intel_tc.o \
              $(BUILD_DIR)/intel_cx0_phy.o \
              $(BUILD_DIR)/intel_lt_phy.o \
              $(BUILD_DIR)/intel_legacy_display.o \
              $(BUILD_DIR)/intel_legacy_clock.o \
              $(BUILD_DIR)/intel_legacy_dpll.o \
              $(BUILD_DIR)/intel_legacy_plane.o \
              $(BUILD_DIR)/intel_legacy_wm.o \
              $(BUILD_DIR)/intel_legacy_fdi.o \
              $(BUILD_DIR)/intel_legacy_vlv.o \
              $(BUILD_DIR)/intel_legacy_gmbus.o \
              $(BUILD_DIR)/intel_legacy_vbt.o \
              $(BUILD_DIR)/intel_legacy_panel.o \
              $(BUILD_DIR)/intel_legacy_lvds.o \
              $(BUILD_DIR)/intel_legacy_crt.o \
              $(BUILD_DIR)/intel_legacy_hdmi.o \
              $(BUILD_DIR)/intel_legacy_dp.o \
              $(BUILD_DIR)/intel_legacy_sdvo.o \
              $(BUILD_DIR)/intel_legacy_dvo.o \
              $(BUILD_DIR)/intel_legacy_tv.o \
              $(BUILD_DIR)/intel_legacy_dsi.o \
              $(BUILD_DIR)/i915_ppgtt.o \
              $(BUILD_DIR)/i915_legacy_uncore.o \
              $(BUILD_DIR)/i915_legacy_gtt.o \
              $(BUILD_DIR)/i915_legacy_fence.o \
              $(BUILD_DIR)/i915_legacy_ring.o \
              $(BUILD_DIR)/i915_legacy_renderstate.o \
              $(BUILD_DIR)/i915_legacy_wa.o \
              $(BUILD_DIR)/i915_legacy_irq.o \
              $(BUILD_DIR)/i915_legacy_rps.o \
              $(BUILD_DIR)/i915_lrc.o \
              $(BUILD_DIR)/i915_step.o \
              $(BUILD_DIR)/i915_wa_lists.o \
              $(BUILD_DIR)/i915_mcr.o \
              $(BUILD_DIR)/i915_renderstate_gen9.o \
              $(BUILD_DIR)/i915_engine.o \
              $(BUILD_DIR)/i915_execlists.o \
              $(BUILD_DIR)/i915_request.o \
              $(BUILD_DIR)/i915_gem_context.o \
              $(BUILD_DIR)/i915_gem.o \
              $(BUILD_DIR)/i915_fence.o \
              $(BUILD_DIR)/i915_gem_execbuf.o \
              $(BUILD_DIR)/i915_query.o \
              $(BUILD_DIR)/i915_ioctl.o \
              $(BUILD_DIR)/firmware.o \
              $(BUILD_DIR)/vmw_drv.o \
              $(BUILD_DIR)/vmw_mob.o \
              $(BUILD_DIR)/vmw_dirty.o \
              $(BUILD_DIR)/vmw_surface.o \
              $(BUILD_DIR)/vmw_context.o \
              $(BUILD_DIR)/vmw_execbuf.o \
              $(BUILD_DIR)/vmw_stdu.o \
              $(BUILD_DIR)/vmw_msg.o \
              $(BUILD_DIR)/vmw_overlay.o \
              $(BUILD_DIR)/vmw_kms.o \
              $(BUILD_DIR)/vmw_fence.o \
              $(BUILD_DIR)/vmw_ioctl.o \
              $(BUILD_DIR)/vmw_cursor.o \
              $(BUILD_DIR)/vmw_cmdbuf.o \
              $(BUILD_DIR)/vmw_resource.o \
              $(BUILD_DIR)/vmw_cmd_reserve.o \
              $(BUILD_DIR)/vmw_binding.o \
              $(BUILD_DIR)/vmw_so.o \
              $(BUILD_DIR)/vmw_cmdbuf_res.o \
              $(BUILD_DIR)/vmw_execbuf_cmds.o \
              $(BUILD_DIR)/vmw_blit.o \
              $(BUILD_DIR)/vmw_devcaps.o \
              $(BUILD_DIR)/vmw_gmrid.o \
              $(BUILD_DIR)/vmw_scrn.o \
              $(BUILD_DIR)/vmw_ldu.o \
              $(BUILD_DIR)/vmw_connector.o \
              $(BUILD_DIR)/vmw_pm.o \
              $(BUILD_DIR)/vmw_kms_atomic.o \
              $(BUILD_DIR)/evdev.o \
              $(BUILD_DIR)/input_core.o \
              $(BUILD_DIR)/input_mt.o \
              $(BUILD_DIR)/interrupt.o \
              $(BUILD_DIR)/interrupt_c.o \
              $(BUILD_DIR)/gdt.o \
              $(BUILD_DIR)/gdt_c.o \
              $(BUILD_DIR)/keyboard.o \
              $(BUILD_DIR)/keymap.o \
			  $(BUILD_DIR)/serial.o \
              $(BUILD_DIR)/mouse.o \
              $(BUILD_DIR)/mousedev.o \
              $(BUILD_DIR)/vmmouse.o \
              $(BUILD_DIR)/memory.o \
			  $(BUILD_DIR)/stack_switch.o \
			  $(BUILD_DIR)/slab.o $(BUILD_DIR)/shm.o $(BUILD_DIR)/sysv_sem.o \
			  $(BUILD_DIR)/mm_rwsem.o \
			  $(BUILD_DIR)/page_use.o \
			  $(BUILD_DIR)/mm_regions.o \
			  $(BUILD_DIR)/scrollbar.o \
			  $(BUILD_DIR)/vfs.o \
			  $(BUILD_DIR)/frlock.o \
			  $(BUILD_DIR)/flock.o \
			  $(BUILD_DIR)/devfs.o \
			  $(BUILD_DIR)/chrdev.o \
			  $(BUILD_DIR)/tty.o \
			  $(BUILD_DIR)/vt.o \
			  $(BUILD_DIR)/pci.o \
			  $(BUILD_DIR)/pci_ecam.o \
			  $(BUILD_DIR)/pci_msi.o \
			  $(BUILD_DIR)/pci_pm.o \
			  $(BUILD_DIR)/pci_vmd.o \
			  $(BUILD_DIR)/pci_driver.o \
			  $(BUILD_DIR)/block.o \
			  $(BUILD_DIR)/xhci.o \
			  $(FAT32_OBJS) \
			  $(BUILD_DIR)/pagecache.o \
			  $(BUILD_DIR)/dcache.o \
			  $(BUILD_DIR)/pathbuf.o \
			  $(BUILD_DIR)/icache.o \
			  $(EXT4_OBJS) \
			  $(NTFS_OBJS) \
			  $(EXFAT_OBJS) \
			  $(BUILD_DIR)/isofs.o \
			  $(BUILD_DIR)/usb.o \
			  $(BUILD_DIR)/usb_serial.o \
			  $(BUILD_DIR)/usb_msd.o \
			  $(BUILD_DIR)/usb_sysfs.o \
			  $(BUILD_DIR)/usb_hid.o \
			  $(BUILD_DIR)/ps2.o \
			  $(BUILD_DIR)/ioapic.o \
			  $(BUILD_DIR)/timer.o \
			  $(BUILD_DIR)/sched.o \
			  $(BUILD_DIR)/fpu.o \
			  $(BUILD_DIR)/hrtimer.o \
			  $(BUILD_DIR)/posix_timers.o \
			  $(BUILD_DIR)/irq.o \
			  $(BUILD_DIR)/irq_matrix.o \
			  $(BUILD_DIR)/irq_gsi.o \
			  $(BUILD_DIR)/irq_affinity.o \
			  $(BUILD_DIR)/completion.o \
			  $(BUILD_DIR)/mutex.o \
			  $(BUILD_DIR)/waitq.o \
			  $(BUILD_DIR)/rcu.o \
			  $(BUILD_DIR)/cpumask.o \
			  $(BUILD_DIR)/ida.o \
			  $(BUILD_DIR)/syscall.o \
			  $(BUILD_DIR)/syscall_c.o \
			  $(BUILD_DIR)/uaccess.o \
			  $(BUILD_DIR)/fs_read_write.o \
			  $(BUILD_DIR)/fs_file.o \
			  $(BUILD_DIR)/fs_namei.o \
			  $(BUILD_DIR)/fs_open.o \
			  $(BUILD_DIR)/fs_stat.o \
			  $(BUILD_DIR)/fs_readdir.o \
			  $(BUILD_DIR)/fs_xattr.o \
			  $(BUILD_DIR)/fs_ioctl.o \
			  $(BUILD_DIR)/fs_pseudofs.o \
			  $(BUILD_DIR)/fs_sysfs.o \
			  $(BUILD_DIR)/fs_procfs.o \
			  $(BUILD_DIR)/fs_tmpfs.o \
			  $(BUILD_DIR)/fs_eventfd.o \
			  $(BUILD_DIR)/fs_timerfd.o \
			  $(BUILD_DIR)/fs_signalfd.o \
			  $(BUILD_DIR)/fs_inotify.o \
			  $(BUILD_DIR)/fs_sync.o \
			  $(BUILD_DIR)/fs_mount.o \
			  $(BUILD_DIR)/fs_kmsg.o \
			  $(BUILD_DIR)/fs_devevent.o \
			  $(BUILD_DIR)/fs_efivars.o \
			  $(BUILD_DIR)/mm_mmap.o \
			  $(BUILD_DIR)/mm_mprotect.o \
			  $(BUILD_DIR)/mm_madvise.o \
			  $(BUILD_DIR)/mm_vmscan.o \
			  $(BUILD_DIR)/mm_vmalloc.o \
			  $(BUILD_DIR)/mm_pti.o \
			  $(BUILD_DIR)/mm_mremap.o \
			  $(BUILD_DIR)/ke_fork.o \
			  $(BUILD_DIR)/ke_exit.o \
			  $(BUILD_DIR)/ke_exec.o \
			  $(BUILD_DIR)/ke_process.o \
			  $(BUILD_DIR)/ke_time.o \
			  $(BUILD_DIR)/ke_vdso.o \
			  $(BUILD_DIR)/ke_vdso_blob.o \
			  $(BUILD_DIR)/ke_system.o \
			  $(BUILD_DIR)/sched_syscalls.o \
			  $(BUILD_DIR)/futex_syscalls.o \
			  $(BUILD_DIR)/ke_ptrace.o \
			  $(BUILD_DIR)/net_syscalls.o \
			  $(BUILD_DIR)/elf_loader.o \
			  $(BUILD_DIR)/script_loader.o \
			  $(BUILD_DIR)/pipe.o \
			  $(BUILD_DIR)/stack_guard.o \
			  $(BUILD_DIR)/bug.o \
			  $(BUILD_DIR)/kallsyms.o \
			  $(BUILD_DIR)/modmap.o \
			  $(BUILD_DIR)/unwind.o \
			  $(BUILD_DIR)/stacktrace.o \
			  $(BUILD_DIR)/pointer.o \
			  $(BUILD_DIR)/signal.o \
			  $(BUILD_DIR)/lapic.o \
			  $(BUILD_DIR)/cpu_pstate.o \
			  $(BUILD_DIR)/acpi.o \
			  $(BUILD_DIR)/hal_efi.o \
			  $(BUILD_DIR)/efi_loadopt.o \
			  $(ACPICA_OBJS) \
			  $(BUILD_DIR)/percpu.o \
			  $(BUILD_DIR)/cpu_area.o \
			  $(BUILD_DIR)/umip.o \
			  $(BUILD_DIR)/smp.o \
			  $(BUILD_DIR)/ap_trampoline.o \
			  $(BUILD_DIR)/futex.o \
			  $(BUILD_DIR)/cred.o \
			  $(BUILD_DIR)/task_path.o \
			  $(BUILD_DIR)/net.o \
			  $(BUILD_DIR)/e1000.o \
			  $(BUILD_DIR)/e1000e.o \
			  $(BUILD_DIR)/rtl8139.o \
			  $(BUILD_DIR)/pcnet32.o \
			  $(BUILD_DIR)/ne2k.o \
			  $(BUILD_DIR)/vmxnet3.o \
			  $(BUILD_DIR)/eepro100.o \
			  $(BUILD_DIR)/igb.o \
			  $(BUILD_DIR)/tulip.o \
			  $(BUILD_DIR)/ethernet.o \
			  $(BUILD_DIR)/arp.o \
			  $(BUILD_DIR)/ipv4.o \
			  $(BUILD_DIR)/icmp.o \
			  $(BUILD_DIR)/udp.o \
			  $(BUILD_DIR)/tcp.o \
			  $(BUILD_DIR)/tcp_input.o \
			  $(BUILD_DIR)/tcp_output.o \
			  $(BUILD_DIR)/tcp_timer.o \
			  $(BUILD_DIR)/tcp_ipv4.o \
			  $(BUILD_DIR)/tcp_minisocks.o \
			  $(BUILD_DIR)/tcp_sack.o \
			  $(BUILD_DIR)/tcp_recovery.o \
			  $(BUILD_DIR)/tcp_rate.o \
			  $(BUILD_DIR)/tcp_cong.o \
			  $(BUILD_DIR)/tcp_cubic.o \
			  $(BUILD_DIR)/net_rbtree.o \
			  $(BUILD_DIR)/dhcp.o \
			  $(BUILD_DIR)/socket.o \
			  $(BUILD_DIR)/poll.o \
			  $(BUILD_DIR)/eventpoll.o \
			  $(BUILD_DIR)/random.o \
			  $(BUILD_DIR)/route.o \
			  $(BUILD_DIR)/dns.o \
			  $(BUILD_DIR)/igmp.o \
			  $(BUILD_DIR)/unix_socket.o \
			  $(BUILD_DIR)/skb.o \
			  $(BUILD_DIR)/softirq.o \
			  $(BUILD_DIR)/ratelimit.o \
			  $(BUILD_DIR)/netstats.o \
			  $(BUILD_DIR)/net_dev.o \
			  $(BUILD_DIR)/net_sysfs.o \
			  $(BUILD_DIR)/napi.o \
			  $(BUILD_DIR)/net_timer.o \
			  $(BUILD_DIR)/neighbour.o \
			  $(BUILD_DIR)/fib.o \
			  $(BUILD_DIR)/dst.o \
			  $(BUILD_DIR)/ip_input.o \
			  $(BUILD_DIR)/ip_output.o \
			  $(BUILD_DIR)/ip_options.o \
			  $(BUILD_DIR)/ip_fragment.o \
			  $(BUILD_DIR)/inet_frag.o \
			  $(BUILD_DIR)/raw.o \
			  $(BUILD_DIR)/datagram.o

# Intel audio DSP (cAVS/ACE, IPC4 firmware, topology) and SoundWire.
SOF_OBJS = $(BUILD_DIR)/sof_pci.o \
	   $(BUILD_DIR)/sof_dsp.o \
	   $(BUILD_DIR)/sof_loader.o \
	   $(BUILD_DIR)/sof_ipc4.o \
	   $(BUILD_DIR)/sof_pcm.o \
	   $(BUILD_DIR)/sof_topology.o \
	   $(BUILD_DIR)/sof_acpi.o \
	   $(BUILD_DIR)/sdw_intel.o \
	   $(BUILD_DIR)/sdw_bus.o \
	   $(BUILD_DIR)/sdw_cs42l43.o \
	   $(BUILD_DIR)/sdca.o

# Sound (kernel/dev/sound): the PCM/mixer core behind /dev/audioN, /dev/dsp
# and /dev/mixer, the HD Audio controller with its codec drivers, AC'97,
# the Ensoniq AudioPCI and the Intel audio DSP with SoundWire.
SOUND_OBJS = $(BUILD_DIR)/snd_core.o \
	     $(BUILD_DIR)/snd_pcm.o \
	     $(BUILD_DIR)/snd_ctl.o \
	     $(BUILD_DIR)/snd_oss.o \
	     $(BUILD_DIR)/hda_controller.o \
	     $(BUILD_DIR)/hda_stream.o \
	     $(BUILD_DIR)/hda_pci_ids.o \
	     $(BUILD_DIR)/hda_codec.o \
	     $(BUILD_DIR)/hda_parse.o \
	     $(BUILD_DIR)/hda_generic.o \
	     $(BUILD_DIR)/hda_group.o \
	     $(BUILD_DIR)/hda_realtek.o \
	     $(BUILD_DIR)/hda_conexant.o \
	     $(BUILD_DIR)/hda_idt.o \
	     $(BUILD_DIR)/hda_analog.o \
	     $(BUILD_DIR)/hda_cirrus.o \
	     $(BUILD_DIR)/hda_via.o \
	     $(BUILD_DIR)/hda_ca0132.o \
	     $(BUILD_DIR)/hda_vm.o \
	     $(BUILD_DIR)/hda_hdmi.o \
	     $(BUILD_DIR)/ac97_codec.o \
	     $(BUILD_DIR)/ac97_ich.o \
	     $(BUILD_DIR)/es1371.o \
	     $(SOF_OBJS)
KERNEL_OBJS += $(SOUND_OBJS)

# Storage (kernel/dev/ata, kernel/dev/block): the AHCI host controller
# driver, the ATA/ATAPI command layer with its SCSI translation, and the
# extended block layer (request queues, disks, partitions, device nodes,
# sysfs/procfs).  Contracts: kernel/dev/ata/ahci.h, kernel/dev/ata/ata.h,
# kernel/dev/block/blkdev.h.
STORAGE_OBJS = $(BUILD_DIR)/ahci_pci.o \
	       $(BUILD_DIR)/ahci_hba.o \
	       $(BUILD_DIR)/ahci_irq.o \
	       $(BUILD_DIR)/ahci_dma.o \
	       $(BUILD_DIR)/ahci_port.o \
	       $(BUILD_DIR)/ahci_pmp.o \
	       $(BUILD_DIR)/ahci_cmd.o \
	       $(BUILD_DIR)/ahci_eh.o \
	       $(BUILD_DIR)/ahci_debug.o \
	       $(BUILD_DIR)/ata_core.o \
	       $(BUILD_DIR)/ata_rw.o \
	       $(BUILD_DIR)/ata_features.o \
	       $(BUILD_DIR)/ata_pm.o \
	       $(BUILD_DIR)/ata_smart.o \
	       $(BUILD_DIR)/ata_trim.o \
	       $(BUILD_DIR)/ata_security.o \
	       $(BUILD_DIR)/atapi.o \
	       $(BUILD_DIR)/ata_sat.o \
	       $(BUILD_DIR)/blk_queue.o \
	       $(BUILD_DIR)/blk_work.o \
	       $(BUILD_DIR)/blk_softirq.o \
	       $(BUILD_DIR)/genhd.o \
	       $(BUILD_DIR)/partition.o \
	       $(BUILD_DIR)/blkdev_node.o \
	       $(BUILD_DIR)/blk_sysfs.o \
	       $(BUILD_DIR)/blk_mq.o \
	       $(BUILD_DIR)/blk_mq_tag.o \
	       $(BUILD_DIR)/blk_mq_cpumap.o \
	       $(BUILD_DIR)/blk_integrity.o \
	       $(BUILD_DIR)/blk_zoned.o \
	       $(BUILD_DIR)/blk_pr.o \
	       $(BUILD_DIR)/blk_settings.o \
	       $(BUILD_DIR)/blk_holder.o
KERNEL_OBJS += $(STORAGE_OBJS)

# Device-mapper (kernel/dev/md): mapped devices, the I/O path, tables,
# the targets linear/striped/error/zero, the control interface
# (/dev/mapper/control, struct dm_ioctl v4: kernel/uapi/dm_ioctl.h) and
# the kernel glue.  Internal contract: kernel/dev/md/dm_int.h.
DM_OBJS = $(BUILD_DIR)/dm_core.o \
	  $(BUILD_DIR)/dm_io.o \
	  $(BUILD_DIR)/dm_table.o \
	  $(BUILD_DIR)/dm_target.o \
	  $(BUILD_DIR)/dm_ioctl.o \
	  $(BUILD_DIR)/dm_dev.o
KERNEL_OBJS += $(DM_OBJS)

# NVMe host driver (kernel/dev/nvme): the transport-independent core
# (controller, admin commands, namespaces, I/O, multipath, zoned
# namespaces, reservations, ioctls, character devices, debug) and the
# PCI Express transport.  Contracts: kernel/dev/nvme/nvme_spec.h (on-wire
# definitions), nvme.h (core), nvme_pci.h (transport),
# kernel/dev/block/blk_mq.h (multi-queue block layer).
NVME_OBJS = $(BUILD_DIR)/nvme_core.o \
	    $(BUILD_DIR)/nvme_admin.o \
	    $(BUILD_DIR)/nvme_constants.o \
	    $(BUILD_DIR)/nvme_hwmon.o \
	    $(BUILD_DIR)/nvme_sysfs.o \
	    $(BUILD_DIR)/nvme_ns.o \
	    $(BUILD_DIR)/nvme_io.o \
	    $(BUILD_DIR)/nvme_mpath.o \
	    $(BUILD_DIR)/nvme_zns.o \
	    $(BUILD_DIR)/nvme_pr.o \
	    $(BUILD_DIR)/nvme_feat_ns.o \
	    $(BUILD_DIR)/nvme_ioctl.o \
	    $(BUILD_DIR)/nvme_chrdev.o \
	    $(BUILD_DIR)/nvme_admin_ops.o \
	    $(BUILD_DIR)/nvme_debug.o \
	    $(BUILD_DIR)/nvme_fault_inject.o \
	    $(BUILD_DIR)/nvme_pci.o \
	    $(BUILD_DIR)/nvme_pci_queue.o \
	    $(BUILD_DIR)/nvme_pci_dma.o \
	    $(BUILD_DIR)/nvme_pci_irq.o \
	    $(BUILD_DIR)/nvme_pci_pm.o \
	    $(BUILD_DIR)/nvme_pci_quirks.o
KERNEL_OBJS += $(NVME_OBJS)

# ACPI device layer (kernel/hal/acpi_dev.c) and its /sys/bus/acpi view
# (kernel/hal/acpi_sysfs.c), generic deferred work and
# delays (kernel/ke/workqueue.c, delay.c), the GPIO core with its ACPI glue
# (kernel/dev/gpio) and the GPIO/pin controller drivers (kernel/dev/gpio/
# pinctrl: Intel community controllers with one table file per SoC or
# the layout from _DSD, Lynx Point, Bay Trail, Cherry View, AMD) and the
# platform identification they match quirks by (kernel/hal/dmi.c).
# Contracts: acpi_dev.h, workqueue.h, delay.h, gpiolib.h, pinctrl-intel.h,
# dmi.h.
GPIO_OBJS = $(BUILD_DIR)/acpi_dev.o \
	    $(BUILD_DIR)/acpi_sysfs.o \
	    $(BUILD_DIR)/dmi.o \
	    $(BUILD_DIR)/dmi_id.o \
	    $(BUILD_DIR)/workqueue.o \
	    $(BUILD_DIR)/delay.o \
	    $(BUILD_DIR)/gpiolib.o \
	    $(BUILD_DIR)/gpiolib-acpi.o \
	    $(BUILD_DIR)/gpiolib-acpi-quirks.o \
	    $(BUILD_DIR)/pinctrl-core.o \
	    $(BUILD_DIR)/pinctrl-intel.o \
	    $(BUILD_DIR)/pinctrl-intel-platform.o \
	    $(BUILD_DIR)/pinctrl-lynxpoint.o \
	    $(BUILD_DIR)/pinctrl-sunrisepoint.o \
	    $(BUILD_DIR)/pinctrl-cannonlake.o \
	    $(BUILD_DIR)/pinctrl-cedarfork.o \
	    $(BUILD_DIR)/pinctrl-denverton.o \
	    $(BUILD_DIR)/pinctrl-lewisburg.o \
	    $(BUILD_DIR)/pinctrl-emmitsburg.o \
	    $(BUILD_DIR)/pinctrl-icelake.o \
	    $(BUILD_DIR)/pinctrl-lakefield.o \
	    $(BUILD_DIR)/pinctrl-tigerlake.o \
	    $(BUILD_DIR)/pinctrl-jasperlake.o \
	    $(BUILD_DIR)/pinctrl-elkhartlake.o \
	    $(BUILD_DIR)/pinctrl-alderlake.o \
	    $(BUILD_DIR)/pinctrl-meteorlake.o \
	    $(BUILD_DIR)/pinctrl-meteorpoint.o \
	    $(BUILD_DIR)/pinctrl-broxton.o \
	    $(BUILD_DIR)/pinctrl-geminilake.o \
	    $(BUILD_DIR)/pinctrl-baytrail.o \
	    $(BUILD_DIR)/pinctrl-cherryview.o \
	    $(BUILD_DIR)/pinctrl-amd.o
KERNEL_OBJS += $(GPIO_OBJS)

# The I2C core (kernel/dev/i2c: adapters, clients, drivers, ACPI
# enumeration, SMBus, /dev/i2c-N) and the Synopsys DesignWare I2C
# controller driver with its PCI (Intel LPSS) and ACPI glue
# (kernel/dev/i2c/busses), with the firmware bus arbitration backends
# it uses: the IOSF sideband mailbox and P-Unit semaphore of Bay Trail /
# Cherry Trail (kernel/hal/iosf_mbi.c) and the AMD PSP platform access
# mailbox (kernel/hal/amd_psp.c).  Contracts: i2c.h,
# i2c-designware-core.h, iosf_mbi.h, amd_psp.h.
I2C_OBJS = $(BUILD_DIR)/iosf_mbi.o \
	   $(BUILD_DIR)/amd_psp.o \
	   $(BUILD_DIR)/i2c-core-base.o \
	   $(BUILD_DIR)/i2c-core-acpi.o \
	   $(BUILD_DIR)/i2c-core-smbus.o \
	   $(BUILD_DIR)/i2c-dev.o \
	   $(BUILD_DIR)/i2c-designware-common.o \
	   $(BUILD_DIR)/i2c-designware-master.o \
	   $(BUILD_DIR)/i2c-designware-pcidrv.o \
	   $(BUILD_DIR)/i2c-designware-platdrv.o \
	   $(BUILD_DIR)/i2c-designware-baytrail.o \
	   $(BUILD_DIR)/i2c-designware-amdpsp.o
KERNEL_OBJS += $(I2C_OBJS)

# HID core (kernel/dev/hid/core: report descriptor parser, report I/O,
# driver binding, hid-input usage mapping, quirks) and hid-multitouch.
# Transport-neutral; the I2C-HID transport registers devices through
# hid.h.
HID_OBJS = $(BUILD_DIR)/hid_core.o \
	   $(BUILD_DIR)/hid_input.o \
	   $(BUILD_DIR)/hid_quirks.o \
	   $(BUILD_DIR)/hid_multitouch.o
KERNEL_OBJS += $(HID_OBJS)

# The I2C-HID transport (kernel/dev/hid/i2c-hid: HID over I2C, the ACPI
# binding, per-machine descriptor overrides).  Contract: i2c-hid.h.
I2C_HID_OBJS = $(BUILD_DIR)/i2c-hid-core.o \
	       $(BUILD_DIR)/i2c-hid-acpi.o \
	       $(BUILD_DIR)/i2c-hid-dmi-quirks.o
KERNEL_OBJS += $(I2C_HID_OBJS)

# The generic DMA API (kernel/hal/dma.c: coherent memory, streaming
# mappings with bounce buffers, DMA pools).  Contract: dma.h.
KERNEL_OBJS += $(BUILD_DIR)/dma.o

# ---- netlink sockets with generic netlink and rtnetlink
# (kernel/net/netlink), packet sockets with classic BPF filters
# (kernel/net/packet).  Contracts: netlink.h, genetlink.h, packet.h. ----
NETLINK_PACKET_OBJS = $(BUILD_DIR)/nl_af_netlink.o \
		      $(BUILD_DIR)/nl_nlattr.o \
		      $(BUILD_DIR)/nl_genetlink.o \
		      $(BUILD_DIR)/nl_rtnetlink.o \
		      $(BUILD_DIR)/pk_af_packet.o \
		      $(BUILD_DIR)/pk_bpf_classic.o
KERNEL_OBJS += $(NETLINK_PACKET_OBJS)

$(BUILD_DIR)/nl_%.o: $(KERNEL_DIR)/net/netlink/%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pk_%.o: $(KERNEL_DIR)/net/packet/%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@
# ---- end of the netlink and packet sockets ----

# ===========================================================================
# WIFI: the wireless stack -- the compat layer and bring-up
# (kernel/dev/nic/wireless), the crypto library (kernel/crypto), the
# wireless core (kernel/net/wireless), the SoftMAC stack
# (kernel/net/net80211) and the drivers.  Contract: tmp/WIFI-CONTRACT.md.
#
# Every component lists its sources in its own sub-block below; the
# objects are mirrored under $(BUILD_DIR)/w/<source path>.o by the one
# pattern rule at the end of the block (drivers have many same-named
# files).  WIFI_CFLAGS adds the include directories of the compat layer
# and of the wireless API headers.  Per-object settings are target-
# specific variables:
#   WIFI_MODNAME       the module name (KBUILD_MODNAME, wifi.<name>.<param>=)
#   WIFI_EXTRA_CFLAGS  more flags; sources taken over from elsewhere use
#                      $(WIFI_DRV_WARN), their own warning baseline
# e.g.  $(call wifi_objs,$(WIFI_DRV_foo_SRCS)): WIFI_MODNAME := foo
# ===========================================================================
WIFI_INC = -I$(KERNEL_DIR)/dev/nic/wireless/compat/include \
	   -I$(KERNEL_DIR)/net/net80211/include \
	   -I$(KERNEL_DIR)/net/wireless/include
WIFI_CFLAGS = $(KERNEL_CFLAGS) $(WIFI_INC)
WIFI_DRV_WARN = -Wno-unused-parameter -Wno-sign-compare \
	-Wno-missing-field-initializers -Wno-type-limits
WIFI_MODNAME = wifi
WIFI_EXTRA_CFLAGS =
wifi_objs = $(patsubst %.c,$(BUILD_DIR)/w/%.o,$(1))

# ---- the compat layer (kernel/dev/nic/wireless/compat) and the
# bring-up thread with the driver table (wl_drivers.c) ----
WIFI_COMPAT_SRCS = $(addprefix $(KERNEL_DIR)/dev/nic/wireless/compat/, \
	wl_core.c wl_alloc.c wl_device.c wl_pci.c wl_acpi.c wl_sched.c \
	wl_timer.c wl_idr.c wl_rhashtable.c wl_bitmap.c wl_crc.c) \
	$(KERNEL_DIR)/dev/nic/wireless/wl_drivers.c

# ---- the cipher library (kernel/crypto).  aes_ni.c alone is built
# with vector code generation (AES-NI, PCLMULQDQ, SSSE3/SSE4.1); it only
# runs between cr_simd_begin() and cr_simd_end() (kernel_fpu_begin/end,
# interrupts off), the rest of the library stays integer-only ----
WIFI_CRYPTO_SRCS = $(addprefix $(KERNEL_DIR)/crypto/, \
	aes.c aes_ni.c ghash.c ccm.c gcm.c cmac.c arc4.c tkip.c sha256.c \
	ieee80211.c selftest.c)
# -mincoming-stack-boundary=3: vector code assumes only the 8-byte stack
# alignment every kernel entry guarantees and realigns its own frame where it
# keeps 16-byte vectors on the stack, so no entry path can make it fault.
SIMD_STACK_CFLAGS = -mincoming-stack-boundary=3
WIFI_CRYPTO_SIMD_CFLAGS = -msse -msse2 -mssse3 -msse4.1 -maes -mpclmul \
	$(SIMD_STACK_CFLAGS)
$(call wifi_objs,$(WIFI_CRYPTO_SRCS)): WIFI_MODNAME := crypto80211
$(call wifi_objs,$(KERNEL_DIR)/crypto/aes_ni.c): \
	WIFI_EXTRA_CFLAGS := $(WIFI_CRYPTO_SIMD_CFLAGS)
# ---- end of the cipher library ----

# ---- the wireless core (kernel/net/wireless): cfg80211, nl80211,
# regulatory, the BSS table, the SME, rfkill and /dev/rfkill.  The
# regulatory table is generated at build time from the wireless-regdb
# source (kernel/net/wireless/regdb/db.txt, version in regdb/VERSION) by
# the host tool kernel/net/wireless/gen_regdb.c ----
WIFI_CFG_SRCS = $(addprefix $(KERNEL_DIR)/net/wireless/, \
	core.c util.c chan.c reg.c scan.c sme.c mlme.c nl80211.c \
	nl80211_cmd.c nl80211_cmd2.c nl80211_ev.c rfkill.c rfkill_dev.c \
	wl_sysfs.c)
$(call wifi_objs,$(WIFI_CFG_SRCS)): WIFI_MODNAME := cfg80211
WIFI_REGDB_DIR = $(KERNEL_DIR)/net/wireless/regdb
WIFI_REGDB_VERSION = $(shell cat $(WIFI_REGDB_DIR)/VERSION)
WIFI_REGDB_GEN = $(BUILD_DIR)/w/gen_regdb
WIFI_REGDB_C = $(BUILD_DIR)/w/$(KERNEL_DIR)/net/wireless/regdb_data.c
WIFI_REGDB_OBJ = $(BUILD_DIR)/w/$(KERNEL_DIR)/net/wireless/regdb_data.o
$(WIFI_REGDB_GEN): $(KERNEL_DIR)/net/wireless/gen_regdb.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	cc -O2 -Wall -Wextra -Werror -o $@ $< -lm
$(WIFI_REGDB_C): $(WIFI_REGDB_GEN) $(WIFI_REGDB_DIR)/db.txt \
		$(WIFI_REGDB_DIR)/VERSION
	@mkdir -p $(@D)
	$(WIFI_REGDB_GEN) $(WIFI_REGDB_DIR)/db.txt "$(WIFI_REGDB_VERSION)" $@
$(WIFI_REGDB_OBJ): $(WIFI_REGDB_C)
	$(GCC) $(WIFI_CFLAGS) -DKBUILD_MODNAME='"cfg80211"' -c $< -o $@
KERNEL_OBJS += $(WIFI_REGDB_OBJ)
# ---- end of the wireless core ----

# ---- net80211 (kernel/net/net80211), the SoftMAC stack offering the
# driver interface of include/net/mac80211.h: radios, interfaces, channel
# contexts, stations, keys and software crypto, the receive and transmit
# paths with the intermediate TX queues, the client MLME, scanning,
# off-channel, A-MPDU receive reordering, rate control (minstrel_ht),
# radiotap ----
WIFI_N80211_SRCS = $(addprefix $(KERNEL_DIR)/net/net80211/, \
	main.c iface.c chan.c sta_info.c key.c wpa.c parse.c caps.c rx.c \
	agg_rx.c tx.c status.c util.c mlme.c scan.c offchannel.c cfg.c \
	rate.c radiotap.c stubs.c)
$(call wifi_objs,$(WIFI_N80211_SRCS)): WIFI_MODNAME := net80211
# ---- end of net80211 ----

# ---- the Intel wireless driver (kernel/dev/nic/wireless/iwlwifi):
# the PCIe transport (gen1 and gen2), firmware loading and parsing, NVM,
# the device configurations of every supported chip.  The op modes dvm,
# mvm and mld follow in their own lists below.  Every file is built with
# the driver directory on the include path and iwl-likeos-config.h
# (the feature switches) force-included.  Firmware: res/firmware/wifi.list ----
WIFI_IWL_DIR = $(KERNEL_DIR)/dev/nic/wireless/iwlwifi
WIFI_DRV_iwlwifi_SRCS = $(addprefix $(WIFI_IWL_DIR)/, \
	iwl-io.c iwl-drv.c iwl-debug.c iwl-nvm-utils.c iwl-utils.c \
	iwl-phy-db.c iwl-nvm-parse.c iwl-dbg-tlv.c iwl-trans.c iwl-opmodes.c \
	pcie/ctxt-info.c pcie/ctxt-info-v2.c pcie/drv.c pcie/utils.c \
	pcie/gen1_2/rx.c pcie/gen1_2/tx.c pcie/gen1_2/trans.c \
	pcie/gen1_2/trans-gen2.c pcie/gen1_2/tx-gen2.c \
	cfg/1000.c cfg/2000.c cfg/5000.c cfg/6000.c cfg/7000.c cfg/8000.c \
	cfg/9000.c cfg/22000.c cfg/ax210.c cfg/bz.c cfg/sc.c cfg/dr.c \
	cfg/rf-jf.c cfg/rf-hr.c cfg/rf-gf.c cfg/rf-fm.c cfg/rf-wh.c \
	cfg/rf-pe.c \
	fw/img.c fw/notif-wait.c fw/rs.c fw/dbg.c fw/dbg-old.c fw/pnvm.c \
	fw/dump.c fw/regulatory.c fw/paging.c fw/smem.c fw/init.c \
	fw/acpi.c fw/uefi.c)
WIFI_IWL_CFLAGS = $(WIFI_DRV_WARN) -Wno-address-of-packed-member \
	-Wno-pointer-sign -fshort-wchar -I$(WIFI_IWL_DIR) \
	-include $(WIFI_IWL_DIR)/iwl-likeos-config.h
WIFI_DRV_SRCS += $(WIFI_DRV_iwlwifi_SRCS)
# compat pieces the driver brought in: scatter lists + core dump hooks +
# the linear skb shared-info view, UEFI variable reads
WIFI_COMPAT_SRCS += $(addprefix $(KERNEL_DIR)/dev/nic/wireless/compat/, \
	wl_scatterlist.c wl_efi.c)
$(call wifi_objs,$(WIFI_DRV_iwlwifi_SRCS)): WIFI_MODNAME := iwlwifi
$(call wifi_objs,$(WIFI_DRV_iwlwifi_SRCS)): \
	WIFI_EXTRA_CFLAGS := $(WIFI_IWL_CFLAGS)
$(call wifi_objs,$(WIFI_IWL_DIR)/pcie/drv.c): \
	WIFI_EXTRA_CFLAGS := $(WIFI_IWL_CFLAGS) -Wno-override-init
# ---- end of the Intel wireless driver ----

# ---- the op modes of the Intel wireless driver, linked in and
# registered by iwl-opmodes.c: dvm (1000..6000 series), mvm (7260 ..
# AX211) and mld (BE200 and newer firmware).  Same flags as the driver;
# module names iwldvm/iwlmvm/iwlmld (wifi.iwlmvm.<param>= etc.).  Not
# built, as their switches are off: debugfs, LEDs, system sleep (d3),
# the CSME link (mei, vendor-cmd) ----
WIFI_DRV_iwldvm_SRCS = $(addprefix $(WIFI_IWL_DIR)/dvm/, \
	main.c rs.c mac80211.c ucode.c tx.c lib.c calib.c tt.c sta.c rx.c \
	eeprom.c power.c scan.c rxon.c devices.c)
WIFI_DRV_iwlmvm_SRCS = $(addprefix $(WIFI_IWL_DIR)/mvm/, \
	fw.c mac80211.c nvm.c ops.c phy-ctxt.c mac-ctxt.c utils.c rx.c \
	rxmq.c tx.c binding.c quota.c sta.c sf.c scan.c time-event.c rs.c \
	rs-fw.c power.c coex.c tt.c offloading.c tdls.c ftm-responder.c \
	ftm-initiator.c rfi.c mld-key.c mld-mac.c link.c mld-sta.c \
	mld-mac80211.c ptp.c time-sync.c)
WIFI_DRV_iwlmld_SRCS = $(addprefix $(WIFI_IWL_DIR)/mld/, \
	mld.c notif.c mac80211.c fw.c power.c iface.c link.c rx.c mcc.c \
	session-protect.c phy.c scan.c sta.c tx.c coex.c tlc.c agg.c key.c \
	regulatory.c ap.c thermal.c roc.c stats.c low_latency.c mlo.c ptp.c \
	time_sync.c ftm-initiator.c nan.c)
WIFI_DRV_SRCS += $(WIFI_DRV_iwldvm_SRCS) $(WIFI_DRV_iwlmvm_SRCS) \
	$(WIFI_DRV_iwlmld_SRCS)
$(call wifi_objs,$(WIFI_DRV_iwldvm_SRCS)): WIFI_MODNAME := iwldvm
$(call wifi_objs,$(WIFI_DRV_iwlmvm_SRCS)): WIFI_MODNAME := iwlmvm
$(call wifi_objs,$(WIFI_DRV_iwlmld_SRCS)): WIFI_MODNAME := iwlmld
$(call wifi_objs,$(WIFI_DRV_iwldvm_SRCS) $(WIFI_DRV_iwlmvm_SRCS) \
	$(WIFI_DRV_iwlmld_SRCS)): WIFI_EXTRA_CFLAGS := $(WIFI_IWL_CFLAGS)
# net80211: A-MPDU transmit sessions (the host rate control of dvm and of
# mvm on 7000/8000-class parts starts them)
WIFI_N80211_SRCS += $(KERNEL_DIR)/net/net80211/agg_tx.c
$(call wifi_objs,$(KERNEL_DIR)/net/net80211/agg_tx.c): WIFI_MODNAME := net80211
# ---- end of the Intel op modes ----

# ---- the Broadcom FullMAC driver (kernel/dev/nic/wireless/broadcom/
# brcmfmac), PCIe bus with the message-buffer protocol only (no SDIO/USB,
# no BCDC); it sits on the wireless core directly (no SoftMAC stack).
# Built with the driver directory and its include/ on the include path and
# brcmf-likeos-config.h (the feature switches) force-included.  Firmware:
# res/firmware/wifi.list ----
WIFI_BRCMF_DIR = $(KERNEL_DIR)/dev/nic/wireless/broadcom/brcmfmac
WIFI_DRV_brcmfmac_SRCS = $(addprefix $(WIFI_BRCMF_DIR)/, \
	cfg80211.c chip.c fwil.c fweh.c p2p.c proto.c common.c core.c \
	firmware.c fwvid.c feature.c btcoex.c vendor.c pno.c xtlv.c \
	commonring.c flowring.c msgbuf.c pcie.c dmi.c \
	wcc/core.c cyw/core.c bca/core.c \
	brcmutil/utils.c brcmutil/d11.c)
WIFI_BRCMF_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign -fshort-wchar \
	-I$(WIFI_BRCMF_DIR) -I$(WIFI_BRCMF_DIR)/include \
	-include $(WIFI_BRCMF_DIR)/brcmf-likeos-config.h
WIFI_DRV_SRCS += $(WIFI_DRV_brcmfmac_SRCS)
# compat pieces the driver brought in: struct net_device_ops on the core's
# device callbacks
WIFI_COMPAT_SRCS += $(KERNEL_DIR)/dev/nic/wireless/compat/wl_netdev.c
$(call wifi_objs,$(WIFI_DRV_brcmfmac_SRCS)): WIFI_MODNAME := brcmfmac
$(call wifi_objs,$(WIFI_DRV_brcmfmac_SRCS)): \
	WIFI_EXTRA_CFLAGS := $(WIFI_BRCMF_CFLAGS)
# ---- end of the Broadcom FullMAC driver ----

# ---- net80211, AP mode (ap.c: beacons/templates, stations
# of hostapd, BSS/queue parameters) and power save (ps.c: AP-side
# buffering with TIM/PS-Poll/U-APSD, the stack's client power save, SMPS);
# and the simulated radio driver mac80211_hwsim (kernel/dev/nic/wireless/
# hwsim, copied, radios on one simulated air in the kernel; created at
# boot with wifi.hwsim=N, default none) with the compat pieces it brought
# (wl_netns.c: the per-namespace data of the one network namespace) ----
WIFI_N80211_SRCS += $(addprefix $(KERNEL_DIR)/net/net80211/, ap.c ps.c)
$(call wifi_objs,$(KERNEL_DIR)/net/net80211/ap.c \
	$(KERNEL_DIR)/net/net80211/ps.c): WIFI_MODNAME := net80211
WIFI_COMPAT_SRCS += $(KERNEL_DIR)/dev/nic/wireless/compat/wl_netns.c
WIFI_HWSIM_DIR = $(KERNEL_DIR)/dev/nic/wireless/hwsim
WIFI_DRV_hwsim_SRCS = $(addprefix $(WIFI_HWSIM_DIR)/, \
	mac80211_hwsim_main.c mac80211_hwsim_nan.c)
WIFI_DRV_SRCS += $(WIFI_DRV_hwsim_SRCS)
$(call wifi_objs,$(WIFI_DRV_hwsim_SRCS)): WIFI_MODNAME := mac80211_hwsim
$(call wifi_objs,$(WIFI_DRV_hwsim_SRCS)): \
	WIFI_EXTRA_CFLAGS := $(WIFI_DRV_WARN) -I$(WIFI_HWSIM_DIR)
# ---- end of net80211 AP mode and power save ----

# ---- the MediaTek drivers (kernel/dev/nic/wireless/mediatek/mt76),
# PCIe only: the common core (mt76), the connac, mt792x and mt76x02
# libraries and the drivers mt76x0e, mt76x2e, mt7915e, mt7921e (MT7921 and
# MT7922) and mt7925e.  Not built: USB/SDIO glue, the system-on-chip and
# router offload parts (soc, WED/NPU), trace points, debugfs
# (mt76-likeos-nodebugfs.c has the entry points), the mt7915 core dump.
# Built with mt76-likeos-config.h (the feature switches) force-included.
# Module names as the drivers' own (wifi.mt7921e.disable_aspm=1,
# wifi.mt7921_common.disable_clc=1, wifi.mt7915e.enable_6ghz=1 ...).  Compat
# pieces the drivers brought: page pools for receive rings
# (wl_page_pool.c); chains of received frames are the core's frag_list.
# Firmware: res/firmware/wifi.list ----
WIFI_COMPAT_SRCS += $(addprefix $(KERNEL_DIR)/dev/nic/wireless/compat/, \
	wl_page_pool.c)
WIFI_MT76_DIR = $(KERNEL_DIR)/dev/nic/wireless/mediatek/mt76
WIFI_DRV_mt76_SRCS = $(addprefix $(WIFI_MT76_DIR)/, \
	mmio.c util.c dma.c mac80211.c eeprom.c tx.c agg-rx.c mcu.c wed.c \
	scan.c channel.c pci.c testmode.c mt76-likeos-nodebugfs.c)
WIFI_DRV_mt76_connac_lib_SRCS = $(addprefix $(WIFI_MT76_DIR)/, \
	mt76_connac_mcu.c mt76_connac_mac.c mt76_connac3_mac.c)
WIFI_DRV_mt792x_lib_SRCS = $(addprefix $(WIFI_MT76_DIR)/, \
	mt792x_core.c mt792x_mac.c mt792x_dma.c mt792x_acpi_sar.c)
WIFI_DRV_mt76x02_lib_SRCS = $(addprefix $(WIFI_MT76_DIR)/, \
	mt76x02_util.c mt76x02_mac.c mt76x02_mcu.c mt76x02_eeprom.c \
	mt76x02_phy.c mt76x02_mmio.c mt76x02_txrx.c mt76x02_dfs.c \
	mt76x02_beacon.c)
WIFI_DRV_mt76x0_common_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt76x0/, \
	init.c main.c eeprom.c phy.c)
WIFI_DRV_mt76x0e_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt76x0/, \
	pci.c pci_mcu.c)
WIFI_DRV_mt76x2_common_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt76x2/, \
	eeprom.c mac.c init.c phy.c mcu.c)
WIFI_DRV_mt76x2e_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt76x2/, \
	pci.c pci_main.c pci_init.c pci_mcu.c pci_phy.c)
WIFI_DRV_mt7915e_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt7915/, \
	pci.c init.c dma.c eeprom.c main.c mcu.c mac.c mmio.c testmode.c)
WIFI_DRV_mt7921_common_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt7921/, \
	mac.c mcu.c regd.c main.c init.c testmode.c)
WIFI_DRV_mt7921e_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt7921/, \
	pci.c pci_mac.c pci_mcu.c)
WIFI_DRV_mt7925_common_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt7925/, \
	mac.c mcu.c regd.c main.c init.c nan.c testmode.c)
WIFI_DRV_mt7925e_SRCS = $(addprefix $(WIFI_MT76_DIR)/mt7925/, \
	pci.c pci_mac.c pci_mcu.c)
WIFI_MT76_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member -I$(WIFI_MT76_DIR) \
	-include $(WIFI_MT76_DIR)/mt76-likeos-config.h
WIFI_MT76_MODS = mt76 mt76_connac_lib mt792x_lib mt76x02_lib \
	mt76x0_common mt76x0e mt76x2_common mt76x2e mt7915e \
	mt7921_common mt7921e mt7925_common mt7925e
WIFI_DRV_SRCS += $(foreach m,$(WIFI_MT76_MODS),$(WIFI_DRV_$(m)_SRCS))
$(foreach m,$(WIFI_MT76_MODS),$(eval \
	$(call wifi_objs,$(WIFI_DRV_$(m)_SRCS)): WIFI_MODNAME := $(m)))
$(call wifi_objs,$(foreach m,$(WIFI_MT76_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_MT76_CFLAGS)
# ---- end of the MediaTek drivers ----

# ---- the Realtek drivers rtw88 (kernel/dev/nic/wireless/realtek/
# rtw88: RTL8822BE, RTL8822CE, RTL8821CE, RTL8723DE, RTL8814AE) and rtw89
# (realtek/rtw89: RTL8851BE, RTL8852AE, RTL8852BE, RTL8852BE-VT,
# RTL8852CE, RTL8922AE, RTL8922DE), PCIe only (no USB/SDIO glue, no
# debugfs, LEDs or WoWLAN).  Built with rtw88-likeos-config.h /
# rtw89-likeos-config.h (the feature switches) force-included.  Module
# names as the drivers' own (wifi.rtw88_core.debug_mask=, wifi.rtw88_pci.
# disable_aspm=1, wifi.rtw89_core.disable_ps_mode=1, wifi.rtw89_pci.
# disable_aspm_l1=1 ...).  Firmware: res/firmware/wifi.list ----
WIFI_RTW88_DIR = $(KERNEL_DIR)/dev/nic/wireless/realtek/rtw88
WIFI_DRV_rtw88_core_SRCS = $(addprefix $(WIFI_RTW88_DIR)/, \
	main.c mac80211.c util.c debug.c tx.c rx.c mac.c phy.c coex.c \
	efuse.c fw.c ps.c sec.c bf.c sar.c regd.c)
WIFI_DRV_rtw88_pci_SRCS = $(WIFI_RTW88_DIR)/pci.c
WIFI_DRV_rtw88_8822b_SRCS = $(addprefix $(WIFI_RTW88_DIR)/, \
	rtw8822b.c rtw8822b_table.c)
WIFI_DRV_rtw88_8822be_SRCS = $(WIFI_RTW88_DIR)/rtw8822be.c
WIFI_DRV_rtw88_8822c_SRCS = $(addprefix $(WIFI_RTW88_DIR)/, \
	rtw8822c.c rtw8822c_table.c)
WIFI_DRV_rtw88_8822ce_SRCS = $(WIFI_RTW88_DIR)/rtw8822ce.c
WIFI_DRV_rtw88_8821c_SRCS = $(addprefix $(WIFI_RTW88_DIR)/, \
	rtw8821c.c rtw8821c_table.c)
WIFI_DRV_rtw88_8821ce_SRCS = $(WIFI_RTW88_DIR)/rtw8821ce.c
WIFI_DRV_rtw88_8723x_SRCS = $(WIFI_RTW88_DIR)/rtw8723x.c
WIFI_DRV_rtw88_8723d_SRCS = $(addprefix $(WIFI_RTW88_DIR)/, \
	rtw8723d.c rtw8723d_table.c)
WIFI_DRV_rtw88_8723de_SRCS = $(WIFI_RTW88_DIR)/rtw8723de.c
WIFI_DRV_rtw88_8814a_SRCS = $(addprefix $(WIFI_RTW88_DIR)/, \
	rtw8814a.c rtw8814a_table.c)
WIFI_DRV_rtw88_8814ae_SRCS = $(WIFI_RTW88_DIR)/rtw8814ae.c
WIFI_RTW88_MODS = rtw88_core rtw88_pci rtw88_8822b rtw88_8822be \
	rtw88_8822c rtw88_8822ce rtw88_8821c rtw88_8821ce rtw88_8723x \
	rtw88_8723d rtw88_8723de rtw88_8814a rtw88_8814ae
WIFI_RTW88_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member -I$(WIFI_RTW88_DIR) \
	-include $(WIFI_RTW88_DIR)/rtw88-likeos-config.h
WIFI_RTW89_DIR = $(KERNEL_DIR)/dev/nic/wireless/realtek/rtw89
WIFI_DRV_rtw89_core_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	core.c mac80211.c mac.c mac_be.c phy.c phy_be.c fw.c cam.c efuse.c \
	efuse_be.c regd.c sar.c coex.c ps.c chan.c ser.c acpi.c util.c \
	debug.c)
WIFI_DRV_rtw89_pci_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, pci.c pci_be.c)
WIFI_DRV_rtw89_8851b_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	rtw8851b.c rtw8851b_table.c rtw8851b_rfk.c rtw8851b_rfk_table.c)
WIFI_DRV_rtw89_8851be_SRCS = $(WIFI_RTW89_DIR)/rtw8851be.c
WIFI_DRV_rtw89_8852a_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	rtw8852a.c rtw8852a_table.c rtw8852a_rfk.c rtw8852a_rfk_table.c)
WIFI_DRV_rtw89_8852ae_SRCS = $(WIFI_RTW89_DIR)/rtw8852ae.c
WIFI_DRV_rtw89_8852b_common_SRCS = $(WIFI_RTW89_DIR)/rtw8852b_common.c
WIFI_DRV_rtw89_8852b_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	rtw8852b.c rtw8852b_table.c rtw8852b_rfk.c rtw8852b_rfk_table.c)
WIFI_DRV_rtw89_8852be_SRCS = $(WIFI_RTW89_DIR)/rtw8852be.c
WIFI_DRV_rtw89_8852bt_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	rtw8852bt.c rtw8852bt_rfk.c rtw8852bt_rfk_table.c)
WIFI_DRV_rtw89_8852bte_SRCS = $(WIFI_RTW89_DIR)/rtw8852bte.c
WIFI_DRV_rtw89_8852c_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	rtw8852c.c rtw8852c_table.c rtw8852c_rfk.c rtw8852c_rfk_table.c)
WIFI_DRV_rtw89_8852ce_SRCS = $(WIFI_RTW89_DIR)/rtw8852ce.c
WIFI_DRV_rtw89_8922a_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	rtw8922a.c rtw8922a_rfk.c)
WIFI_DRV_rtw89_8922ae_SRCS = $(WIFI_RTW89_DIR)/rtw8922ae.c
WIFI_DRV_rtw89_8922d_SRCS = $(addprefix $(WIFI_RTW89_DIR)/, \
	rtw8922d.c rtw8922d_rfk.c)
WIFI_DRV_rtw89_8922de_SRCS = $(WIFI_RTW89_DIR)/rtw8922de.c
WIFI_RTW89_MODS = rtw89_core rtw89_pci rtw89_8851b rtw89_8851be \
	rtw89_8852a rtw89_8852ae rtw89_8852b_common rtw89_8852b rtw89_8852be \
	rtw89_8852bt rtw89_8852bte rtw89_8852c rtw89_8852ce rtw89_8922a \
	rtw89_8922ae rtw89_8922d rtw89_8922de
WIFI_RTW89_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member -I$(WIFI_RTW89_DIR) \
	-include $(WIFI_RTW89_DIR)/rtw89-likeos-config.h
WIFI_DRV_SRCS += $(foreach m,$(WIFI_RTW88_MODS) $(WIFI_RTW89_MODS), \
	$(WIFI_DRV_$(m)_SRCS))
$(foreach m,$(WIFI_RTW88_MODS) $(WIFI_RTW89_MODS),$(eval \
	$(call wifi_objs,$(WIFI_DRV_$(m)_SRCS)): WIFI_MODNAME := $(m)))
$(call wifi_objs,$(foreach m,$(WIFI_RTW88_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_RTW88_CFLAGS)
$(call wifi_objs,$(foreach m,$(WIFI_RTW89_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_RTW89_CFLAGS)
# ---- end of the Realtek drivers rtw88 and rtw89 ----

# ---- the Qualcomm Atheros drivers (kernel/dev/nic/wireless/ath),
# PCI/PCIe only: the common library (ath), ath5k (802.11abg), ath9k
# (802.11n: ath9k_hw, ath9k_common, ath9k) and ath10k (802.11ac:
# ath10k_core, ath10k_pci).  Not built: the on-chip (AHB), USB (ath9k_htc)
# and SDIO/SNOC variants, debugfs, LEDs, trace points, spectral scan,
# thermal, core dumps, WoWLAN, TX99, radar detection (the common pattern
# detector is built, DFS_CERTIFIED is off).  Built with ath-likeos-config.h
# (the feature switches) force-included.  Module names as the drivers' own
# (wifi.ath9k.nohwcrypt=1, wifi.ath10k_core.debug_mask=<mask>,
# wifi.ath10k_pci.irq_mode=1 ...).  Firmware (ath10k only):
# res/firmware/wifi.list ----
WIFI_ATH_DIR = $(KERNEL_DIR)/dev/nic/wireless/ath
WIFI_DRV_ath_SRCS = $(addprefix $(WIFI_ATH_DIR)/, \
	main.c regd.c hw.c key.c dfs_pattern_detector.c dfs_pri_detector.c \
	debug.c)
WIFI_DRV_ath5k_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath5k/, \
	caps.c initvals.c eeprom.c gpio.c desc.c dma.c qcu.c pcu.c phy.c \
	reset.c attach.c base.c led.c rfkill.c ani.c sysfs.c mac80211-ops.c \
	pci.c)
WIFI_DRV_ath9k_hw_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath9k/, \
	ar9002_hw.c ar9003_hw.c hw.c ar9003_phy.c ar9002_phy.c ar5008_phy.c \
	ar9002_calib.c ar9003_calib.c calib.c eeprom.c eeprom_def.c \
	eeprom_4k.c eeprom_9287.c ani.c mac.c ar9002_mac.c ar9003_mac.c \
	ar9003_eeprom.c ar9003_paprd.c btcoex.c ar9003_mci.c ar9003_aic.c \
	ar9003_rtt.c)
WIFI_DRV_ath9k_common_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath9k/, \
	common.c common-init.c common-beacon.c)
WIFI_DRV_ath9k_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath9k/, \
	beacon.c gpio.c init.c main.c recv.c xmit.c link.c antenna.c \
	channel.c mci.c pci.c)
WIFI_DRV_ath10k_core_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath10k/, \
	mac.c debug.c core.c htc.c htt.c htt_rx.c htt_tx.c txrx.c wmi.c \
	wmi-tlv.c bmi.c hw.c p2p.c swap.c testmode.c ce.c)
WIFI_DRV_ath10k_pci_SRCS = $(WIFI_ATH_DIR)/ath10k/pci.c
WIFI_ATH_MODS = ath ath5k ath9k_hw ath9k_common ath9k ath10k_core \
	ath10k_pci
WIFI_ATH_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member -Wno-shift-negative-value \
	-include $(WIFI_ATH_DIR)/ath-likeos-config.h
WIFI_DRV_SRCS += $(foreach m,$(WIFI_ATH_MODS),$(WIFI_DRV_$(m)_SRCS))
$(foreach m,$(WIFI_ATH_MODS),$(eval \
	$(call wifi_objs,$(WIFI_DRV_$(m)_SRCS)): WIFI_MODNAME := $(m)))
$(call wifi_objs,$(foreach m,$(WIFI_ATH_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_ATH_CFLAGS)
# ---- end of the Qualcomm Atheros drivers ----

# ---- the older PCI/PCIe drivers.  (1) Realtek rtlwifi
# (kernel/dev/nic/wireless/realtek/rtlwifi): the core with its own rate
# control (rtlwifi), the PCI glue (rtl_pci), Bluetooth coexistence
# (btcoexist), the chip libraries and the PCI chips RTL8192CE, RTL8192SE,
# RTL8192DE, RTL8723AE, RTL8723BE, RTL8188EE, RTL8192EE, RTL8821AE/8812AE
# (no USB chips).  (2) Ralink rt2x00 (ralink/rt2x00): rt2x00lib + MMIO/PCI
# glue, rt2800lib + rt2800mmio, rt2800pci, rt61pci, rt2500pci, rt2400pci
# (no USB/SoC), with the 93cx6 EEPROM reader (compat/eeprom_93cx6.c).
# (3) Broadcom b43 (broadcom/b43, PHYs G/N/LP/HT) on its two on-chip
# buses, PCI hosts only: ssb (broadcom/ssb) and bcma (broadcom/bcma).
# Each family force-includes its *-likeos-config.h.  Module names as
# the drivers' own (wifi.rtl8192ce.debug_level=, wifi.rtl8723be.ant_sel=,
# wifi.rt2800pci.nohwcrypt=1, wifi.b43.hwpctl= ...).  Firmware:
# res/firmware/wifi.list (b43 firmware is not redistributable) ----
WIFI_RTL_DIR = $(KERNEL_DIR)/dev/nic/wireless/realtek/rtlwifi
WIFI_DRV_rtlwifi_SRCS = $(addprefix $(WIFI_RTL_DIR)/, \
	base.c cam.c core.c debug.c efuse.c ps.c rc.c regd.c stats.c)
WIFI_DRV_rtl_pci_SRCS = $(WIFI_RTL_DIR)/pci.c
WIFI_DRV_btcoexist_SRCS = $(addprefix $(WIFI_RTL_DIR)/btcoexist/, \
	halbtc8192e2ant.c halbtc8723b1ant.c halbtc8723b2ant.c \
	halbtc8821a1ant.c halbtc8821a2ant.c halbtcoutsrc.c rtl_btc.c)
WIFI_DRV_rtl8192c_common_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8192c/, \
	main.c dm_common.c fw_common.c phy_common.c)
WIFI_DRV_rtl8192d_common_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8192d/, \
	dm_common.c fw_common.c hw_common.c main.c phy_common.c rf_common.c \
	trx_common.c)
WIFI_DRV_rtl8723_common_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8723com/, \
	main.c dm_common.c fw_common.c phy_common.c)
WIFI_DRV_rtl8192ce_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8192ce/, \
	dm.c hw.c led.c phy.c rf.c sw.c table.c trx.c)
WIFI_DRV_rtl8192se_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8192se/, \
	dm.c fw.c hw.c led.c phy.c rf.c sw.c table.c trx.c)
WIFI_DRV_rtl8192de_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8192de/, \
	dm.c fw.c hw.c led.c phy.c rf.c sw.c table.c trx.c)
WIFI_DRV_rtl8723ae_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8723ae/, \
	dm.c fw.c hal_btc.c hal_bt_coexist.c hw.c led.c phy.c pwrseq.c rf.c \
	sw.c table.c trx.c)
WIFI_RTL_CHIP_FILES = dm.c fw.c hw.c led.c phy.c pwrseq.c rf.c sw.c \
	table.c trx.c
WIFI_DRV_rtl8723be_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8723be/, \
	$(WIFI_RTL_CHIP_FILES))
WIFI_DRV_rtl8188ee_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8188ee/, \
	$(WIFI_RTL_CHIP_FILES))
WIFI_DRV_rtl8192ee_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8192ee/, \
	$(WIFI_RTL_CHIP_FILES))
WIFI_DRV_rtl8821ae_SRCS = $(addprefix $(WIFI_RTL_DIR)/rtl8821ae/, \
	$(WIFI_RTL_CHIP_FILES))
WIFI_RTL_MODS = rtlwifi rtl_pci btcoexist rtl8192c_common \
	rtl8192d_common rtl8723_common rtl8192ce rtl8192se rtl8192de \
	rtl8723ae rtl8723be rtl8188ee rtl8192ee rtl8821ae
WIFI_RTL_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member \
	-include $(WIFI_RTL_DIR)/rtlwifi-likeos-config.h
WIFI_RT2X_DIR = $(KERNEL_DIR)/dev/nic/wireless/ralink/rt2x00
WIFI_DRV_eeprom_93cx6_SRCS = \
	$(KERNEL_DIR)/dev/nic/wireless/compat/eeprom_93cx6.c
WIFI_DRV_rt2x00lib_SRCS = $(addprefix $(WIFI_RT2X_DIR)/, \
	rt2x00dev.c rt2x00mac.c rt2x00config.c rt2x00queue.c rt2x00link.c \
	rt2x00crypto.c rt2x00firmware.c)
WIFI_DRV_rt2x00mmio_SRCS = $(WIFI_RT2X_DIR)/rt2x00mmio.c
WIFI_DRV_rt2x00pci_SRCS = $(WIFI_RT2X_DIR)/rt2x00pci.c
WIFI_DRV_rt2800lib_SRCS = $(WIFI_RT2X_DIR)/rt2800lib.c
WIFI_DRV_rt2800mmio_SRCS = $(WIFI_RT2X_DIR)/rt2800mmio.c
WIFI_DRV_rt2800pci_SRCS = $(WIFI_RT2X_DIR)/rt2800pci.c
WIFI_DRV_rt61pci_SRCS = $(WIFI_RT2X_DIR)/rt61pci.c
WIFI_DRV_rt2500pci_SRCS = $(WIFI_RT2X_DIR)/rt2500pci.c
WIFI_DRV_rt2400pci_SRCS = $(WIFI_RT2X_DIR)/rt2400pci.c
WIFI_RT2X_MODS = eeprom_93cx6 rt2x00lib rt2x00mmio rt2x00pci rt2800lib \
	rt2800mmio rt2800pci rt61pci rt2500pci rt2400pci
WIFI_RT2X_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member \
	-include $(WIFI_RT2X_DIR)/rt2x00-likeos-config.h
WIFI_BCM_DIR = $(KERNEL_DIR)/dev/nic/wireless/broadcom
WIFI_DRV_ssb_SRCS = $(addprefix $(WIFI_BCM_DIR)/ssb/, \
	main.c scan.c sprom.c pci.c pcihost_wrapper.c b43_pci_bridge.c \
	driver_chipcommon.c driver_chipcommon_pmu.c driver_pcicore.c)
WIFI_DRV_bcma_SRCS = $(addprefix $(WIFI_BCM_DIR)/bcma/, \
	main.c scan.c core.c sprom.c driver_chipcommon.c driver_chipcommon_b.c \
	driver_chipcommon_pmu.c driver_pci.c driver_pcie2.c host_pci.c)
WIFI_DRV_b43_SRCS = $(addprefix $(WIFI_BCM_DIR)/b43/, \
	main.c bus.c phy_g.c tables.c lo.c wa.c tables_nphy.c radio_2055.c \
	radio_2056.c radio_2057.c phy_common.c phy_n.c phy_lp.c \
	tables_lpphy.c phy_ht.c tables_phy_ht.c radio_2059.c sysfs.c xmit.c \
	dma.c pio.c rfkill.c ppr.c)
WIFI_BCM_MODS = ssb bcma b43
WIFI_BCM_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member \
	-include $(WIFI_BCM_DIR)/b43/b43-likeos-config.h
WIFI_DRV_SRCS += $(foreach m,$(WIFI_RTL_MODS) $(WIFI_RT2X_MODS) \
	$(WIFI_BCM_MODS),$(WIFI_DRV_$(m)_SRCS))
$(foreach m,$(WIFI_RTL_MODS) $(WIFI_RT2X_MODS) $(WIFI_BCM_MODS),$(eval \
	$(call wifi_objs,$(WIFI_DRV_$(m)_SRCS)): WIFI_MODNAME := $(m)))
$(call wifi_objs,$(foreach m,$(WIFI_RTL_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_RTL_CFLAGS)
$(call wifi_objs,$(foreach m,$(WIFI_RT2X_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_RT2X_CFLAGS)
$(call wifi_objs,$(foreach m,$(WIFI_BCM_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_BCM_CFLAGS)
# ---- end of the older PCI/PCIe drivers ----

# ---- the Qualcomm Wi-Fi 6/6E/7 drivers, PCIe only, with the buses
# they sit on (kernel/dev/nic/wireless/ath): the MHI host stack (mhi:
# ath/mhi, BHI/BHIe firmware download, state machine, rings), the
# Qualcomm IPC router as a kernel-internal endpoint (qrtr: ath/qrtr
# af_qrtr.c + ns.c, the name service; qrtr_mhi: its MHI transport) over
# the kernel-internal socket layer of the compat (wl_sock.c, never visible
# to user space), the QMI helpers (qmi_helpers: ath/qmi encoder/decoder +
# client), ath11k (ath11k, ath11k_pci: QCA6390, WCN6855, QCN9074,
# QCA2066, QCA6698AQ) and ath12k (ath12k + ath12k_wifi7: WCN7850,
# QCN9274, QCC2072).  Not built: AHB parts, debugfs, trace points,
# spectral/CFR, thermal, core dumps, WoWLAN.  Built with
# ath1x-likeos-config.h force-included.  Module names as the drivers' own
# (wifi.ath11k.debug_mask=, wifi.ath11k.crypto_mode=1 (software crypto),
# wifi.ath12k.debug_mask=).  Firmware: res/firmware/wifi.list ----
WIFI_COMPAT_SRCS += $(KERNEL_DIR)/dev/nic/wireless/compat/wl_sock.c
WIFI_DRV_mhi_SRCS = $(addprefix $(WIFI_ATH_DIR)/mhi/host/, \
	init.c main.c pm.c boot.c)
WIFI_DRV_qrtr_SRCS = $(addprefix $(WIFI_ATH_DIR)/qrtr/, af_qrtr.c ns.c)
WIFI_DRV_qrtr_mhi_SRCS = $(WIFI_ATH_DIR)/qrtr/mhi.c
WIFI_DRV_qmi_helpers_SRCS = $(addprefix $(WIFI_ATH_DIR)/qmi/, \
	qmi_encdec.c qmi_interface.c)
WIFI_DRV_ath11k_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath11k/, \
	core.c hal.c hal_tx.c hal_rx.c wmi.c mac.c reg.c htc.c qmi.c dp.c \
	dp_tx.c dp_rx.c debug.c ce.c peer.c dbring.c hw.c pcic.c fw.c p2p.c \
	testmode.c)
WIFI_DRV_ath11k_pci_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath11k/, mhi.c pci.c)
WIFI_DRV_ath12k_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath12k/, \
	core.c hal.c wmi.c mac.c reg.c htc.c qmi.c dp.c dp_tx.c dp_rx.c \
	dp_htt.c dp_peer.c debug.c ce.c peer.c dbring.c mhi.c pci.c dp_mon.c \
	fw.c p2p.c acpi.c testmode.c)
WIFI_DRV_ath12k_wifi7_SRCS = $(addprefix $(WIFI_ATH_DIR)/ath12k/wifi7/, \
	core.c pci.c wmi.c mhi.c ce.c hw.c hal_tx.c hal_rx.c dp_rx.c dp_tx.c \
	dp.c dp_mon.c hal.c hal_qcn9274.c hal_wcn7850.c hal_qcc2072.c)
WIFI_ATH1X_MODS = mhi qrtr qrtr_mhi qmi_helpers ath11k ath11k_pci ath12k \
	ath12k_wifi7
WIFI_ATH1X_CFLAGS = $(WIFI_DRV_WARN) -Wno-pointer-sign \
	-Wno-address-of-packed-member \
	-include $(WIFI_ATH_DIR)/ath1x-likeos-config.h
WIFI_DRV_SRCS += $(foreach m,$(WIFI_ATH1X_MODS),$(WIFI_DRV_$(m)_SRCS))
$(foreach m,$(WIFI_ATH1X_MODS),$(eval \
	$(call wifi_objs,$(WIFI_DRV_$(m)_SRCS)): WIFI_MODNAME := $(m)))
$(call wifi_objs,$(foreach m,$(WIFI_ATH1X_MODS),$(WIFI_DRV_$(m)_SRCS))): \
	WIFI_EXTRA_CFLAGS := $(WIFI_ATH1X_CFLAGS)
# ---- end of the Qualcomm Wi-Fi 6/6E/7 drivers ----

# ---- the other components add their source lists here:
# WIFI_CRYPTO_SRCS, WIFI_CFG_SRCS, WIFI_N80211_SRCS, and per driver
# WIFI_DRV_<name>_SRCS appended to WIFI_DRV_SRCS ----

WIFI_SRCS = $(WIFI_COMPAT_SRCS) $(WIFI_CRYPTO_SRCS) $(WIFI_CFG_SRCS) \
	$(WIFI_N80211_SRCS) $(WIFI_DRV_SRCS)
WIFI_OBJS = $(call wifi_objs,$(WIFI_SRCS))
KERNEL_OBJS += $(WIFI_OBJS)
# ============================== end of WIFI ================================
# Target files
KERNEL_ELF = $(BUILD_DIR)/kernel.elf
BOOTLOADER_EFI = $(BUILD_DIR)/bootloader.efi

# Single GPT USB disk = the live USB medium.  Layout:
#   P1: small FAT EFI System Partition carrying the bootloader
#       (/EFI/BOOT/BOOTX64.EFI) and the boot menu (/EFI/LIKEOS/bootmenu.conf)
#       — FAT is mandated by UEFI for the ESP.
#   P2: ext4 root holding /boot/kernel.elf and the whole userland, the
#       installer and the installed system's image (/install/likeos-rootfs.tar.zst).
# The bootloader reads /boot/kernel.elf straight from the ext4 partition, so
# the complete OS lives on one stick with no FAT data filesystem anywhere.
# EXT4_STAGING_STAMP: the staging of everything the live medium and the
# installed system share is done (user/bin/installer/installer.mk, release section).
EXT4_STAGING  = $(BUILD_DIR)/ext4_staging
# Normalises the staged modes: no file or directory of the image is
# group-writable unless it is also world-writable on purpose (the 1777
# directories /tmp, /var/tmp and /tmp/.X11-unix).  The staging copies
# keep whatever the build user's umask gave them -- 0775/0664 under the usual
# per-user-group umask 002 -- which would leave /etc and its files writable
# by group root on the installed system and make the tarball depend on who
# built it.  Everything staged is owned by root:root, so this only takes away
# the group's write bit.  $(1) is the tree.
STAGING_MODE_FIX = find $(1) \( -type f -o -type d \) -perm -g+w ! -perm -o+w \
	-exec chmod g-w {} +
# Stops the build when a program or library of the image is not position
# independent or lacks a protection; it takes a second or two.
CHECK_IMAGE_ELF = @host/check-image-elf.py $(EXT4_STAGING) || { \
	echo "ERROR: no image: a program or library in $(EXT4_STAGING) is not as it must be, see above" >&2; \
	exit 1; \
}
EXT4_STAGING_STAMP = $(BUILD_DIR)/.ext4-staging
# The Intel graphics firmware ships in res/firmware (i915/ and xe/, with
# LICENSE.i915 and LICENSE.xe) and all of it is staged.  FIRMWARE_SRC, the
# vendor package as the build host has it (plain or zstd-compressed), only
# fills in an i915/ blob res/firmware/i915.list names that the bundle
# lacks; whatever is still absent is reported, never an error.
FIRMWARE_SRC ?= /lib/firmware/i915
# Fallback for the Intel audio DSP firmware: a file res/firmware/sof.list
# names that the bundle in res/firmware/intel lacks is taken from here.
SOF_FIRMWARE_SRC ?= /lib/firmware
# The wireless drivers' firmware (res/firmware/wifi.list), taken from the
# build host's package unless res/firmware bundles a file.
WIFI_FIRMWARE_SRC ?= /lib/firmware
# Where the host keeps the firmware licence texts (the package documents them
# separately from the blobs).
FIRMWARE_LICENSE_DIR ?= $(firstword $(wildcard /usr/share/doc/*-firmware/licenses))
EXT4_ROOT_IMG = $(BUILD_DIR)/ext4root.img
EXT4_ESP_IMG  = $(BUILD_DIR)/ext4esp.img
GPT_DISK      = $(BUILD_DIR)/likeos-ext4.img
ESP_MB       ?= 64
# ext4 root partition size in MB.  Leave empty to auto-size to the staged
# content (+50% slack, min 64M); override e.g. EXT4_MB=512 to force a size.
EXT4_MB      ?=
# mkfs.ext4 feature flags.  metadata_csum is ON by default: the driver maintains
# every metadata checksum on WRITE (P6 Step 2 — verified e2fsck-clean 2026-06-17).
# 64bit stays off (32-byte group descriptors), the verified configuration.
# The installed /etc/mke2fs.conf carries the same set (e2fsprogs patch 0004).
# Overrides:
#   make EXT4_MKFS_FEATURES=                       (also enable 64bit / 64-byte descs)
#   make EXT4_MKFS_FEATURES=^metadata_csum,^64bit  (legacy no-csum image)
EXT4_MKFS_FEATURES ?= ^64bit

# ---------------------------------------------------------------------------
# Canonical userland file lists shared by the ext4 image build.
#   ROOT_BIN_PROGS    -> /bin/<name>           (dest basename == build basename)
#   ROOT_LIBS         -> /lib/<name>
#   ROOT_USRLOCAL_BINS-> /usr/local/bin/<name> (a few are renamed; see recipe)
# ---------------------------------------------------------------------------
ROOT_BIN_PROGS = bash ls cat cmp pwd stat uname shutdown poweroff reboot halt ps cp mv rm \
	mkdir rmdir ln chmod readlink touch more less clear env kill find df du hexdump \
	sleep strings file grep wc head tail echo printf free uptime nproc dmesg which date time \
	sort uniq cut tr sed expr tty yes true false top man hostname ping ifconfig netstat route arp \
	traceroute arping dhclient dig nslookup host nano tmux nc openssl curl login \
	id whoami groups su passwd adduser addgroup deluser delgroup kdump drminfo \
	backlight gdb gdbserver loadkeys dumpkeys kbd_mode setleds setmetamode showkey \
	lsblk mount umount getopt mktemp basename dirname
# System binaries -> /sbin/<name>, the disk administration tools (hdparm,
# blkid, fdisk, sfdisk, wipefs, blockdev, blkdiscard, findfs) and the file
# system tools (e2fsprogs: mke2fs, e2fsck, tune2fs, dumpe2fs, resize2fs,
# debugfs, badblocks; dosfstools: mkfs.fat, fsck.fat, fatlabel; exfatprogs:
# mkfs.exfat, fsck.exfat, exfatlabel, tune.exfat; ntfsprogs: mkntfs,
# ntfsfix, ntfslabel, ntfsinfo) among them.
ROOT_SBIN_PROGS = init getty hdparm blkid fdisk sfdisk wipefs blockdev blkdiscard findfs \
	mke2fs e2fsck tune2fs dumpe2fs resize2fs debugfs badblocks \
	mkfs.fat fsck.fat fatlabel \
	mkfs.exfat fsck.exfat exfatlabel tune.exfat \
	mkntfs ntfsfix ntfslabel ntfsinfo
# The other names of those tools, as symbolic links in /sbin (<link>:<target>):
# the programs act on the name they are started under (mkfs.ext4 makes ext4,
# e2label is tune2fs -L ...).
ROOT_SBIN_LINKS = mkfs.ext2:mke2fs mkfs.ext3:mke2fs mkfs.ext4:mke2fs \
	fsck.ext2:e2fsck fsck.ext3:e2fsck fsck.ext4:e2fsck e2label:tune2fs \
	mkfs.vfat:mkfs.fat mkfs.msdos:mkfs.fat mkdosfs:mkfs.fat \
	fsck.vfat:fsck.fat fsck.msdos:fsck.fat dosfsck:fsck.fat \
	dosfslabel:fatlabel mkfs.ntfs:mkntfs
ROOT_LIBS = ld-likeos.so libc.so ncurses.so libevent.so libcrypto.so.3 libssl.so.3 \
	libz.so.1 libnghttp2.so.14 libcurl.so.4 libtestlib.so libcrypt.so libpam.so \
	libdlbase.so libdlchain.so libaudio.so libudev.so.1 libnetmgr.so \
	liblikepkg-client.so
# Audio tools -> /usr/bin, the audio service -> /usr/sbin
USR_BIN_AUDIO_PROGS = audioctl audioplay audiotest audioinfo eventsound
# The device manager's client -> /usr/bin, the device manager (devd) -> /usr/sbin
USR_BIN_DEVICE_PROGS = devctl
# util-linux's logger -> /usr/bin (lvm2's lvresize_fs_helper logs with it)
USR_BIN_DISK_PROGS = logger
# setarch -> /usr/bin (also under the name x86_64, a link)
USR_BIN_PROCESS_PROGS = setarch
# likeos-input-devices -> /usr/sbin as well (started by init: keeps the X
# server's touchpad configuration current), and likeos-dm (started by init:
# the graphical login or a text login on the console).
USR_SBIN_PROGS = audiod devd smartctl smartd partx addpart delpart resizepart nvme \
	likeos-input-devices likeos-dm $(USR_SBIN_WIFI_PROGS) $(USR_SBIN_NETMGR_PROGS) \
	$(LVM2_PROGS)
# Wi-Fi (the ports-libnl/-wpa_supplicant/-hostapd/-iw block): the
# supplicant, hostapd and iw -> /usr/sbin (through USR_SBIN_PROGS), the
# control clients and the passphrase tool -> /usr/bin.  hostapd runs an
# access point (the simulated radios of wifi.hwsim=N, a hotspot).
USR_SBIN_WIFI_PROGS = wpa_supplicant iw hostapd
USR_BIN_WIFI_PROGS = wpa_cli wpa_passphrase
USR_BIN_HOSTAPD_PROGS = hostapd_cli
# Staged with them: OpenSSL's legacy provider (MD4/DES/RC4 for the
# supplicant) -> /usr/lib/ossl-modules/legacy.so.
WIFI_PORTS_STAGED = $(BUILD_DIR)/ossl-modules/legacy.so
# The network manager (the "Network manager (netmgrd)" block): the daemon
# -> /usr/sbin (through USR_SBIN_PROGS; started by init from inittab), the
# wifi command -> /usr/bin, its client library libnetmgr.so -> /lib
# (ROOT_LIBS).
USR_SBIN_NETMGR_PROGS = netmgrd
USR_BIN_NETMGR_PROGS = wifi
# Helpers -> /usr/libexec/<name>
USR_LIBEXEC_PROGS = likeos-display-save likeos-keyboard-save likeos-session-switch \
	likeos-lock likeos-theme-save
ROOT_USRLOCAL_BINS = user_test.elf test_libc hello progerr testmem memstat teststress \
	netstress openssltest usbtest ext4test permbench fbtest pmap ttydump \
	cxxprobe forkstress oncetest shmtest dirtest tlstest souptest snifftest \
	webstress wkstress codecheck apload disktest mounttest usbhotplug \
	pathtest flocktest exectest threadtest kbench
# Configuration and data files staged into the image, and the script that stages
# the X.Org tree.  These are prerequisites for exactly the same reason the
# binaries are: editing one and rebuilding has to CHANGE the image.  Without
# them make compared only build artifacts, found them all unchanged, declared
# the image up to date and wrote the PREVIOUS one to the device -- an edited
# config that never reached the running system, which looks identical to the
# edit not working.
RES_PREREQS = res/Uni2-Terminus16.psf res/left_ptr res/nanorc \
	res/LikeOS.png res/LikeOS-polar.png res/LikeOS-horizon.png \
	res/LikeOS-drift.png \
	res/etc/skel/.profile res/etc/skel/.bashrc \
	$(wildcard res/etc/skel/Desktop/*.desktop) res/videos \
	$(wildcard res/man/*.1) $(wildcard res/etc/*) \
	$(wildcard res/etc/ssl/certs/*) $(wildcard res/xorg/*) \
	$(wildcard res/xorg/applications/*) \
	$(wildcard res/xorg/gtk3/*) \
	$(wildcard res/xorg/gtk3/fonts/*) \
	res/xorg/themes/cde/ctwmrc.in \
	$(wildcard res/xorg/themes/cde/*.list) \
	$(wildcard res/xorg/themes/cde/*/*) \
	$(wildcard res/xorg/gtk3/skel-claws-mail/*) \
	$(shell find res/xorg/icons -type f -o -type l 2>/dev/null) \
	$(shell find res/lightdm -type f -o -type l 2>/dev/null) \
	res/firmware/i915.list res/firmware/sof.list \
	$(wildcard res/firmware/i915/*.bin res/firmware/xe/*.bin) \
	$(shell find res/firmware/intel -type f 2>/dev/null) \
	res/firmware/cs42l43.bin res/firmware/LICENCE.sof res/firmware/LICENSE.cirrus \
	res/firmware/wifi.list res/firmware/LICENCE.iwlwifi_firmware \
	$(wildcard res/firmware/iwlwifi-*.ucode) \
	res/firmware/LICENCE.broadcom_bcm43xx res/firmware/LICENCE.cypress \
	res/firmware/LICENCE.brcmfmac-nvram \
	res/firmware/LICENCE.mediatek \
	res/firmware/LICENCE.ralink_a_mediatek_company_firmware \
	$(shell find res/firmware/mediatek -type f 2>/dev/null) \
	res/firmware/LICENCE.rtlwifi_firmware.txt \
	$(shell find res/firmware/rtw88 res/firmware/rtw89 -type f 2>/dev/null) \
	res/firmware/LICENSE.QualcommAtheros_ath10k \
	$(shell find res/firmware/ath11k res/firmware/ath12k -type f -o -type l 2>/dev/null) \
	res/firmware/LICENCE.ralink-firmware.txt \
	kernel/net/wireless/regdb/LICENSE \
	$(wildcard res/sounds/likeos/*.wav) \
	ports/xorg/stage.sh ports/xorg/gtk3/stage.sh \
	host/gen-cursors.c \
	res/keyboard/layouts.tsv res/etc/likeos/keyboard.conf \
	res/hwdata/pci.ids res/hwdata/usb.ids res/hwdata/pnp.ids \
	res/hwdata/COPYING \
	host/gen-keymaps.pl host/ckbcomp/ckbcomp \
	ports/kbd-2.10.0/defkeymap.map \
	user/bin/tests/apnews-urls.txt

# Full prerequisite set for the ext4 image (every staged build artifact).
# The C++ runtime's test program, but only once there is a C++ runtime.
#
# Evaluated when this file is read: if the GTK3 port has installed libstdc++
# into the sysroot, testcxx becomes a prerequisite of the image and is built
# like anything else.  If it has not, the variable is empty and a tree without
# that port still builds a working image.
#
# It used to be neither -- built by hand with `make build/testcxx' and staged
# only if it happened to be there.  `make clean' removes everything under
# build/, so the next image quietly shipped without the one program that
# proves the C++ runtime works, and the staging script's existence check
# turned that into silence rather than an error.
# Sentinel for the GTK3 stack, on the same principle as the X server's below:
# a file that exists only once the port has built, so the image depends on the
# port having RUN rather than on a test of what happens to be lying around.
#
# This was a $(shell test -f .../libstdc++.so) assigned with `:=`, which make
# evaluates while PARSING the makefile -- necessarily before anything is built.
# After `make distclean` the sysroot is gone at that moment, so it expanded to
# nothing and the image was left with no GTK3 prerequisite at all: the port
# never ran, and gtk3/stage.sh, which is deliberately silent when there is
# nothing to stage, produced an image with no Claws Mail and said nothing.  It
# only appeared to work after `make clean`, which keeps the sysroot and so
# leaves the parse-time test looking at the PREVIOUS build's output.
#
# The file it names is the LAST program the manifest builds, which is what
# makes its presence mean "the whole stack".  That was Claws Mail, then
# PCManFM, then LikeOS Explorer, and is now the LightDM greeter
# (web-greeter), the last package of gtk3/packages.list -- a sentinel left at
# an earlier package would go on being satisfied by a port that stopped
# before the packages added after it.
# (Explorer, the media player, the image viewer, Task Viewer, Device
# Viewer and the GStreamer audio sink are the shell's own programs, built
# after the port: SHELL_MESON_PROGS.)
GTK3_SENTINEL = $(BUILD_DIR)/xorg-sysroot/usr/bin/lightdm-webkit2-greeter
GTK3_TESTCXX = $(BUILD_DIR)/testcxx
# Chromium (ports/xorg/chromium; the ports-chromium rule below).  Its build
# lives in the tree, chromium-<version>/.likeos-build, and its stamp in
# ports/xorg/chromium/.stamps -- both outside build/, so `make clean' leaves
# them alone, as it does the package made from it (packages/packages.mk).
# Only `make distclean' removes them (ports/xorg/chromium/clean.sh).
CHROMIUM_DIR = ports/xorg/chromium
CHROMIUM_VERSION := $(shell awk '$$2 == "chromium" { print $$3 }' $(CHROMIUM_DIR)/packages.list 2>/dev/null)
CHROMIUM_SRC = $(CHROMIUM_DIR)/chromium-$(CHROMIUM_VERSION)
CHROMIUM_OUT = $(CHROMIUM_SRC)/.likeos-build
# Written by build.sh when a build of `chrome' succeeds, with the time that
# build started.
CHROMIUM_STAMP = $(CHROMIUM_DIR)/.stamps/chrome
# What the build is rebuilt for.  The tree itself is an unpacked tarball and
# changes only where LikeOS changes it: the files patchwork.sh keeps pristine
# copies of (.pristine/, a new file marked <path>.new), and the patches they
# end up in.  Plus the manifest (the version), build.sh (args.gn) and the
# Rust target files.  The sysroot and the C library are not on the list:
# a change there seldom concerns Chromium, and every header change would
# recompile all of it.  When one does concern it, build it by hand with
# `ports/xorg/chromium/build.sh --wait chrome' -- ninja knows exactly which
# files include the changed header -- and the next `make' sees the stamp.
CHROMIUM_EDITED := $(shell cd $(CHROMIUM_DIR)/.pristine 2>/dev/null && \
	find . -type f | sed 's|^\./||; s|\.new$$||')
CHROMIUM_INPUTS = $(CHROMIUM_DIR)/packages.list $(CHROMIUM_DIR)/build.sh \
	$(wildcard $(CHROMIUM_DIR)/patches/chromium/*.patch) \
	$(wildcard $(CHROMIUM_DIR)/rust/*) \
	$(wildcard $(addprefix $(CHROMIUM_SRC)/,$(CHROMIUM_EDITED)))
# The desktop bar widgets; built like testcxx, against the GTK3 sysroot.
GTK3_BAR_PROGS = $(BUILD_DIR)/datetime $(BUILD_DIR)/load $(BUILD_DIR)/taskbar \
	$(BUILD_DIR)/likeos-display-settings $(BUILD_DIR)/likeos-settings \
	$(BUILD_DIR)/likeos-keyboard-settings $(BUILD_DIR)/likeos-volume-agent \
	$(BUILD_DIR)/likeos-journal-prompt $(BUILD_DIR)/likeos-network-settings \
	$(BUILD_DIR)/likeos-themed $(BUILD_DIR)/likeos-theme-settings \
	$(BUILD_DIR)/likeos-sound-settings
# The shell's meson programs (user/bin/shell/<name>/), built like the bar
# widgets against the GTK3 sysroot and installed into it; see their rule.
SHELL_MESON_PROGS = gst-likeos-audio likeos-mediaplayer likeos-imageviewer \
	likeos-explorer likeos-taskviewer likeos-deviceviewer likeos-packages
SHELL_MESON_STAMPS = $(patsubst %,$(BUILD_DIR)/shell-meson/%.installed,$(SHELL_MESON_PROGS))

GPT_PREREQS = $(addprefix $(BUILD_DIR)/,$(ROOT_BIN_PROGS) $(ROOT_SBIN_PROGS) $(ROOT_LIBS) $(ROOT_USRLOCAL_BINS)) \
	$(addprefix $(BUILD_DIR)/,$(USR_BIN_AUDIO_PROGS) $(USR_BIN_DEVICE_PROGS) $(USR_BIN_DISK_PROGS) $(USR_BIN_PROCESS_PROGS) $(USR_SBIN_PROGS) $(USR_LIBEXEC_PROGS)) \
	$(addprefix $(BUILD_DIR)/,$(USR_BIN_WIFI_PROGS) $(USR_BIN_HOSTAPD_PROGS)) \
	$(WIFI_PORTS_STAGED) \
	$(addprefix $(BUILD_DIR)/,$(USR_BIN_NETMGR_PROGS)) \
	$(BUILD_DIR)/xorg-sysroot/usr/bin/Xorg \
	$(GTK3_SENTINEL) \
	$(GTK3_TESTCXX) \
	$(GTK3_BAR_PROGS) \
	$(SHELL_MESON_STAMPS) \
	$(KEYMAPS_STAMP) \
	$(RES_PREREQS)

# Default target: build the single ext4 GPT USB disk.
all: $(GPT_DISK)

# Create build directory
$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# SCREEN_SIZE and MAX_SCREEN_SIZE are baked into the bootloader and the SVGA
# driver at compile time, and no source file changes when they do -- so make
# would happily keep yesterday's objects and boot the old resolution.  This
# stamp holds the current screen flags and is rewritten only when they differ,
# which rebuilds exactly the two objects that read them, without a full clean.
SCREEN_STAMP = $(BUILD_DIR)/.screen_flags

$(SCREEN_STAMP): FORCE | $(BUILD_DIR)
	@echo '$(SCREEN_PREF_CFLAGS) $(SCREEN_MAX_CFLAGS)' | cmp -s - $@ || \
		echo '$(SCREEN_PREF_CFLAGS) $(SCREEN_MAX_CFLAGS)' > $@

# /etc/likeos-release: which LikeOS this is, for people and for programs, in
# the form of shell assignments.  Without the -HEAD of a version that is still
# being worked on.  Like the stamp above written only when it differs, and the
# staging tree is made again then.
LIKEOS_RELEASE = $(patsubst %-HEAD,%,$(LIKEOS_VERSION))
LIKEOS_RELEASE_LINES = 'PRETTY_NAME="LikeOS $(LIKEOS_RELEASE) ($(CODENAME))"' \
	'NAME="LikeOS"' \
	'VERSION_ID="$(LIKEOS_RELEASE)"' \
	'VERSION="$(LIKEOS_RELEASE) ($(CODENAME))"' \
	'VERSION_CODENAME=$(CODENAME)' \
	'ID=likeos'

$(BUILD_DIR)/likeos-release: FORCE | $(BUILD_DIR)
	@printf '%s\n' $(LIKEOS_RELEASE_LINES) | cmp -s - $@ || \
		printf '%s\n' $(LIKEOS_RELEASE_LINES) > $@

FORCE:
.PHONY: FORCE

# ---------------------------------------------------------------------------
# make ADD_USER=<name>: the image comes with an ordinary account <name>,
# password "likeos", made the way adduser(8) makes one on the running system:
# the first free uid from 1000, a group of its own (gid = uid when free), no
# further groups, /bin/bash, a home directory /home/<name> (0755) seeded from
# the image's /etc/skel and owned by the account, and the password hashed as
# passwd(1) hashes it -- yescrypt, by LikeOS's own libcrypt built for this
# host (HOST_CRYPT), so the system checks it with the code that made it.
# Change the password with passwd after the first login.
# ---------------------------------------------------------------------------
ADD_USER ?=
ADD_USER_PASSWORD = likeos
ifneq ($(strip $(ADD_USER)),)
  ifneq ($(shell printf '%s' '$(strip $(ADD_USER))' | grep -Eq '^[a-z_][a-z0-9_-]{0,31}$$' && echo ok),ok)
    $(error ADD_USER must be a user name: lower-case letters, digits, '_' and '-', starting with a letter or '_', at most 32 characters)
  endif
  ifneq ($(shell cut -d: -f1 res/etc/passwd | grep -qx '$(strip $(ADD_USER))' && echo taken),)
    $(error ADD_USER=$(strip $(ADD_USER)) is already an account of the image (res/etc/passwd))
  endif
endif

# The image is rebuilt when ADD_USER changes, as for the screen flags.
ADD_USER_STAMP = $(BUILD_DIR)/.add_user
$(ADD_USER_STAMP): FORCE | $(BUILD_DIR)
	@echo '$(strip $(ADD_USER))' | cmp -s - $@ || \
		echo '$(strip $(ADD_USER))' > $@

# The host-side password hasher (host/likeos-crypt.c):
# LikeOS's yescrypt compiled for the build machine.  The include directory
# holds LikeOS's crypt.h alone, so the host's own is not picked up in its
# place; everything else comes from the host's C library.
HOST_CRYPT = $(BUILD_DIR)/hosttools/likeos-crypt
HOST_CRYPT_SRC = host/likeos-crypt.c user/lib/libcrypt/crypt.c \
	user/lib/libcrypt/yescrypt-common.c user/lib/libcrypt/yescrypt-ref.c \
	user/lib/libcrypt/sha256.c user/lib/libcrypt/insecure_memzero.c
$(HOST_CRYPT): $(HOST_CRYPT_SRC) user/lib/libc/include/crypt.h | $(BUILD_DIR)
	mkdir -p $(BUILD_DIR)/hosttools/include
	cp user/lib/libc/include/crypt.h $(BUILD_DIR)/hosttools/include/crypt.h
	$(GCC) -O2 -Wall -Wno-cpp -include sys/random.h \
		-I$(BUILD_DIR)/hosttools/include -Iuser/lib/libcrypt \
		-o $@ $(HOST_CRYPT_SRC)

# Compile kernel source files
$(BUILD_DIR)/init.o: $(KERNEL_DIR)/ke/init.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/userinit.o: $(KERNEL_DIR)/ke/userinit.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/xhci_boot.o: $(KERNEL_DIR)/ke/xhci_boot.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/storage.o: $(KERNEL_DIR)/ke/storage.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/console.o: $(KERNEL_DIR)/io/console.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/sysfont.o: $(KERNEL_DIR)/io/sysfont.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/unicode.o: $(KERNEL_DIR)/io/unicode.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/cursor.o: $(KERNEL_DIR)/io/cursor.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The framebuffer's SSE blits are the reason it keeps up.  Only those
# functions are built for SSE2 (a target attribute in fb.c), each wrapped in
# kernel_fpu_begin()/kernel_fpu_end(), which parks the interrupted task's
# register file before borrowing it; the rest of fb.c is built without
# vector code, so nothing outside a section touches the registers.
$(BUILD_DIR)/fb.o: KERNEL_CFLAGS += $(SIMD_STACK_CFLAGS)

$(BUILD_DIR)/fb.o: $(KERNEL_DIR)/dev/video/fb.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmsvga2.o: $(KERNEL_DIR)/dev/video/vmsvga2.c $(SCREEN_STAMP) | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fbdev.o: $(KERNEL_DIR)/dev/video/fbdev.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_drv.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_drv.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_console.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_console.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_gem.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_gem.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_dirty.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_dirty.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_dirty.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_dirty.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_fence.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_fence.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_kms.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_kms.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_atomic.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_atomic.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_syncobj.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_syncobj.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_edid.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_edid.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_edid_parse.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_edid_parse.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/drm_modes.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_modes.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The rest of the display-manager core, the VMware SVGA driver and the SVGA II
# hardware layer: one pattern rule per directory, so a new source file needs
# only its object in KERNEL_OBJS.  The explicit rules above take precedence.
$(BUILD_DIR)/drm_%.o: $(KERNEL_DIR)/dev/video/gpu/drm/drm_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_%.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmsvga2_%.o: $(KERNEL_DIR)/dev/video/vmsvga2_%.c $(SCREEN_STAMP) | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The Intel graphics driver (kernel/dev/video/gpu/i915): one rule per object.
$(BUILD_DIR)/i915_%.o: $(KERNEL_DIR)/dev/video/gpu/i915/i915_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/intel_%.o: $(KERNEL_DIR)/dev/video/gpu/i915/display/intel_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# Sound drivers (kernel/dev/sound): one rule per file-name prefix.
$(BUILD_DIR)/snd_%.o: $(KERNEL_DIR)/dev/sound/snd_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hda_%.o: $(KERNEL_DIR)/dev/sound/hda_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ac97_%.o: $(KERNEL_DIR)/dev/sound/ac97_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/sof_%.o: $(KERNEL_DIR)/dev/sound/sof_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/sdw_%.o: $(KERNEL_DIR)/dev/sound/sdw_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/es1371.o: $(KERNEL_DIR)/dev/sound/es1371.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/sdca.o: $(KERNEL_DIR)/dev/sound/sdca.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# Storage (kernel/dev/ata, kernel/dev/block): one rule per file-name
# prefix, explicit rules for the rest.
$(BUILD_DIR)/ahci_%.o: $(KERNEL_DIR)/dev/ata/ahci_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ata_%.o: $(KERNEL_DIR)/dev/ata/ata_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/atapi.o: $(KERNEL_DIR)/dev/ata/atapi.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/blk_%.o: $(KERNEL_DIR)/dev/block/blk_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# Device-mapper (kernel/dev/md): one rule for every dm_*.c.
$(BUILD_DIR)/dm_%.o: $(KERNEL_DIR)/dev/md/dm_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# NVMe (kernel/dev/nvme): one rule for every nvme_*.c.
$(BUILD_DIR)/nvme_%.o: $(KERNEL_DIR)/dev/nvme/nvme_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# PCI core (kernel/hal/pci_*.c) and the interrupt core (kernel/ke/irq_*.c).
$(BUILD_DIR)/pci_%.o: $(KERNEL_DIR)/hal/pci_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/irq_%.o: $(KERNEL_DIR)/ke/irq_%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# Kernel synchronisation primitives and registries.
$(BUILD_DIR)/completion.o: $(KERNEL_DIR)/ke/completion.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mutex.o: $(KERNEL_DIR)/ke/mutex.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/waitq.o: $(KERNEL_DIR)/ke/waitq.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/rcu.o: $(KERNEL_DIR)/ke/rcu.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/cpumask.o: $(KERNEL_DIR)/ke/cpumask.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ida.o: $(KERNEL_DIR)/ke/ida.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/chrdev.o: $(KERNEL_DIR)/fs/chrdev.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/genhd.o: $(KERNEL_DIR)/dev/block/genhd.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/partition.o: $(KERNEL_DIR)/dev/block/partition.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/blkdev_node.o: $(KERNEL_DIR)/dev/block/blkdev_node.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/firmware.o: $(KERNEL_DIR)/ke/firmware.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/dma.o: $(KERNEL_DIR)/hal/dma.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The wireless stack's objects (the WIFI block above).
$(BUILD_DIR)/w/%.o: %.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(GCC) $(WIFI_CFLAGS) $(WIFI_EXTRA_CFLAGS) \
		-DKBUILD_MODNAME='"$(WIFI_MODNAME)"' -c $< -o $@

$(BUILD_DIR)/vmw_drv.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_drv.c $(SCREEN_STAMP) | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_mob.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_mob.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_surface.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_surface.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_context.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_context.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_execbuf.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_execbuf.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_stdu.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_stdu.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_msg.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_msg.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmw_overlay.o: $(KERNEL_DIR)/dev/video/gpu/vmwgfx/vmw_overlay.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/evdev.o: $(KERNEL_DIR)/dev/input/evdev.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/input_core.o: $(KERNEL_DIR)/dev/input/input.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/input_mt.o: $(KERNEL_DIR)/dev/input/input-mt.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/interrupt.o: $(KERNEL_DIR)/ke/interrupt.asm $(KERNEL_DIR)/ke/orc.inc $(KERNEL_DIR)/ke/pti.inc | $(BUILD_DIR)
	$(KERNEL_NASM)

$(BUILD_DIR)/interrupt_c.o: $(KERNEL_DIR)/ke/interrupt.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/gdt.o: $(KERNEL_DIR)/ke/gdt.asm $(KERNEL_DIR)/ke/orc.inc | $(BUILD_DIR)
	$(KERNEL_NASM)

$(BUILD_DIR)/gdt_c.o: $(KERNEL_DIR)/ke/gdt.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/keyboard.o: $(KERNEL_DIR)/dev/input/keyboard.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/keymap.o: $(KERNEL_DIR)/dev/input/keymap.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/serial.o: $(KERNEL_DIR)/hal/serial.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mouse.o: $(KERNEL_DIR)/dev/input/mouse.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmmouse.o: $(KERNEL_DIR)/dev/input/vmmouse.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mousedev.o: $(KERNEL_DIR)/dev/input/mousedev.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/memory.o: $(KERNEL_DIR)/mm/memory.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/stack_switch.o: $(KERNEL_DIR)/mm/stack_switch.asm $(KERNEL_DIR)/ke/orc.inc | $(BUILD_DIR)
	$(KERNEL_NASM)

$(BUILD_DIR)/slab.o: $(KERNEL_DIR)/mm/slab.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/page_use.o: $(KERNEL_DIR)/mm/page_use.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/shm.o: $(KERNEL_DIR)/mm/shm.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/sysv_sem.o: $(KERNEL_DIR)/mm/sysv_sem.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_rwsem.o: $(KERNEL_DIR)/mm/rwsem.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/scrollbar.o: $(KERNEL_DIR)/io/scrollbar.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vfs.o: $(KERNEL_DIR)/fs/vfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/frlock.o: $(KERNEL_DIR)/fs/frlock.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/flock.o: $(KERNEL_DIR)/fs/flock.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/devfs.o: $(KERNEL_DIR)/fs/devfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pci.o: $(KERNEL_DIR)/hal/pci.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/block.o: $(KERNEL_DIR)/dev/block/block.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/xhci.o: $(KERNEL_DIR)/dev/usb/xhci.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The FAT driver (kernel/fs/fat32/).
$(BUILD_DIR)/fs/fat32/%.o: $(KERNEL_DIR)/fs/fat32/%.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pagecache.o: $(KERNEL_DIR)/fs/pagecache.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/dcache.o: $(KERNEL_DIR)/fs/dcache.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pathbuf.o: $(KERNEL_DIR)/fs/pathbuf.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/icache.o: $(KERNEL_DIR)/fs/icache.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The ext4 driver (kernel/fs/ext4/).
$(BUILD_DIR)/fs/ext4/%.o: $(KERNEL_DIR)/fs/ext4/%.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The NTFS driver (kernel/fs/ntfs/).
$(BUILD_DIR)/fs/ntfs/%.o: $(KERNEL_DIR)/fs/ntfs/%.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The exFAT driver (kernel/fs/exfat/).
$(BUILD_DIR)/fs/exfat/%.o: $(KERNEL_DIR)/fs/exfat/%.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/isofs.o: $(KERNEL_DIR)/fs/isofs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/usb.o: $(KERNEL_DIR)/dev/usb/usb.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/usb_serial.o: $(KERNEL_DIR)/dev/usb/usb_serial.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/usb_msd.o: $(KERNEL_DIR)/dev/usb/usb_msd.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/usb_sysfs.o: $(KERNEL_DIR)/dev/usb/usb_sysfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/usb_hid.o: $(KERNEL_DIR)/dev/hid/usb_hid.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ps2.o: $(KERNEL_DIR)/dev/hid/ps2.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hid_core.o: $(KERNEL_DIR)/dev/hid/core/hid-core.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hid_input.o: $(KERNEL_DIR)/dev/hid/core/hid-input.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hid_quirks.o: $(KERNEL_DIR)/dev/hid/core/hid-quirks.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hid_multitouch.o: $(KERNEL_DIR)/dev/hid/hid-multitouch.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The I2C-HID transport.
$(BUILD_DIR)/i2c-hid-%.o: $(KERNEL_DIR)/dev/hid/i2c-hid/i2c-hid-%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# Networking stack
$(BUILD_DIR)/net.o: $(KERNEL_DIR)/net/net.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/e1000.o: $(KERNEL_DIR)/dev/nic/e1000.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/e1000e.o: $(KERNEL_DIR)/dev/nic/e1000e.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/rtl8139.o: $(KERNEL_DIR)/dev/nic/rtl8139.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pcnet32.o: $(KERNEL_DIR)/dev/nic/pcnet32.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ne2k.o: $(KERNEL_DIR)/dev/nic/ne2k.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vmxnet3.o: $(KERNEL_DIR)/dev/nic/vmxnet3.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/eepro100.o: $(KERNEL_DIR)/dev/nic/eepro100.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/igb.o: $(KERNEL_DIR)/dev/nic/igb.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tulip.o: $(KERNEL_DIR)/dev/nic/tulip.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ethernet.o: $(KERNEL_DIR)/net/ethernet.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/arp.o: $(KERNEL_DIR)/net/arp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ipv4.o: $(KERNEL_DIR)/net/ipv4.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/icmp.o: $(KERNEL_DIR)/net/icmp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/udp.o: $(KERNEL_DIR)/net/udp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp.o: $(KERNEL_DIR)/net/tcp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_input.o: $(KERNEL_DIR)/net/tcp_input.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_output.o: $(KERNEL_DIR)/net/tcp_output.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_timer.o: $(KERNEL_DIR)/net/tcp_timer.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_ipv4.o: $(KERNEL_DIR)/net/tcp_ipv4.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_minisocks.o: $(KERNEL_DIR)/net/tcp_minisocks.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_sack.o: $(KERNEL_DIR)/net/tcp_sack.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_recovery.o: $(KERNEL_DIR)/net/tcp_recovery.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_rate.o: $(KERNEL_DIR)/net/tcp_rate.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_cong.o: $(KERNEL_DIR)/net/tcp_cong.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tcp_cubic.o: $(KERNEL_DIR)/net/tcp_cubic.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/net_rbtree.o: $(KERNEL_DIR)/net/rbtree.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/dhcp.o: $(KERNEL_DIR)/net/dhcp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/socket.o: $(KERNEL_DIR)/net/socket.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/poll.o: $(KERNEL_DIR)/net/poll.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/eventpoll.o: $(KERNEL_DIR)/net/eventpoll.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/random.o: $(KERNEL_DIR)/dev/rand/random.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/route.o: $(KERNEL_DIR)/net/route.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/dns.o: $(KERNEL_DIR)/net/dns.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/igmp.o: $(KERNEL_DIR)/net/igmp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/unix_socket.o: $(KERNEL_DIR)/net/unix_socket.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/skb.o: $(KERNEL_DIR)/net/skb.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/softirq.o: $(KERNEL_DIR)/net/softirq.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ratelimit.o: $(KERNEL_DIR)/net/ratelimit.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/netstats.o: $(KERNEL_DIR)/net/stats.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/net_dev.o: $(KERNEL_DIR)/net/dev.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/net_sysfs.o: $(KERNEL_DIR)/net/net_sysfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/napi.o: $(KERNEL_DIR)/net/napi.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/net_timer.o: $(KERNEL_DIR)/net/net_timer.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/neighbour.o: $(KERNEL_DIR)/net/neighbour.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fib.o: $(KERNEL_DIR)/net/fib.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/dst.o: $(KERNEL_DIR)/net/dst.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ip_input.o: $(KERNEL_DIR)/net/ip_input.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ip_output.o: $(KERNEL_DIR)/net/ip_output.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ip_options.o: $(KERNEL_DIR)/net/ip_options.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ip_fragment.o: $(KERNEL_DIR)/net/ip_fragment.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/inet_frag.o: $(KERNEL_DIR)/net/inet_frag.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/raw.o: $(KERNEL_DIR)/net/raw.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/datagram.o: $(KERNEL_DIR)/net/datagram.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ioapic.o: $(KERNEL_DIR)/hal/ioapic.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/timer.o: $(KERNEL_DIR)/ke/timer.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/sched.o: $(KERNEL_DIR)/ke/sched.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fpu.o: $(KERNEL_DIR)/ke/fpu.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hrtimer.o: $(KERNEL_DIR)/ke/hrtimer.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/posix_timers.o: $(KERNEL_DIR)/ke/posix_timers.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/irq.o: $(KERNEL_DIR)/ke/irq.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tty.o: $(KERNEL_DIR)/io/tty.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vt.o: $(KERNEL_DIR)/io/vt.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/syscall.o: $(KERNEL_DIR)/ke/syscall.asm $(KERNEL_DIR)/ke/orc.inc $(KERNEL_DIR)/ke/pti.inc | $(BUILD_DIR)
	$(KERNEL_NASM)

$(BUILD_DIR)/syscall_c.o: $(KERNEL_DIR)/ke/syscall.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/uaccess.o: $(KERNEL_DIR)/ke/uaccess.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_read_write.o: $(KERNEL_DIR)/fs/read_write.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_file.o: $(KERNEL_DIR)/fs/file.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_namei.o: $(KERNEL_DIR)/fs/namei.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_open.o: $(KERNEL_DIR)/fs/open.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_stat.o: $(KERNEL_DIR)/fs/stat.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_readdir.o: $(KERNEL_DIR)/fs/readdir.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_xattr.o: $(KERNEL_DIR)/fs/xattr.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_ioctl.o: $(KERNEL_DIR)/fs/ioctl.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_pseudofs.o: $(KERNEL_DIR)/fs/pseudofs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_sysfs.o: $(KERNEL_DIR)/fs/sysfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_procfs.o: $(KERNEL_DIR)/fs/procfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_tmpfs.o: $(KERNEL_DIR)/fs/tmpfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_eventfd.o: $(KERNEL_DIR)/fs/eventfd.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_timerfd.o: $(KERNEL_DIR)/fs/timerfd.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_signalfd.o: $(KERNEL_DIR)/fs/signalfd.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_inotify.o: $(KERNEL_DIR)/fs/inotify.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_sync.o: $(KERNEL_DIR)/fs/sync.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_mount.o: $(KERNEL_DIR)/fs/mount.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_kmsg.o: $(KERNEL_DIR)/fs/kmsg.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_devevent.o: $(KERNEL_DIR)/fs/devevent.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/fs_efivars.o: $(KERNEL_DIR)/fs/efivars.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_mmap.o: $(KERNEL_DIR)/mm/mmap.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_regions.o: $(KERNEL_DIR)/mm/regions.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_mprotect.o: $(KERNEL_DIR)/mm/mprotect.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_madvise.o: $(KERNEL_DIR)/mm/madvise.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_vmscan.o: $(KERNEL_DIR)/mm/vmscan.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_vmalloc.o: $(KERNEL_DIR)/mm/vmalloc.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_pti.o: $(KERNEL_DIR)/mm/pti.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mm_mremap.o: $(KERNEL_DIR)/mm/mremap.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ke_fork.o: $(KERNEL_DIR)/ke/fork.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ke_exit.o: $(KERNEL_DIR)/ke/exit.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ke_exec.o: $(KERNEL_DIR)/ke/exec.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ke_process.o: $(KERNEL_DIR)/ke/process.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ke_time.o: $(KERNEL_DIR)/ke/time.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The vDSO: a small position-independent shared object, built with its own
# flags and linker script, checked to need no relocations, and embedded in
# the kernel as data (kernel/ke/vdso_blob.S).  Stripped, as every byte of it
# is; its debug information goes to symbols/ by build ID.
VDSO_CFLAGS = -O2 -g -fPIC -m64 -ffreestanding -nostdlib -nostdinc -fno-builtin \
	-fno-stack-protector -fno-plt -fno-jump-tables -mno-sse -mno-sse2 \
	-mno-mmx -mno-80387 -Wall -Wextra -Werror -I.

$(BUILD_DIR)/vdso_image.o: $(KERNEL_DIR)/ke/vdso_image.c $(KERNEL_DIR)/ke/vdso_data.h | $(BUILD_DIR)
	$(GCC) $(VDSO_CFLAGS) -c $< -o $@

$(BUILD_DIR)/vdso.so: $(BUILD_DIR)/vdso_image.o $(KERNEL_DIR)/ke/vdso.lds
	$(LD) -shared -nostdlib -T $(KERNEL_DIR)/ke/vdso.lds --hash-style=both \
		--eh-frame-hdr -soname=likeos-vdso.so.1 -z max-page-size=4096 \
		-z noexecstack --build-id=sha1 --no-undefined -o $@.tmp $<
	@if readelf -rW $@.tmp | grep -q 'R_X86_64'; then \
		echo "vdso.so: the vDSO must not need relocations" >&2; \
		rm -f $@.tmp; exit 1; fi
	-host/install-debug.sh $@.tmp vdso
	$(STRIP) --strip-unneeded $@.tmp
	mv -f $@.tmp $@

$(BUILD_DIR)/ke_vdso_blob.o: $(KERNEL_DIR)/ke/vdso_blob.S $(BUILD_DIR)/vdso.so | $(BUILD_DIR)
	$(GCC) -c -Wa,-I$(BUILD_DIR) $< -o $@

$(BUILD_DIR)/ke_vdso.o: $(KERNEL_DIR)/ke/vdso.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ke_system.o: $(KERNEL_DIR)/ke/system.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/sched_syscalls.o: $(KERNEL_DIR)/ke/sched_syscalls.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/futex_syscalls.o: $(KERNEL_DIR)/ke/futex_syscalls.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ke_ptrace.o: $(KERNEL_DIR)/ke/ptrace.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/net_syscalls.o: $(KERNEL_DIR)/net/syscalls.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/elf_loader.o: $(KERNEL_DIR)/ke/elf_loader.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/script_loader.o: $(KERNEL_DIR)/ke/script_loader.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pipe.o: $(KERNEL_DIR)/ke/pipe.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/stack_guard.o: $(KERNEL_DIR)/ke/stack_guard.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/bug.o: $(KERNEL_DIR)/ke/bug.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/kallsyms.o: $(KERNEL_DIR)/ke/kallsyms.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/modmap.o: $(KERNEL_DIR)/ke/modmap.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/unwind.o: $(KERNEL_DIR)/ke/unwind.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/stacktrace.o: $(KERNEL_DIR)/ke/stacktrace.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pointer.o: $(KERNEL_DIR)/io/pointer.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/signal.o: $(KERNEL_DIR)/ke/signal.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/lapic.o: $(KERNEL_DIR)/hal/lapic.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/cpu_pstate.o: $(KERNEL_DIR)/hal/cpu_pstate.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/acpi.o: $(KERNEL_DIR)/hal/acpi.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/acpi_dev.o: $(KERNEL_DIR)/hal/acpi_dev.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/acpi_sysfs.o: $(KERNEL_DIR)/hal/acpi_sysfs.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/dmi.o: $(KERNEL_DIR)/hal/dmi.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/dmi_id.o: $(KERNEL_DIR)/hal/dmi_id.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/iosf_mbi.o: $(KERNEL_DIR)/hal/iosf_mbi.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/amd_psp.o: $(KERNEL_DIR)/hal/amd_psp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/workqueue.o: $(KERNEL_DIR)/ke/workqueue.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/delay.o: $(KERNEL_DIR)/ke/delay.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/gpiolib.o: $(KERNEL_DIR)/dev/gpio/gpiolib.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/gpiolib-acpi.o: $(KERNEL_DIR)/dev/gpio/gpiolib-acpi.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/gpiolib-acpi-quirks.o: $(KERNEL_DIR)/dev/gpio/gpiolib-acpi-quirks.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pinctrl-core.o: $(KERNEL_DIR)/dev/gpio/pinctrl/pinctrl-core.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/pinctrl-amd.o: $(KERNEL_DIR)/dev/gpio/pinctrl/amd/pinctrl-amd.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The I2C core and the DesignWare controller driver.
$(BUILD_DIR)/i2c-core-%.o: $(KERNEL_DIR)/dev/i2c/i2c-core-%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/i2c-dev.o: $(KERNEL_DIR)/dev/i2c/i2c-dev.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/i2c-designware-%.o: $(KERNEL_DIR)/dev/i2c/busses/i2c-designware-%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# The Intel pin controllers: the core and one table file per SoC.
$(BUILD_DIR)/pinctrl-%.o: $(KERNEL_DIR)/dev/gpio/pinctrl/intel/pinctrl-%.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# UEFI runtime services (kernel/hal/efi.c) and the device path / load
# option code the kernel shares with the bootloader and likeos-efiboot.
$(BUILD_DIR)/hal_efi.o: $(KERNEL_DIR)/hal/efi.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/efi_loadopt.o: $(BOOT_DIR)/efi_loadopt.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# Pattern rule for all ACPICA source files
$(BUILD_DIR)/acpica/%.o: $(ACPICA_DIR)/%.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(GCC) $(ACPICA_CFLAGS) -c $< -o $@

$(BUILD_DIR)/percpu.o: $(KERNEL_DIR)/ke/percpu.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/cpu_area.o: $(KERNEL_DIR)/ke/cpu_area.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/umip.o: $(KERNEL_DIR)/ke/umip.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/smp.o: $(KERNEL_DIR)/ke/smp.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/ap_trampoline.o: $(KERNEL_DIR)/ke/ap_trampoline.S $(KERNEL_DIR)/ke/orc.inc | $(BUILD_DIR)
	$(KERNEL_NASM)

$(BUILD_DIR)/futex.o: $(KERNEL_DIR)/ke/futex.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/cred.o: $(KERNEL_DIR)/ke/cred.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/task_path.o: $(KERNEL_DIR)/ke/task_path.c | $(BUILD_DIR)
	$(GCC) $(KERNEL_CFLAGS) -c $< -o $@

# Build userland C library
.PHONY: userland-libc
userland-libc:
	$(MAKE) -C user/lib/libc DEBUG=$(DEBUG)

# Build runtime linker
.PHONY: userland-rtld
userland-rtld:
	$(MAKE) -C user/lib/rtld DEBUG=$(DEBUG)

# Build test shared library
.PHONY: userland-testlib
userland-testlib:
	$(MAKE) -C user/lib/testlib

# Two-level DSO chain (libdlchain.so -> libdlbase.so) used only by testlibc to
# prove dlopen() relocates and initialises a dependency, not just the object
# it was handed.
.PHONY: userland-dlchain
userland-dlchain:
	$(MAKE) -C user/lib/dlchain

# Build password-hashing library (yescrypt-based crypt())
.PHONY: userland-libcrypt
userland-libcrypt: userland-libc
	$(MAKE) -C user/lib/libcrypt

# The audio client library (programs talk to audiod through it).
.PHONY: userland-libaudio
userland-libaudio: userland-libc
	$(MAKE) -C user/lib/libaudio

# The libudev API on this system's device information: input device
# classification (ID_INPUT_*) and hotplug for libinput, its tools and
# likeos-input-devices.
.PHONY: userland-libudev
userland-libudev: userland-libc
	$(MAKE) -C user/lib/libudev

# Build minimal PAM library (depends on libcrypt for crypt())
.PHONY: userland-libpam
userland-libpam: userland-libc userland-libcrypt
	$(MAKE) -C user/lib/libpam

# Copy shared libraries to build directory
$(BUILD_DIR)/ld-likeos.so: userland-rtld | $(BUILD_DIR)
	cp user/lib/rtld/ld-likeos.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libc.so: userland-libc | $(BUILD_DIR)
	cp user/lib/libc/libc.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libtestlib.so: userland-testlib | $(BUILD_DIR)
	cp user/lib/testlib/libtestlib.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libdlbase.so: userland-dlchain | $(BUILD_DIR)
	cp user/lib/dlchain/libdlbase.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libdlchain.so: userland-dlchain | $(BUILD_DIR)
	cp user/lib/dlchain/libdlchain.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libcrypt.so: userland-libcrypt | $(BUILD_DIR)
	cp user/lib/libcrypt/libcrypt.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libaudio.so: userland-libaudio | $(BUILD_DIR)
	cp user/lib/libaudio/libaudio.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libudev.so.1: userland-libudev | $(BUILD_DIR)
	cp user/lib/libudev/libudev.so.1 $@
	$(USER_STRIP) --strip-unneeded $@

# Audio tools (user/bin, linked against libaudio) and the audio service.
$(addprefix $(BUILD_DIR)/,$(USR_BIN_AUDIO_PROGS)): $(BUILD_DIR)/%: userland-libc userland-rtld userland-libaudio | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) $*
	cp $(USER_DIR)/$* $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/audiod: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C user/sbin/audiod
	cp user/sbin/audiod/audiod $@
	$(USER_STRIP) --strip-unneeded $@

# The device manager (devd) and its command-line client (devctl): one
# sub-make builds both.
$(BUILD_DIR)/devd $(BUILD_DIR)/devctl: $(BUILD_DIR)/%: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C user/sbin/devd
	cp user/sbin/devd/$* $@
	$(USER_STRIP) --strip-unneeded $@

# ---- Network manager (netmgrd) ---------------------------------------------
# netmgrd (user/sbin/netmgrd, started by init from inittab): Wi-Fi through
# wpa_supplicant, its own DHCP client, routes and DNS; libnetmgr
# (user/lib/libnetmgr), the client library of the wifi command
# (user/bin/wifi.c) and the desktop; host tests: host/test-netmgr.sh.
.PHONY: userland-libnetmgr
userland-libnetmgr: userland-libc
	$(MAKE) -C user/lib/libnetmgr

$(BUILD_DIR)/libnetmgr.so: userland-libnetmgr | $(BUILD_DIR)
	cp user/lib/libnetmgr/libnetmgr.so $@
	$(USER_STRIP) --strip-unneeded $@

# The client library of the package service (likepkgd), for the Package
# Installer and the Application Manager; the service, the package engine and
# the likepkg command are built by packages/packages.mk.
.PHONY: userland-liblikepkg-client
userland-liblikepkg-client: userland-libc
	$(MAKE) -C user/lib/liblikepkg/client

$(BUILD_DIR)/liblikepkg-client.so: userland-liblikepkg-client | $(BUILD_DIR)
	cp user/lib/liblikepkg/client/liblikepkg-client.so $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/netmgrd: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C user/sbin/netmgrd
	cp user/sbin/netmgrd/netmgrd $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/wifi: userland-libc userland-rtld userland-libnetmgr | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) wifi
	cp $(USER_DIR)/wifi $@
	$(USER_STRIP) --strip-unneeded $@
# ---- end of the network manager block --------------------------------------

# The X server's touchpad configuration keeper (started by init from
# inittab): finds the touchpads through libudev and writes
# /etc/X11/xorg.conf.d/50-likeos-touchpads.conf.
$(BUILD_DIR)/likeos-input-devices: userland-libc userland-rtld userland-libudev | $(BUILD_DIR)
	$(MAKE) -C user/sbin/likeos-input-devices
	cp user/sbin/likeos-input-devices/likeos-input-devices $@
	$(USER_STRIP) --strip-unneeded $@

# The console's display manager (started by init from inittab): runs LightDM,
# or a text login, and switches between them on request.  Its setuid helper
# likeos-session-switch is built from the same directory.
$(BUILD_DIR)/likeos-dm: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C user/sbin/likeos-dm likeos-dm
	cp user/sbin/likeos-dm/likeos-dm $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/likeos-session-switch: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C user/sbin/likeos-dm likeos-session-switch
	cp user/sbin/likeos-dm/likeos-session-switch $@
	$(USER_STRIP) --strip-unneeded $@

# The lock for desktops started with startx (the taskbar's Lock screen there):
# setuid root to check the password, the greeter runs as the user.
$(BUILD_DIR)/likeos-lock: userland-libc userland-rtld userland-libpam | $(BUILD_DIR)
	$(MAKE) -C user/sbin/likeos-dm likeos-lock
	cp user/sbin/likeos-dm/likeos-lock $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/libpam.so: userland-libpam | $(BUILD_DIR)
	cp user/lib/libpam/libpam.so $@
	$(USER_STRIP) --strip-unneeded $@

# Build test programs using libc
$(BUILD_DIR)/user_test.elf: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/test_syscalls
	cp $(USER_DIR)/tests/test_syscalls $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/test_libc: userland-libc userland-rtld userland-libcrypt userland-libpam \
		userland-libudev | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/test_libc
	cp $(USER_DIR)/tests/test_libc $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/ext4test: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/ext4test
	cp $(USER_DIR)/tests/ext4test $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/hello: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) hello
	cp $(USER_DIR)/hello $@
	$(USER_STRIP) --strip-unneeded $@

# Login stack: login authenticates via libpam/libcrypt; getty+init use libc only.
$(BUILD_DIR)/login: userland-libc userland-rtld userland-libcrypt userland-libpam | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) login
	cp $(USER_DIR)/login $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/getty: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) getty
	cp $(USER_DIR)/getty $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/init: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) init
	cp $(USER_DIR)/init $@
	$(USER_STRIP) --strip-unneeded $@

# mount/umount: /etc/fstab and /proc/mounts aware, sharing that code with
# init (user/bin/fstab-util.c).  Ordered one after the other: separate
# sub-makes running in parallel would each compile fstab-util.o, into the
# same file at the same time.
$(BUILD_DIR)/mount: | $(BUILD_DIR)/init
$(BUILD_DIR)/umount: | $(BUILD_DIR)/mount
$(BUILD_DIR)/mount $(BUILD_DIR)/umount: $(BUILD_DIR)/%: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) $*
	cp $(USER_DIR)/$* $@
	$(USER_STRIP) --strip-unneeded $@

# Account/identity utilities.  id/whoami/groups/adduser/addgroup use libc only;
# su and passwd link against libpam/libcrypt.
$(BUILD_DIR)/id: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) id
	cp $(USER_DIR)/id $@
	$(USER_STRIP) --strip-unneeded $@

# /dev/fb0 exerciser (X.org fbdev-style ioctl+mmap sequence)
$(BUILD_DIR)/fbtest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/fbtest
	cp $(USER_DIR)/tests/fbtest $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/whoami: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) whoami
	cp $(USER_DIR)/whoami $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/groups: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) groups
	cp $(USER_DIR)/groups $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/adduser: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) adduser
	cp $(USER_DIR)/adduser $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/addgroup: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) addgroup
	cp $(USER_DIR)/addgroup $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/deluser: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) deluser
	cp $(USER_DIR)/deluser $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/delgroup: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) delgroup
	cp $(USER_DIR)/delgroup $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/su: userland-libc userland-rtld userland-libcrypt userland-libpam | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) su
	cp $(USER_DIR)/su $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/passwd: userland-libc userland-rtld userland-libcrypt | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) passwd
	cp $(USER_DIR)/passwd $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/ls: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) ls
	cp $(USER_DIR)/ls $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/cat: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) cat
	cp $(USER_DIR)/cat $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/pwd: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) pwd
	cp $(USER_DIR)/pwd $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/stat: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) stat
	cp $(USER_DIR)/stat $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/progerr: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) progerr
	cp $(USER_DIR)/progerr $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/testmem: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/testmem
	cp $(USER_DIR)/tests/testmem $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/forkstress: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/forkstress
	cp $(USER_DIR)/tests/forkstress $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/kbench: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/kbench
	cp $(USER_DIR)/tests/kbench $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/wkstress: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/wkstress
	cp $(USER_DIR)/tests/wkstress $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/codecheck: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/codecheck
	cp $(USER_DIR)/tests/codecheck $@
	$(USER_STRIP) --strip-unneeded $@

# drminfo: what the display-manager device is and what it can do, read from
# the device itself through plain ioctls -- no libdrm, so it still answers on a
# system whose graphics stack above the kernel is broken or absent.
$(BUILD_DIR)/drminfo: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) drminfo
	cp $(USER_DIR)/drminfo $@
	$(USER_STRIP) --strip-unneeded $@

# backlight: the display backlight through /sys/class/backlight.
$(BUILD_DIR)/backlight: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) backlight
	cp $(USER_DIR)/backlight $@
	$(USER_STRIP) --strip-unneeded $@

# likeos-display-save: writes the display size Display settings saves
# (/etc/likeos/display.conf); setuid root in /usr/libexec.
$(BUILD_DIR)/likeos-display-save: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) likeos-display-save
	cp $(USER_DIR)/likeos-display-save $@
	$(USER_STRIP) --strip-unneeded $@

# likeos-theme-save: writes the desktop theme Settings > Themes saves
# (/etc/likeos/theme.conf); setuid root in /usr/libexec.
$(BUILD_DIR)/likeos-theme-save: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) likeos-theme-save
	cp $(USER_DIR)/likeos-theme-save $@
	$(USER_STRIP) --strip-unneeded $@

# likeos-keyboard-save: writes the keyboard layout Settings and loadkeys save
# (/etc/likeos/keyboard.conf); setuid root in /usr/libexec.
$(BUILD_DIR)/likeos-keyboard-save: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) likeos-keyboard-save
	cp $(USER_DIR)/likeos-keyboard-save $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/memstat: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) memstat
	cp $(USER_DIR)/memstat $@
	$(USER_STRIP) --strip-unneeded $@

# pmap: prints a process's region table and brk, and can watch them for
# movement.  ps reports one VSZ total, which cannot separate a table filling
# up from a few regions growing.
$(BUILD_DIR)/pmap: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/pmap
	cp $(USER_DIR)/tests/pmap $@
	$(USER_STRIP) --strip-unneeded $@

# cxxprobe: what a C++ MAIN EXECUTABLE needs from this system, step by step.
#
# Built the way gdb is -- likeos-c++, the X sysroot, and the compiler's own
# default link -- and not the way everything in user/ is, because that is the
# whole point: a program linked through user_dyn.lds comes out with neither a
# DT_INIT_ARRAY nor symbol versioning, and gdb has both.  It prints a marker
# around every step, so a crash names the feature that broke rather than
# leaving an 11 MB binary and a null RIP to explain themselves.
$(BUILD_DIR)/cxxprobe: user/tests/cxxprobe.cc userland-libc userland-rtld ports-gtk3 | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/build/xorg-sysroot \
		ports/xorg/toolchain/likeos-c++ -g -O2 -o $@ $<
	$(USER_STRIP) --strip-unneeded $@
	$(USER_STRIP) --strip-unneeded $@

# ttydump: shows what the terminal actually sends, and in which reads.  Every
# other reader on this image is canonical-mode, which hides any sequence that
# does not end in a newline; this one sets its own raw mode.
$(BUILD_DIR)/ttydump: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/ttydump
	cp $(USER_DIR)/tests/ttydump $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/teststress: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/teststress
	cp $(USER_DIR)/tests/teststress $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/netstress: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/netstress
	cp $(USER_DIR)/tests/netstress $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/openssltest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/openssltest
	cp $(USER_DIR)/tests/openssltest $@
	$(USER_STRIP) --strip-unneeded $@

# openssltest is staged into the ext4 image via GPT_PREREQS (ROOT_USRLOCAL_BINS).

# disktest: block device stress and data-integrity tester (writes only to a
# partition named likeos-test* or one named in DISKTEST_DISK/TESTLIBC_DISK).
$(BUILD_DIR)/disktest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/disktest
	cp $(USER_DIR)/tests/disktest $@
	$(USER_STRIP) --strip-unneeded $@

# mounttest: mount table and *at() syscall tests (formats the scratch
# partition named on its command line; see the source).
$(BUILD_DIR)/mounttest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/mounttest
	cp $(USER_DIR)/tests/mounttest $@
	$(USER_STRIP) --strip-unneeded $@

# pathtest: path names up to PATH_MAX (4095 bytes) in work directories made
# in the directories named on its command line (see the source).
$(BUILD_DIR)/pathtest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/pathtest
	cp $(USER_DIR)/tests/pathtest $@
	$(USER_STRIP) --strip-unneeded $@

# flocktest: flock(2) between descriptors and processes, in a work directory
# made in the directory named on its command line (default /tmp).
$(BUILD_DIR)/flocktest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/flocktest
	cp $(USER_DIR)/tests/flocktest $@
	$(USER_STRIP) --strip-unneeded $@

# exectest: execve() from a process with more than one thread (the other
# threads killed first, the pid kept, one winner among concurrent execs);
# runs itself again as the exec'd program.
$(BUILD_DIR)/exectest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/exectest
	cp $(USER_DIR)/tests/exectest $@
	$(USER_STRIP) --strip-unneeded $@

# threadtest: what the threads of a process share and how they end (main
# thread exiting first, vfork with the waiting thread killed, exec errors);
# runs itself again as the exec'd program.
$(BUILD_DIR)/threadtest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/threadtest
	cp $(USER_DIR)/tests/threadtest $@
	$(USER_STRIP) --strip-unneeded $@

# usbhotplug: watches /sys/block for USB storage coming and going; --io
# reads each new disk and checks that I/O to a removed one fails with EIO
# without hanging (never writes).
$(BUILD_DIR)/usbhotplug: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/usbhotplug
	cp $(USER_DIR)/tests/usbhotplug $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/usbtest: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tests/usbtest
	cp $(USER_DIR)/tests/usbtest $@
	$(USER_STRIP) --strip-unneeded $@

# usbtest is staged into the ext4 image via GPT_PREREQS (ROOT_USRLOCAL_BINS).

$(BUILD_DIR)/permbench: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) permbench
	cp $(USER_DIR)/permbench $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/uname: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) uname
	cp $(USER_DIR)/uname $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/shutdown: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) shutdown
	cp $(USER_DIR)/shutdown $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/poweroff: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) poweroff
	cp $(USER_DIR)/poweroff $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/ps: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) ps
	cp $(USER_DIR)/ps $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/cp: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) cp
	cp $(USER_DIR)/cp $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/mv: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) mv
	cp $(USER_DIR)/mv $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/rm: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) rm
	cp $(USER_DIR)/rm $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/mkdir: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) mkdir
	cp $(USER_DIR)/mkdir $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/ln: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) ln
	cp $(USER_DIR)/ln $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/chmod: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) chmod
	cp $(USER_DIR)/chmod $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/readlink: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) readlink
	cp $(USER_DIR)/readlink $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/rmdir: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) rmdir
	cp $(USER_DIR)/rmdir $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/basename: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) basename
	cp $(USER_DIR)/basename $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/dirname: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) dirname
	cp $(USER_DIR)/dirname $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/mktemp: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) mktemp
	cp $(USER_DIR)/mktemp $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/setarch: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) setarch
	cp $(USER_DIR)/setarch $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/touch: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) touch
	cp $(USER_DIR)/touch $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/more: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) more
	cp $(USER_DIR)/more $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/less: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) less
	cp $(USER_DIR)/less $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/clear: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) clear
	cp $(USER_DIR)/clear $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/env: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) env
	cp $(USER_DIR)/env $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/kill: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) kill
	cp $(USER_DIR)/kill $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/find: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) find
	cp $(USER_DIR)/find $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/df: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) df
	cp $(USER_DIR)/df $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/du: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) du
	cp $(USER_DIR)/du $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/hexdump: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) hexdump
	cp $(USER_DIR)/hexdump $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/cmp: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) cmp
	cp $(USER_DIR)/cmp $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/sleep: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) sleep
	cp $(USER_DIR)/sleep $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/strings: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) strings
	cp $(USER_DIR)/strings $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/file: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) file
	cp $(USER_DIR)/file $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/grep: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) grep
	cp $(USER_DIR)/grep $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/wc: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) wc
	cp $(USER_DIR)/wc $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/head: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) head
	cp $(USER_DIR)/head $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/tail: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tail
	cp $(USER_DIR)/tail $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/echo: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) echo
	cp $(USER_DIR)/echo $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/printf: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) printf
	cp $(USER_DIR)/printf $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/free: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) free
	cp $(USER_DIR)/free $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/uptime: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) uptime
	cp $(USER_DIR)/uptime $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/nproc: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) nproc
	cp $(USER_DIR)/nproc $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/dmesg: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) dmesg
	cp $(USER_DIR)/dmesg $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/kdump: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) kdump
	cp $(USER_DIR)/kdump $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/which: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) which
	cp $(USER_DIR)/which $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/date: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) date
	cp $(USER_DIR)/date $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/time: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) time
	cp $(USER_DIR)/time $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/sort: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) sort
	cp $(USER_DIR)/sort $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/uniq: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) uniq
	cp $(USER_DIR)/uniq $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/cut: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) cut
	cp $(USER_DIR)/cut $@
	$(USER_STRIP) --strip-unneeded $@

# Text and expression utilities that scripts assume exist.  sed and expr were
# missing until startx needed them: it calls `tty` to find its terminal, `expr`
# to test that against /dev/ttyN, and `sed` to pull a cookie out of xauth's
# output.
$(BUILD_DIR)/sed: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) sed
	cp $(USER_DIR)/sed $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/expr: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) expr
	cp $(USER_DIR)/expr $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/tty: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tty
	cp $(USER_DIR)/tty $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/tr: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) tr
	cp $(USER_DIR)/tr $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/yes: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) yes
	cp $(USER_DIR)/yes $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/true: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) true
	cp $(USER_DIR)/true $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/false: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) false
	cp $(USER_DIR)/false $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/top: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) top
	cp $(USER_DIR)/top $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/man: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) man
	cp $(USER_DIR)/man $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/hostname: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) hostname
	cp $(USER_DIR)/hostname $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/ping: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) ping
	cp $(USER_DIR)/ping $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/ifconfig: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) ifconfig
	cp $(USER_DIR)/ifconfig $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/netstat: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) netstat
	cp $(USER_DIR)/netstat $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/route: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) route
	cp $(USER_DIR)/route $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/arp: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) arp
	cp $(USER_DIR)/arp $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/traceroute: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) traceroute
	cp $(USER_DIR)/traceroute $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/arping: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) arping
	cp $(USER_DIR)/arping $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/dhclient: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) dhclient
	cp $(USER_DIR)/dhclient $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/dig: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) dig
	cp $(USER_DIR)/dig $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/nslookup: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) nslookup
	cp $(USER_DIR)/nslookup $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/host: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C $(USER_DIR) host
	cp $(USER_DIR)/host $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/reboot: $(BUILD_DIR)/poweroff | $(BUILD_DIR)
	cp $(BUILD_DIR)/poweroff $@

$(BUILD_DIR)/halt: $(BUILD_DIR)/poweroff | $(BUILD_DIR)
	cp $(BUILD_DIR)/poweroff $@

# Build ncurses shared library (custom LikeOS ANSI escape implementation)
.PHONY: ports-ncurses
ports-ncurses: userland-libc
	$(MAKE) -C ports/lib/ncurses-likeos

$(BUILD_DIR)/ncurses.so: ports-ncurses | $(BUILD_DIR)
	cp ports/lib/ncurses-likeos/ncurses.so $@
	$(USER_STRIP) --strip-unneeded $@

# Build GNU nano (ported to LikeOS)
.PHONY: ports-nano
ports-nano: userland-libc userland-rtld ports-ncurses
	$(MAKE) -C ports/nano-8.3 -f Makefile.likeos

$(BUILD_DIR)/nano: ports-nano | $(BUILD_DIR)
	cp ports/nano-8.3/nano $@
	$(USER_STRIP) --strip-unneeded $@

# --- GNU bash ---------------------------------------------------------------
.PHONY: ports-bash
ports-bash: userland-libc userland-rtld ports-ncurses
	$(MAKE) -C ports/bash-5.2.37 -f Makefile.likeos

$(BUILD_DIR)/bash: ports-bash | $(BUILD_DIR)
	cp ports/bash-5.2.37/bash $@
	$(USER_STRIP) --strip-unneeded $@

# Build libevent (shared library used by tmux)
.PHONY: ports-libevent
ports-libevent: userland-libc userland-rtld
	$(MAKE) -C ports/lib/libevent-2.1.12 -f Makefile.likeos

$(BUILD_DIR)/libevent.so: ports-libevent | $(BUILD_DIR)
	cp ports/lib/libevent-2.1.12/libevent.so $@
	$(USER_STRIP) --strip-unneeded $@

# Build tmux (terminal multiplexer)
.PHONY: ports-tmux
ports-tmux: userland-libc userland-rtld ports-ncurses ports-libevent
	$(MAKE) -C ports/tmux-3.6a -f Makefile.likeos

$(BUILD_DIR)/tmux: ports-tmux | $(BUILD_DIR)
	cp ports/tmux-3.6a/tmux $@
	$(USER_STRIP) --strip-unneeded $@

# kbd: the console keyboard tools.  loadkeys/dumpkeys load and print the
# console keymap (/usr/share/keymaps), kbd_mode, setleds, setmetamode and
# showkey the keyboard mode, LEDs, Meta handling and key codes.
.PHONY: ports-kbd
ports-kbd: userland-libc userland-rtld
	$(MAKE) -C ports/kbd-2.10.0 -f Makefile.likeos

KBD_PROGS = loadkeys dumpkeys kbd_mode setleds setmetamode showkey
$(addprefix $(BUILD_DIR)/,$(KBD_PROGS)): ports-kbd | $(BUILD_DIR)
	cp ports/kbd-2.10.0/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# hdparm: ATA drive parameters, identify data, timing (-t/-T), power modes
# (-C/-y/-Y), write cache, APM, AAM, security, sanitize -- through SG_IO
# (ATA PASS-THROUGH) on /dev/sdX and the HDIO_* requests.
.PHONY: ports-hdparm
ports-hdparm: userland-libc userland-rtld
	$(MAKE) -C ports/hdparm-9.65 -f Makefile.likeos

$(BUILD_DIR)/hdparm: ports-hdparm | $(BUILD_DIR)
	cp ports/hdparm-9.65/build/hdparm $@
	$(USER_STRIP) --strip-unneeded $@

# smartmontools: smartctl (SMART status, attributes, logs and self-tests of
# SATA disks through the SCSI/ATA translation on /dev/sdX, SCSI and ATAPI
# devices) and the smartd monitor.  C++: built with likeos-c++ against the
# libstdc++ the GTK3 port installs into the sysroot -- the prerequisite gdb
# has too, checked the way testcxx checks it.
.PHONY: ports-smartmontools
ports-smartmontools: userland-libc userland-rtld $(GTK3_SENTINEL)
	@test -f $(XORG_SYSROOT)/usr/lib/libstdc++.so || { \
		echo "ERROR: no libstdc++ in $(XORG_SYSROOT)."; \
		echo "  The C++ runtime is built by the GTK3 port:"; \
		echo "      make ports-gtk3"; \
		exit 1; \
	}
	$(MAKE) -C ports/smartmontools-7.5 -f Makefile.likeos

SMARTMONTOOLS_PROGS = smartctl smartd
$(addprefix $(BUILD_DIR)/,$(SMARTMONTOOLS_PROGS)): ports-smartmontools | $(BUILD_DIR)
	cp ports/smartmontools-7.5/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# The disk and partition tools -- lsblk, blkid, fdisk, sfdisk, wipefs, partx
# (+ addpart/delpart/resizepart), blockdev, blkdiscard, findfs -- and getopt (the shell scripts' option parser: lvm's
# lvresize_fs_helper) from the port in ports/util-linux-2.42.4.  libblkid, libfdisk, libsmartcols, libuuid
# and the table-parsing part of libmount are static archives linked into the
# programs.
.PHONY: ports-disktools
ports-disktools: userland-libc userland-rtld
	$(MAKE) -C ports/util-linux-2.42.4 -f Makefile.likeos

DISKTOOLS_PROGS = lsblk blkid fdisk sfdisk wipefs blockdev blkdiscard findfs \
	partx addpart delpart resizepart getopt logger
$(addprefix $(BUILD_DIR)/,$(DISKTOOLS_PROGS)): ports-disktools | $(BUILD_DIR)
	cp ports/util-linux-2.42.4/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# e2fsprogs: creating, checking, tuning, resizing and inspecting ext2/ext3/
# ext4 file systems -- mke2fs (mkfs.ext2/3/4, defaults in /etc/mke2fs.conf),
# e2fsck (fsck.ext2/3/4), tune2fs (e2label), dumpe2fs, resize2fs (off-line
# only), debugfs and badblocks.  libuuid and libblkid are util-linux's
# (ports-disktools builds them first); libext2fs, libe2p, libcom_err, libss
# and e2fsprogs' support library are static archives linked into each tool.
.PHONY: ports-e2fsprogs
ports-e2fsprogs: userland-libc userland-rtld ports-disktools
	$(MAKE) -C ports/e2fsprogs-1.47.4 -f Makefile.likeos

E2FSPROGS_PROGS = mke2fs e2fsck tune2fs dumpe2fs resize2fs debugfs badblocks
$(addprefix $(BUILD_DIR)/,$(E2FSPROGS_PROGS)): ports-e2fsprogs | $(BUILD_DIR)
	cp ports/e2fsprogs-1.47.4/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# dosfstools: FAT12/16/32 file systems (the EFI System Partition) --
# mkfs.fat (mkfs.vfat, mkfs.msdos, mkdosfs), fsck.fat (fsck.vfat,
# fsck.msdos, dosfsck) and fatlabel (dosfslabel).
.PHONY: ports-dosfstools
ports-dosfstools: userland-libc userland-rtld
	$(MAKE) -C ports/dosfstools-4.2 -f Makefile.likeos

DOSFSTOOLS_PROGS = mkfs.fat fsck.fat fatlabel
$(addprefix $(BUILD_DIR)/,$(DOSFSTOOLS_PROGS)): ports-dosfstools | $(BUILD_DIR)
	cp ports/dosfstools-4.2/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# exfatprogs: exFAT file systems (SD cards, USB drives) -- mkfs.exfat,
# fsck.exfat, exfatlabel and tune.exfat.  libblkid (ports-disktools
# builds it first) is linked into mkfs.exfat as a static
# archive, the release's libexfat into every tool.
.PHONY: ports-exfatprogs
ports-exfatprogs: userland-libc userland-rtld ports-disktools
	$(MAKE) -C ports/exfatprogs-1.4.5 -f Makefile.likeos

EXFATPROGS_PROGS = mkfs.exfat fsck.exfat exfatlabel tune.exfat
$(addprefix $(BUILD_DIR)/,$(EXFATPROGS_PROGS)): ports-exfatprogs | $(BUILD_DIR)
	cp ports/exfatprogs-1.4.5/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# ntfsprogs from ntfs-3g: NTFS file systems -- mkntfs (mkfs.ntfs), ntfsfix,
# ntfslabel and ntfsinfo.  libntfs-3g is a static archive linked into each
# tool; the FUSE driver and its mount helper are not built.  libuuid
# (ports-disktools) gives mkntfs its volume GUIDs.
.PHONY: ports-ntfsprogs
ports-ntfsprogs: userland-libc userland-rtld ports-disktools
	$(MAKE) -C ports/ntfs-3g-2026.9.28 -f Makefile.likeos

NTFSPROGS_PROGS = mkntfs ntfsfix ntfslabel ntfsinfo
$(addprefix $(BUILD_DIR)/,$(NTFSPROGS_PROGS)): ports-ntfsprogs | $(BUILD_DIR)
	cp ports/ntfs-3g-2026.9.28/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# LVM2: logical volumes -- lvm (pvs, vgs, lvs, pvscan, vgchange, lvcreate
# ... as links to it, the names upstream installs; their list is the
# port's build/lvm-commands) and dmsetup (dmstats), with libdevmapper
# linked in statically.  /etc/lvm/lvm.conf is the release's example
# configuration with udev and dmeventd switched off.  libblkid
# (ports-disktools) detects the signatures pvcreate and lvcreate wipe.
# devd activates the volume groups whose PVs appear (user/sbin/devd/lvm.c).
.PHONY: ports-lvm2
ports-lvm2: userland-libc userland-rtld ports-disktools
	$(MAKE) -C ports/lvm2-2.03.44 -f Makefile.likeos

LVM2_PROGS = lvm dmsetup
$(addprefix $(BUILD_DIR)/,$(LVM2_PROGS)): ports-lvm2 | $(BUILD_DIR)
	cp ports/lvm2-2.03.44/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

# nvme-cli: the `nvme' program -- list, id-ctrl/id-ns, smart-log, error-log,
# fw-log/fw-download/fw-commit, get/set-feature, format, sanitize, self-test,
# ns management, zns, reservations, telemetry and the vendor plugins -- on
# /dev/nvmeX, /dev/nvmeXnY and /dev/ngXnY through the NVME_IOCTL_* requests
# and the /sys/class/nvme* topology.  libnvme (ports/libnvme-1.16.2) is a
# static archive linked into it.  Without json-c, openssl, keyutils, dbus,
# liburing: no -o json, no fabrics TLS/authentication (NVMe over Fabrics is
# not supported anyway).
.PHONY: ports-libnvme ports-nvmecli
ports-libnvme: userland-libc
	$(MAKE) -C ports/libnvme-1.16.2 -f Makefile.likeos

ports-nvmecli: userland-libc userland-rtld ports-libnvme
	$(MAKE) -C ports/nvme-cli-2.16 -f Makefile.likeos

$(BUILD_DIR)/nvme: ports-nvmecli | $(BUILD_DIR)
	cp ports/nvme-cli-2.16/build/nvme $@
	$(USER_STRIP) --strip-unneeded $@

# gdb.
#
# Depends on the GTK3 package set, which is what populates build/xorg-sysroot --
# gdb is C++ and links libstdc++, gmp, mpfr, expat and zlib out of there.  That
# is a heavier prerequisite than any other non-xorg port carries, and it is the
# reason this rule names it rather than only the libc.
#
# It also names ncurses, and build/ncurses.so specifically, which is not
# decoration.  gdb links curses for terminal capabilities even with the TUI
# disabled, and it finds it through a libncurses.so symlink in the sysroot that
# points at build/ncurses.so.  After `make clean' that file is gone and the
# symlink dangles -- whereupon gdb's configure quietly stops finding the
# system's curses and settles for the BUILD HOST's libtinfo instead, producing a
# link full of undefined glibc references and no hint that a missing
# prerequisite caused it.
.PHONY: ports-gdb
ports-gdb: userland-libc userland-rtld ports-ncurses $(BUILD_DIR)/ncurses.so ports-gtk3 | $(BUILD_DIR)
	$(MAKE) -C ports/gdb-17.2 -f Makefile.likeos

# $(STRIP), deliberately, where every other userspace binary uses $(USER_STRIP):
# gdb is the one program on the image exempt from NO_STRIP_USER.
#
# NO_STRIP_USER exists so that a DEBUGGEE has function names for gdb to resolve.
# gdb's own symbols do nothing for that -- a debugger reads its target's DWARF,
# not its own -- and gdb builds with autoconf's default -g -O2, so keeping them
# costs 148M: the binary is 159M unstripped against 10.4M stripped, and the root
# filesystem is sized at 1.5x its contents, so a DEBUG=1 image grew to ~530M to
# carry debug info nothing could use.  Distributions strip it and ship the debug
# info separately for the same reason.
#
# The unstripped binary is not lost: it stays at ports/gdb-17.2/build/gdb/gdb,
# which is what to point a debugger at to debug gdb itself.
$(BUILD_DIR)/gdb: ports-gdb | $(BUILD_DIR)
	cp ports/gdb-17.2/build/gdb/gdb $@
	$(STRIP) --strip-unneeded $@

# gdbserver, from the same tree and stripped for the same reason.
#
# What it is FOR is debugging a LikeOS program from a debugger running
# somewhere else: gdbserver holds the ptrace end here and speaks the remote
# protocol over TCP or a serial line, so the symbols, the source and the 166M
# of gdb stay on the developer's machine.
#
#   on LikeOS:   gdbserver :2345 /usr/local/bin/test_libc all
#                gdbserver --attach :2345 <pid>
#   elsewhere:   gdb <the same program>
#                (gdb) target remote <likeos-ip>:2345
#                or host/gdb-likeos.sh <program> <likeos-ip>:2345, which knows
#                where the libraries and the debug information are
#
# The debugger at the other end has to know this system's OS ABI to relocate a
# position-independent executable and to find shared libraries; a gdb built
# from this port's own source with --target=x86_64-unknown-likeos does, and a
# stock one gets most of the way with `set osabi GNU/Linux'.
$(BUILD_DIR)/gdbserver: ports-gdb | $(BUILD_DIR)
	cp ports/gdb-17.2/build/gdbserver/gdbserver $@
	$(STRIP) --strip-unneeded $@

# Build netcat (nc)
.PHONY: ports-netcat
ports-netcat: userland-libc userland-rtld
	$(MAKE) -C ports/netcat-OpenBSD -f Makefile.likeos

$(BUILD_DIR)/nc: ports-netcat | $(BUILD_DIR)
	cp ports/netcat-OpenBSD/nc $@
	$(USER_STRIP) --strip-unneeded $@

# Build OpenSSL (libcrypto.so, libssl.so, openssl binary)
.PHONY: ports-openssl
ports-openssl: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C ports/openssl-3.5.6 -f Makefile.likeos

$(BUILD_DIR)/openssl: ports-openssl | $(BUILD_DIR)
	@# copied by Makefile.likeos already

$(BUILD_DIR)/libcrypto.so.3: ports-openssl | $(BUILD_DIR)
	@# copied by Makefile.likeos already

$(BUILD_DIR)/libcrypto.so: ports-openssl | $(BUILD_DIR)
	@# symlink created by Makefile.likeos already

$(BUILD_DIR)/libssl.so.3: ports-openssl | $(BUILD_DIR)
	@# copied by Makefile.likeos already

$(BUILD_DIR)/libssl.so: ports-openssl | $(BUILD_DIR)
	@# symlink created by Makefile.likeos already

.PHONY: ports-zlib
ports-zlib: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C ports/lib/zlib-1.3.1 -f Makefile.likeos

$(BUILD_DIR)/libz.so.1: ports-zlib | $(BUILD_DIR)
	@# copied by Makefile.likeos already

.PHONY: ports-nghttp2
ports-nghttp2: userland-libc userland-rtld | $(BUILD_DIR)
	$(MAKE) -C ports/lib/nghttp2-1.65.0 -f Makefile.likeos

$(BUILD_DIR)/libnghttp2.so.14: ports-nghttp2 | $(BUILD_DIR)
	@# copied by Makefile.likeos already

.PHONY: ports-curl
ports-curl: userland-libc userland-rtld ports-openssl ports-zlib ports-nghttp2 | $(BUILD_DIR)
	$(MAKE) -C ports/curl-8.14.1 -f Makefile.likeos

$(BUILD_DIR)/curl: ports-curl | $(BUILD_DIR)
	@# copied by Makefile.likeos already

$(BUILD_DIR)/libcurl.so.4: ports-curl | $(BUILD_DIR)
	@# copied by Makefile.likeos already

# ---------------------------------------------------------------------------
# OpenSSH (ssh/scp/sftp/ssh-keygen + sshd server suite).  Links the LikeOS
# libc, ported OpenSSL (libcrypto/libssl) and zlib.  The port is configured
# and built by its own Makefile.likeos (see ports/openssh-10.4p1); this target
# also renders fresh host keys with the BUILD machine's ssh-keygen so the
# image ships a ready-to-run sshd.
# ---------------------------------------------------------------------------
OPENSSH_DIR   = ports/openssh-10.4p1
# /usr/bin clients + /usr/sbin daemon + /usr/libexec helpers
OPENSSH_UBIN  = ssh scp sftp ssh-keygen ssh-add ssh-agent ssh-keyscan
OPENSSH_SBIN  = sshd
OPENSSH_LIBX  = sshd-session sshd-auth sftp-server ssh-keysign \
                ssh-pkcs11-helper ssh-sk-helper
OPENSSH_ALL   = $(OPENSSH_UBIN) $(OPENSSH_SBIN) $(OPENSSH_LIBX)
OPENSSH_HOSTKEYS = ssh_host_rsa_key ssh_host_ecdsa_key ssh_host_ed25519_key

.PHONY: ports-openssh
ports-openssh: userland-libc userland-rtld ports-openssl ports-zlib | $(BUILD_DIR)
	$(MAKE) -C $(OPENSSH_DIR) -f Makefile.likeos
	mkdir -p $(BUILD_DIR)/openssh/bin $(BUILD_DIR)/openssh/etc
	for b in $(OPENSSH_ALL); do \
		cp $(OPENSSH_DIR)/$$b $(BUILD_DIR)/openssh/bin/$$b; \
		$(USER_STRIP) --strip-unneeded $(BUILD_DIR)/openssh/bin/$$b 2>/dev/null || true; \
	done
	cp $(OPENSSH_DIR)/sshd_config $(OPENSSH_DIR)/ssh_config \
	   $(OPENSSH_DIR)/moduli $(BUILD_DIR)/openssh/etc/
	# Fresh host keys, generated with the host's ssh-keygen (the target's own
	# ssh-keygen cannot run here).  -N '' = no passphrase (host keys never
	# have one); regenerated only when missing so rebuilds are stable.
	for t in rsa ecdsa ed25519; do \
		k=$(BUILD_DIR)/openssh/etc/ssh_host_$${t}_key; \
		[ -f $$k ] || ssh-keygen -q -t $$t -f $$k -N '' -C likeos-host; \
	done

# Sentinel the image build depends on (first client + the daemon + a helper).
$(BUILD_DIR)/openssh/bin/ssh: ports-openssh | $(BUILD_DIR)
	@# built and copied by ports-openssh above

# ======================= Wi-Fi user space (ports) ==========================
# libnl, wpa_supplicant, hostapd and iw.
#
#   ports-libnl           ports/libnl-3.12.0: libnl-3 and libnl-genl-3, static
#                         archives linked into the three programs below
#   ports-wpa_supplicant  ports/hostap-2.12: wpa_supplicant (nl80211 driver,
#                         WPA2/WPA3-SAE/OWE/802.1X, control sockets in
#                         /var/run/wpa_supplicant), wpa_cli, wpa_passphrase;
#                         TLS and crypto from ports-openssl
#   ports-hostapd         the same tree: hostapd (-> /usr/sbin) and hostapd_cli
#                         (-> /usr/bin), an access point (the simulated
#                         radios of wifi.hwsim=N, a hotspot)
#   ports-iw              ports/iw-6.17: iw, the nl80211 command-line tool
#
# wpa_supplicant's MSCHAPv2 (MD4, DES) and WPA1-TKIP key unwrapping (RC4)
# come from OpenSSL's legacy provider: it is staged with the programs as
# /usr/lib/ossl-modules/legacy.so, the module directory libcrypto.so.3 looks
# in (WIFI_PORTS_STAGED).  Licences: /usr/share/doc/{libnl,wpa_supplicant,iw}.
.PHONY: ports-libnl ports-wpa_supplicant ports-hostapd ports-iw
ports-libnl: userland-libc
	$(MAKE) -C ports/libnl-3.12.0 -f Makefile.likeos

ports-wpa_supplicant: userland-libc userland-rtld ports-openssl ports-libnl | $(BUILD_DIR)
	$(MAKE) -C ports/hostap-2.12 -f Makefile.likeos wpa_supplicant

ports-hostapd: userland-libc userland-rtld ports-openssl ports-libnl | $(BUILD_DIR)
	$(MAKE) -C ports/hostap-2.12 -f Makefile.likeos hostapd

ports-iw: userland-libc userland-rtld ports-libnl
	$(MAKE) -C ports/iw-6.17 -f Makefile.likeos

$(addprefix $(BUILD_DIR)/,wpa_supplicant $(USR_BIN_WIFI_PROGS)): ports-wpa_supplicant | $(BUILD_DIR)
	cp ports/hostap-2.12/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

$(addprefix $(BUILD_DIR)/,hostapd hostapd_cli): ports-hostapd | $(BUILD_DIR)
	cp ports/hostap-2.12/build/$(notdir $@) $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/iw: ports-iw | $(BUILD_DIR)
	cp ports/iw-6.17/build/iw $@
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/ossl-modules/legacy.so: ports-openssl | $(BUILD_DIR)
	mkdir -p $(dir $@)
	cp ports/openssl-3.5.6/providers/legacy.so $@
	$(USER_STRIP) --strip-unneeded $@
# ============================ end of Wi-Fi ports ===========================

# --------------------------------------------------------------------------
# X.Org: the display server, its drivers, the client libraries and a session.
#
# Nearly fifty upstream packages, so unlike the other ports this one is driven
# by scripts in ports/xorg/ rather than a Makefile.likeos: fetch.sh downloads
# and records checksums, unpack.sh extracts and applies patches/, build.sh
# builds each package in dependency order into build/xorg-sysroot.
#
# All three are idempotent -- fetch.sh skips tarballs it already has, unpack.sh
# skips trees that exist, build.sh skips packages with a stamp -- so running
# them on every build costs a few seconds and nothing else.
#
# The libraries it links against have to exist first: openssl (the server uses
# libcrypto for SHA1), zlib (libXfont2), ncurses (xterm's termcap) and curl
# (published alongside them for any X client that wants it).
#
# Those four are ports in their own right and install nowhere near the X
# sysroot, so import-base-libs.sh copies their headers, libraries and
# pkg-config descriptions into it before anything is built against them.  It
# has to run HERE rather than by hand: `make distclean` deletes the sysroot,
# and without this step a build once got all the way to the first client
# needing libcurl before failing to find it.
#
# import-egl-headers.sh is the same idea for the two Khronos EGL type headers.
# libepoxy is built -Degl=yes because WebKitGTK does not compile without
# <epoxy/egl.h>, and epoxy's GENERATED header includes <EGL/eglplatform.h>.
# That header defines types, not code -- there is still no libEGL on this
# system.  See the script for the full reasoning.
# --------------------------------------------------------------------------
XORG_SYSROOT = $(BUILD_DIR)/xorg-sysroot

.PHONY: ports-xorg
ports-xorg: userland-libc userland-rtld ports-openssl ports-zlib ports-ncurses \
		ports-curl $(BUILD_DIR)/libudev.so.1 | $(BUILD_DIR)
	ports/xorg/fetch.sh
	ports/xorg/unpack.sh
	ports/xorg/import-base-libs.sh
	ports/xorg/import-egl-headers.sh
	@# libudev (headers, library, .pc) for libinput and its X driver.
	ports/xorg/import-libudev.sh
	ports/xorg/build.sh

# The GTK3 stack and Claws Mail.
#
# A sub-port of the X.Org one rather than a tree of its own: it cross-compiles
# with the same toolchain wrappers into the same sysroot, because a GTK program
# links against the very libX11 that port built.  Only the manifest differs, and
# the scripts below are four-line wrappers that say which one to read.
#
# Ordered after ports-xorg for the same reason its own manifest is ordered:
# GTK's X11 backend cannot be configured until the X libraries are installed.
.PHONY: ports-gtk3
ports-gtk3: ports-xorg $(BUILD_DIR)/libaudio.so $(BUILD_DIR)/libpam.so \
	$(BUILD_DIR)/libnetmgr.so | $(BUILD_DIR)
	@# Checked HERE rather than left to the package that needs it.  GLib is
	@# the fifth thing this target builds and the first to require a meson
	@# newer than Ubuntu 24.04 ships, so without this the build spends
	@# several minutes succeeding and then stops with meson's own message,
	@# which says what is wrong but not what to do about it.
	@have=$$(PATH="$$(pwd)/ports/xorg/.hosttools/bin:$$PATH" meson --version 2>/dev/null || echo 0); \
	need=$(MESON_MIN_VERSION); \
	if [ "$$(printf '%s\n%s\n' "$$need" "$$have" | sort -V | head -1)" != "$$need" ]; then \
		echo "ERROR: meson $$have is too old; GLib requires >= $$need."; \
		echo "  The apt package is not new enough on this distribution, and"; \
		echo "  installing one system-wide is refused from Ubuntu 24.04 on."; \
		echo "  This installs a current meson into the port's own venv,"; \
		echo "  without root and without touching anything outside the tree:"; \
		echo "      make deps"; \
		exit 1; \
	fi
	ports/xorg/gtk3/fetch.sh
	ports/xorg/gtk3/unpack.sh
	@# libaudio (headers, library, .pc) for the GStreamer audio sink.
	ports/xorg/import-libaudio.sh
	@# libnetmgr (headers, library, .pc) for the desktop's network UI.
	ports/xorg/import-libnetmgr.sh
	@# libpam (headers, library) for LightDM.
	ports/xorg/import-libpam.sh
	ports/xorg/gtk3/build.sh
	@# The X server, a SECOND time.
	@#
	@# Which server gets built is decided by what the sysroot holds when it
	@# configures (see the xorg-server arm of ports/xorg/build.sh): libdrm
	@# and Mesa's libgbm turn on DRI2/DRI3/Present, glamor and the
	@# modesetting driver, and gl.pc turns on GLX.  All three are built
	@# HERE, by the target above -- after the X.Org port has been and gone.
	@#
	@# So a build in manifest order gets the fbdev-only server, and that is
	@# invisible until X starts: xserverrc picks a modesetting config when
	@# /dev/dri/card0 exists, the server then cannot load `modesetting' or
	@# `glamoregl' because neither was built, and it stops with
	@#
	@#     (EE) Failed to load module "modesetting" (module does not exist)
	@#     (EE) No drivers available.
	@#     Fatal server error: no screens found
	@#
	@# An incremental build hides it -- the sysroot still holds the previous
	@# run's libdrm and Mesa when the server configures -- so it appears
	@# only after `make distclean', on the machine that did the clean.
	@#
	@# Hence this pass, which is a no-op in every other case: it rebuilds
	@# the server only when the pieces are now present AND the driver it
	@# would have produced is not, so a second `make' does nothing and the
	@# incremental build it already worked on does nothing either.
	@if [ -f $(XORG_SYSROOT)/usr/lib/pkgconfig/libdrm.pc ] && \
	   [ -f $(XORG_SYSROOT)/usr/lib/pkgconfig/gbm.pc ] && \
	   [ ! -f $(XORG_SYSROOT)/usr/lib/xorg/modules/drivers/modesetting_drv.so ]; then \
		echo "xorg-server: libdrm and Mesa are in the sysroot now --"; \
		echo "  rebuilding it with glamor, the modesetting driver and GLX"; \
		ports/xorg/build.sh -f xorg-server; \
	fi

# The desktop shell: the taskbar panel and the two widgets it shares its
# drawing with.
#
# GTK3 programs, so they are built with the port's cross driver against the
# X sysroot rather than with the userland compiler -- the same arrangement
# testcxx uses below, and for the same reason: the libraries they link live in
# the sysroot the GTK3 port installs into, and it does not exist until that
# port has built.
#
# taskbar is the desktop bar: the LikeOS panel that replaced ctwm's icon
# manager and workspace manager, and that draws the clock and the load
# monitor in its own tray rather than leaving them as separate windows.
# datetime and load remain as standalone programs -- they share panel.c with
# the panel, so the same code draws them either way -- but xinitrc no longer
# starts them.
#
# Ordered after the GTK3 sentinel rather than merely needing the same port: the
# two are independent entries in the image's prerequisite list, so under -j make
# is free to start these first and they would fail on a GTK that was still
# being built.
# x11 as well as gtk+-3.0: the taskbar talks to the server directly for the
# EWMH properties GDK does not wrap, so it needs Xlib's headers and -lX11.
GTK3_BAR_CFLAGS = $(shell LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-pkg-config --cflags gtk+-3.0 x11 2>/dev/null)
GTK3_BAR_LIBS = $(shell LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-pkg-config --libs gtk+-3.0 x11 2>/dev/null)

# panel.c carries the drawing all three share, so each links its own copy --
# there are three programs and no library, which for 380 lines is the simpler
# arrangement.
PANEL_SRC = user/bin/shell/panel.c user/bin/shell/panel.h
# The keyboard setting and the layout catalogue, read by the taskbar, the
# Settings window and the Keyboard settings window.
KBDCONF_SRC = user/bin/shell/keyboard-conf.c user/bin/shell/keyboard-conf.h
# The desktop theme setting (/etc/likeos/theme.conf) and the CDE theme's
# palettes and backdrops, read by likeos-themed, the taskbar and Settings >
# Themes.
THEMECONF_SRC = user/bin/shell/theme-conf.c user/bin/shell/theme-conf.h

# The port's compiler driver links programs with this script.
$(GTK3_BAR_PROGS) $(addprefix $(BUILD_DIR)/,souptest snifftest webstress apload \
	tlstest dirtest shmtest oncetest testcxx): user/bin/user_dyn.lds

$(BUILD_DIR)/datetime: user/bin/shell/datetime.c $(PANEL_SRC) $(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		-o $@ $< user/bin/shell/panel.c $(GTK3_BAR_LIBS)
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/load: user/bin/shell/load.c $(PANEL_SRC) $(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		-o $@ $< user/bin/shell/panel.c $(GTK3_BAR_LIBS)
	$(USER_STRIP) --strip-unneeded $@

# taskbar also links libaudio, for its volume control and the start-up sound;
# the GTK3 port imports it into the sysroot, so the sentinel covers it too.
# ---- Wi-Fi desktop: the network UI's link to netmgrd ------------------------
# The taskbar (tray glyph, the Control Center's Wi-Fi and airplane rows and
# its Wi-Fi page), Settings (its Network card) and Network settings talk to
# netmgrd through libnetmgr.  Its headers, library and .pc go into the X
# sysroot by ports/xorg/import-libnetmgr.sh, which the ports-gtk3 target
# runs and which each of these runs again before it compiles: it copies only
# what changed, so it costs nothing and touches nothing that would cause a
# rebuild -- and a sysroot made before libnetmgr existed gets it too.
NETMGR_HDRS = user/lib/libnetmgr/include/netmgr/netmgr.h \
	user/lib/libnetmgr/include/netmgr/proto.h
NETMGR_IMPORT = LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/import-libnetmgr.sh >/dev/null
NETMGR_GTK_CFLAGS = $$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-pkg-config --cflags libnetmgr)
NETMGR_GTK_LIBS = $$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-pkg-config --libs libnetmgr)
# ---- end of the Wi-Fi desktop block ------------------------------------------

# The same for libaudio, for the programs that need its newest functions: the
# Sound settings (the microphone's levels) and Settings (its Sound card).
AUDIO_HDRS = user/lib/libaudio/include/audio/audio.h \
	user/lib/libaudio/include/audio/protocol.h
AUDIO_IMPORT = LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/import-libaudio.sh >/dev/null
AUDIO_GTK_CFLAGS = $$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-pkg-config --cflags libaudio)
AUDIO_GTK_LIBS = $$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-pkg-config --libs libaudio)

$(BUILD_DIR)/taskbar: user/bin/shell/taskbar.c $(PANEL_SRC) $(KBDCONF_SRC) $(THEMECONF_SRC) \
	$(GTK3_SENTINEL) $(NETMGR_HDRS) | $(BUILD_DIR) $(BUILD_DIR)/libnetmgr.so
	$(NETMGR_IMPORT)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --cflags libaudio) \
		$(NETMGR_GTK_CFLAGS) \
		-o $@ $< user/bin/shell/panel.c user/bin/shell/keyboard-conf.c \
		user/bin/shell/theme-conf.c $(GTK3_BAR_LIBS) \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --libs libaudio) \
		$(NETMGR_GTK_LIBS)
	$(USER_STRIP) --strip-unneeded $@

# The session's volume agent: plain C, no GTK -- a devd client (the protocol
# helpers come from user/sbin/devd) that mounts USB drives for the user and
# plays the device sounds through libaudio, which the GTK3 port imports into
# the sysroot, hence the sentinel.
$(BUILD_DIR)/likeos-volume-agent: user/bin/shell/volume-agent.c \
	user/sbin/devd/devproto.c user/sbin/devd/devproto.h $(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g -Wall -Wextra -Iuser/sbin/devd \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --cflags libaudio) \
		-o $@ $< user/sbin/devd/devproto.c \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --libs libaudio)
	$(USER_STRIP) --strip-unneeded $@

# The session's theme daemon (xinitrc starts it): the XSETTINGS manager and
# what makes the session follow /etc/likeos/theme.conf.  Xlib only.
$(BUILD_DIR)/likeos-themed: user/bin/shell/themed.c $(THEMECONF_SRC) $(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g -Wall -Wextra \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --cflags x11) \
		-o $@ $< user/bin/shell/theme-conf.c \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --libs x11) -lm
	$(USER_STRIP) --strip-unneeded $@

# Settings > Themes: GTK3; it saves through likeos-theme-save.
$(BUILD_DIR)/likeos-theme-settings: user/bin/shell/theme-settings.c $(THEMECONF_SRC) \
	$(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		-o $@ $< user/bin/shell/theme-conf.c $(GTK3_BAR_LIBS)
	$(USER_STRIP) --strip-unneeded $@

# The Display settings dialog: GTK3 for the window, RandR for the switch.
$(BUILD_DIR)/likeos-display-settings: user/bin/shell/display-settings.c $(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --cflags xrandr) \
		-o $@ $< $(GTK3_BAR_LIBS) \
		$$(LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
		   ports/xorg/toolchain/likeos-pkg-config --libs xrandr)
	$(USER_STRIP) --strip-unneeded $@

# The question before a drive's journal is replayed: GTK3 only.  The volume
# agent and Explorer run it when devd refuses a mount with EUCLEAN.
$(BUILD_DIR)/likeos-journal-prompt: user/bin/shell/journal-prompt.c $(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		-o $@ $< $(GTK3_BAR_LIBS)
	$(USER_STRIP) --strip-unneeded $@

# The Settings window: the cards that open each area's settings.
# (libnetmgr and libaudio for the Network and Sound cards' state.)
$(BUILD_DIR)/likeos-settings: user/bin/shell/settings.c $(KBDCONF_SRC) $(THEMECONF_SRC) $(GTK3_SENTINEL) \
	$(NETMGR_HDRS) $(AUDIO_HDRS) \
	| $(BUILD_DIR) $(BUILD_DIR)/libnetmgr.so $(BUILD_DIR)/libaudio.so
	$(NETMGR_IMPORT)
	$(AUDIO_IMPORT)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		$(NETMGR_GTK_CFLAGS) $(AUDIO_GTK_CFLAGS) \
		-o $@ $< user/bin/shell/keyboard-conf.c \
		user/bin/shell/theme-conf.c $(GTK3_BAR_LIBS) $(NETMGR_GTK_LIBS) \
		$(AUDIO_GTK_LIBS)
	$(USER_STRIP) --strip-unneeded $@

# The Sound settings window: GTK3, and libaudio for the audio service.
$(BUILD_DIR)/likeos-sound-settings: user/bin/shell/sound-settings.c $(GTK3_SENTINEL) \
	$(AUDIO_HDRS) | $(BUILD_DIR) $(BUILD_DIR)/libaudio.so
	$(AUDIO_IMPORT)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		$(AUDIO_GTK_CFLAGS) -o $@ $< $(GTK3_BAR_LIBS) \
		$(AUDIO_GTK_LIBS) -lm
	$(USER_STRIP) --strip-unneeded $@

# The Network settings window: GTK3, and libnetmgr for netmgrd.
$(BUILD_DIR)/likeos-network-settings: user/bin/shell/network-settings.c $(GTK3_SENTINEL) \
	$(NETMGR_HDRS) | $(BUILD_DIR) $(BUILD_DIR)/libnetmgr.so
	$(NETMGR_IMPORT)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		$(NETMGR_GTK_CFLAGS) \
		-o $@ $< $(GTK3_BAR_LIBS) $(NETMGR_GTK_LIBS)
	$(USER_STRIP) --strip-unneeded $@

# The Keyboard settings window: GTK3 for the window, XKB (libX11) for the
# layout the test field types in; the setting is saved by
# likeos-keyboard-save and set in the session by likeos-xkb-apply.
$(BUILD_DIR)/likeos-keyboard-settings: user/bin/shell/keyboard-settings.c $(KBDCONF_SRC) $(GTK3_SENTINEL) | $(BUILD_DIR)
	LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/toolchain/likeos-cc -g $(GTK3_BAR_CFLAGS) -Wall -Wextra \
		-o $@ $< user/bin/shell/keyboard-conf.c $(GTK3_BAR_LIBS)
	$(USER_STRIP) --strip-unneeded $@

# The shell's meson programs: the file manager (likeos-explorer, with its
# backend test program explorer-backend-test), the image viewer, the media
# player, and the GStreamer plugin with likeosaudiosink, GStreamer's output to
# the audio service (audiod) through libaudio, at a rank that makes
# autoaudiosink -- what playbin and WebKit use -- pick it first.
#
# Each is a meson project of its own under user/bin/shell, cross-compiled with
# the GTK3 port's toolchain (the cross file, the compiler and pkg-config
# wrappers, the port's native GLib tools and meson on PATH) and installed into
# the sysroot, from where ports/xorg/gtk3/stage.sh puts the programs, the
# plugin, the desktop entries and Explorer's schema on the image.  Configured
# from scratch on every build, inside the source tree (.likeos-build), so the
# compiler sees the same relative source paths wherever the tree lives.
#
# Explorer's GStreamer support is required rather than automatic, so a missing
# plugin base is a build failure rather than a quieter program.  libaudio's
# headers and libaudio.pc come from ports/xorg/import-libaudio.sh, which the
# ports-gtk3 target runs.
SHELL_MESON_DIR = user/bin/shell
SHELL_MESON_OPTS_likeos-explorer = -Dtests=true -Dgstreamer=enabled \
	-Dlibarchive_include=$(CURDIR)/ports/libarchive-3.8.11/build/include \
	-Dlibarchive_static=$(CURDIR)/ports/libarchive-3.8.11/build/lib/libarchive.a,$(CURDIR)/ports/xz-5.8.5/build/lib/liblzma.a,$(CURDIR)/ports/bzip2-1.0.8/build/lib/libbz2.a,$(CURDIR)/ports/zstd-1.5.7/build/lib/libzstd.a
SHELL_MESON_PATH = $(CURDIR)/ports/xorg/toolchain:$(CURDIR)/ports/xorg/.hosttools/bin:$$PATH
shell_meson_srcs = $(shell find $(SHELL_MESON_DIR)/$(1) -name .likeos-build -prune \
	-o -type f -print 2>/dev/null)

$(BUILD_DIR)/shell-meson/gst-likeos-audio.installed: \
	$(call shell_meson_srcs,gst-likeos-audio)
$(BUILD_DIR)/shell-meson/likeos-mediaplayer.installed: \
	$(call shell_meson_srcs,likeos-mediaplayer)
$(BUILD_DIR)/shell-meson/likeos-imageviewer.installed: \
	$(call shell_meson_srcs,likeos-imageviewer)
# Explorer's project also builds LikeOS Archiver, which links the static
# libarchive port (and the compression libraries it was built against).
$(BUILD_DIR)/shell-meson/likeos-explorer.installed: \
	$(call shell_meson_srcs,likeos-explorer) | ports-libarchive
$(BUILD_DIR)/shell-meson/likeos-taskviewer.installed: \
	$(call shell_meson_srcs,likeos-taskviewer)
$(BUILD_DIR)/shell-meson/likeos-deviceviewer.installed: \
	$(call shell_meson_srcs,likeos-deviceviewer)
# The Package Installer and the Application Manager, which talk to likepkgd
# through liblikepkg-client: its headers, library and .pc go into the sysroot
# first (only what changed is copied).
LIKEPKG_CLIENT_HDRS = \
	user/lib/liblikepkg/client/include/likepkg/client.h \
	user/lib/liblikepkg/include/likepkg/likepkg.h \
	user/lib/liblikepkg/include/likepkg/proto.h
SHELL_MESON_IMPORT_likeos-packages = LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) \
	ports/xorg/import-liblikepkg.sh >/dev/null
$(BUILD_DIR)/shell-meson/likeos-packages.installed: \
	$(call shell_meson_srcs,likeos-packages) $(LIKEPKG_CLIENT_HDRS) \
	ports/xorg/import-liblikepkg.sh | $(BUILD_DIR)/liblikepkg-client.so

# -Ddebug=true: with debug information; stage.sh of the ports keeps it in
# symbols/ (host/install-debug.sh) and strips what goes on the image.
$(BUILD_DIR)/shell-meson/%.installed: $(GTK3_SENTINEL) user/bin/user_dyn.lds | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(SHELL_MESON_IMPORT_$*)
	@echo "  MESON   $(SHELL_MESON_DIR)/$* (log: $(@D)/$*.log)"
	@( cd $(SHELL_MESON_DIR)/$* && rm -rf .likeos-build && \
	   LIKEOS_SYSROOT=$(CURDIR)/$(XORG_SYSROOT) && export LIKEOS_SYSROOT && \
	   PATH="$(SHELL_MESON_PATH)" && export PATH && \
	   meson setup .likeos-build \
		--cross-file $(CURDIR)/ports/xorg/toolchain/likeos-cross.ini \
		--prefix=/usr --libdir=/usr/lib -Ddefault_library=shared \
		-Ddebug=true $(SHELL_MESON_OPTS_$*) && \
	   DESTDIR=$(CURDIR)/$(XORG_SYSROOT) meson install -C .likeos-build \
	) > $(@D)/$*.log 2>&1 || { \
		tail -n 40 $(@D)/$*.log; \
		echo "ERROR: building $(SHELL_MESON_DIR)/$* failed; see $(@D)/$*.log"; \
		exit 1; \
	}
	touch $@

.PHONY: shell-meson
shell-meson: $(SHELL_MESON_STAMPS)

# The C++ runtime's own test program.
#
# Built with the port's C++ driver rather than the userland one, because it is
# the only thing in user/bin that is C++ and because it has to link against the
# libstdc++ in the port sysroot -- which is where the C++ runtime for this
# system lives, and which does not exist until the GTK3 port has built it.
#
# Built as part of the image, and ordered AFTER the GTK3 sentinel rather than
# merely needing the same port: the two are independent entries in the image's
# prerequisite list, so under -j make is free to start this one first, and it
# would then fail on a libstdc++ that was still being built.
# Does std::call_once work?  WebKit died at RIP=0 with pthread_once's return
# address on the stack, which is the shape libstdc++'s call_once produces when
# the thread-local it tail-jumps through reads as zero.  This asks the question
# away from WebKit, and prints each step BEFORE running it so the last line
# printed names the one that died.
# Does WebKit's shared-memory idiom work?  With compositing off (no GL), the
# non-composited path -- cairo into a ShareableBitmap backed by POSIX shared
# memory -- is the ONLY way a page reaches the screen, and pages are blank.
# SharedMemoryUnix.cpp logs only the shm_open failure; a silent ftruncate or
# mmap failure looks exactly like this.  Runs that sequence in WebKit's order
# and names the step that fails.  Plain C, so no GTK3 sysroot needed beyond
# the toolchain.
# Does std::filesystem::directory_iterator work?  WebKit finds a web extension
# by listing its directory with C++ filesystem, and a failure there is SILENT:
# the error_code is set, the loop body never runs, and an empty list comes back.
# A program that loads a web extension (Claws Mail's HTML view) then shows a
# blank page; MiniBrowser loads none and renders the same file.  Needs the
# GTK3 sysroot for libstdc++.
# Does GIO's TLS work?  curl (OpenSSL) fetches https fine and MiniBrowser hangs
# on it, so TCP is fine and the fault is in the OTHER TLS stack: GIO ->
# glib-networking -> gnutls, which is what WebKit uses.  This drives exactly
# that path and nothing else, with a timeout so a hang reports instead of
# hanging.  Needs the GTK3 sysroot for gio.
# Does libsoup fetch https?  This is the layer WebKit's network process
# actually uses.  tlstest drives raw GIO and passes; MiniBrowser still hangs on
# https.  Raw GIO was a reconstruction of libsoup's behaviour, and it only ever
# tested the reconstruction -- so this uses SoupSession itself, sync and async.
$(BUILD_DIR)/souptest: user/bin/tests/souptest.c $(GTK3_SENTINEL) | $(BUILD_DIR)
	ports/xorg/toolchain/likeos-cc -g -o $@ $< \
		$$(ports/xorg/toolchain/likeos-pkg-config --cflags --libs libsoup-3.0)
	$(USER_STRIP) --strip-unneeded $@

# The 512-byte stop in MiniBrowser, reproduced without WebKit.  souptest used
# soup_session_send_and_read() on a plain session and passed; WebKit adds a
# SoupContentSniffer (SoupNetworkSession.cpp:130) and drives the stream by hand
# with g_input_stream_read_async().  This assembles that chain and varies one
# element per run so the failing element names itself.
$(BUILD_DIR)/snifftest: user/bin/tests/snifftest.c $(GTK3_SENTINEL) | $(BUILD_DIR)
	ports/xorg/toolchain/likeos-cc -g -o $@ $< \
		$$(ports/xorg/toolchain/likeos-pkg-config --cflags --libs libsoup-3.0)
	$(USER_STRIP) --strip-unneeded $@

# Phase-timed browser-like load: N threads doing parallel DNS + TCP + TLS +
# HTTP, optional fork/SIGCHLD storm with an FPU-integrity sentinel.  Whichever
# phase carries the navigation stall names the subsystem.
$(BUILD_DIR)/webstress: user/bin/tests/webstress.c $(GTK3_SENTINEL) | $(BUILD_DIR)
	ports/xorg/toolchain/likeos-cc -g -o $@ $< \
		$$(ports/xorg/toolchain/likeos-pkg-config --cflags --libs libsoup-3.0) \
		-lpthread
	$(USER_STRIP) --strip-unneeded $@

# apnews.com the way WebKit loads it, without a browser: a web process that
# issues the captured URL list and a --network-process child running libsoup
# exactly as WebKit's SoupNetworkSession/NetworkDataTaskSoup drive it, joined
# by the same SOCK_SEQPACKET + shared-memory IPC.  Per-phase timings from
# libsoup's metrics, stall reports from both sides.  The URL list is staged
# next to it (see the recipe below).
$(BUILD_DIR)/apload: user/bin/tests/apload.c $(GTK3_SENTINEL) | $(BUILD_DIR)
	ports/xorg/toolchain/likeos-cc -g -o $@ $< \
		$$(ports/xorg/toolchain/likeos-pkg-config --cflags --libs libsoup-3.0) \
		-lpthread
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/tlstest: user/bin/tests/tlstest.c $(GTK3_SENTINEL) | $(BUILD_DIR)
	ports/xorg/toolchain/likeos-cc -g -o $@ $< \
		$$(ports/xorg/toolchain/likeos-pkg-config --cflags --libs gio-2.0)
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/dirtest: user/bin/tests/dirtest.cpp $(GTK3_SENTINEL) | $(BUILD_DIR)
	ports/xorg/toolchain/likeos-c++ -g -o $@ $<
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/shmtest: user/bin/tests/shmtest.c | $(BUILD_DIR)
	ports/xorg/toolchain/likeos-cc -g -o $@ $<
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/oncetest: user/bin/tests/oncetest.cpp $(GTK3_SENTINEL) | $(BUILD_DIR)
	@test -f $(XORG_SYSROOT)/usr/lib/libstdc++.so || { \
		echo "ERROR: no libstdc++ in $(XORG_SYSROOT)."; \
		echo "  The C++ runtime is built by the GTK3 port:"; \
		echo "      make ports-gtk3"; \
		exit 1; \
	}
	ports/xorg/toolchain/likeos-c++ -g -o $@ $<
	$(USER_STRIP) --strip-unneeded $@

$(BUILD_DIR)/testcxx: user/bin/tests/testcxx.cpp $(GTK3_SENTINEL) | $(BUILD_DIR)
	@test -f $(XORG_SYSROOT)/usr/lib/libstdc++.so || { \
		echo "ERROR: no libstdc++ in $(XORG_SYSROOT)."; \
		echo "  The C++ runtime is built by the GTK3 port:"; \
		echo "      make ports-gtk3"; \
		exit 1; \
	}
	ports/xorg/toolchain/likeos-c++ -g -o $@ $<
	$(USER_STRIP) --strip-unneeded $@

# Sentinel the image build depends on.  The server is the last thing that can
# be produced without every library beneath it, so its presence means the whole
# stack built.
#
# The recipe CHECKS rather than assuming.  A rule whose recipe does not create
# its target is a rule make cannot verify: it runs the prerequisite, runs the
# (empty) recipe, and carries on regardless -- which is how a missing sysroot
# turned into an image without an X server and only a warning to show for it,
# thirty seconds before the image was written.
$(XORG_SYSROOT)/usr/bin/Xorg: ports-xorg | $(BUILD_DIR)
	@test -x $@ || { \
		echo "ERROR: $@ is missing after building the X.Org port."; \
		echo "  The per-package stamps in ports/xorg/.stamps say the"; \
		echo "  packages are built, but the sysroot they install into"; \
		echo "  is not there.  Rebuild it with:"; \
		echo "      ports/xorg/clean.sh && make"; \
		exit 1; \
	}

# The console keymaps: /usr/share/keymaps/<id>.map for every layout of the
# catalogue (res/keyboard/layouts.tsv), plus the classic alias names as links.
#
# Generated on the build host, not committed: each map is translated from the
# XKB layout the X server loads for the same catalogue line, with its dead keys
# composing what the X compose table composes, so the console and the session
# type the same characters and a layout added to the catalogue gets its keymap.
# host/gen-keymaps.pl explains the translation; the translator is
# console-setup's ckbcomp (host/ckbcomp, unmodified, GPL-2).  All three inputs
# come out of the X.Org port's checksummed tarballs: the XKB layouts
# (xkeyboard-config), the compose table (libX11) and the keysym names
# (xorgproto).  Takes about twenty seconds, so it is a target of its own that
# reruns only when one of them changes.
KEYMAPS_DIR = $(BUILD_DIR)/keymaps
KEYMAPS_STAMP = $(KEYMAPS_DIR)/.generated
KEYMAPS_XKB = $(XORG_SYSROOT)/usr/share/X11/xkb
KEYMAPS_COMPOSE = $(XORG_SYSROOT)/usr/share/X11/locale/en_US.UTF-8/Compose
KEYMAPS_KEYSYMS = $(XORG_SYSROOT)/usr/include/X11/keysymdef.h
KEYMAPS_INPUTS = $(KEYMAPS_XKB)/rules/evdev.lst $(KEYMAPS_COMPOSE) $(KEYMAPS_KEYSYMS)

# Made by the X.Org port; checked here for the same reason as Xorg above.
$(KEYMAPS_INPUTS): $(XORG_SYSROOT)/usr/bin/Xorg
	@test -f $@ || { \
		echo "ERROR: $@ is missing after building the X.Org port."; \
		exit 1; \
	}

$(KEYMAPS_STAMP): host/gen-keymaps.pl host/ckbcomp/ckbcomp res/keyboard/layouts.tsv \
		$(KEYMAPS_INPUTS) | $(BUILD_DIR)
	rm -rf $(KEYMAPS_DIR)
	perl host/gen-keymaps.pl res/keyboard/layouts.tsv $(KEYMAPS_XKB) \
		$(KEYMAPS_COMPOSE) $(KEYMAPS_KEYSYMS) $(KEYMAPS_DIR)
	touch $@

.PHONY: keymaps
keymaps: $(KEYMAPS_STAMP)

# The same sentinel for the GTK3 stack.  The LightDM greeter is the last
# package its manifest builds and sits on top of nearly everything below it
# (WebKit, GTK, LightDM's library), so its presence means the whole stack --
# GLib, GTK, Cairo, Pango, the C++ runtime, libetpan, GtkSourceView, libfm,
# menu-cache, GStreamer, WebKit and LightDM -- is installed in the
# sysroot.
#
# Checks rather than assumes, for the reason given above: without a recipe that
# verifies its own target, a rule reports success for a file that was never
# created and the missing program is not noticed until the image is booted.
$(GTK3_SENTINEL): ports-gtk3 | $(BUILD_DIR)
	@test -x $@ || { \
		echo "ERROR: $@ is missing after building the GTK3 port."; \
		echo "  The per-package stamps in ports/xorg/gtk3/.stamps say"; \
		echo "  the packages are built, but the sysroot they install"; \
		echo "  into is not there.  Rebuild it with:"; \
		echo "      ports/xorg/gtk3/clean.sh && make"; \
		exit 1; \
	}

# Chromium, the second web browser (ports/xorg/chromium).
#
# Not a manifest of packages like the GTK3 sub-port: one tree, built by gn and
# ninja with the toolchain inside the tarball, in a memory-capped systemd unit
# (see build.sh).  A full build takes most of a day, so it runs only when
# something it is built from changed (CHROMIUM_INPUTS above) or `chrome' is
# missing; otherwise the stamp is current and ninja is not started at all.
# build.sh --wait stays until the unit has ended and returns ninja's status,
# so the package is made from a finished build or not at all.  It is asked for
# only when that package has to be made (packages/packages.mk).
#
# After the GTK3 port: Chromium links against GTK, GLib, NSS and the rest of
# the sysroot, and against the C library and its runtime linker.  Order-only,
# because neither being rebuilt makes the browser out of date.
.PHONY: ports-chromium
ports-chromium: $(CHROMIUM_STAMP)

$(CHROMIUM_STAMP): $(CHROMIUM_INPUTS) $(if $(wildcard $(CHROMIUM_OUT)/chrome),,FORCE) \
		| userland-libc userland-rtld $(GTK3_SENTINEL)
	$(CHROMIUM_DIR)/fetch.sh
	$(CHROMIUM_DIR)/unpack.sh
	@# gn gen on a fresh tree, and after build.sh changed: it writes args.gn.
	@if [ ! -f $(CHROMIUM_OUT)/build.ninja ] || \
	    [ $(CHROMIUM_DIR)/build.sh -nt $(CHROMIUM_OUT)/args.gn ]; then \
		echo "$(CHROMIUM_DIR)/build.sh gen"; \
		$(CHROMIUM_DIR)/build.sh gen || exit 1; \
	fi
	$(CHROMIUM_DIR)/build.sh --wait chrome
	@test -f $@ && test -x $(CHROMIUM_OUT)/chrome || { \
		echo "ERROR: the Chromium build ended without $(CHROMIUM_OUT)/chrome"; \
		echo "  or its stamp $@; see $(CHROMIUM_DIR)/.logs/chromium-build.log"; \
		exit 1; \
	}


$(KERNEL_ELF): $(KERNEL_OBJS) kernel.lds host/link-kernel.sh host/orcgen.py host/kreloc.py \
		host/kallsyms.py host/kelf.py | $(BUILD_DIR)
	@echo "Building LikeOS kernel as ELF64..."
	@LD='$(LD)' LDFLAGS='$(KERNEL_LDFLAGS)' STRIP='$(STRIP)' \
		OBJCOPY='$(OBJCOPY)' CC='$(GCC)' NO_STRIP='$(NO_STRIP)' \
		host/link-kernel.sh $(KERNEL_ELF) kernel.lds $(KERNEL_OBJS)
	@echo "LikeOS ELF64 kernel built: $(KERNEL_ELF)"

# Build UEFI bootloader
# The boot menu (menu.c, drawn by gfx.c from the generated font and logo
# headers -- host/gen-bootfont.py, host/gen-bootlogo.py), the firmware boot
# entry registration (fallback.c) and the device path / load option code it
# shares with the kernel and likeos-efiboot (efi_loadopt.c), and address
# randomisation of the kernel (kaslr.c).  The newer
# files are held to -Wall -Wextra and built with -O2 (the renderer works
# per pixel over the whole screen).
BOOTLOADER_SRCS = $(BOOT_DIR)/bootloader.c $(BOOT_DIR)/boot_stack_chk.c \
	$(BOOT_DIR)/trampoline.S $(BOOT_DIR)/menu.c $(BOOT_DIR)/gfx.c \
	$(BOOT_DIR)/fallback.c $(BOOT_DIR)/efi_loadopt.c $(BOOT_DIR)/kaslr.c
BOOTLOADER_HDRS = $(BOOT_DIR)/bootcommon.h $(BOOT_DIR)/gfx.h \
	$(BOOT_DIR)/bootfont.h $(BOOT_DIR)/bootlogo.h $(BOOT_DIR)/efi_loadopt.h \
	$(BOOT_DIR)/kaslr.h
# -ffreestanding -fno-tree-loop-distribute-patterns: no C library behind the
# loader, so the optimiser must not turn a loop into a call to strlen/memset.
BOOTLOADER_WFLAGS = -O2 -ffreestanding -fno-tree-loop-distribute-patterns \
	-Wall -Wextra
$(BOOTLOADER_EFI): $(BOOTLOADER_SRCS) $(BOOTLOADER_HDRS) $(KERNEL_DIR)/dev/video/screen_modes.h $(SCREEN_STAMP) | $(BUILD_DIR)
	@echo "Building UEFI bootloader..."
	# Compile bootloader C code
	$(GCC) $(UEFI_CFLAGS) -c $(BOOT_DIR)/bootloader.c -o $(BUILD_DIR)/bootloader.o
	
	# Compile stack canary support
	$(GCC) $(UEFI_CFLAGS) -c $(BOOT_DIR)/boot_stack_chk.c -o $(BUILD_DIR)/boot_stack_chk.o
	
	# Assemble trampoline code
	$(GCC) $(UEFI_CFLAGS) -c $(BOOT_DIR)/trampoline.S -o $(BUILD_DIR)/trampoline.o
	
	# Boot menu, its renderer, boot entry registration, load options,
	# address randomisation
	$(GCC) $(UEFI_CFLAGS) $(BOOTLOADER_WFLAGS) -c $(BOOT_DIR)/menu.c -o $(BUILD_DIR)/boot_menu.o
	$(GCC) $(UEFI_CFLAGS) $(BOOTLOADER_WFLAGS) -c $(BOOT_DIR)/gfx.c -o $(BUILD_DIR)/boot_gfx.o
	$(GCC) $(UEFI_CFLAGS) $(BOOTLOADER_WFLAGS) -c $(BOOT_DIR)/fallback.c -o $(BUILD_DIR)/boot_fallback.o
	$(GCC) $(UEFI_CFLAGS) $(BOOTLOADER_WFLAGS) -c $(BOOT_DIR)/efi_loadopt.c -o $(BUILD_DIR)/boot_efi_loadopt.o
	$(GCC) $(UEFI_CFLAGS) $(BOOTLOADER_WFLAGS) -c $(BOOT_DIR)/kaslr.c -o $(BUILD_DIR)/boot_kaslr.o
	
	# Link as shared object
	$(LD) $(UEFI_LDFLAGS) $(EFI_LIBS) $(BUILD_DIR)/bootloader.o $(BUILD_DIR)/boot_stack_chk.o $(BUILD_DIR)/trampoline.o \
		$(BUILD_DIR)/boot_menu.o $(BUILD_DIR)/boot_gfx.o $(BUILD_DIR)/boot_fallback.o $(BUILD_DIR)/boot_efi_loadopt.o \
		$(BUILD_DIR)/boot_kaslr.o \
		-o $(BUILD_DIR)/bootloader.so \
		/usr/lib/libgnuefi.a /usr/lib/libefi.a
	# A shared object links with symbols left undefined, and the firmware
	# would jump to address 0 for them: stop before making the .efi.
	@undef=$$(nm $(BUILD_DIR)/bootloader.so | awk '$$1 == "U" { print $$2 }'); \
	if [ -n "$$undef" ]; then \
		echo "ERROR: undefined symbols in the bootloader: $$undef"; \
		exit 1; \
	fi
	
	# Convert to EFI executable
	$(OBJCOPY) -j .text -j .sdata -j .data -j .dynamic \
		-j .dynsym -j .rel -j .rela -j .reloc \
		--target=efi-app-x86_64 $(BUILD_DIR)/bootloader.so $(BOOTLOADER_EFI)
	@echo "UEFI bootloader built: $(BOOTLOADER_EFI)"

# ---------------------------------------------------------------------------
# Single ext4 GPT USB disk: FAT ESP (bootloader + boot menu) + ext4 root
# (everything).  The ext4 root staging tree is assembled directly from the
# build artifacts (no intermediate FAT image), then populated with
# `mkfs.ext4 -d` under fakeroot (root-owned).  The ext4 partition is
# auto-sized to the staged content so the image stays small and builds fast;
# override with EXT4_MB=.
#
# Two rules (see the release section of user/bin/installer/installer.mk): this one stages
# what the live medium and the installed system share and copies the
# installed system's tree off it; $(GPT_DISK) below adds what only the live
# medium has and makes the image.
# ---------------------------------------------------------------------------
$(EXT4_STAGING_STAMP): $(BOOTLOADER_EFI) $(KERNEL_ELF) $(GPT_PREREQS) $(ADD_USER_STAMP) \
	$(BUILD_DIR)/likeos-release \
	| $(BUILD_DIR)
	@echo "Assembling ext4 root staging tree from build artifacts..."
	rm -f $@
	rm -rf $(EXT4_STAGING)
	mkdir -p $(EXT4_STAGING)/boot $(EXT4_STAGING)/bin $(EXT4_STAGING)/sbin \
		$(EXT4_STAGING)/lib $(EXT4_STAGING)/usr/bin $(EXT4_STAGING)/usr/sbin \
		$(EXT4_STAGING)/usr/libexec \
		$(EXT4_STAGING)/usr/local/bin $(EXT4_STAGING)/usr/share/man/man1 \
		$(EXT4_STAGING)/usr/share/nano $(EXT4_STAGING)/res \
		$(EXT4_STAGING)/etc/ssl/certs $(EXT4_STAGING)/etc/ssh \
		$(EXT4_STAGING)/root $(EXT4_STAGING)/home \
		$(EXT4_STAGING)/var/empty $(EXT4_STAGING)/var/run \
		$(EXT4_STAGING)/var/log $(EXT4_STAGING)/tmp \
		$(EXT4_STAGING)/var/tmp $(EXT4_STAGING)/var/lib/dbus \
		$(EXT4_STAGING)/run/dbus $(EXT4_STAGING)/var/lib/lightdm \
		$(EXT4_STAGING)/var/cache/lightdm
	# /run holds what lives only while the system runs: the system
	# message bus's socket (/run/dbus, where dbus-daemon --system
	# listens), LightDM's state and likeos-dm's requests.  It is not a
	# memory file system here, so the directory dbus-daemon needs (it
	# makes no directories) ships in the image; likeos-dm makes it again
	# should it be missing.  /var/lib/lightdm is the login screen's home
	# (the `lightdm' account's: the greeter keeps the last user there) and
	# /var/cache/lightdm LightDM's cache; likeos-dm gives the home to its
	# account at every start, as the image's files are all root's.
	# /var/lib/dbus holds the machine id, which dbus-daemon refuses to
	# start without.  xinitrc writes it with dbus-uuidgen on the first
	# session -- it identifies the INSTALLATION, so it is generated on the
	# machine rather than shipped in the image where every copy would
	# share one.  The directory is made here so that the only thing the
	# session has to do is write a file.
	# Kernel lives ONLY at /boot/kernel.elf (the bootloader loads it from ext4)
	cp $(KERNEL_ELF) $(EXT4_STAGING)/boot/kernel.elf
	# Userland programs -> /bin
	for p in $(ROOT_BIN_PROGS); do cp $(BUILD_DIR)/$$p $(EXT4_STAGING)/bin/$$p; done
	# /bin/sh is GNU bash (bash runs in POSIX-ish sh mode when invoked
	# as "sh"); the ext4 resolver follows the symlink for exec/open.
	ln -sfn bash $(EXT4_STAGING)/bin/sh
	# System programs (init, getty) -> /sbin
	for p in $(ROOT_SBIN_PROGS); do cp $(BUILD_DIR)/$$p $(EXT4_STAGING)/sbin/$$p; done
	# Their other names (mkfs.ext4 -> mke2fs, fsck.vfat -> fsck.fat ...)
	for l in $(ROOT_SBIN_LINKS); do ln -sfn $${l#*:} $(EXT4_STAGING)/sbin/$${l%%:*}; done
	# setuid-root helpers: passwd (write /etc/shadow) and su (switch user).
	# Owner is root (root_owner=0:0 below), so mode 4755 = -rwsr-xr-x root.
	# Each drops or confines privilege internally and decides on getuid().
	# ping does NOT get setuid: it uses the unprivileged ICMP echo syscall.
	chmod 4755 $(EXT4_STAGING)/bin/passwd $(EXT4_STAGING)/bin/su
	# The power commands: setuid root, and they act only for root and the
	# user logged in at the console (user/bin/power_policy.h).
	chmod 4755 $(EXT4_STAGING)/bin/poweroff $(EXT4_STAGING)/bin/reboot \
		$(EXT4_STAGING)/bin/halt $(EXT4_STAGING)/bin/shutdown
	# Shared libraries -> /lib
	for l in $(ROOT_LIBS); do cp $(BUILD_DIR)/$$l $(EXT4_STAGING)/lib/$$l; done
	# /usr/bin/env so "#!/usr/bin/env <interp>" shebangs resolve (real copy;
	# the exec path does not depend on symlink support)
	cp $(BUILD_DIR)/env $(EXT4_STAGING)/usr/bin/env
	# Desktop bar widgets -> /usr/bin, beside xclock, the X client the
	# clock replaces, which is also where xinitrc looks for them.
	cp $(BUILD_DIR)/datetime $(EXT4_STAGING)/usr/bin/datetime
	cp $(BUILD_DIR)/load     $(EXT4_STAGING)/usr/bin/load
	cp $(BUILD_DIR)/taskbar  $(EXT4_STAGING)/usr/bin/taskbar
	# The session's volume agent (xinitrc starts it): mounts USB drives
	# through devd and plays the device sounds.
	cp $(BUILD_DIR)/likeos-volume-agent $(EXT4_STAGING)/usr/bin/likeos-volume-agent
	# The question before a drive's journal is replayed, which the volume
	# agent and Explorer run.
	cp $(BUILD_DIR)/likeos-journal-prompt $(EXT4_STAGING)/usr/bin/likeos-journal-prompt
	# Display settings: the dialog -> /usr/bin (the desktop menu starts it,
	# xinitrc runs it with --restore), its setuid-root helper ->
	# /usr/libexec, and /etc/likeos, where the helper saves the setting.
	cp $(BUILD_DIR)/likeos-display-settings $(EXT4_STAGING)/usr/bin/likeos-display-settings
	# Settings (the launcher's and the Control Center's), and Keyboard
	# settings, which it opens; their desktop entries come with
	# res/xorg/applications, their icons with the LikeOS icon theme.
	cp $(BUILD_DIR)/likeos-settings $(EXT4_STAGING)/usr/bin/likeos-settings
	cp $(BUILD_DIR)/likeos-keyboard-settings $(EXT4_STAGING)/usr/bin/likeos-keyboard-settings
	# Network settings (Settings' Network card, the Control Center's
	# Wi-Fi page); its desktop entry comes with res/xorg/applications.
	cp $(BUILD_DIR)/likeos-network-settings $(EXT4_STAGING)/usr/bin/likeos-network-settings
	# Sound settings (Settings' Sound card); likewise.
	cp $(BUILD_DIR)/likeos-sound-settings $(EXT4_STAGING)/usr/bin/likeos-sound-settings
	# The desktop theme: the session's theme daemon (xinitrc starts it),
	# Settings > Themes, and the CDE theme's window manager template (its
	# palettes, backdrops and previews come with ports/xorg/gtk3/stage.sh).
	cp $(BUILD_DIR)/likeos-themed $(EXT4_STAGING)/usr/bin/likeos-themed
	cp $(BUILD_DIR)/likeos-theme-settings $(EXT4_STAGING)/usr/bin/likeos-theme-settings
	mkdir -p $(EXT4_STAGING)/usr/share/likeos/themes/cde
	cp res/xorg/themes/cde/ctwmrc.in $(EXT4_STAGING)/usr/share/likeos/themes/cde/ctwmrc.in
	for b in $(USR_LIBEXEC_PROGS); do cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/libexec/$$b; done
	chmod 4755 $(EXT4_STAGING)/usr/libexec/likeos-display-save
	# likeos-theme-save: setuid root, writes /etc/likeos/theme.conf for
	# Settings > Themes (the session's likeos-themed follows the file).
	chmod 4755 $(EXT4_STAGING)/usr/libexec/likeos-theme-save
	# likeos-session-switch: setuid root, asks likeos-dm (above, in
	# /usr/sbin) to switch the console between the graphical login and a
	# console login, for the user logged in at the console only.
	chmod 4755 $(EXT4_STAGING)/usr/libexec/likeos-session-switch
	# likeos-lock: setuid root, locks a desktop started with startx with
	# the login screen's greeter and checks the password of the user who
	# runs it (only that user's).
	chmod 4755 $(EXT4_STAGING)/usr/libexec/likeos-lock
	mkdir -p $(EXT4_STAGING)/etc/likeos
	# Keyboard: the setting (/etc/likeos/keyboard.conf, US until Settings
	# or loadkeys changes it), its setuid-root helper, the layout
	# catalogue Settings lists, the console keymaps made from it (see
	# KEYMAPS_STAMP; the aliases are links), and likeos-xkb-apply, which
	# gives the X session the saved layout.
	chmod 4755 $(EXT4_STAGING)/usr/libexec/likeos-keyboard-save
	cp res/etc/likeos/keyboard.conf $(EXT4_STAGING)/etc/likeos/keyboard.conf
	chmod 0644 $(EXT4_STAGING)/etc/likeos/keyboard.conf
	mkdir -p $(EXT4_STAGING)/usr/share/likeos/keyboard $(EXT4_STAGING)/usr/share/keymaps
	cp res/keyboard/layouts.tsv $(EXT4_STAGING)/usr/share/likeos/keyboard/layouts.tsv
	cp $(KEYMAPS_DIR)/nonlatin.list $(EXT4_STAGING)/usr/share/likeos/keyboard/nonlatin.list
	cp -P $(KEYMAPS_DIR)/*.map $(EXT4_STAGING)/usr/share/keymaps/
	cp ports/kbd-2.10.0/defkeymap.map $(EXT4_STAGING)/usr/share/keymaps/defkeymap.map
	chmod 0755 $(EXT4_STAGING)/usr/share/likeos $(EXT4_STAGING)/usr/share/likeos/keyboard \
		$(EXT4_STAGING)/usr/share/keymaps
	chmod 0644 $(EXT4_STAGING)/usr/share/likeos/keyboard/layouts.tsv \
		$(EXT4_STAGING)/usr/share/likeos/keyboard/nonlatin.list
	find $(EXT4_STAGING)/usr/share/keymaps -type f -exec chmod 0644 {} +
	cp res/xorg/likeos-xkb-apply.sh $(EXT4_STAGING)/usr/bin/likeos-xkb-apply
	chmod 0755 $(EXT4_STAGING)/usr/bin/likeos-xkb-apply
	# Sound: the tools -> /usr/bin, audiod -> /usr/sbin (started by init
	# from inittab; it creates /var/run/audiod and /var/lib/audiod with
	# their owners itself), the system sounds -> /usr/share/sounds/likeos.
	for b in $(USR_BIN_AUDIO_PROGS); do cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/bin/$$b; \
		chmod 0755 $(EXT4_STAGING)/usr/bin/$$b; done
	for b in $(USR_SBIN_PROGS); do cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/sbin/$$b; \
		chmod 0755 $(EXT4_STAGING)/usr/sbin/$$b; done
	# LVM2: lvm and dmsetup -> /usr/sbin (above, USR_SBIN_PROGS), the
	# command names lvm answers to (pvs, vgs, lvs, vgchange ...) and
	# dmstats as links to them, /etc/lvm/lvm.conf.  lvm makes /run/lvm,
	# /run/lock/lvm and /etc/lvm/{backup,archive} itself when it needs them.
	for c in $$(cat ports/lvm2-2.03.44/build/lvm-commands); do \
		ln -sfn lvm $(EXT4_STAGING)/usr/sbin/$$c; done
	ln -sfn dmsetup $(EXT4_STAGING)/usr/sbin/dmstats
	mkdir -p $(EXT4_STAGING)/etc/lvm
	install -m 0644 ports/lvm2-2.03.44/build/lvm.conf $(EXT4_STAGING)/etc/lvm/lvm.conf
	# The file system script lvm runs for lvextend -r / lvresize --fs
	# resize: lvresize_fs_helper -> /usr/libexec, where upstream installs
	# it.  fsadm (only --fs resize_fsadm and direct use) is not shipped: it
	# needs awk, which the system does not have.
	mkdir -p $(EXT4_STAGING)/usr/libexec
	install -m 0755 ports/lvm2-2.03.44/build/lvresize_fs_helper \
		$(EXT4_STAGING)/usr/libexec/lvresize_fs_helper
	# util-linux's logger -> /usr/bin: the helper's messages go to the
	# system log through /dev/log; without a syslog daemon logger drops
	# them and succeeds, as it does elsewhere without one.
	for b in $(USR_BIN_DISK_PROGS); do cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/bin/$$b; \
		chmod 0755 $(EXT4_STAGING)/usr/bin/$$b; done
	# setarch, also under the architecture's name
	for b in $(USR_BIN_PROCESS_PROGS); do cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/bin/$$b; \
		chmod 0755 $(EXT4_STAGING)/usr/bin/$$b; done
	ln -sfn setarch $(EXT4_STAGING)/usr/bin/x86_64
	# Devices: devd -> /usr/sbin (above; started by init from inittab, it
	# creates /var/run/devd itself), devctl -> /usr/bin, and /media, where
	# devd mounts USB drives for users (/media/<user>/<label>): root's and
	# never writable by anyone else.
	for b in $(USR_BIN_DEVICE_PROGS); do cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/bin/$$b; \
		chmod 0755 $(EXT4_STAGING)/usr/bin/$$b; done
	mkdir -p $(EXT4_STAGING)/media
	chmod 0755 $(EXT4_STAGING)/media
	# Wi-Fi: wpa_supplicant, hostapd and iw -> /usr/sbin (above,
	# USR_SBIN_PROGS), wpa_cli, wpa_passphrase and hostapd_cli -> /usr/bin,
	# OpenSSL's legacy provider into the module directory libcrypto looks
	# in, and the licences of libnl (LGPL-2.1), wpa_supplicant and hostapd
	# (BSD) and iw (ISC).
	for b in $(USR_BIN_WIFI_PROGS) $(USR_BIN_HOSTAPD_PROGS); do \
		cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/bin/$$b; \
		chmod 0755 $(EXT4_STAGING)/usr/bin/$$b; done
	mkdir -p $(EXT4_STAGING)/usr/lib/ossl-modules
	cp $(BUILD_DIR)/ossl-modules/legacy.so $(EXT4_STAGING)/usr/lib/ossl-modules/legacy.so
	chmod 0755 $(EXT4_STAGING)/usr/lib/ossl-modules $(EXT4_STAGING)/usr/lib/ossl-modules/legacy.so
	mkdir -p $(EXT4_STAGING)/usr/share/doc/libnl $(EXT4_STAGING)/usr/share/doc/wpa_supplicant \
		$(EXT4_STAGING)/usr/share/doc/hostapd $(EXT4_STAGING)/usr/share/doc/iw
	install -m 0644 ports/libnl-3.12.0/src/COPYING $(EXT4_STAGING)/usr/share/doc/libnl/COPYING
	install -m 0644 ports/hostap-2.12/src/wpa_supplicant/COPYING \
		$(EXT4_STAGING)/usr/share/doc/wpa_supplicant/COPYING
	install -m 0644 ports/hostap-2.12/src/hostapd/COPYING \
		$(EXT4_STAGING)/usr/share/doc/hostapd/COPYING
	install -m 0644 ports/iw-6.17/src/COPYING $(EXT4_STAGING)/usr/share/doc/iw/COPYING
	# The network manager: netmgrd -> /usr/sbin (above, USR_SBIN_PROGS;
	# started by init from inittab, it creates /var/run/netmgr,
	# /var/lib/netmgr and /etc/likeos/wifi (0700) itself), the wifi
	# command -> /usr/bin, libnetmgr.so -> /lib (ROOT_LIBS).
	for b in $(USR_BIN_NETMGR_PROGS); do cp $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/bin/$$b; \
		chmod 0755 $(EXT4_STAGING)/usr/bin/$$b; done
	# smartd's configuration: the upstream sample, whose one active line
	# monitors every device it finds (DEVICESCAN).
	install -m 0644 ports/smartmontools-7.5/src/smartd.conf $(EXT4_STAGING)/etc/smartd.conf
	# Ends the desktop session with the log-out sound (menus and taskbar).
	cp res/xorg/likeos-logout.sh $(EXT4_STAGING)/usr/bin/likeos-logout
	chmod 0755 $(EXT4_STAGING)/usr/bin/likeos-logout
	cp res/xorg/xdg-open.sh $(EXT4_STAGING)/usr/bin/xdg-open
	chmod 0755 $(EXT4_STAGING)/usr/bin/xdg-open
	# The default web browser and URL handlers, asked and set by browsers
	# (Chromium's "Make default"): mimeapps.list through gio, as xdg-open
	# reads it.
	cp res/xorg/xdg-settings.sh $(EXT4_STAGING)/usr/bin/xdg-settings
	chmod 0755 $(EXT4_STAGING)/usr/bin/xdg-settings
	# The hardware databases Device Viewer names devices from (PCI and
	# USB IDs, the manufacturer codes of screens and firmware IDs), and
	# their licence (GPL-2.0-or-later or BSD-3-Clause; res/hwdata/COPYING).
	mkdir -p $(EXT4_STAGING)/usr/share/hwdata $(EXT4_STAGING)/usr/share/doc/hwdata
	install -m 0644 res/hwdata/pci.ids res/hwdata/usb.ids res/hwdata/pnp.ids \
		$(EXT4_STAGING)/usr/share/hwdata/
	install -m 0644 res/hwdata/COPYING $(EXT4_STAGING)/usr/share/doc/hwdata/COPYING
	chmod 0755 $(EXT4_STAGING)/usr/share/hwdata $(EXT4_STAGING)/usr/share/doc/hwdata
	mkdir -p $(EXT4_STAGING)/usr/share/sounds/likeos
	cp res/sounds/likeos/*.wav $(EXT4_STAGING)/usr/share/sounds/likeos/
	chmod 0755 $(EXT4_STAGING)/usr/share/sounds $(EXT4_STAGING)/usr/share/sounds/likeos
	chmod 0644 $(EXT4_STAGING)/usr/share/sounds/likeos/*.wav
	cp res/etc/audiod.conf $(EXT4_STAGING)/etc/audiod.conf
	chmod 0644 $(EXT4_STAGING)/etc/audiod.conf
	# Tests and demos -> /usr/local/bin (a few are renamed)
	cp $(BUILD_DIR)/user_test.elf $(EXT4_STAGING)/usr/local/bin/tests
	cp $(BUILD_DIR)/test_libc     $(EXT4_STAGING)/usr/local/bin/testlibc
	cp $(BUILD_DIR)/hello         $(EXT4_STAGING)/usr/local/bin/hello
	cp $(BUILD_DIR)/progerr       $(EXT4_STAGING)/usr/local/bin/progerr
	cp $(BUILD_DIR)/testmem       $(EXT4_STAGING)/usr/local/bin/testmem
	cp $(BUILD_DIR)/forkstress    $(EXT4_STAGING)/usr/local/bin/forkstress
	cp $(BUILD_DIR)/kbench        $(EXT4_STAGING)/usr/local/bin/kbench
	cp $(BUILD_DIR)/wkstress      $(EXT4_STAGING)/usr/local/bin/wkstress
	cp $(BUILD_DIR)/codecheck     $(EXT4_STAGING)/usr/local/bin/codecheck
	cp $(BUILD_DIR)/memstat       $(EXT4_STAGING)/usr/local/bin/memstat
	cp $(BUILD_DIR)/teststress    $(EXT4_STAGING)/usr/local/bin/teststress
	cp $(BUILD_DIR)/netstress     $(EXT4_STAGING)/usr/local/bin/netstress
	cp $(BUILD_DIR)/openssltest   $(EXT4_STAGING)/usr/local/bin/openssltest
	cp $(BUILD_DIR)/usbtest       $(EXT4_STAGING)/usr/local/bin/usbtest
	cp $(BUILD_DIR)/ext4test      $(EXT4_STAGING)/usr/local/bin/ext4test
	cp $(BUILD_DIR)/permbench     $(EXT4_STAGING)/usr/local/bin/permbench
	cp $(BUILD_DIR)/fbtest        $(EXT4_STAGING)/usr/local/bin/fbtest
	cp $(BUILD_DIR)/pmap          $(EXT4_STAGING)/usr/local/bin/pmap
	cp $(BUILD_DIR)/ttydump       $(EXT4_STAGING)/usr/local/bin/ttydump
	cp $(BUILD_DIR)/cxxprobe      $(EXT4_STAGING)/usr/local/bin/cxxprobe
	cp $(BUILD_DIR)/oncetest      $(EXT4_STAGING)/usr/local/bin/oncetest
	cp $(BUILD_DIR)/shmtest       $(EXT4_STAGING)/usr/local/bin/shmtest
	cp $(BUILD_DIR)/dirtest       $(EXT4_STAGING)/usr/local/bin/dirtest
	cp $(BUILD_DIR)/tlstest       $(EXT4_STAGING)/usr/local/bin/tlstest
	cp $(BUILD_DIR)/souptest      $(EXT4_STAGING)/usr/local/bin/souptest
	cp $(BUILD_DIR)/snifftest     $(EXT4_STAGING)/usr/local/bin/snifftest
	cp $(BUILD_DIR)/webstress     $(EXT4_STAGING)/usr/local/bin/webstress
	cp $(BUILD_DIR)/apload        $(EXT4_STAGING)/usr/local/bin/apload
	cp $(BUILD_DIR)/disktest      $(EXT4_STAGING)/usr/local/bin/disktest
	cp $(BUILD_DIR)/mounttest     $(EXT4_STAGING)/usr/local/bin/mounttest
	cp $(BUILD_DIR)/pathtest      $(EXT4_STAGING)/usr/local/bin/pathtest
	cp $(BUILD_DIR)/flocktest     $(EXT4_STAGING)/usr/local/bin/flocktest
	cp $(BUILD_DIR)/exectest      $(EXT4_STAGING)/usr/local/bin/exectest
	cp $(BUILD_DIR)/threadtest    $(EXT4_STAGING)/usr/local/bin/threadtest
	cp $(BUILD_DIR)/usbhotplug    $(EXT4_STAGING)/usr/local/bin/usbhotplug
	cp user/bin/tests/apnews-urls.txt $(EXT4_STAGING)/usr/local/bin/apnews-urls.txt
	# Shebang smoke-test script (mode 755 propagates via fakeroot mkfs -d)
	cp user/bin/tests/scripttest.sh $(EXT4_STAGING)/usr/local/bin/scripttest.sh
	chmod 755 $(EXT4_STAGING)/usr/local/bin/scripttest.sh
	# bash language/builtin test suite (run: testbash.sh)
	cp user/bin/tests/testbash.sh $(EXT4_STAGING)/usr/local/bin/testbash.sh
	chmod 755 $(EXT4_STAGING)/usr/local/bin/testbash.sh
	# Resources, manpages, config
	cp res/Uni2-Terminus16.psf $(EXT4_STAGING)/res/Uni2-Terminus16.psf
	cp res/left_ptr          $(EXT4_STAGING)/res/left_ptr
	cp res/man/*.1           $(EXT4_STAGING)/usr/share/man/man1/
	# ...without those that come with the program's package.
	cd $(EXT4_STAGING)/usr/share/man/man1 && rm -f $(PACKAGES_MAN1)
	# Intel graphics firmware.  Every blob the driver can ask for ships in
	# res/firmware (i915/ for the display microcode and the GuC/HuC/GSC of
	# the parts up to Meteor Lake and the newer display microcode, xe/ for
	# the GT firmware of Lunar Lake and later), with its licence; all of it
	# goes onto the image so any supported machine finds what it needs.
	# FIRMWARE_SRC (the host's package) only fills in a listed blob the
	# bundle lacks, decompressed where the host keeps it compressed.
	mkdir -p $(EXT4_STAGING)/lib/firmware/i915 $(EXT4_STAGING)/lib/firmware/xe
	cp res/firmware/i915/*.bin $(EXT4_STAGING)/lib/firmware/i915/
	cp res/firmware/xe/*.bin $(EXT4_STAGING)/lib/firmware/xe/
	mkdir -p $(EXT4_STAGING)/usr/share/doc/firmware
	cp res/firmware/LICENSE.i915 res/firmware/LICENSE.xe $(EXT4_STAGING)/usr/share/doc/firmware/
	@n=0; missing=0; \
	for f in $$(grep -v '^#' res/firmware/i915.list | grep -v '^$$'); do \
		if [ -f "$(EXT4_STAGING)/lib/firmware/$$f" ]; then \
			n=$$((n+1)); \
		elif [ -f "$(FIRMWARE_SRC)/$${f#i915/}" ]; then \
			cp "$(FIRMWARE_SRC)/$${f#i915/}" $(EXT4_STAGING)/lib/firmware/$$f; n=$$((n+1)); \
		elif [ -f "$(FIRMWARE_SRC)/$${f#i915/}.zst" ]; then \
			zstd -q -d -f "$(FIRMWARE_SRC)/$${f#i915/}.zst" -o $(EXT4_STAGING)/lib/firmware/$$f; n=$$((n+1)); \
		else \
			missing=$$((missing+1)); echo "firmware: $$f is neither bundled nor in $(FIRMWARE_SRC)"; \
		fi; \
	done; \
	echo "firmware: $$(ls $(EXT4_STAGING)/lib/firmware/i915 $(EXT4_STAGING)/lib/firmware/xe | grep -c bin) Intel graphics blobs staged ($$n of the driver's list present, $$missing missing)"
	# Sound firmware.  The Intel audio DSP firmware, its loadable libraries
	# and topologies (res/firmware/intel, every file res/firmware/sof.list
	# names) and the CS42L43 codec's patch ship in res/firmware with their
	# licences, and all of it goes onto the image, as with the graphics
	# firmware.  SOF_FIRMWARE_SRC (the host's package) only fills in a
	# listed file the bundle lacks, decompressed where the host keeps it
	# compressed.  Machines without the DSP never ask for any of it.
	mkdir -p $(EXT4_STAGING)/lib/firmware/intel
	cp -R res/firmware/intel/. $(EXT4_STAGING)/lib/firmware/intel/
	cp res/firmware/cs42l43.bin $(EXT4_STAGING)/lib/firmware/cs42l43.bin
	cp res/firmware/LICENCE.sof res/firmware/LICENSE.cirrus $(EXT4_STAGING)/usr/share/doc/firmware/
	find $(EXT4_STAGING)/lib/firmware/intel -type d -exec chmod 0755 {} +
	find $(EXT4_STAGING)/lib/firmware/intel -type f -exec chmod 0644 {} +
	@n=0; missing=0; \
	for f in $$(grep -v '^#' res/firmware/sof.list | grep -v '^$$'); do \
		if [ -f "$(EXT4_STAGING)/lib/firmware/$$f" ]; then \
			n=$$((n+1)); continue; \
		fi; \
		mkdir -p "$$(dirname $(EXT4_STAGING)/lib/firmware/$$f)"; \
		if [ -f "$(SOF_FIRMWARE_SRC)/$$f" ]; then \
			cp -L "$(SOF_FIRMWARE_SRC)/$$f" $(EXT4_STAGING)/lib/firmware/$$f; n=$$((n+1)); \
		elif [ -f "$(SOF_FIRMWARE_SRC)/$$f.zst" ]; then \
			zstd -q -d -f "$(SOF_FIRMWARE_SRC)/$$f.zst" -o $(EXT4_STAGING)/lib/firmware/$$f; n=$$((n+1)); \
		else \
			missing=$$((missing+1)); echo "firmware: $$f is neither bundled nor in $(SOF_FIRMWARE_SRC)"; \
		fi; \
	done; \
	echo "firmware: $$n audio DSP files staged ($$missing of the driver's list missing)"
	# Wireless firmware: every file res/firmware/wifi.list names (the
	# newest version each driver supports, see the list), from the tree
	# when bundled there, else from WIFI_FIRMWARE_SRC, decompressed where
	# the host keeps it compressed (zstd -f also reads through the
	# package's symbolic links).  Missing files are reported only.
	cp res/firmware/LICENCE.iwlwifi_firmware $(EXT4_STAGING)/usr/share/doc/firmware/
	cp res/firmware/LICENCE.broadcom_bcm43xx res/firmware/LICENCE.cypress \
		res/firmware/LICENCE.brcmfmac-nvram \
		$(EXT4_STAGING)/usr/share/doc/firmware/
	cp res/firmware/LICENCE.mediatek \
		res/firmware/LICENCE.ralink_a_mediatek_company_firmware \
		$(EXT4_STAGING)/usr/share/doc/firmware/
	cp res/firmware/LICENCE.rtlwifi_firmware.txt \
		$(EXT4_STAGING)/usr/share/doc/firmware/
	cp res/firmware/LICENSE.QualcommAtheros_ath10k \
		$(EXT4_STAGING)/usr/share/doc/firmware/
	cp res/firmware/LICENCE.ralink-firmware.txt \
		$(EXT4_STAGING)/usr/share/doc/firmware/
	# The regulatory database compiled into the kernel (wireless-regdb).
	mkdir -p $(EXT4_STAGING)/usr/share/doc/wireless-regdb
	install -m 0644 kernel/net/wireless/regdb/LICENSE \
		$(EXT4_STAGING)/usr/share/doc/wireless-regdb/LICENSE
	# One name per line, read whole: board-specific NVRAM files carry the
	# board's vendor and product name, spaces included.  A name whose
	# source is a relative symbolic link to another listed name (WCN6855
	# hw2.1 -> hw2.0) stays a link (mkfs.ext4 -d and the installer's tar
	# keep it, the firmware loader follows it), so the blob is in the
	# image once; a link whose target was not staged is dropped again and
	# reported missing.
	@grep -v '^#' res/firmware/wifi.list | grep -v '^$$' | { \
	n=0; links=0; missing=0; \
	while IFS= read -r f; do \
		dst="$(EXT4_STAGING)/lib/firmware/$$f"; \
		mkdir -p "$$(dirname "$$dst")"; \
		src=""; sfx=""; \
		if [ -f "res/firmware/$$f" ]; then src="res/firmware/$$f"; \
		elif [ -f "$(WIFI_FIRMWARE_SRC)/$$f" ]; then src="$(WIFI_FIRMWARE_SRC)/$$f"; \
		elif [ -f "$(WIFI_FIRMWARE_SRC)/$$f.zst" ]; then src="$(WIFI_FIRMWARE_SRC)/$$f.zst"; sfx=.zst; fi; \
		if [ -n "$$src" ] && [ -L "$$src" ]; then \
			l="$$(readlink "$$src")"; l="$${l%$$sfx}"; \
			case "$$l" in \
			/*|"") ;; \
			*) t="$$(realpath -m -s --relative-to=/fw "/fw/$$(dirname "$$f")/$$l")"; \
			   case "$$t" in \
			   ../*|"$$f") ;; \
			   *) if grep -qxF "$$t" res/firmware/wifi.list; then \
				ln -sfn "$$l" "$$dst"; links=$$((links+1)); continue; \
			      fi;; \
			   esac;; \
			esac; \
		fi; \
		if [ -z "$$src" ]; then \
			missing=$$((missing+1)); echo "firmware: $$f is neither bundled nor in $(WIFI_FIRMWARE_SRC)"; \
			continue; \
		elif [ -z "$$sfx" ]; then \
			cp -L "$$src" "$$dst"; \
		else \
			zstd -q -d -f "$$src" -o "$$dst"; \
		fi; \
		n=$$((n+1)); chmod 0644 "$$dst"; \
	done; \
	d=$$(find "$(EXT4_STAGING)/lib/firmware" -xtype l | wc -l); \
	if [ "$$d" -gt 0 ]; then \
		find "$(EXT4_STAGING)/lib/firmware" -xtype l -printf 'firmware: %P links to a file not staged\n' -delete; \
		links=$$((links-d)); missing=$$((missing+d)); \
	fi; \
	echo "firmware: $$n wireless firmware files and $$links links staged ($$missing of the list missing)"; }
	# X cursor theme.
	#
	# Generated, not committed: the artwork is geometry, so it lives as the
	# program that draws it (host/gen-cursors.c) rather than as a directory
	# of binary files nobody can review.  Built with the HOST compiler
	# because it runs here, at image-build time.
	#
	# Without a theme installed libXcursor falls back to the X core cursor
	# font, whose "watch" is a 1-bit wristwatch; this replaces the busy
	# cursors with an animated busy ring, adds the resize and link pointers
	# GTK asks for by names the core font does not have and the hands for
	# what is dragged about under the pointer, and leaves every
	# other cursor to the fallback, which is why the theme is under a
	# megabyte.
	mkdir -p $(BUILD_DIR)/hosttools
	$(GCC) -O2 -o $(BUILD_DIR)/hosttools/gen-cursors host/gen-cursors.c -lm
	mkdir -p $(EXT4_STAGING)/usr/share/icons/LikeOS/cursors
	$(BUILD_DIR)/hosttools/gen-cursors \
		$(EXT4_STAGING)/usr/share/icons/LikeOS
	# The LikeOS CDE cursor theme, LikeOS-CDE-Cursors: the same busy
	# cursors in the CDE colours, inheriting LikeOS for every other cursor.
	# The session names it while the CDE look is chosen (xinitrc's
	# XCURSOR_THEME, likeos-themed's Gtk/CursorThemeName and Xcursor.theme).
	mkdir -p $(EXT4_STAGING)/usr/share/icons/LikeOS-CDE-Cursors/cursors
	$(BUILD_DIR)/hosttools/gen-cursors --cde \
		$(EXT4_STAGING)/usr/share/icons/LikeOS-CDE-Cursors
	# "man sh" shows the bash page: sh IS bash now (see /bin/sh symlink)
	ln -sfn bash.1 $(EXT4_STAGING)/usr/share/man/man1/sh.1
	cp ports/nano-8.3/syntax/*.nanorc $(EXT4_STAGING)/usr/share/nano/
	cp /etc/services         $(EXT4_STAGING)/etc/services
	# The valid login shells.  Consulted by chsh, by daemons that refuse a
	# login whose shell is not listed, and by xterm -- which falls back to
	# /bin/sh when the file is missing, whatever the password database says.
	cp res/etc/shells        $(EXT4_STAGING)/etc/shells
	cp res/etc/hosts         $(EXT4_STAGING)/etc/hosts
	install -m 0644 $(BUILD_DIR)/likeos-release $(EXT4_STAGING)/etc/likeos-release
	# adduser's defaults: new accounts join `users'.
	install -m 0644 res/etc/adduser.conf $(EXT4_STAGING)/etc/adduser.conf
	# /etc/mtab is the kernel's mount table, as on the distributions: what
	# setmntent("/etc/mtab") readers (lvm, e2fsprogs, df) look at.
	ln -sfn ../proc/self/mounts $(EXT4_STAGING)/etc/mtab
	# (/etc/fstab: the live medium's and the installed system's are staged
	# by user/bin/installer/installer.mk -- INSTALLER_STAGE_LIVE and host/stage-rootfs.sh.)
	# mke2fs's defaults per file system type and usage (from e2fsprogs;
	# built with $(BUILD_DIR)/mke2fs, which is in ROOT_SBIN_PROGS)
	cp ports/e2fsprogs-1.47.4/build/mke2fs.conf $(EXT4_STAGING)/etc/mke2fs.conf
	# The time zone, as an Olson name.  /etc/profile exports it as $$TZ,
	# which is the only way ICU (and so the browser's Date and Intl) can
	# learn the zone on this system; libc and GLib (through the zoneinfo
	# files of the tzdata package) also read this file directly when TZ is
	# unset.  See the comment in res/etc/profile.
	cp res/etc/timezone      $(EXT4_STAGING)/etc/timezone
	# Media types.  Claws Mail reads this to set an attachment's
	# Content-Type; without it every attachment is sent as
	# application/octet-stream and the receiving client has to guess.
	cp res/etc/mime.types    $(EXT4_STAGING)/etc/mime.types
	# Which program opens an attachment of a given type.  Claws Mail
	# reads ~/.mailcap and then this file before falling back to its
	# "Open with" prompt; without it every PDF attachment asks first.
	cp res/etc/mailcap       $(EXT4_STAGING)/etc/mailcap
	cp res/etc/resolv.conf   $(EXT4_STAGING)/etc/resolv.conf
	# What init (process 1) starts and supervises at boot: the console getty
	# and the services listed there.
	cp res/etc/inittab       $(EXT4_STAGING)/etc/inittab
	cp res/nanorc            $(EXT4_STAGING)/etc/nanorc
	# OpenSSH itself is a package (packages/openssh), its configuration
	# with it.  The host keys are not: these are the live medium's (private
	# keys mode 0600), an installed system makes its own
	# (res/etc/likeos-ssh-hostkeys).
	for t in rsa ecdsa ed25519; do \
		cp $(BUILD_DIR)/openssh/etc/ssh_host_$${t}_key     $(EXT4_STAGING)/etc/ssh/; \
		cp $(BUILD_DIR)/openssh/etc/ssh_host_$${t}_key.pub $(EXT4_STAGING)/etc/ssh/; \
	done
	chmod 0600 $(EXT4_STAGING)/etc/ssh/ssh_host_*_key
	chmod 0644 $(EXT4_STAGING)/etc/ssh/ssh_host_*_key.pub
	chmod 0700 $(EXT4_STAGING)/var/empty
	# User/group/shadow databases (root:toor preconfigured, yescrypt hash)
	cp res/etc/passwd        $(EXT4_STAGING)/etc/passwd
	cp res/etc/group         $(EXT4_STAGING)/etc/group
	cp res/etc/shadow        $(EXT4_STAGING)/etc/shadow
	chmod 0644 $(EXT4_STAGING)/etc/passwd $(EXT4_STAGING)/etc/group
	chmod 0600 $(EXT4_STAGING)/etc/shadow
	# Shell startup files.  /etc/profile runs for login shells and sources
	# /etc/bash.bashrc; bash reads /etc/bash.bashrc directly for interactive
	# non-login shells (built with SYS_BASHRC).  /etc/skel is copied into
	# each new home by adduser, so new users get the same prompt.
	cp res/etc/profile       $(EXT4_STAGING)/etc/profile
	cp res/etc/bash.bashrc   $(EXT4_STAGING)/etc/bash.bashrc
	cp res/etc/root.profile  $(EXT4_STAGING)/root/.profile
	cp res/etc/root.bashrc   $(EXT4_STAGING)/root/.bashrc
	mkdir -p $(EXT4_STAGING)/etc/skel
	cp res/etc/skel/.profile $(EXT4_STAGING)/etc/skel/.profile
	cp res/etc/skel/.bashrc  $(EXT4_STAGING)/etc/skel/.bashrc
	# Desktop shortcuts.  Into /etc/skel/Desktop so every new account gets
	# them (adduser copies the skeleton recursively), and into /root/Desktop
	# as well because root already exists and is never created by adduser.
	# They are .desktop launchers for programs this image actually installs
	# (a package brings its own, see PACKAGES_STAGE);
	# each Icon= name resolves to a PNG in the staged Adwaita/hicolor themes,
	# which matters because there is no librsvg here and the SVG variants
	# would not render.
	mkdir -p $(EXT4_STAGING)/etc/skel/Desktop $(EXT4_STAGING)/root/Desktop
	# The file manager's "Create New" templates live in ~/Templates, and it
	# warns at every start when the folder is missing.
	mkdir -p $(EXT4_STAGING)/etc/skel/Templates $(EXT4_STAGING)/root/Templates
	# An empty ~/Documents, for root and every new account.
	mkdir -p $(EXT4_STAGING)/etc/skel/Documents $(EXT4_STAGING)/root/Documents
	# ~/Videos, with the sample videos from res/videos/ (named with spaces,
	# so the directory, not each file, is what the image depends on).
	for d in $(EXT4_STAGING)/etc/skel $(EXT4_STAGING)/root; do \
		mkdir -p "$$d/Videos"; \
		cp res/videos/* "$$d/Videos/"; \
		chmod 0644 "$$d"/Videos/*; \
	done
	# ~/Pictures/Wallpapers, with the wallpapers a user can pick by hand.
	for d in $(EXT4_STAGING)/etc/skel $(EXT4_STAGING)/root; do \
		mkdir -p "$$d/Pictures/Wallpapers"; \
		cp res/LikeOS.png res/LikeOS-polar.png res/LikeOS-horizon.png \
			res/LikeOS-drift.png "$$d/Pictures/Wallpapers/"; \
		chmod 0644 "$$d"/Pictures/Wallpapers/*; \
	done
	cp res/etc/skel/Desktop/*.desktop $(EXT4_STAGING)/etc/skel/Desktop/
	cp res/etc/skel/Desktop/*.desktop $(EXT4_STAGING)/root/Desktop/
	chmod 0644 $(EXT4_STAGING)/etc/skel/Desktop/*.desktop \
	           $(EXT4_STAGING)/root/Desktop/*.desktop
	chmod 0700 $(EXT4_STAGING)/root
	# X11 puts its per-display listening socket at /tmp/.X11-unix/X<n>.  The
	# directory must exist before the server binds, and carries the same
	# world-writable + sticky mode as /tmp itself.
	mkdir -p $(EXT4_STAGING)/tmp/.X11-unix
	chmod 1777 $(EXT4_STAGING)/tmp/.X11-unix
	# World-writable + sticky /tmp (1777, like every Unix): lets any user create
	# their own /tmp/tmux-<uid> socket dir (tmux then makes it 0700); the sticky
	# bit keeps users from deleting each other's files.
	chmod 1777 $(EXT4_STAGING)/tmp
	# /var/tmp, the same mode: temporary files that are too big for /tmp or
	# must survive a reboot.  WebKit's media player writes a progressively
	# downloaded video there (GStreamer's download buffering) -- without the
	# directory an ordinary <video src=...mp4> never starts, while Media
	# Source streams (YouTube) play, which is how it was found.
	chmod 1777 $(EXT4_STAGING)/var/tmp
	# --- X.Org: server, drivers, libraries, keymaps, fonts, config.
	# Staged by a script rather than inline: it is a few hundred files
	# picked out of a build sysroot that also holds static archives,
	# headers and host tools, and the selection needs explaining.
	# ports-xorg is a prerequisite of the image, so the sysroot is normally
	# there.  The guard is for the case where it has been removed by hand
	# between the build and the staging step: an image without an X server is
	# a better outcome than a staging failure, as long as it says so.
	@# Refuses rather than warning: an image that silently has no X server
	@# is the failure this whole chain exists to prevent, and a warning in
	@# the middle of a long build is not seen.
	ports/xorg/stage.sh $(EXT4_STAGING)
	# --- The GTK3 stack, staged the same way and for the same
	# reasons.  Every item inside is guarded on having been built, so this
	# is a no-op until the port has produced something: an image without
	# GTK3 is a working image, one that half-contains it is not.
	ports/xorg/gtk3/stage.sh $(EXT4_STAGING)
	# A page that tests, from inside the browser, everything a web site
	# needs from the engine: storage, cookies, crypto, the clock and the
	# time zone, and which APIs this build leaves out.  Open
	# file:///usr/share/likeos/webcheck.html in the browser when a site works
	# elsewhere and not here -- the red lines are the reason.
	mkdir -p $(EXT4_STAGING)/usr/share/likeos
	cp res/xorg/webcheck.html $(EXT4_STAGING)/usr/share/likeos/webcheck.html
	cp ports/openssl-3.5.6/apps/openssl.cnf $(EXT4_STAGING)/etc/ssl/openssl.cnf
	cp res/etc/ssl/certs/ca-certificates.crt $(EXT4_STAGING)/etc/ssl/certs/ca-certificates.crt
	# ...and again under the name OpenSSL looks for on its own.
	#
	# A program that names the bundle explicitly finds it above.  One that
	# calls SSL_CTX_set_default_verify_paths() -- which is what most of
	# them do, and all a program has to do to "use the system's CAs" --
	# looks in two places decided when OpenSSL was configured: the file
	# $$OPENSSLDIR/cert.pem and hashed symlinks in $$OPENSSLDIR/certs.
	# This port is built with --openssldir=/etc/ssl, so those are
	# /etc/ssl/cert.pem and /etc/ssl/certs/<hash>.0, and until now the
	# image had neither -- every certificate on it was unreachable by the
	# default path.  HexChat is where that surfaced, as
	#
	#   Connection failed (Unable to get local issuer certificate.? (20))
	#
	# but nothing using the defaults could have verified anything.
	#
	# A relative symlink, which is what a distribution ships, rather than a
	# second copy of 200KB that could drift from the first.
	ln -sfn certs/ca-certificates.crt $(EXT4_STAGING)/etc/ssl/cert.pem
	# Signature file selects this device as the OS root; sample text file
	echo "THIS IS A DEVICE STORING LIKEOS" > $(EXT4_STAGING)/LIKEOS.SIG
	echo "Hello from USB mass storage" > $(EXT4_STAGING)/HELLO.TXT
	# The installer's tools, which both systems have (user/bin/installer/installer.mk).
	$(INSTALLER_STAGE_COMMON)
	# The package manager, and the programs that are packages, installed
	# with it (packages/packages.mk).
	$(PACKAGES_STAGE)
	# The icons appear in modification-time order, oldest first: PCManFM's
	# desktop defaults to sorting by mtime (desktop_sort_by, app-config.c),
	# not by name.  cp gives every file the same timestamp, so the tie broke
	# on name and the order was alphabetical -- which put a newly added
	# Calculator at the very top.  Stamping them one second apart in the
	# order below is what actually decides the layout, so it is written here
	# rather than left to fall out of the filenames.  The two that do the
	# same job are kept together and the preferred one first: Terminal
	# before Xterm.  Here, because most of them came with the packages.
	i=0; for f in explorer xfce4-terminal xterm mousepad chromium \
	              hexchat claws-mail mediaplayer imageviewer galculator; do \
		for d in $(EXT4_STAGING)/etc/skel/Desktop \
		         $(EXT4_STAGING)/root/Desktop; do \
			[ -f "$$d/$$f.desktop" ] && \
				touch -d "2026-01-01 00:00:$$i UTC" \
				      "$$d/$$f.desktop"; \
		done; \
		i=$$((i+1)); \
	done; true
	# No umask leftovers (0775/0664) in either system: see STAGING_MODE_FIX.
	$(call STAGING_MODE_FIX,$(EXT4_STAGING))
	# Every program and library can be placed at a random address and has its
	# protections (position independent, RELRO, no executable stack, ...); an
	# image with one that does not is not made.  The kernel is exempt.
	$(CHECK_IMAGE_ELF)
	# The installed system's tree ($(ROOTFS_STAGING), packed into
	# likeos-rootfs.tar.zst), copied off this one before anything of the
	# live medium alone goes into it.
	$(INSTALLER_STAGE_SPLIT)
	touch $@

# The live medium.  Adds to $(EXT4_STAGING) in place what only the live
# medium has, and runs again without a new staging when only one of those
# files changed: every step gives the same result when repeated.
$(GPT_DISK): $(EXT4_STAGING_STAMP) $(ADD_USER_STAMP) \
	$(if $(strip $(ADD_USER)),$(HOST_CRYPT)) | $(BUILD_DIR)
	# The live medium's fstab, the installer, its session,
	# /install/likeos-rootfs.tar.zst (user/bin/installer/installer.mk).
	$(INSTALLER_STAGE_LIVE)
	$(CHECK_IMAGE_ELF)
	# make ADD_USER=<name>: the account adduser would make (see ADD_USER
	# above), after everything else has gone into /etc/skel.  Its files
	# are given to the account inside the fakeroot that builds the file
	# system, below.  The live medium's alone: an installed system gets
	# the accounts the installer makes.  Made once per staging.
	@set -e; \
	if [ -n "$(strip $(ADD_USER))" ] && \
	   ! cut -d: -f1 $(EXT4_STAGING)/etc/passwd | grep -qx '$(strip $(ADD_USER))'; then \
	  st=$(EXT4_STAGING); user="$(strip $(ADD_USER))"; \
	  uid=1000; \
	  while cut -d: -f3 $$st/etc/passwd | grep -qx $$uid; do uid=$$((uid + 1)); done; \
	  gid=$$uid; \
	  while cut -d: -f3 $$st/etc/group | grep -qx $$gid; do gid=$$((gid + 1)); done; \
	  hash=$$(printf '%s' '$(ADD_USER_PASSWORD)' | $(HOST_CRYPT)); \
	  case "$$hash" in '$$y$$'*) ;; *) echo "ADD_USER: hashing the password failed" >&2; exit 1;; esac; \
	  echo "$$user:x:$$gid:" >> $$st/etc/group; \
	  echo "$$user:x:$$uid:$$gid::/home/$$user:/bin/bash" >> $$st/etc/passwd; \
	  echo "$$user:$$hash:$$(( $$(date +%s) / 86400 )):0:99999:7:::" >> $$st/etc/shadow; \
	  mkdir -p $$st/home/$$user; chmod 0755 $$st/home/$$user; \
	  ( cd $$st/etc/skel && find . -mindepth 1 -type d ) | while read -r d; do \
	    mkdir -p "$$st/home/$$user/$$d"; \
	    chmod --reference="$$st/etc/skel/$$d" "$$st/home/$$user/$$d"; \
	  done; \
	  ( cd $$st/etc/skel && find . -type f ) | while read -r f; do \
	    cp -p "$$st/etc/skel/$$f" "$$st/home/$$user/$$f"; \
	  done; \
	  echo "ADD_USER: account $$user (uid $$uid, gid $$gid), password '$(ADD_USER_PASSWORD)'"; \
	fi
	# The live-only files and the ADD_USER home were copied under the build
	# user's umask as well.
	$(call STAGING_MODE_FIX,$(EXT4_STAGING))
	@set -e; \
	if [ -n "$(EXT4_MB)" ]; then ext4_mb=$(EXT4_MB); \
	else \
	  staged_kb=$$(du -sk $(EXT4_STAGING) | cut -f1); \
	  ext4_mb=$$(( staged_kb / 1024 * 3 / 2 + 32 )); \
	  if [ $$ext4_mb -lt 64 ]; then ext4_mb=64; fi; \
	fi; \
	echo "Building ext4 root: $${ext4_mb}M (staged $$(du -sh $(EXT4_STAGING) | cut -f1))"; \
	rm -f $(EXT4_ROOT_IMG); \
	feat="$(EXT4_MKFS_FEATURES)"; \
	: "resize=536870912 (4k blocks = 2TB) sizes the resize_inode so an offline"; \
	: "resize2fs can grow this small image to fill a large drive; the default"; \
	: "headroom (~1024x = ~64GB) is too small for >64GB drives and aborts with"; \
	: "an invalid-double-indirect-block error."; \
	owner=""; \
	if [ -n "$(strip $(ADD_USER))" ]; then \
	  owner=$$(awk -F: -v u="$(strip $(ADD_USER))" '$$1 == u { print $$3 ":" $$4 }' \
		   $(EXT4_STAGING)/etc/passwd); \
	fi; \
	: "The account's home is its own: chowned inside the same fakeroot"; \
	: "that builds the file system, which is what records the owner."; \
	fakeroot sh -c 'if [ -n "$$1" ]; then chown -R "$$1" "$$2"; fi; shift 2; exec mkfs.ext4 "$$@"' \
		sh "$$owner" "$(EXT4_STAGING)/home/$(strip $(ADD_USER))" \
		-F -q -b 4096 $${feat:+-O $$feat} -E root_owner=0:0,resize=536870912 \
		-d $(EXT4_STAGING) $(EXT4_ROOT_IMG) $${ext4_mb}M; \
	e2fsck -fn $(EXT4_ROOT_IMG) || true; \
	rm -f $(EXT4_ESP_IMG); \
	truncate -s $(ESP_MB)M $(EXT4_ESP_IMG); \
	$(MKFS_FAT) -F32 -n LIKEOSESP $(EXT4_ESP_IMG) >/dev/null; \
	MTOOLS_SKIP_CHECK=1 mmd -i $(EXT4_ESP_IMG) ::/EFI ::/EFI/BOOT; \
	MTOOLS_SKIP_CHECK=1 mcopy -i $(EXT4_ESP_IMG) $(BOOTLOADER_EFI) ::/EFI/BOOT/BOOTX64.EFI; \
	$(INSTALLER_ESP_EXTRA) \
	rm -f $(GPT_DISK); \
	truncate -s $$(( $(ESP_MB) + ext4_mb + 2 ))M $(GPT_DISK); \
	sgdisk -Z $(GPT_DISK) >/dev/null 2>&1; \
	sgdisk -a 2048 -n 1:2048:+$(ESP_MB)M -t 1:EF00 -c 1:"ESP"         $(GPT_DISK) >/dev/null; \
	sgdisk         -n 2:0:+$${ext4_mb}M  -t 2:4f68bce3-e8cd-4db1-96e7-fbcaf984b709 -c 2:"likeos-root" $(GPT_DISK) >/dev/null; \
	$(DD) if=$(EXT4_ESP_IMG)  of=$(GPT_DISK) bs=512 seek=2048 conv=sparse,notrunc status=none; \
	$(DD) if=$(EXT4_ROOT_IMG) of=$(GPT_DISK) bs=512 seek=$$(( 2048 + $(ESP_MB) * 2048 )) conv=sparse,notrunc status=none; \
	echo "ext4 GPT disk created: $(GPT_DISK)  (ESP=$(ESP_MB)M ext4=$${ext4_mb}M)"

# Write the single ext4 GPT USB disk to a real USB device (like Rufus, but the
# whole GPT layout — FAT ESP + ext4 root — is just dd'd straight over).
# Usage: make usb-write USB_DEVICE=/dev/sdX
usb-write: $(GPT_DISK)
	@if [ -z "$(USB_DEVICE)" ]; then \
		echo "Error: USB_DEVICE not specified. Usage: make usb-write USB_DEVICE=/dev/sdX"; \
		echo "Available devices:"; \
		lsblk -d -o NAME,SIZE,TYPE | grep disk; \
		exit 1; \
	fi
	@echo "WARNING: This will completely erase $(USB_DEVICE) and write the ext4 GPT disk image!"
	@echo "Press Enter to continue or Ctrl+C to cancel..."
	@read confirm
	@echo "Unmounting any mounted partitions on $(USB_DEVICE)..."
	-sudo umount $(USB_DEVICE)* 2>/dev/null || true
	@echo "Writing $(GPT_DISK) to $(USB_DEVICE) (this may take a while)..."
	sudo dd if=$(GPT_DISK) of=$(USB_DEVICE) bs=4M conv=fsync status=progress
	sudo sync
	@# The image is small (auto-sized to the build).  Grow the ext4 root partition
	@# and filesystem to fill the WHOLE target drive, so the running system has the
	@# drive's full capacity (and contiguous free space -> fast writes), not ~64MB.
	@echo "Growing the ext4 root partition + filesystem to fill $(USB_DEVICE)..."
	@PART=$$(case "$(USB_DEVICE)" in *[0-9]) echo "$(USB_DEVICE)p2";; *) echo "$(USB_DEVICE)2";; esac); \
	 sudo umount $$PART 2>/dev/null || true; \
	 START=$$(sudo sgdisk -i 2 $(USB_DEVICE) | awk '/First sector/{print $$3}'); \
	 if [ -z "$$START" ]; then echo "ERROR: could not read partition 2 start; skipping grow"; else \
	   sudo sgdisk -e $(USB_DEVICE) >/dev/null; \
	   sudo sgdisk -d 2 $(USB_DEVICE) >/dev/null; \
	   sudo sgdisk -a 1 -n 2:$$START:0 -t 2:4f68bce3-e8cd-4db1-96e7-fbcaf984b709 -c 2:"likeos-root" $(USB_DEVICE) >/dev/null; \
	   DISKSZ=$$(sudo blockdev --getsize64 $(USB_DEVICE)); ok=0; PSZ=0; \
	   for n in 1 2 3 4 5 6; do \
	     sudo partprobe $(USB_DEVICE) 2>/dev/null || true; \
	     sudo blockdev --rereadpt $(USB_DEVICE) 2>/dev/null || true; \
	     sudo partx -u $(USB_DEVICE) 2>/dev/null || true; \
	     command -v udevadm >/dev/null 2>&1 && sudo udevadm settle 2>/dev/null || true; \
	     sleep 1; \
	     PSZ=$$(sudo blockdev --getsize64 $$PART 2>/dev/null || echo 0); \
	     if [ "$$PSZ" -gt $$((DISKSZ/2)) ]; then ok=1; break; fi; \
	   done; \
	   if [ "$$ok" != 1 ]; then \
	     echo "WARNING: the kernel did not re-read the new size of $$PART (still $$PSZ bytes)."; \
	     echo "         Unplug + replug the USB, then run:  sudo e2fsck -fy $$PART && sudo resize2fs $$PART"; \
	   else \
	     sudo e2fsck -fy $$PART || true; \
	     if sudo resize2fs $$PART; then \
	       sudo sync; \
	       echo "Grown: $$PART now fills the drive ($$(sudo blockdev --getsize64 $(USB_DEVICE) | awk '{printf "%.1f GiB", $$1/1073741824}'))."; \
	     else \
	       echo "ERROR: resize2fs failed — the filesystem was NOT grown."; \
	       echo "       Repair, then retry:  sudo e2fsck -fy $$PART && sudo resize2fs $$PART"; \
	     fi; \
	   fi; \
	 fi
	@echo "UEFI bootable USB drive created successfully on $(USB_DEVICE)"
	@echo "The USB drive boots on UEFI systems: ESP bootloader -> ext4 /boot/kernel.elf."

# Clean build files
ifneq ($(PACKAGES_ONLY),clean)
clean:
	@# Everything in build/ EXCEPT the X.Org sysroot.
	@#
	@# build/xorg-sysroot is the X port's build state, not one of our
	@# outputs -- it is where the 51 packages install to, and it is the
	@# counterpart of the object files that `clean` leaves alone inside
	@# ports/openssh-10.4p1 and the others.  Deleting it here while
	@# ports/xorg/.stamps survived meant build.sh skipped every package as
	@# "already done" and never recreated it, so `make clean && make`
	@# produced an image with no X server at all.
	@#
	@# `make distclean` removes it, through ports/xorg/clean.sh.
	@if [ -d $(BUILD_DIR) ]; then \
		find $(BUILD_DIR) -mindepth 1 -maxdepth 1 \
			! -name xorg-sysroot -exec rm -rf {} + ; \
	fi
	$(MAKE) -C user/lib/libc clean
	$(MAKE) -C user/lib/rtld clean
	$(MAKE) -C user/lib/testlib clean
	$(MAKE) -C user/lib/libcrypt clean
	$(MAKE) -C user/lib/libpam clean
	$(MAKE) -C user/lib/libaudio clean
	$(MAKE) -C user/lib/libudev clean
	$(MAKE) -C user/sbin/audiod clean
	$(MAKE) -C user/sbin/devd clean
	$(MAKE) -C user/lib/libnetmgr clean
	$(MAKE) -C user/lib/liblikepkg/client clean
	$(MAKE) -C user/sbin/netmgrd clean
	$(MAKE) -C user/sbin/likeos-input-devices clean
	$(MAKE) -C user/sbin/likeos-dm clean
	$(MAKE) -C $(USER_DIR) clean
	@# The package manager.  The packages stay (packages/packages.mk).
	$(PACKAGES_CLEAN)
	@# The shell's meson build directories (SHELL_MESON_PROGS).
	rm -rf $(addsuffix /.likeos-build,$(addprefix $(SHELL_MESON_DIR)/,$(SHELL_MESON_PROGS)))
endif

distclean: clean
	@# The LLVM math objects, which `clean' keeps -- see user/lib/libc/Makefile.
	$(MAKE) -C user/lib/libc distclean
	$(MAKE) -C ports/lib/ncurses-likeos clean
	$(MAKE) -C ports/lib/libevent-2.1.12 -f Makefile.likeos clean
	$(MAKE) -C ports/lib/zlib-1.3.1 -f Makefile.likeos clean
	$(MAKE) -C ports/lib/nghttp2-1.65.0 -f Makefile.likeos clean
	$(MAKE) -C ports/nano-8.3 -f Makefile.likeos clean
	$(MAKE) -C ports/bash-5.2.37 -f Makefile.likeos distclean
	$(MAKE) -C ports/tmux-3.6a -f Makefile.likeos clean
	$(MAKE) -C ports/kbd-2.10.0 -f Makefile.likeos clean
	$(MAKE) -C ports/hdparm-9.65 -f Makefile.likeos distclean
	$(MAKE) -C ports/smartmontools-7.5 -f Makefile.likeos distclean
	$(MAKE) -C ports/util-linux-2.42.4 -f Makefile.likeos distclean
	$(MAKE) -C ports/libnvme-1.16.2 -f Makefile.likeos distclean
	$(MAKE) -C ports/nvme-cli-2.16 -f Makefile.likeos distclean
	$(MAKE) -C ports/e2fsprogs-1.47.4 -f Makefile.likeos distclean
	$(MAKE) -C ports/lvm2-2.03.44 -f Makefile.likeos distclean
	$(MAKE) -C ports/dosfstools-4.2 -f Makefile.likeos distclean
	$(MAKE) -C ports/exfatprogs-1.4.5 -f Makefile.likeos distclean
	$(MAKE) -C ports/ntfs-3g-2026.9.28 -f Makefile.likeos distclean
	$(MAKE) -C ports/libnl-3.12.0 -f Makefile.likeos distclean
	$(MAKE) -C ports/hostap-2.12 -f Makefile.likeos distclean
	$(MAKE) -C ports/iw-6.17 -f Makefile.likeos distclean
	$(MAKE) -C ports/netcat-OpenBSD -f Makefile.likeos clean
	$(MAKE) -C ports/openssl-3.5.6 -f Makefile.likeos clean
	$(MAKE) -C ports/curl-8.14.1 -f Makefile.likeos clean
	$(MAKE) -C ports/openssh-10.4p1 -f Makefile.likeos distclean
	rm -rf $(BUILD_DIR)/openssh
	# gdb: distclean, not clean.  Its src/ is an unpacked, patched tarball and
	# its build/ is a separate out-of-tree configure -- 940M between them, none
	# of it tracked, all of it reproducible from the tarball and patches/ that
	# stay.  The port's own `clean' only runs the configure-generated clean,
	# which would leave both trees in place.
	$(MAKE) -C ports/gdb-17.2 -f Makefile.likeos distclean
	# X.Org: the source trees are unpacked tarballs rather than checked-in
	# sources, so cleaning deletes them.  The tarballs themselves are kept --
	# they ARE this port's sources, and re-downloading forty-seven of them
	# would make `make distclean && make` need a network connection.
	# ports/xorg/clean.sh -a removes those too.
	ports/xorg/clean.sh
	# The packages that are on the image.  The others stay.
	$(PACKAGES_DISTCLEAN)

# Regenerate res/man/bash.1 from the port's troff source.  man(1) reads
# PRE-FORMATTED (catman) text, not troff, so the upstream doc/bash.1 has to be
# rendered to 78-column plain text first.  Deliberately NOT part of the normal
# build: the rendered page is checked in, and groff is not a build dependency.
.PHONY: bash-manpage
bash-manpage:
	GROFF_NO_SGR=1 groff -t -e -mandoc -Tascii -rLL=78n -rLT=78n \
		ports/bash-5.2.37/doc/bash.1 | col -bx > res/man/bash.1
	@echo "res/man/bash.1 regenerated ($$(wc -l < res/man/bash.1) lines)"

# gdb's manual comes from its own source tree, like every other ported
# program's.  Man 1 only: the debugger's full manual is Texinfo, which nothing
# on the image can read, and this system's manual is a flat directory of
# preformatted pages.  Requires ./unpack.sh in the port first.
.PHONY: gdb-manpage
gdb-manpage:
	GROFF_NO_SGR=1 groff -t -e -mandoc -Tascii -rLL=78n -rLT=78n \
		ports/gdb-17.2/src/gdb/doc/gdb.1 | col -bx > res/man/gdb.1
	@echo "res/man/gdb.1 regenerated ($$(wc -l < res/man/gdb.1) lines)"
	GROFF_NO_SGR=1 groff -t -e -mandoc -Tascii -rLL=78n -rLT=78n \
		ports/gdb-17.2/src/gdb/doc/gdbserver.1 | col -bx \
		> res/man/gdbserver.1
	@echo "res/man/gdbserver.1 regenerated ($$(wc -l < res/man/gdbserver.1) lines)"

# Regenerate the OpenSSH catman pages in res/man from the port's mdoc sources.
# Like bash-manpage this is a maintenance target, not part of the build: the
# rendered pages are checked in and groff is not a build dependency.  Every
# page is stored as NAME.1 because LikeOS keeps a single flat man1 catman dir.
# The footer of an mdoc page names an operating system.  Pages that leave .Os
# empty get groff's compiled-in default, which is the identity of whatever
# machine rendered them -- so pages built here came out stamped with the build
# host's distribution rather than this system's name.  That default is not
# settable per run (mdoc overwrites a pre-set string when its macros load), so
# it is detected once and rewritten in the output.  The replacement is padded to
# the original width to keep the footer's column alignment.
MANPAGE_HOST_OS = $(shell printf '.Dd x\n.Dt T 1\n.Os\n' \
	| GROFF_NO_SGR=1 groff -Tascii -mandoc 2>/dev/null | tail -1 | awk '{print $$1}')
MANPAGE_FIXUP = awk -v old="$(MANPAGE_HOST_OS)" -v new=LikeOS \
	'BEGIN { if (old == "") old = "\001" ; n = length(old); \
	         while (length(new) < n) new = new " "; new = substr(new, 1, n) } \
	 { if (index($$0, old) == 1) sub(/^[^ ]*/, new); print }'

.PHONY: openssh-manpages
openssh-manpages:
	@for m in ssh.1 scp.1 sftp.1 ssh-keygen.1 ssh-add.1 ssh-agent.1 \
		 ssh-keyscan.1 sshd.8 sftp-server.8 ssh-keysign.8 ssh-sk-helper.8 \
		 ssh-pkcs11-helper.8 ssh_config.5 sshd_config.5 moduli.5; do \
		base=$$(echo $$m | sed 's/\.[0-9]$$//'); \
		GROFF_NO_SGR=1 groff -Tascii -mandoc ports/openssh-10.4p1/$$m \
			| col -bx | $(MANPAGE_FIXUP) > res/man/$$base.1; \
		echo "  res/man/$$base.1 ($$(wc -l < res/man/$$base.1) lines)"; \
	done

# Render the exFAT and NTFS tools' manual pages (exfatprogs, ntfsprogs) into
# res/man, from the ports' own troff sources.  A maintenance target like
# openssh-manpages: the rendered pages are checked in, groff is not a build
# dependency.  Requires ./unpack.sh in both ports first.  The ntfsprogs
# pages are templates (*.8.in) that carry the release version; mkfs.ntfs.1
# is the page of the name mkntfs is also installed under.
EXFATPROGS_MANPAGES = mkfs.exfat fsck.exfat exfatlabel tune.exfat
NTFSPROGS_MANPAGES = mkntfs ntfsfix ntfslabel ntfsinfo
.PHONY: fstools-manpages
fstools-manpages:
	@for p in $(EXFATPROGS_MANPAGES); do \
		GROFF_NO_SGR=1 groff -t -e -mandoc -Tascii -rLL=78n -rLT=78n \
			ports/exfatprogs-1.4.5/src/manpages/$$p.8 \
			| col -bx > res/man/$$p.1; \
		echo "  res/man/$$p.1 ($$(wc -l < res/man/$$p.1) lines)"; \
	done
	@for p in $(NTFSPROGS_MANPAGES); do \
		sed 's/@VERSION@/2026.9.28/g' \
			ports/ntfs-3g-2026.9.28/src/ntfsprogs/$$p.8.in \
			| GROFF_NO_SGR=1 groff -t -e -mandoc -Tascii -rLL=78n \
				-rLT=78n | col -bx > res/man/$$p.1; \
		echo "  res/man/$$p.1 ($$(wc -l < res/man/$$p.1) lines)"; \
	done
	cp res/man/mkntfs.1 res/man/mkfs.ntfs.1

# The naming rule, checked rather than remembered.
#
# This system does not name another operating system in its own code: the
# right words are "conventional Unix", "the reference driver", "POSIX", or
# the name of the thing itself.  The rule is easy to keep and easy to forget,
# and a slip is invisible in review because the sentence still reads well.
#
# So it is a target.  It looks at THIS tree's sources -- the kernel, the
# libc, the userland programs and the resources -- and not at the ports,
# whose sources are upstream's and whose patches quote upstream identifiers
# (a build target named "x86_64-linux-gcc", a `#ifdef __linux__' being
# extended) that cannot be spelled any other way.
#
# The exemptions in the grep are of the same kind: NAMES of things outside
# this system, where the word is an identifier rather than a description --
# the terminfo entry a terminal reports as TERM, the ELF OSABI constant, the
# console font format, and the PAM implementation whose ABI the libpam here
# matches.  Renaming any of those would name something that does not exist.
#
# Not wired into the build: a failing grep in the middle of an image build
# would be a poor way to learn this, and the check costs nothing to run.
NAMING_DIRS = kernel user res
# ...except the interface headers copied in verbatim.  The display manager's
# ioctl definitions (kernel/uapi/drm, user/lib/libc/include/drm) and
# the device's own SVGA3D headers are UPSTREAM FILES, kept byte-faithful so
# that a program built against them here and one built elsewhere agree about
# the interface; their copyright and licence lines are not this tree's prose
# to edit.
# acpica is likewise an upstream tree, imported whole: its per-platform
# headers are named after the systems they configure ACPICA for.
NAMING_SKIP_DIRS = drm uapi svga acpica
.PHONY: check-naming
check-naming:
	@bad=$$(grep -rniE '\blinux\b' $(NAMING_DIRS) \
		$(addprefix --exclude-dir=,$(NAMING_SKIP_DIRS)) \
		--include='*.c' --include='*.h' --include='*.S' \
		--include='*.asm' --include='*.lua' --include='*.sh' \
		--include='*.conf' 2>/dev/null \
		| grep -viE '__linux__|__gnu_linux__|-U ?linux|x86_64-linux|linux-gnu|TERM=linux|"linux"|GNU/Linux|Linux/i386|Linux-PAM' \
		|| true); \
	if [ -n "$$bad" ]; then \
		echo "$$bad"; \
		echo "check-naming: the sources above name another operating system."; \
		echo "  Say \"conventional Unix\", \"POSIX\", or the name of the thing."; \
		exit 1; \
	fi; \
	echo "check-naming: clean ($(NAMING_DIRS))"

# Render the X.Org manual pages, the same way openssh-manpages above does.
#
# Maintenance target, not part of the build: the rendered pages are checked in
# and groff is not a build dependency.  Sources are taken from the built
# sysroot rather than the source trees, because several are generated at build
# time from .man templates with paths substituted in -- rendering the template
# would ship a page full of unexpanded @variables@.
#
# ONLY section 1: programs someone can actually run.  Everything else is left
# out on purpose -- section 3 is 3631 pages of Xlib function reference (22 MB,
# for writing X clients, not for using this system), section 4 documents driver
# options and section 5 file formats.  This system's manual is a flat man1
# catman directory, and putting a file-format page in it produces entries like
# "Compose(5)" sitting among the commands.
#
# A few section-1 pages are skipped by name because their programs are build
# host tooling and are not staged onto the image; a manual page for a command
# that does not exist is worse than no page.  The libinput pages skipped
# are its Python tools (measure, analyze, replay, list-kernel-devices) and its
# test suite, none of which is staged (ports/xorg/stage.sh).
#
# Some packages install their page already gzipped, so the source is piped
# through zcat where needed rather than handed to groff by name.
#
# groff runs FROM the man root with a relative path, because some pages are a
# single .so line (an include of another page) resolved relative to the working
# directory.  A few spell it without the directory, so those get a second
# attempt from the page's own directory; between the two forms every page
# renders.
XORG_MAN_SKIP = bdftruncate ucs2any libevdev-tweak-device mouse-dpi-tool \
		touchpad-edge-detector koi8rxterm gtf \
		icu-config derb genbrk gencfu gencnval gendict genrb \
		makeconv pkgdata uconv icupkg gensprep icuexportdata \
		ffmpeg-all ffmpeg-bitstream-filters ffmpeg-codecs ffmpeg-filters \
		ffmpeg-formats ffmpeg-protocols ffmpeg-resampler ffmpeg-scaler \
		ffmpeg-utils ffprobe-all gst-stats-1.0 \
		jpgicc linkicc psicc tificc transicc metaflac out123 \
		libinput-analyze libinput-analyze-buttons \
		libinput-analyze-per-slot-delta libinput-analyze-recording \
		libinput-analyze-touch-down-state libinput-measure \
		libinput-measure-fuzz libinput-measure-touchpad-pressure \
		libinput-measure-touchpad-size libinput-measure-touchpad-tap \
		libinput-measure-touch-size libinput-list-kernel-devices \
		libinput-replay libinput-test

.PHONY: xorg-manpages
xorg-manpages:
	@set -e; \
	sysroot=$$(pwd)/$(BUILD_DIR)/xorg-sysroot; \
	if [ ! -d $$sysroot/usr/share/man ]; then \
		echo "no X.Org sysroot; run ports/xorg/build.sh first"; exit 1; \
	fi; \
	out=$$(cd res/man && pwd); \
	cd $$sysroot/usr/share/man; \
	n=0; \
	for m in $$(find man1 -type f \( -name '*.[0-9]' -o -name '*.[0-9].gz' \) \
			2>/dev/null | sort); do \
		base=$$(basename $$m); \
		base=$$(echo $$base | sed 's/\.gz$$//; s/\.[0-9]$$//'); \
		skip=0; \
		for x in $(XORG_MAN_SKIP); do \
			[ "$$base" = "$$x" ] && skip=1; \
		done; \
		[ $$skip = 1 ] && continue; \
		case $$m in \
		*.gz) cat="zcat" ;; \
		*)    cat="cat"  ;; \
		esac; \
		$$cat $$m 2>/dev/null | GROFF_NO_SGR=1 groff -Tascii -mandoc - \
			2>/dev/null | col -bx | $(MANPAGE_FIXUP) > $$out/$$base.1; \
		if [ ! -s $$out/$$base.1 ]; then \
			( cd $$(dirname $$m) && $$cat $$(basename $$m) \
				2>/dev/null | GROFF_NO_SGR=1 groff -Tascii \
				-mandoc - 2>/dev/null ) \
				| col -bx > $$out/$$base.1; \
		fi; \
		if [ -s $$out/$$base.1 ]; then \
			n=$$((n + 1)); \
		else \
			rm -f $$out/$$base.1; \
			echo "  SKIP $$base (rendered empty)"; \
		fi; \
	done; \
	echo "rendered $$n X.Org manual pages into res/man/"

# Render the manual pages of the GTK3 port, into the same catman directory.
#
# By SHIPPED BINARY rather than by what the sysroot contains, which is the
# opposite of xorg-manpages above and deliberate.  That target walks the
# sysroot's man1 and names the exceptions to skip; here the exceptions would be
# the rule -- building this stack leaves about fifty section 1 pages behind for
# the tiff, jpeg, pcre2, gettext and enchant command-line tools, none of which
# are staged.  A manual page for a command that does not exist is worse than no
# page, so the list below is exactly the programs that gtk3/stage.sh and the
# packages (packages/) install.
#
# Most of them have no page at all: fontconfig and GLib are built with their
# documentation off, since it needs a toolchain whose output nothing here
# reads.  claws-mail, pcmanfm, libfm-pref-apps, lxshortcut and mousepad render;
# the rest are listed so that adding one to the image adds its page without
# anyone having to remember.
#
# mousepad's page is the one that did not come from its own tarball -- upstream
# ships none -- so the port supplies it (ports/xorg/gtk3/man/mousepad.1) and
# the build driver installs it into the sysroot's man1.  From here it is
# indistinguishable from the others, which is the point.
#
# galculator, xfce4-terminal and hexchat each ship a page in their own tarball
# and render like the rest.  The programs staged BESIDE them do not appear
# here and cannot: the D-Bus tools and xfconf-query document themselves in
# DocBook XML, which needs xmlto to turn into troff, and this tree deliberately
# requires no documentation toolchain of the machine that builds it (every
# port above is configured --disable-docs for the same reason).  Their absence
# is a gap, not an oversight.
GTK3_MAN_PROGS = claws-mail pcmanfm mousepad libfm-pref-apps lxshortcut \
		 galculator xfce4-terminal hexchat \
		 sqlite3 \
		 gio gsettings gdbus gapplication \
		 fc-list fc-match fc-cache \
		 vainfo ffmpeg ffprobe

.PHONY: gtk3-manpages
gtk3-manpages:
	@set -e; \
	sysroot=$$(pwd)/$(BUILD_DIR)/xorg-sysroot; \
	if [ ! -d $$sysroot/usr/share/man/man1 ]; then \
		echo "no sysroot; run make ports-gtk3 first"; exit 1; \
	fi; \
	out=$$(cd res/man && pwd); \
	n=0; \
	for prog in $(GTK3_MAN_PROGS); do \
		src=""; \
		for cand in $$sysroot/usr/share/man/man1/$$prog.1 \
			    $$sysroot/usr/share/man/man1/$$prog.1.gz; do \
			[ -f $$cand ] && src=$$cand && break; \
		done; \
		[ -n "$$src" ] || continue; \
		case $$src in \
		*.gz) cat="zcat" ;; \
		*)    cat="cat"  ;; \
		esac; \
		$$cat $$src 2>/dev/null | GROFF_NO_SGR=1 groff -Tascii \
			-mandoc - 2>/dev/null | col -bx \
			| $(MANPAGE_FIXUP) > $$out/$$prog.1; \
		if [ -s $$out/$$prog.1 ]; then \
			n=$$((n + 1)); \
			echo "  res/man/$$prog.1 ($$(wc -l < $$out/$$prog.1) lines)"; \
		else \
			rm -f $$out/$$prog.1; \
			echo "  SKIP $$prog (rendered empty)"; \
		fi; \
	done; \
	echo "rendered $$n GTK3 manual pages into res/man/"

# Install dependencies (Ubuntu/Debian)
#
# The newest meson any package in the tree asks for: GLib's meson.build, which
# is well ahead of what Ubuntu 24.04 packages (1.3.2) -- hence the pip install
# in `deps` below.  Raise it when a package that needs more is added.
MESON_MIN_VERSION = 1.4.0

# The newest g++ any package in the tree asks for.  VTE 0.84 is C++23 and its
# meson.build asserts this exact version; nothing else here is anywhere near it.
GXX_MIN_VERSION = 12.1

deps:
	@echo "Installing build dependencies..."
	sudo apt update
	# gdisk -> sgdisk, e2fsprogs -> mkfs.ext4/e2fsck, fakeroot -> root-owned ext4 -d, dosfstools -> mkfs.fat (ESP).
	# Ubuntu names the package gnu-efi (no -dev); Debian uses gnu-efi-dev. Try both.
	sudo apt install -y gcc nasm mtools dosfstools e2fsprogs fakeroot gdisk || true
	sudo apt install -y gnu-efi-dev || sudo apt install -y gnu-efi
	# X.Org port build tooling.  meson/ninja are needed by the packages that
	# dropped autotools (pixman, libxkbcommon); libtool/gperf/xsltproc by the
	# autotools ones; xfonts-utils supplies bdftopcf and mkfontdir, which
	# render and index the bitmap fonts on the HOST at image-build time.
	# cmake is for ctwm, which is the one package here that uses neither
	# autotools nor meson.  groff/man-db render the manual pages
	# (maintenance target only, but the tools belong on the list).
	# shared-mime-info supplies update-mime-database, which the GTK3 port
	# runs on the BUILD host to turn the MIME database's XML into the binary
	# form every reader of it actually opens -- the file manager's icons,
	# descriptions and "open with" all come from it.  It is not a library
	# dependency and nothing links against it; the port needs the program.
	sudo apt install -y meson ninja-build libtool gperf xsltproc xfonts-utils \
		bison flex cmake groff python3-pip shared-mime-info || true
	# The package manager installs packages into the image with a build of
	# itself for this machine (packages/packages.mk).
	sudo apt install -y libsqlite3-dev libssl-dev zlib1g-dev || true
	# GIMP's build draws its pictures from SVG files with librsvg, by a
	# script; unsquashfs is for gimp/update.sh (ports/xorg/packages).
	sudo apt install -y python3-gi gir1.2-rsvg-2.0 squashfs-tools || true
	# zstd unpacks the Intel graphics firmware blobs, which the vendor
	# firmware package stores compressed, at image-build time.
	sudo apt install -y zstd || true
	# Mesa's Intel driver (iris) compiles its helper kernels at build
	# time with mesa_clc and vtn_bindgen2, two programs the port builds
	# natively (ports/xorg/build.sh, meson_host_opts mesa) against the
	# HOST's LLVM and clang, with libclc and the SPIR-V tools.  Without
	# these the port builds Mesa without iris and says so.
	# The libclc RUNTIME (the .bc/.spv libraries under /usr/lib/clc) is a
	# separate package from its -dev headers and the -dev does not pull it
	# in; mesa_clc links the OpenCL builtins from it, so it is named here.
	# The versioned names first: a release that ships only llvm-NN-dev
	# has no unversioned llvm-dev/clang metapackages.
	#
	# Three tiers, newest first, and the middle one is not optional.
	# Mesa's CLC needs LLVM >= 15 AND an LLVMSPIRVLib of the SAME major
	# version.  Ubuntu 22.04 has no -18 packages, so the first line fails
	# there -- and its UNVERSIONED names are the trap: llvm-dev is 14,
	# libllvmspirvlib-dev is 13 and libclc-dev a 2019 snapshot, all of which
	# install happily and none of which Mesa can use.  The -15 set is the
	# newest 22.04 carries with a matching LLVMSPIRVLib (15.0.0), so it is
	# named explicitly, ahead of the unversioned fallback.
	sudo apt install -y llvm-18-dev clang-18 libclang-18-dev libclang-cpp18-dev \
		libclc-18 libclc-18-dev spirv-tools libllvmspirvlib-18-dev \
		python3-mako python3-yaml || \
	sudo apt install -y llvm-15-dev clang-15 libclang-15-dev libclang-cpp15-dev \
		libclc-15 libclc-15-dev spirv-tools libllvmspirvlib-15-dev \
		python3-mako python3-yaml || \
	sudo apt install -y llvm-dev clang libclang-dev libclc-dev spirv-tools \
		libllvmspirvlib-dev python3-mako python3-yaml || true
	# GTK3 port build tooling.  g++ builds the target's libstdc++ and the two
	# C++ packages above it (HarfBuzz, Enchant); gettext supplies the HOST's
	# msgfmt, which every package with translations runs at build time;
	# docbook-xsl is the stylesheet set xsltproc needs to turn GLib's and
	# GTK's manual-page sources into troff -- without it those packages
	# configure with man pages silently off.
	sudo apt install -y g++ gettext docbook-xsl docbook-xml itstool || true
	# WebKitGTK's build tooling: JavaScriptCore's code generators are ruby
	# programs (the offline assembler that produces the interpreter is
	# one), and cmake+ninja drive the tree.  Both cmake and ninja are on
	# the lists above; ruby is only needed from the WebKit port on.
	sudo apt install -y ruby || true
	# ...and g++ has to be a NEW ENOUGH one, which is a second requirement
	# hiding inside the first.  VTE is C++23, and its meson.build checks the
	# compiler's version rather than trusting -std=gnu++23 to be accepted:
	#
	#     meson.build:179:2: ERROR: Assert failed: needs g++ >= 12.1 for
	#     gnu++23 support
	#
	# Ubuntu 22.04's default g++ is 11.4, so that one package stops a GTK3
	# port whose other 45 packages build -- a property of the build machine,
	# not of the port, exactly like the meson version below.
	#
	# jammy carries g++-12 in universe beside the default compiler.
	# Installing it changes nothing about what `g++' means on this machine,
	# and nothing else needs to be told: ports/xorg/toolchain/likeos-c++ is
	# the single door every C++ compile for the target goes through, and it
	# picks the newest versioned g++ it can find whenever the default is too
	# old.  (LIKEOS_CXX=... overrides that, for a compiler installed
	# somewhere apt did not put it.)
	@have=$$(g++ -dumpfullversion -dumpversion 2>/dev/null | head -1); \
	need=$(GXX_MIN_VERSION); \
	if [ -n "$$have" ] && \
	   [ "$$(printf '%s\n%s\n' "$$need" "$$have" | sort -V | head -1)" = "$$need" ]; then \
		echo "g++ $$have is new enough (need >= $$need)"; \
	else \
		echo "g++ $${have:-(none)} is older than $$need -- installing a versioned g++ beside it"; \
		got=0; \
		for v in 15 14 13 12; do \
			if command -v g++-$$v >/dev/null 2>&1 && \
			   [ "$$(printf '%s\n%s\n' "$$need" "$$(g++-$$v -dumpfullversion -dumpversion)" | sort -V | head -1)" = "$$need" ]; then \
				got=$$v; break; \
			fi; \
		done; \
		if [ "$$got" = 0 ]; then \
			for v in 15 14 13 12; do \
				apt-cache show g++-$$v >/dev/null 2>&1 || continue; \
				if sudo apt install -y g++-$$v; then got=$$v; break; fi; \
			done; \
		fi; \
		if [ "$$got" = 0 ]; then \
			echo "WARNING: no g++ >= $$need available; the GTK3 port's vte package will not configure"; \
		else \
			echo "  using g++-$$got for the port's C++ (through toolchain/likeos-c++)"; \
		fi; \
	fi
	# The apt meson is not always new enough.  GLib's meson.build asks for
	# >= 1.4.0 and Ubuntu 24.04 ships 1.3.2, so the port stops there with
	#
	#     meson.build:1:0: ERROR: Meson version is 1.3.2 but project requires >= 1.4.0
	#
	# which is a property of the build machine, not of the port -- the same
	# tree builds on a newer distro.  meson is a Python program and upstream
	# publishes it on PyPI, so pip supplies a current one where apt cannot.
	#
	# Into a virtual environment belonging to the PORT, not system-wide.
	# `sudo pip3 install` is refused outright on Debian and Ubuntu from 24.04
	# (PEP 668, "externally-managed-environment"): the system Python belongs
	# to the distribution, and overriding that with --break-system-packages
	# risks the package manager's own Python tools for the sake of one build
	# dependency.  A venv under ports/xorg/.hosttools needs no root, changes
	# nothing outside this tree, and sits exactly where the port's other
	# build-host programs already live -- so `git clean` takes it away with
	# everything else derived, and nothing is left behind on the machine.
	#
	# ports/xorg/build.sh puts that bin directory ahead of $$PATH when it
	# invokes meson, so the venv copy is found without anything else needing
	# to know it exists.
	@have=$$(PATH="$$(pwd)/ports/xorg/.hosttools/bin:$$PATH" meson --version 2>/dev/null || echo 0); \
	need=$(MESON_MIN_VERSION); \
	if [ "$$(printf '%s\n%s\n' "$$need" "$$have" | sort -V | head -1)" = "$$need" ]; then \
		echo "meson $$have is new enough (need >= $$need)"; \
	else \
		echo "meson $$have is older than $$need -- installing into the port's own venv"; \
		venv=ports/xorg/.hosttools/venv; \
		mkdir -p ports/xorg/.hosttools/bin; \
		python3 -m venv $$venv 2>/dev/null || { \
			echo "  python3 -m venv failed; install python3-venv:"; \
			echo "      sudo apt install -y python3-venv"; \
			exit 1; \
		}; \
		$$venv/bin/pip install --quiet --upgrade "meson>=$$need" || { \
			echo "WARNING: could not install meson >= $$need into $$venv"; \
			exit 1; \
		}; \
		ln -sfn ../venv/bin/meson ports/xorg/.hosttools/bin/meson; \
		echo "  meson $$($$venv/bin/meson --version) installed in $$venv"; \
	fi
	# Same shape, for the same reason: xkeyboard-config's rules generator
	# imports StrEnum, which is in the standard library from Python 3.11.
	# Below that its meson.build requires the PyPI backport instead, and
	# stops with
	#
	#     rules/meson.build:159:19: ERROR: python3 is missing modules: strenum
	#
	# Installed through `python3 -m pip` rather than `pip3`, which on this
	# machine belongs to a different interpreter than the python3 on PATH --
	# so pip3 would report success while meson still could not import it.
	@ver=$$(python3 -c 'import sys; print("%d.%d" % sys.version_info[:2])'); \
	if [ "$$(printf '%s\n%s\n' 3.11 "$$ver" | sort -V | head -1)" = "3.11" ]; then \
		echo "python3 $$ver has StrEnum in the standard library"; \
	else \
		echo "python3 $$ver predates StrEnum -- installing the strenum backport"; \
		python3 -m pip install --user strenum || \
			echo "WARNING: no strenum; the xkeyboard-config port will not configure"; \
	fi

# Help target
help:
	@echo "LikeOS UEFI Build System"
	@echo "Available targets:"
	@echo "  all        - Build the live USB medium (build/likeos-ext4.img): the live system, the installer, the boot menu and /install/likeos-rootfs.tar.zst"
	@echo "  rootfs-tarball - Build only the installed system's image, build/likeos-rootfs.tar.zst (+ .sha256, .info), without the USB medium"
	@echo "  kernel     - Build kernel ELF only"
	@echo "  bootloader - Build UEFI bootloader only"
	@echo "  usb        - Build the live USB medium (alias for the default image)"
	@echo "  usb-write  - dd the ext4 GPT USB disk to a real device (requires USB_DEVICE=/dev/sdX)"
	@echo "  bash-manpage - Re-render res/man/bash.1 from the bash port's troff source (needs groff)"
	@echo "  clean      - Clean build files (ports and packages are preserved for fast incremental rebuild)"
	@echo "  distclean  - Clean everything including ports and the packages on the image, Chromium's build too (full rebuild next time); the other packages are preserved"
	@echo "  ports-chromium - Build Chromium if anything it is built from changed (clean keeps the build, distclean removes it)"
	@echo "  packages   - Build the missing packages that are not on the image (packages/NAME), one by one, and the repository index into $(PACKAGES_OUT), which is what gets uploaded; the image build makes the packages on the image"
	@echo "  packages clean - Remove the packages that are not on the image and what they were built from (downloads are preserved)"
	@echo "  deps       - Install build dependencies"
	@echo ""
	@echo "Environment/Options:"
	@echo "  EXT4_MB=N         - Force the ext4 root partition size in MB (default: auto-size to content)"
	@echo "  ESP_MB=N          - FAT EFI System Partition size in MB (default: 64)"
	@echo "  SCREEN_SIZE=large or unset - Real-hardware start resolution when none is saved in Display settings: sizes above 1920x1200, then 1920x1200 (fallback: 1920x1080, 1280x800, 1280x768, 1024x768); VMs start at 1280x800"
	@echo "  SCREEN_SIZE=medium - Real-hardware start resolution 1280x800 (fallback: 1280x768, 1024x768)"
	@echo "  MAX_SCREEN_SIZE=WxH - Ceiling on the size the machine starts in on its own, e.g. MAX_SCREEN_SIZE=1920x1080 picks 1920x1080 instead of 1920x1200; a saved Display setting is not held to it (default: no ceiling)"
	@echo "  ADD_USER=<name>     - The live medium ships an ordinary account <name> (password likeos), made as adduser makes one; not in likeos-rootfs.tar.zst (the installer makes the accounts)"
	@echo "  NO_DISKINSTALLER=1  - Faster live medium: do not pack likeos-rootfs.tar.zst and leave /install empty (the installer then has nothing to install), e.g. make usb-write NO_DISKINSTALLER=1 USB_DEVICE=/dev/sdX"
	@echo "  BUILD_PACKAGES=1    - Build again all packages on the image or, with 'make packages', all others, those from source; without it only missing ones are built (delete $(PACKAGES_OUT)/NAME.lpkg to build one again)"
	@echo "  ROOTFS_ZSTD_LEVEL=N - zstd level of likeos-rootfs.tar.zst (default: 19; lower packs faster, e.g. 3 for a quick test build)"
	@echo "  ROOTFS_ZSTD_THREADS=N - zstd threads for likeos-rootfs.tar.zst (default: 0 = one per CPU; the archive is the same for any count)"
	@echo "  SOURCE_DATE_EPOCH=N - Latest time stamp in likeos-rootfs.tar.zst and its build date (default: the time of the last commit)"
	@echo "  LIKEOS_VERSION=x.y.z - Override the version in the boot banner and uname (default: $(LIKEOS_VERSION))"
	@echo "  CRASH_VERBOSE=1   - Emit detailed userspace and kernel crash reports (registers, fault decode, page-table walk) in an otherwise stripped, non-poisoned production-like build."
	@echo "  DEBUG=1           - Full debug build: kernel memory poisoning, DWARF symbols, unstripped kernel, libc stack-smash detail, and the RIP byte dumps (implies CRASH_VERBOSE=1)."
	@echo "  NO_STRIP=1        - Keep the kernel symbol table (do not strip kernel.elf) so a crash trace can be resolved to function names with nm/objdump (implied by DEBUG=1)."
	@echo "  NO_STRIP_USER=1   - Keep symbol tables in USERSPACE programs and libraries, so gdb can resolve function names and set breakpoints by name rather than by address (implied by DEBUG=1).  gdb itself is always stripped: its own symbols cannot help it debug anything else and they cost 148M.  The unstripped binary stays at ports/gdb-17.2/build/gdb/gdb."
	@echo ""
	@echo "Subsystem Notes:"
	@echo "  PS/2: Optional; modern hardware may lack controller (fallback to USB HID planned)."
	@echo "  IOAPIC: Minimal; ACPI parsing not yet implemented (polarity for IRQ1 forced low)."
	@echo ""
	@echo "Example USB write: make usb-write USB_DEVICE=/dev/sdb"

# Individual targets
kernel: $(KERNEL_ELF)
bootloader: $(BOOTLOADER_EFI)
usb: $(GPT_DISK)

.PHONY: all clean distclean usb-write deps help kernel bootloader usb

# Installer: libgpt, backend, GTK3 frontend, CLI, release image (user/bin/installer/installer.mk).
include user/bin/installer/installer.mk

# Packages: the programs that likepkg manages, the package manager itself and
# what it needs on the image.
include packages/packages.mk

# Feed back the header dependencies recorded by -MMD (see DEPFLAGS above).
#
# `-include' rather than `include': the files do not exist before the first
# build of each object, and their absence is not an error.  The wildcards are
# evaluated when this line is read, which is exactly right -- a .d that does
# not exist yet belongs to an object that is going to be compiled anyway.
-include $(wildcard $(BUILD_DIR)/*.d)
-include $(wildcard $(BUILD_DIR)/acpica/*.d)
-include $(wildcard $(BUILD_DIR)/acpica/*/*.d)
-include $(wildcard $(BUILD_DIR)/fs/*/*.d)
-include $(shell find $(BUILD_DIR)/w -name '*.d' 2>/dev/null)
