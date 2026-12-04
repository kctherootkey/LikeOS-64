# LikeOS -- LikeOS Device Viewer: all the hardware in the computer, by
# category or by connection, and for each device whether a driver runs it,
# the system looks after it, or LikeOS has no driver for it yet.
#
# Part of the desktop shell (user/bin/shell), like Task Viewer: the top-level
# Makefile builds it with meson against the GTK3 port sysroot and
# ports/xorg/gtk3/stage.sh puts it on the image.  The device names come from
# the hardware databases in /usr/share/hwdata (res/hwdata, staged by the
# Makefile).
#
# Built for the build host (meson setup -Dtests=true, then meson test) only
# the backend and its tests are built: they read fixture trees, which the
# tests make, through the same code the program uses on LikeOS.
#
# Copyright (C) 2026 The LikeOS Project

project('likeos-deviceviewer', 'c',
  version : '1.0',
  license : 'GPL-2.0-only',
  meson_version : '>= 0.60',
  default_options : [
    'c_std=gnu11',
    'warning_level=2',
    'werror=true',
    'buildtype=release',
  ])

cc = meson.get_compiler('c')

glib_dep = dependency('glib-2.0', version : '>= 2.66')
m_dep = cc.find_library('m', required : false)

add_project_arguments(
  '-DG_LOG_DOMAIN="deviceviewer"',
  '-DDV_VERSION="@0@"'.format(meson.project_version()),
  '-DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_66',
  '-DGDK_VERSION_MIN_REQUIRED=GDK_VERSION_3_22',
  # GTK's own headers trip this one; ours do not.
  '-Wno-unused-parameter',
  language : 'c')

# The backend: no GTK, built for the program and for the tests alike.
backend_sources = files(
  'src/dv-model.c',
  'src/dv-scan.c',
  'src/dv-ids.c',
  'src/dv-audio.c',
  'src/dv-watch.c',
  'src/dv-edid.c',
)
backend_deps = [glib_dep]
if m_dep.found()
  backend_deps += m_dep
endif

if host_machine.system() == 'likeos'
  deps = backend_deps + [
    dependency('gtk+-3.0', version : '>= 3.22'),
    dependency('gtk+-x11-3.0'),
    dependency('gio-2.0', version : '>= 2.66'),
    # The screens' own data (EDID), read through RandR.
    dependency('x11'),
    dependency('xrandr'),
  ]

  executable('likeos-deviceviewer',
    files(
      'src/dv-main.c',
      'src/dv-window.c',
      'src/dv-props.c',
      'src/dv-glyphs.c',
    ) + backend_sources,
    dependencies : deps,
    install : true)

  install_data('data/likeos-deviceviewer.desktop',
    install_dir : get_option('datadir') / 'applications')
  foreach size : ['16x16', '22x22', '24x24', '32x32', '48x48', '64x64',
                  '96x96', '128x128', '256x256']
    install_data('data/icons' / size / 'likeos-deviceviewer.png',
      install_dir : get_option('datadir') / 'icons' / 'hicolor' / size / 'apps')
  endforeach
endif

if get_option('tests')
  subdir('tests')
endif
