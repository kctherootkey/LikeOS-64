#!/usr/bin/env python3
# Files of any name reach Thunderbird's -compose as they are.  Part of
# host/test-thunderbird.sh.
#
#   attach.py DIR     DIR/link starts the start script, which starts a program
#                     that prints what it was given
#
# Copyright (C) 2026 The LikeOS Project

import os
import re
import subprocess
import sys
from urllib.parse import unquote, urlsplit

where = os.path.abspath(sys.argv[1])
NAMES = ["a.txt", "two words.txt", "it's, really.txt", 'a"b".txt', "100%.txt",
         "a#b?c=d&e;f.txt", "Grüße €.txt", "%2C.txt", "a$b`c\\d.txt", "-x"]
for name in NAMES:
    open(os.path.join(where, name), "w").close()


def run(*args):
    out = subprocess.run(["./link", *args], cwd=where, check=True, text=True,
                         stdout=subprocess.PIPE).stdout.split("\n")[:-1]
    if out[0] != "/usr/bin/thunderbird":
        sys.exit("MOZ_APP_LAUNCHER is %r" % out[0])
    return out[1:]


def files(argument):
    """What Thunderbird makes of attachment='...': a list with commas."""
    value = re.fullmatch(r"attachment='([^']*)'", argument)
    if not value:
        sys.exit("not one quoted list: " + argument)
    # A comma that no file: follows belongs to a name, for Thunderbird.
    got = []
    for uri in value[1].split(","):
        parts = urlsplit(uri)
        if parts.scheme != "file" or parts.query or parts.fragment:
            sys.exit("not the address of a file: " + uri)
        got.append(unquote(parts.path))
    return got


whole = [os.path.join(where, n) for n in NAMES]
for given in NAMES, whole, whole[:1]:
    option, argument = run("--attach", *given)
    want = [n if n.startswith("/") else os.path.join(where, n) for n in given]
    if option != "-compose" or files(argument) != want:
        sys.exit("%r became %r" % (given, argument))
# Everything else is left alone.
for given in [], ["mailto:a@b.c?subject=x y"], ["-compose", "to='a,b'"]:
    if run(*given) != given:
        sys.exit("%r became %r" % (given, run(*given)))
