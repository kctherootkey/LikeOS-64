// LikeOS -- package programs: the packages of the stand-in service
// (pk-mock.c).  Names and texts are those of packages/*/recipe.json, sizes,
// dates and the newer versions are made up.
//
// Copyright (C) 2026 The LikeOS Project

static const MockSeed seeds[] = {
	{ .id = "org.likeos.chromium",
	  .name = "Chromium",
	  .version = "160.0.8201.44-1",
	  .installed = "159.0.8154.112-1", .previous = "",
	  .application = TRUE, .chosen = TRUE, .days = 40,
	  .size = 412600000, .download = 148200000,
	  .category = "Network", .license = "BSD-3-Clause",
	  .summary = "Browse the web",
	  .description =
		  "Chromium is the open source web browser Google Chrome "
		  "is made from.  It opens today's web sites, plays their "
		  "videos with the help of the graphics card, and keeps "
		  "tabs, bookmarks, history and passwords.\n\nExtensions add "
		  "to it, private windows leave no history, and it is the "
		  "program LikeOS opens links with.",
	  .homepage = "https://www.chromium.org/",
	  .desktop = "chromium.desktop", .icon = "chromium", .picture = "likeos-chromium",
	  .deps = "atk cairo dbus expat glib lib.nss libx11 pango" },
	{ .id = "org.likeos.claws-mail",
	  .name = "Claws Mail",
	  .version = "4.4.0-1",
	  .installed = "4.4.0-1", .previous = "",
	  .application = TRUE, .chosen = TRUE, .days = 40,
	  .size = 21900000, .download = 8100000,
	  .category = "Office", .license = "GPL-3.0-or-later",
	  .summary = "Read, write and sort your e-mail",
	  .description =
		  "Claws Mail is a mail program that stays quick with tens "
		  "of thousands of messages.  It works with several "
		  "accounts at once, over IMAP and POP3, and reads "
		  "newsgroups and news feeds as well.\n\nFilters sort "
		  "incoming mail into folders, templates and actions save "
		  "typing, the spelling is checked while you write, and "
		  "messages with pictures and formatting are shown the way "
		  "they were made.  Plugins against spam, for mailing "
		  "lists and for sieve filters on the server are included.",
	  .homepage = "https://www.claws-mail.org/",
	  .desktop = "claws-mail.desktop", .icon = "claws-mail", .picture = "claws-mail",
	  .deps = "cairo curl expat gdk-pixbuf glib gnutls gtk3 lib.etpan "
		  "lib.startup-notification libiconv libintl nettle pango" },
	{ .id = "org.likeos.hexchat",
	  .name = "HexChat",
	  .version = "2.17.0-1",
	  .installed = "2.16.2-1", .previous = "",
	  .application = TRUE, .chosen = TRUE, .days = 40,
	  .size = 4700000, .download = 1600000,
	  .category = "Network", .license = "GPL-2.0-or-later",
	  .summary = "Chat with other people on IRC",
	  .description =
		  "HexChat connects you to Internet Relay Chat, where "
		  "people meet in channels to talk, to get help and to "
		  "work together.  Many networks are set up already: "
		  "choose a nickname, pick one and join a channel.\n\nBe in "
		  "several networks and channels at once, talk to somebody "
		  "alone, send files, and be told when your name is "
		  "mentioned.  Connections can be encrypted.",
	  .homepage = "https://hexchat.github.io/",
	  .desktop = "io.github.Hexchat.desktop", .icon = "io.github.Hexchat", .picture = "hexchat",
	  .deps = "gdk-pixbuf glib lib.gtk2 libintl libx11 openssl pango" },
	{ .id = "org.likeos.mousepad",
	  .name = "Mousepad",
	  .version = "0.7.0-1",
	  .installed = "", .previous = "",
	  .application = TRUE, .chosen = FALSE, .days = 0,
	  .size = 1100000, .download = 400000,
	  .category = "Utilities", .license = "GPL-2.0-or-later",
	  .summary = "A simple and fast text editor",
	  .description =
		  "Mousepad opens at once and stays out of your way: "
		  "notes, lists, settings files and program code, each in "
		  "its own tab or window.\n\nIt colours the syntax of many "
		  "programming languages, finds and replaces with "
		  "patterns, shows line numbers, and brings back what was "
		  "open the last time if you want it to.",
	  .homepage = "https://docs.xfce.org/apps/mousepad/start",
	  .desktop = "org.xfce.mousepad.desktop", .icon = "org.xfce.mousepad", .picture = "mousepad",
	  .deps = "glib lib.mousepad libintl" },
	{ .id = "org.likeos.galculator",
	  .name = "Galculator",
	  .version = "2.1.4-1",
	  .installed = "2.1.4-1", .previous = "",
	  .application = TRUE, .chosen = TRUE, .days = 40,
	  .size = 1300000, .download = 500000,
	  .category = "Utilities", .license = "GPL-2.0-or-later",
	  .summary = "A calculator with scientific functions",
	  .description =
		  "Galculator adds up as simply as a pocket calculator and "
		  "turns into a scientific one when you need it: powers, "
		  "roots, logarithms, trigonometry, constants and "
		  "functions of your own.\n\nIt counts in decimal, "
		  "hexadecimal, octal and binary, understands reverse "
		  "Polish notation, and has a paper mode that keeps every "
		  "calculation in view.",
	  .homepage = "http://galculator.mnim.org/",
	  .desktop = "galculator.desktop", .icon = "galculator", .picture = "galculator",
	  .deps = "glib gtk3 libintl pango" },
	{ .id = "org.likeos.xfce4-terminal",
	  .name = "Xfce Terminal",
	  .version = "1.2.0-1",
	  .installed = "1.2.0-1", .previous = "1.1.5-1",
	  .application = TRUE, .chosen = TRUE, .days = 3,
	  .size = 2200000, .download = 700000,
	  .category = "System", .license = "GPL-2.0-or-later",
	  .summary = "A terminal window with tabs",
	  .description =
		  "Xfce Terminal is the window for the command line: "
		  "several shells in tabs, as much text to scroll back to "
		  "as you like, searching in it, and links that open with "
		  "a click.\n\nFonts, colours, keyboard shortcuts and the "
		  "tool bar are set in its preferences; the colours follow "
		  "the theme of the desktop until you choose your own.",
	  .homepage = "https://docs.xfce.org/apps/terminal/start",
	  .desktop = "xfce4-terminal.desktop", .icon = "org.xfce.terminal", .picture = "org.xfce.terminal",
	  .deps = "atk cairo gdk-pixbuf glib gtk3 lib.vte lib.xfce libx11 "
		  "pango pcre2" },
	{ .id = "org.likeos.openssh",
	  .name = "OpenSSH",
	  .version = "10.2p1-1",
	  .installed = "10.2p1-1", .previous = "",
	  .application = TRUE, .chosen = TRUE, .days = 40,
	  .size = 9800000, .download = 3400000,
	  .category = "Network", .license = "BSD-2-Clause AND BSD-3-Clause AND ISC AND MIT",
	  .summary = "Work on other computers over an encrypted connection",
	  .description =
		  "With ssh you log in to another computer and work on it "
		  "as if you sat in front of it; scp and sftp copy files "
		  "there and back.  Everything sent is encrypted, and both "
		  "sides prove who they are.  These programs run in a "
		  "terminal window.\n\nThe other direction works too: sshd "
		  "lets you log in to this computer from elsewhere.  It is "
		  "off until you enable it in /etc/inittab.",
	  .homepage = "https://www.openssh.com/",
	  .desktop = "", .icon = "", .picture = "openssh",
	  .deps = "openssl" },
	{ .id = "org.likeos.filezilla",
	  .name = "FileZilla",
	  .version = "3.72.1-1",
	  .installed = "", .previous = "",
	  .application = TRUE, .chosen = FALSE, .days = 0,
	  .size = 14600000, .download = 5300000,
	  .category = "Network", .license = "GPL-2.0-or-later",
	  .summary = "Transfer files with FTP and SFTP",
	  .description =
		  "FileZilla copies files to and from servers over FTP, "
		  "FTP with TLS, and SFTP.  Files on this computer and on "
		  "the server are shown side by side; transfers wait in a "
		  "queue, can be limited in speed, and go on where they "
		  "stopped when a connection was lost.\n\nThe site manager "
		  "keeps the servers you use often.  Bookmarks, filters, "
		  "folder comparison and synchronized browsing help with "
		  "large sites.\n\nThis software incorporates components "
		  "from fzssh, copyright (c) 2025-2026 Tim Kosse and "
		  "Business Follows Srl",
	  .homepage = "https://filezilla-project.org/",
	  .desktop = "filezilla.desktop", .icon = "filezilla", .picture = "filezilla",
	  .deps = "cairo dbus gdk-pixbuf glib gtk3 lib.filezilla lib.fzssh "
		  "lib.wxwidgets-3.2 libstdcxx sqlite" },
	{ .id = "org.likeos.lib.gtk2",
	  .name = "GTK 2",
	  .version = "2.24.33-1",
	  .installed = "2.24.33-1", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 40,
	  .size = 11200000, .download = 3900000,
	  .category = "Libraries", .license = "LGPL-2.0-or-later",
	  .summary = "Windows, menus and dialogs for older programs",
	  .description =
		  "The previous generation of the GTK toolkit, for "
		  "programs that have not moved to GTK 3.  LikeOS itself "
		  "does not need it.",
	  .homepage = "https://www.gtk.org/",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "atk cairo fontconfig gdk-pixbuf glib libintl libx11 "
		  "pango" },
	{ .id = "org.likeos.lib.gtksourceview4",
	  .name = "GtkSourceView 4",
	  .version = "4.8.4-1",
	  .installed = "", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 0,
	  .size = 4800000, .download = 1200000,
	  .category = "Libraries", .license = "LGPL-2.1-or-later",
	  .summary = "A text editing area with coloured syntax",
	  .description =
		  "The part of a text editor that shows and edits the "
		  "text: syntax colouring for many programming languages, "
		  "colour schemes, line numbers and searching.",
	  .homepage = "https://gitlab.gnome.org/GNOME/gtksourceview",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "atk cairo gdk-pixbuf glib gtk3 libintl libxml2 pango" },
	{ .id = "org.likeos.lib.mousepad",
	  .name = "Mousepad library",
	  .version = "0.7.0-1",
	  .installed = "", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 0,
	  .size = 1400000, .download = 500000,
	  .category = "Libraries", .license = "GPL-2.0-or-later",
	  .summary = "The editor that the program Mousepad starts",
	  .description =
		  "Mousepad keeps nearly all of itself in a library; its "
		  "program only starts it.  Nothing else uses this package.",
	  .homepage = "https://docs.xfce.org/apps/mousepad/start",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "glib gtk3 lib.gtksourceview4 libintl pango" },
	{ .id = "org.likeos.lib.vte",
	  .name = "VTE",
	  .version = "0.84.1-1",
	  .installed = "0.84.1-1", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 3,
	  .size = 3900000, .download = 1300000,
	  .category = "Libraries", .license = "LGPL-3.0-or-later AND GPL-3.0-or-later AND BSD-2-Clause "
		  "AND MIT",
	  .summary = "The screen of a terminal window",
	  .description =
		  "Understands what programs in a terminal window print, "
		  "draws it, and keeps what has scrolled away.\n\nThe "
		  "package also holds the libraries only VTE uses: LZ4, "
		  "which compresses the scrolled text, and simdutf, which "
		  "checks it.",
	  .homepage = "https://gitlab.gnome.org/GNOME/vte",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "atk cairo glib gnutls gtk3 libintl libstdcxx pango pcre2" },
	{ .id = "org.likeos.lib.xfce",
	  .name = "Xfce libraries",
	  .version = "4.20.2-1",
	  .installed = "4.20.2-1", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 40,
	  .size = 2600000, .download = 900000,
	  .category = "Libraries", .license = "LGPL-2.0-or-later AND GPL-2.0-only",
	  .summary = "What programs of the Xfce desktop have in common",
	  .description =
		  "Widgets, keyboard shortcuts and helpers for programs of "
		  "the Xfce desktop, and Xfconf, which keeps their "
		  "settings: libxfce4ui 4.20.2, libxfce4util 4.20.1 and "
		  "Xfconf 4.20.0.",
	  .homepage = "https://www.xfce.org/",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "atk gdk-pixbuf glib gtk3 lib.startup-notification "
		  "libintl libx11" },
	{ .id = "org.likeos.lib.startup-notification",
	  .name = "startup-notification",
	  .version = "0.12-1",
	  .installed = "0.12-1", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 40,
	  .size = 90000, .download = 40000,
	  .category = "Libraries", .license = "LGPL-2.0-or-later AND MIT",
	  .summary = "Tells the desktop that a program is starting",
	  .description =
		  "With this library a program announces its start and "
		  "says when its window is ready, so that the desktop can "
		  "show a busy pointer in between.",
	  .homepage = ""
		  "https://www.freedesktop.org/wiki/Software/startup-notification/",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "libx11" },
	{ .id = "org.likeos.lib.etpan",
	  .name = "libEtPan!",
	  .version = "1.10.1-1",
	  .installed = "1.10.1-1", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 40,
	  .size = 1900000, .download = 700000,
	  .category = "Libraries", .license = "BSD-3-Clause",
	  .summary = "Mail protocols and mail folders for programs",
	  .description =
		  "Speaks the languages of mail servers (IMAP, POP3, SMTP "
		  "and NNTP) and reads mail kept in files.",
	  .homepage = "https://www.etpan.org/libetpan.html",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "libiconv openssl" },
	{ .id = "org.likeos.lib.nss",
	  .name = "Network Security Services",
	  .version = "3.135-1",
	  .installed = "3.135-1", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 40,
	  .size = 9400000, .download = 3600000,
	  .category = "Libraries", .license = "MPL-2.0",
	  .summary = "Certificates and encryption for web browsers",
	  .description =
		  "The certificate database, encrypted connections and the "
		  "built-in list of certificate authorities, made for the "
		  "Mozilla programs and used by Chromium too.  With NSPR, "
		  "the library it is built on.",
	  .homepage = "https://firefox-source-docs.mozilla.org/security/nss/",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "sqlite" },
	{ .id = "org.likeos.lib.wxwidgets-3.2",
	  .name = "wxWidgets 3.2",
	  .version = "3.2.12-1",
	  .installed = "", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 0,
	  .size = 36800000, .download = 11900000,
	  .category = "Libraries", .license = "LGPL-2.0-or-later WITH WxWindows-exception-3.1",
	  .summary = "Windows, menus and dialogs for C++ programs",
	  .description =
		  "A library for programs that run on several systems.  On "
		  "LikeOS it draws with GTK 3, so its programs look like "
		  "the rest of the desktop.",
	  .homepage = "https://www.wxwidgets.org/",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "cairo expat fontconfig gdk-pixbuf glib gtk3 libiconv "
		  "libjpeg libpng libstdcxx libtiff libx11 pango" },
	{ .id = "org.likeos.lib.filezilla",
	  .name = "libfilezilla",
	  .version = "0.59.0-1",
	  .installed = "", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 0,
	  .size = 2700000, .download = 900000,
	  .category = "Libraries", .license = "GPL-2.0-or-later",
	  .summary = "Sockets, TLS, events and files for FileZilla",
	  .description =
		  "The base library of the FileZilla programs: an event "
		  "system, sockets with TLS, rate limits, files, processes "
		  "and text conversion.",
	  .homepage = "https://lib.filezilla-project.org/",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "gmp gnutls libiconv libstdcxx nettle" },
	{ .id = "org.likeos.lib.fzssh",
	  .name = "fzssh",
	  .version = "1.5.2-1",
	  .installed = "", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 0,
	  .size = 1600000, .download = 600000,
	  .category = "Libraries", .license = "AGPL-3.0-or-later",
	  .summary = "SSH and SFTP for FileZilla",
	  .description =
		  "The client side of the SSH protocol as a library, with "
		  "SFTP, keys and agents.\n\nThis software incorporates "
		  "components from fzssh, copyright (c) 2025-2026 Tim "
		  "Kosse and Business Follows Srl",
	  .homepage = "https://fzssh.filezilla-project.org/",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "gmp lib.argon2 lib.filezilla libstdcxx nettle" },
	{ .id = "org.likeos.lib.argon2",
	  .name = "Argon2",
	  .version = "20190702-1",
	  .installed = "", .previous = "",
	  .application = FALSE, .chosen = FALSE, .days = 0,
	  .size = 60000, .download = 30000,
	  .category = "Libraries", .license = "CC0-1.0 OR Apache-2.0",
	  .summary = "Password hashing",
	  .description =
		  "The Argon2 password hash, winner of the Password "
		  "Hashing Competition.  Protected SSH key files use it.",
	  .homepage = "https://github.com/P-H-C/phc-winner-argon2",
	  .desktop = "", .icon = "", .picture = "",
	  .deps = "" },
};
