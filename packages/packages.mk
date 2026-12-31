# Packages: the programs of LikeOS that can be removed, updated and
# installed again with likepkg.
#
# Included at the end of the top-level Makefile, after installer.mk, so every
# variable of both is visible here (BUILD_DIR, XORG_SYSROOT, EXT4_STAGING,
# ROOTFS_EPOCH, ...).
#
#   packages/NAME/recipe.json   what goes into a package (packages/README.md)
#   packages/out/CODENAME       the packages of this release with their index,
#                               pictures and source code: exactly what is
#                               uploaded, as the repository's directory of
#                               the same name
#
# The packages on the image from the start are part of the system's build:
# `make' builds them and `make distclean' removes them.  The others, which are
# only in the repository, are built by `make packages', one after the other,
# and removed by `make packages clean', and by nothing else.
#
# A package is built once.  Both build the ones that are missing and leave the
# rest alone, whatever changed in their sources: users get a new package when
# its version says so, not with every image.  `make clean' keeps them all.
# To build one again, delete its file; with BUILD_PACKAGES=1 `make' builds all
# of the image's again, from what their ports installed, and `make packages'
# all of the others, from their sources.
#
# They are signed with a key that is not in this tree; the first build makes
# it (host/lpkg-build.py keygen says where, and to keep a backup).
#
# Copyright (C) 2026 The LikeOS Project

PACKAGES_DIR = packages
PACKAGES_OUT = $(PACKAGES_DIR)/out/$(CODENAME)
PACKAGES_WORK = $(PACKAGES_DIR)/.work
PACKAGES_PUBKEY = res/etc/likeos/packages/keys/likeos.pub
PACKAGES_TOOL = python3 host/lpkg-build.py
# FileZilla, WordCraft, GridCraft, PdfCraft, DeckCraft, LightCraft, PhotoCraft,
# FilmCraft, SoundCraft, EffectCraft, VectorCraft, GIMP, LibreOffice, Thunderbird
# and what else only packages need: ports whose files never go into the image's
# own sysroot.
PACKAGES_PORTS_DIR = ports/xorg/packages

# On the image from the start.
PACKAGES_PREINSTALLED = chromium claws-mail hexchat mousepad galculator \
	xfce4-terminal openssh
# What those need: installed with them, by their dependencies.
PACKAGES_PREINSTALLED_LIBS = lib-gtk2 lib-gtksourceview4 lib-mousepad lib-vte \
	lib-xfce lib-startup-notification lib-etpan lib-nss
# Only in the repository, built from PACKAGES_PORTS_DIR.  EffectCraft is not
# offered for now: add effectcraft here to have it in the repository again.
PACKAGES_FROM_PORTS = filezilla lib-filezilla lib-fzssh lib-wxwidgets-3.2 \
	lib-argon2 wordcraft gridcraft pdfcraft deckcraft lightcraft \
	photocraft filmcraft soundcraft vectorcraft gimp libreoffice \
	thunderbird

PACKAGES_ON_IMAGE = $(PACKAGES_PREINSTALLED) $(PACKAGES_PREINSTALLED_LIBS)
PACKAGES = $(PACKAGES_ON_IMAGE) $(PACKAGES_FROM_PORTS)

# Manual pages in res/man that belong to them, left out of the system's.
PACKAGES_MAN1 = claws-mail.1 galculator.1 hexchat.1 mousepad.1 \
	xfce4-terminal.1 ssh.1 scp.1 sftp.1 ssh-keygen.1 ssh-add.1 \
	ssh-agent.1 ssh-keyscan.1 sshd.1 sftp-server.1 ssh-keysign.1 \
	ssh-sk-helper.1 ssh-pkcs11-helper.1 ssh_config.1 sshd_config.1 \
	moduli.1

packages_files = $(patsubst %,$(PACKAGES_OUT)/%.lpkg,$(1))
# Those of $(1) that this run builds.  Looked up when the makefile is read,
# like $(CHROMIUM_OUT)/chrome in the top-level Makefile.
packages_due = $(if $(BUILD_PACKAGES),$(1),$(foreach p,$(1),$(if \
	$(wildcard $(PACKAGES_OUT)/$(p).lpkg),,$(p))))

