# LikeOS -- package programs: tests (host/test-likeos-packages.sh runs them
# on the build host).
#
#   test-text   sizes, versions, dates, states, what a removal says,
#               progress, errors
#   test-mock   the queue of requests and the made-up service: the plans,
#               the password, cancelling, events, who is forgotten
#   test-installer, test-manager
#               the windows themselves, with the made-up service, and the
#               first with a real one, too.  They need a display, so the
#               script runs them
#   test-real   the connection to a real service, when there is one:
#               LIKEPKG_TEST_SOCKET and LIKEPKG_TEST_PEER name it
#
# Copyright (C) 2026 The LikeOS Project

test('text', executable('test-text', files('test-text.c'),
  dependencies : core_dep, install : false))
if not on_likeos
  test('mock', executable('test-mock', files('test-mock.c'),
    dependencies : core_dep, install : false))
  foreach t : ['test-installer', 'test-manager']
    executable(t, files(t + '.c'), link_with : ui,
      dependencies : [core_dep, gtk_dep], install : false)
  endforeach
endif
executable('test-real', files('test-real.c'),
  dependencies : core_dep, install : false)
