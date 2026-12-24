# What the sysroot holds for programs that reach the image as packages.
#
# Chromium, Claws Mail, HexChat, Mousepad, Galculator and Xfce Terminal, and
# the libraries that only they use, are installed on the image as packages
# (packages/), so that they can be removed, updated and installed again.
# Their files must not be there a second time as part of the system: a file
# at a path a package wants is a conflict, and a library in /lib would be
# found before the package's.  stage.sh and gtk3/stage.sh, which read this
# file, leave out what is named here.
#
# A name belongs here when a recipe in packages/ takes the file, and only when
# nothing that stays on the image uses it (host/test-packages.sh checks both).
#
# Copyright (C) 2026 The LikeOS Project

# Shared libraries, without .so and what follows it.  libfmt has no package:
# VTE compiles the parts it uses in, and nothing loads the library.
packaged_libs='
	libgtk-x11-2.0 libgdk-x11-2.0 libgailutil
	libgtksourceview-4 libmousepad
	libvte-2.91 liblz4 libsimdutf libfmt
	libxfce4util libxfconf-0 libxfce4ui-2 libxfce4kbd-private-3
	libstartup-notification-1
	libetpan
'

# Desktop entries.
packaged_entries='
	claws-mail.desktop
	galculator.desktop
	io.github.Hexchat.desktop
	org.xfce.mousepad.desktop org.xfce.mousepad-settings.desktop
	xfce4-terminal.desktop xfce4-terminal-settings.desktop
'

# Icons, without the ending, in every theme and size.
packaged_icons='
	chromium chromium-browser likeos-chromium
	claws-mail galculator
	hexchat io.github.Hexchat
	mousepad org.xfce.mousepad
	org.xfce.terminal org.xfce.terminal-settings
	org.xfce.about xfce4-logo
'

# packaged_lib FILE: is this file of the sysroot's usr/lib in a package?
packaged_lib() {
	for packaged_l in $packaged_libs; do
		case "${1##*/}" in
		"$packaged_l".so | "$packaged_l".so.*) return 0 ;;
		esac
	done
	return 1
}

# remove_packaged_icons THEME-DIRECTORY
remove_packaged_icons() {
	for packaged_i in $packaged_icons; do
		rm -f "$1"/*/apps/"$packaged_i".png \
			"$1"/*/apps/"$packaged_i".svg
	done
}