# The packages this run is about: the image's, with `make packages' the others,
# with both both, and any that is asked for by its file.
PACKAGES_WANTED := $(if $(PACKAGES_ONLY),,$(PACKAGES_ON_IMAGE)) \
	$(if $(filter packages,$(MAKECMDGOALS)),$(PACKAGES_FROM_PORTS)) \
	$(patsubst $(PACKAGES_OUT)/%.lpkg,%,$(filter \
		$(PACKAGES_OUT)/%.lpkg,$(MAKECMDGOALS)))
PACKAGES_DUE := $(call packages_due,$(PACKAGES_WANTED))

.PHONY: packages packages-ports packages-stale
ifeq ($(PACKAGES_ONLY),clean)
packages:
	@:
clean:
	$(PACKAGES_REPOSITORY_CLEAN)
else
packages: $(PACKAGES_OUT)/index.json.sig packages-stale
	@for p in $(PACKAGES_ON_IMAGE); do \
		[ -f $(PACKAGES_OUT)/$$p.lpkg ] || \
			echo "note: $$p is not in the index: it is on the image, and make builds it"; \
	done
endif

# The key packages are signed with, once.  If the tree has the public key and
# this machine has no private key, the tool says what to do.
$(PACKAGES_PUBKEY):
	$(PACKAGES_TOOL) keygen $@

# What a package is made from has to be there first, and only when it is made:
# otherwise every `make' would go through those builds, and a change in
# Chromium's tree would compile it for a day for a package that stays as it is.
# Order-only, so that newer sources alone rebuild nothing.
$(call packages_files,$(PACKAGES_DUE)): \
	| $(GTK3_SENTINEL) $(addprefix $(BUILD_DIR)/,$(ROOT_LIBS))
$(call packages_files,$(filter chromium,$(PACKAGES_DUE))): | $(CHROMIUM_STAMP)
$(call packages_files,$(filter openssh,$(PACKAGES_DUE))): \
	| $(BUILD_DIR)/openssh/bin/ssh
# The tool looks into every recipe to know which package has which library:
# none is made while the ports of some are being installed.
$(if $(filter $(PACKAGES_FROM_PORTS),$(PACKAGES_DUE)),$(call \
	packages_files,$(PACKAGES_DUE)): | packages-ports)
# `make packages' builds one by one, with -j too: each waits for the one before.
define packages_after
$(call packages_files,$(1)): | $(packages_before)
packages_before := $(call packages_files,$(1))
endef
packages_before :=
$(foreach p,$(filter $(PACKAGES_FROM_PORTS),$(PACKAGES_DUE)),$(eval \
	$(call packages_after,$(p))))

# WordCraft, GridCraft, PdfCraft, DeckCraft, LightCraft, PhotoCraft, FilmCraft,
# SoundCraft, EffectCraft, VectorCraft, the SVG library of GIMP and Thunderbird
# are compiled with the Rust compiler of Chromium's tree.
# Only a tree without one needs that port first: a Chromium that is merely
# older than its sources has it, and is not compiled for their sake.  When it is
# compiled for its own package, then before these and not beside them.
packages-ports: | $(GTK3_SENTINEL) $(if $(and $(wildcard \
	ports/xorg/chromium/chromium-*/third_party/rust-toolchain/bin/cargo),$(if \
	$(filter chromium,$(PACKAGES_DUE)),,yes)),,$(CHROMIUM_STAMP))
	$(if $(BUILD_PACKAGES),$(PACKAGES_PORTS_DIR)/clean.sh)
	$(PACKAGES_PORTS_DIR)/fetch.sh
	$(PACKAGES_PORTS_DIR)/unpack.sh
	$(PACKAGES_PORTS_DIR)/build.sh

# The system's libraries are the shared sysroot's and the ones in build/ (the C
# library, the loader, libz ...): the check that a package names everything
# it needs reads them.  A tree without Chromium gives an image without it.
$(if $(BUILD_PACKAGES),$(call packages_files,$(PACKAGES_WANTED)): FORCE)
$(call packages_files,$(PACKAGES)): | $(PACKAGES_PUBKEY)
	@if [ $(@F) = chromium.lpkg ] && [ ! -x $(CHROMIUM_OUT)/chrome ]; then \
		echo "Chromium is not built ($(CHROMIUM_OUT)): no package of it"; \
	else \
		echo "  PACKAGE $@"; \
		$(PACKAGES_TOOL) build $(PACKAGES_DIR)/$(basename $(@F)) \
			--out $(PACKAGES_OUT) --work $(PACKAGES_WORK) \
			--recipes $(PACKAGES_DIR) --public-key $(PACKAGES_PUBKEY) \
			--likeos-version $(LIKEOS_VERSION) \
			--system-libs $(XORG_SYSROOT)/usr/lib $(BUILD_DIR); \
	fi

