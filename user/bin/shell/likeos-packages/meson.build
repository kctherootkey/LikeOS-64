# LikeOS -- LikeOS Package Installer and LikeOS Application Manager: the
# catalogue of applications to install, and what is installed with its
# updates.  Both ask the package service (likepkgd) for everything, through
# liblikepkg-client.
#
# Part of the desktop shell (user/bin/shell), like Task Viewer: the top-level
# Makefile builds it with meson against the GTK3 port sysroot, into which it
# puts the client library, and ports/xorg/gtk3/stage.sh puts it on the image.
#
# Built for the build host (host/test-likeos-packages.sh) the client library
# is compiled in, and the programs have --mock, a made-up package service for
# tests and pictures.  With -Dtests=true the tests are built, too.
#
# Copyright (C) 2026 The LikeOS Project

project('likeos-packages', 'c',
  version : '1.0',
  license : 'GPL-2.0-only',
  meson_version : '>= 0.60',
  default_options : [
    'c_std=gnu11',
    'warning_level=2',
    'werror=true',
    'buildtype=release',
  ])

on_likeos = host_machine.system() == 'likeos'

add_project_arguments(
  '-DG_LOG_DOMAIN="packages"',
  '-DPK_VERSION="@0@"'.format(meson.project_version()),
  '-DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_66',
  '-DGDK_VERSION_MIN_REQUIRED=GDK_VERSION_3_22',
  # The handlers' arguments are GTK's choice, not ours.
  '-Wno-unused-parameter',
  language : 'c')

glib_deps = [
  dependency('glib-2.0', version : '>= 2.66'),
  dependency('gio-2.0', version : '>= 2.66'),
  dependency('gio-unix-2.0'),
]
gtk_dep = dependency('gtk+-3.0', version : '>= 3.22')

sources = files(
  'src/pk-backend.c',
  'src/pk-real.c',
  'src/pk-text.c',
)
ui_sources = files(
  'src/pk-art.c',
  'src/pk-job.c',
  'src/pk-store.c',
  'src/pk-ui.c',
)

if on_likeos
  client_dep = dependency('liblikepkg-client')
else
  # LPC_TEST: the tests' own socket instead of the service's.
  client = '../../../lib/liblikepkg'
  client_dep = declare_dependency(
    sources : files(
      client / 'client/src/client.c',
      client / 'src/lpproto.c',
      client / 'src/shared.c'),
    include_directories : include_directories(
      client / 'client/include', client / 'include', client / 'src'),
    compile_args : ['-D_GNU_SOURCE', '-DLPC_TEST'])
  add_project_arguments('-DPK_WITH_MOCK=1',
    '-DPK_MOCK_TREE="@0@"'.format(
      meson.current_source_dir() / '../../../..'),
    language : 'c')
  sources += files('src/pk-mock.c')
endif

core = static_library('pk-core', sources,
  dependencies : glib_deps + [client_dep],
  install : false)
core_dep = declare_dependency(link_with : core,
  dependencies : glib_deps + [
    client_dep.partial_dependency(compile_args : true, includes : true,
                                  links : true)],
  include_directories : include_directories('src'))
ui = static_library('pk-ui', ui_sources,
  dependencies : [core_dep, gtk_dep],
  install : false)

foreach p : [['likeos-package-installer', 'src/pk-installer.c'],
             ['likeos-application-manager', 'src/pk-manager.c']]
  executable(p[0], files(p[1]),
    link_with : ui,
    dependencies : [core_dep, gtk_dep],
    install : on_likeos)
endforeach

if on_likeos
  share = get_option('datadir')
  install_data('data/likeos-package-installer.desktop',
    'data/likeos-application-manager.desktop',
    install_dir : share / 'applications')
  foreach size : ['16x16', '22x22', '24x24', '32x32', '48x48', '64x64',
                  '96x96', '128x128', '256x256']
    foreach icon : ['likeos-package-installer', 'likeos-application-manager',
                    'likeos-package']
      install_data('data/icons' / size / icon + '.png',
        install_dir : share / 'icons' / 'hicolor' / size / 'apps')
    endforeach
  endforeach
endif

if get_option('tests')
  subdir('tests')
endif
