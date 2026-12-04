# LikeOS -- LikeOS Device Viewer: tests of the backend.
#
# Built with -Dtests=true; on the build host (meson setup -Dtests=true,
# meson test, best with -Db_sanitize=address,undefined) they run there, in a
# LikeOS build they are only compiled.  Each test makes its fixture trees
# itself (fixture.c).
#
#   test-ids     reading pci.ids, usb.ids and pnp.ids
#   test-scan    the device list of a notebook, a virtual machine, an
#                empty and a broken tree
#   test-watch   the fingerprint, devd's event lines, the watch thread
#   dv-dump      not a test: prints the list a tree gives
#                (DV_SYSROOT=<dir> dv-dump [-v])
#
# Copyright (C) 2026 The LikeOS Project

fixture = files('fixture.c')

foreach t : ['ids', 'scan', 'watch']
  exe = executable('test-' + t,
    files('test-' + t + '.c') + fixture + backend_sources,
    dependencies : backend_deps,
    install : false)
  test(t, exe, timeout : 60)
endforeach

executable('dv-dump', files('dv-dump.c') + backend_sources,
  dependencies : backend_deps,
  install : false)