# The index has every package that is there: the ones of this run and those of
# the other kind that were built before.
# The signature is written last, so it is what says that the index is done.
# Not with SOURCE_DATE_EPOCH: the serial number is the time, and an index with
# a smaller one than the last is refused by the systems that saw that.
$(PACKAGES_OUT)/index.json.sig: $(call packages_files,$(PACKAGES_WANTED)) \
		$(wildcard $(call packages_files,$(PACKAGES)))
	$(PACKAGES_TOOL) sources $(PACKAGES_OUT) --recipes $(PACKAGES_DIR)
	env -u SOURCE_DATE_EPOCH $(PACKAGES_TOOL) index $(PACKAGES_OUT) \
		--public-key $(PACKAGES_PUBKEY)

# Says which packages are older than what they are made from.  Only says it:
# whether a new package is due, with a new version, is for a person to decide.
packages_source_openssh = $(OPENSSH_DIR)/ssh
packages_source_chromium = $(CHROMIUM_STAMP)
packages_source_claws-mail = $(XORG_SYSROOT)/usr/bin/claws-mail
packages_source_hexchat = $(XORG_SYSROOT)/usr/bin/hexchat
packages_source_mousepad = $(XORG_SYSROOT)/usr/bin/mousepad
packages_source_galculator = $(XORG_SYSROOT)/usr/bin/galculator
packages_source_xfce4-terminal = $(XORG_SYSROOT)/usr/bin/xfce4-terminal
packages_source_filezilla = $(PACKAGES_PORTS_DIR)/.stamps/filezilla
packages_source_wordcraft = $(PACKAGES_PORTS_DIR)/.stamps/wordcraft
packages_source_gridcraft = $(PACKAGES_PORTS_DIR)/.stamps/gridcraft
packages_source_pdfcraft = $(PACKAGES_PORTS_DIR)/.stamps/pdfcraft
packages_source_deckcraft = $(PACKAGES_PORTS_DIR)/.stamps/deckcraft
packages_source_lightcraft = $(PACKAGES_PORTS_DIR)/.stamps/lightcraft
packages_source_photocraft = $(PACKAGES_PORTS_DIR)/.stamps/photocraft
packages_source_filmcraft = $(PACKAGES_PORTS_DIR)/.stamps/filmcraft
packages_source_soundcraft = $(PACKAGES_PORTS_DIR)/.stamps/soundcraft
packages_source_effectcraft = $(PACKAGES_PORTS_DIR)/.stamps/effectcraft
packages_source_vectorcraft = $(PACKAGES_PORTS_DIR)/.stamps/vectorcraft
packages_source_gimp = $(PACKAGES_PORTS_DIR)/.stamps/gimp
packages_source_libreoffice = $(PACKAGES_PORTS_DIR)/.stamps/libreoffice
packages_source_thunderbird = $(PACKAGES_PORTS_DIR)/.stamps/thunderbird
packages-stale: | $(PACKAGES_OUT)/index.json.sig
	@$(foreach p,$(PACKAGES),f=$(PACKAGES_OUT)/$(p).lpkg; \
	if [ -f $$f ] && [ -n "$$(find $(PACKAGES_DIR)/$(p) \
		$(packages_source_$(p)) -type f -newer $$f 2>/dev/null)" ]; then \
		echo "note: $(p) changed after $$f was built;" \
			"delete that file to build it again"; \
	fi;) true

# ---- the package manager -----------------------------------------------------
# The programs of the package manager by where they go: a program added here
# is built and staged.  It needs a rule for $(BUILD_DIR)/<name>, with
# userland-liblikepkg as a prerequisite when it links the engine.  The window
# program is one of the shell's (SHELL_MESON_PROGS).
LIKEPKG_BIN_PROGS = likepkg
LIKEPKG_SBIN_PROGS = likepkgd
LIKEPKG_LIBEXEC_PROGS =
LIKEPKG_PROGS = $(LIKEPKG_BIN_PROGS) $(LIKEPKG_SBIN_PROGS) \
	$(LIKEPKG_LIBEXEC_PROGS)

