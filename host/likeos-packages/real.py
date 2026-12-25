#!/usr/bin/env python3
"""
real.py - the package programs' connections and a real likepkgd

Runs test-real and test-installer (user/bin/shell/likeos-packages/tests),
named in PK_TEST_REAL and PK_TEST_INSTALLER, as an ordinary user of the test
build of the service; what it needs of the service comes from the tests of
the package engine (host/likepkg).

Copyright (C) 2026 The LikeOS Project
"""

import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "likepkg"))

import mkpkg                                # noqa: E402
from svc import PASSWORD, with_service      # noqa: E402
from testlib import KEY, main, need         # noqa: E402


@with_service()
def t_real(s, svc):
    s.publish("lib.gtk", "3.24.1")
    s.publish("edit", needs=["net.likeos.lib.gtk"], category="Office")
    s.publish("paint")
    s.refresh()
    # Large enough that a cancellation arrives while it is unpacked.
    package = s.make("paint", files={"share/hello": os.urandom(16 << 20)})
    e = dict(svc.env, LIKEPKG_TEST_SOCKET=svc.socket,
             LIKEPKG_TEST_PEER="2000.100")
    p = subprocess.Popen([os.environ["PK_TEST_REAL"], package, PASSWORD],
                         env=e, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True)
    out = ""
    for line in p.stdout:
        out += line
        if line == "stop\n":
            svc.stop()
        elif line == "start\n":
            svc.start()
    need(p.wait(60) == 0 and "passed\n" in out, out)
    need(s.installed() == {"paint": "explicit"}, s.installed())


@with_service()
def t_first(s, svc):
    """An application asked for by name where no list was ever fetched, and
    a password that no request can carry, in the installer's window."""
    s.publish("lib.gtk", "3.24.1")
    s.publish("edit", needs=["net.likeos.lib.gtk"], category="Office")
    mkpkg.repository(s.repo, s.offer, KEY)
    e = dict(svc.env, LIKEPKG_TEST_SOCKET=svc.socket,
             LIKEPKG_TEST_PEER="2000.100", ASAN_OPTIONS="detect_leaks=0")
    p = subprocess.run([sys.executable, HERE + "/display.py",
                        os.environ["PK_TEST_INSTALLER"], "--real",
                        "net.likeos.edit", PASSWORD], env=e, text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    need(p.returncode == 0 and "passed\n" in p.stdout, p.stdout)
    need(s.installed() == {"edit": "explicit", "lib.gtk": "automatic"},
         s.installed())


main(globals())