LIKEPKG_ENGINE_DIR = user/lib/liblikepkg
LIKEPKG_DIR = user/bin/likepkg
LIKEPKGD_DIR = user/sbin/likepkgd

# The engine and the command, linked with SQLite, OpenSSL, curl and zlib from
# the shared sysroot.  The copy changes only when the program does
# (INSTALLER_COPY_STRIPPED), so that running make again stages nothing anew.
.PHONY: userland-liblikepkg
userland-liblikepkg: userland-libc userland-rtld ports-openssl ports-zlib \
		ports-curl | $(GTK3_SENTINEL)
	$(MAKE) -C $(LIKEPKG_ENGINE_DIR)

$(BUILD_DIR)/likepkg: userland-liblikepkg userland-liblikepkg-client \
		| $(BUILD_DIR)
	$(MAKE) -C $(LIKEPKG_DIR)
	$(call INSTALLER_COPY_STRIPPED,$(LIKEPKG_DIR)/likepkg)

# The service that changes packages for users who are not root (started by
# init from inittab).
$(BUILD_DIR)/likepkgd: userland-liblikepkg userland-libpam userland-libcrypt \
		| $(BUILD_DIR)
	$(MAKE) -C $(LIKEPKGD_DIR)
	$(call INSTALLER_COPY_STRIPPED,$(LIKEPKGD_DIR)/likepkgd)

# The same command for this machine, which installs into the staging tree.
LIKEPKG_HOST_OUT = $(BUILD_DIR)/likepkg-host
LIKEPKG_HOST = $(LIKEPKG_HOST_OUT)/likepkg
.PHONY: likepkg-host
likepkg-host: | $(BUILD_DIR)
	$(MAKE) -C $(LIKEPKG_DIR) host HOST_OUT=$(abspath $(LIKEPKG_HOST_OUT))

# ---- tools it runs on the image ----------------------------------------------
# A package may bring settings schemas and file types; both are compiled into
# one database for the system, on the system.  glib-compile-schemas comes with
# the GLib port.  shared-mime-info is not built as a port (its data is all the
# image needed), so its one program is compiled here.
SHARED_MIME_INFO_DIR = ports/xorg/gtk3/shared-mime-info-$(shell awk \
	'$$2 == "shared-mime-info" { print $$3 }' ports/xorg/gtk3/packages.list 2>/dev/null)
UPDATE_MIME_SRC = $(SHARED_MIME_INFO_DIR)/src/update-mime-database.cpp

# The source is there when the port has been unpacked, hence no prerequisite.
$(BUILD_DIR)/update-mime-database: ports/xorg/gtk3/packages.list | $(GTK3_SENTINEL)
	mkdir -p $@-config
	printf '#define PACKAGE "shared-mime-info"\n#define VERSION "%s"\n#define HAVE_FDATASYNC 1\n' \
		'$(patsubst ports/xorg/gtk3/shared-mime-info-%,%,$(SHARED_MIME_INFO_DIR))' \
		> $@-config/config.h
	flags=$$(ports/xorg/toolchain/likeos-pkg-config --cflags --libs \
		glib-2.0 libxml-2.0) && \
	ports/xorg/toolchain/likeos-c++ -std=c++17 -O2 -I$@-config \
		-o $@ $(UPDATE_MIME_SRC) $$flags
	$(USER_STRIP) --strip-unneeded $@

# ---- the staging tree ----------------------------------------------------------
# After everything else is staged and before the tree is copied for the
# installed system: both systems start with the same packages installed.
# The schemas are compiled and the index of the desktop entries is written once
# more in there, now with the packages' own.
#
# SOURCE_DATE_EPOCH: the package database records when a package was installed,
# and likeos-rootfs.tar.zst has to be the same for the same sources.
define PACKAGES_STAGE
for b in $(LIKEPKG_BIN_PROGS); do install -m 0755 $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/bin/; done
for b in $(LIKEPKG_SBIN_PROGS); do install -m 0755 $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/sbin/; done
for b in $(LIKEPKG_LIBEXEC_PROGS); do install -m 0755 $(BUILD_DIR)/$$b $(EXT4_STAGING)/usr/libexec/; done
install -m 0755 $(BUILD_DIR)/update-mime-database $(EXT4_STAGING)/usr/bin/
install -m 0755 $(XORG_SYSROOT)/usr/bin/glib-compile-schemas $(EXT4_STAGING)/usr/bin/
$(USER_STRIP) --strip-debug $(EXT4_STAGING)/usr/bin/glib-compile-schemas
install -m 0755 res/etc/likeos-ssh-hostkeys $(EXT4_STAGING)/usr/libexec/likeos-ssh-hostkeys
install -m 0755 res/xorg/likeos-launch.sh $(EXT4_STAGING)/usr/libexec/likeos-launch
$(PACKAGES_TOOL) system $(BUILD_DIR)/packages-system.json --likeos-version $(LIKEOS_VERSION)
SOURCE_DATE_EPOCH=$(ROOTFS_EPOCH) host/stage-packages.sh -l $(LIKEPKG_HOST) \
	-c ports/xorg/.hosttools/bin/glib-compile-schemas -r $(PACKAGES_OUT) \
	-k $(PACKAGES_PUBKEY) -s $(BUILD_DIR)/packages-system.json \
	$(EXT4_STAGING) $(PACKAGES_PREINSTALLED)
endef

# A package that was built again is newer than the staging and has it done
# again.  The index is order-only: FileZilla is in it and not on the image.  So
# is OpenSSH's build, for the live medium's host keys: its target counts as
# new every time.
$(EXT4_STAGING_STAMP): \
	$(call packages_files,$(PACKAGES_ON_IMAGE)) \
	$(addprefix $(BUILD_DIR)/,$(LIKEPKG_PROGS) update-mime-database) \
	$(PACKAGES_DIR)/system-provides.json host/stage-packages.sh \
	res/etc/likeos/packages/repositories.conf \
	ports/xorg/packaged.sh \
	| $(PACKAGES_PUBKEY) $(PACKAGES_OUT)/index.json.sig packages-stale \
	likepkg-host $(BUILD_DIR)/openssh/bin/ssh

# ---- manual pages --------------------------------------------------------------
# A maintenance target like installer-manpages: the rendered pages are checked
# in, and groff is not needed to build the system.
.PHONY: likepkg-manpages
likepkg-manpages:
	GROFF_NO_SGR=1 groff -t -e -mandoc -Tascii -rLL=78n -rLT=78n \
		$(LIKEPKG_DIR)/man/likepkg.1 | col -bx > res/man/likepkg.1
	GROFF_NO_SGR=1 groff -t -e -mandoc -Tascii -rLL=78n -rLT=78n \
		$(LIKEPKG_DIR)/man/likepkg.conf.5 | col -bx > res/man5/likepkg.conf.5

# ---- cleaning ----------------------------------------------------------------
define PACKAGES_CLEAN
$(MAKE) -C $(LIKEPKG_ENGINE_DIR) clean
$(MAKE) -C $(LIKEPKG_DIR) clean
$(MAKE) -C $(LIKEPKGD_DIR) clean
endef

# Removes the packages $(1) of this release with their source code.  The
# signature goes with them, and the next build writes the index anew; the rest
# goes with the last package.
define packages_remove
rm -f $(call packages_files,$(1)) $(PACKAGES_OUT)/index.json.sig
rm -f $(foreach p,$(1),$(PACKAGES_OUT)/sources/$(p)-[0-9]*.tar)
ls $(PACKAGES_OUT)/*.lpkg > /dev/null 2>&1 || rm -rf $(PACKAGES_OUT)
rm -rf $(PACKAGES_WORK)
endef

# The image's packages.  Their ports are the system's, which `make distclean'
# has cleaned already, Chromium with them.
define PACKAGES_DISTCLEAN
$(call packages_remove,$(PACKAGES_ON_IMAGE))
endef

# `make packages clean': the others, and the trees of the ports only they need.
# The tarballs, the packages of other releases, the public key and, outside
# this tree, the signing key stay.
define PACKAGES_REPOSITORY_CLEAN
$(call packages_remove,$(PACKAGES_FROM_PORTS))
$(PACKAGES_PORTS_DIR)/clean.sh
endef
