#!/usr/bin/env python3
# Which program opens mail, dates and contacts, for every combination of Claws
# Mail and Thunderbird.  Part of host/test-thunderbird.sh.
#
#   openers.py WORK
#
# Copyright (C) 2026 The LikeOS Project

import importlib.util
import itertools
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "office", os.path.join(HERE, "../libreoffice/openers.py"))
office = importlib.util.module_from_spec(spec)
spec.loader.exec_module(office)

CLAWS, BIRD = "claws-mail.desktop", "thunderbird.desktop"
EDITOR = office.EDITOR
ENTRY = os.path.join(office.ROOT, "packages/thunderbird", BIRD)
MAIL = ["message/rfc822", "x-scheme-handler/mailto"]
TEXT = ["text/calendar", "text/vcard"]
# A message is text, too.
NOBODY = {"message/rfc822": EDITOR}
LINKS = ["x-scheme-handler/webcal", "x-scheme-handler/webcals",
         "x-scheme-handler/mid", "x-scheme-handler/net.thunderbird"]


class System(office.System):
    def install(self, entries):
        office.System.install(self, [])
        claims = {}
        for name in CLAWS, BIRD:
            path = os.path.join(self.apps, name)
            if os.path.exists(path):
                os.unlink(path)
        with open(self.apps + "/mimeinfo.cache") as f:
            for line in f:
                if "=" in line:
                    t, names = line.strip().split("=", 1)
                    claims[t] = {n for n in names.split(";") if n}
        for name in entries:
            self.program(name.split(".")[0])
            if name == BIRD:
                with open(ENTRY, encoding="utf-8") as f:
                    text = f.read()
                types = office.types_of(ENTRY)
            else:
                types = ["application/mbox", "message/rfc822",
                         "x-scheme-handler/mailto"]
                text = ("[Desktop Entry]\nType=Application\nName=Claws Mail\n"
                        "Exec=claws-mail %%u\nMimeType=%s;\n" %
                        ";".join(types))
            with open(os.path.join(self.apps, name), "w",
                      encoding="utf-8") as f:
                f.write(text)
            for t in types:
                claims.setdefault(t, set()).add(name)
        with open(self.apps + "/mimeinfo.cache", "w") as f:
            f.write("[MIME Cache]\n")
            for t in sorted(claims):
                f.write("%s=%s;\n" % (t, ";".join(sorted(claims[t]))))


bad = 0
types = office.guess(["eml", "ics", "vcf"])
if types != {"eml": "message/rfc822", "ics": "text/calendar",
             "vcf": "text/vcard"}:
    print("the types of the files are", types)
    bad += 1
missing = set(MAIL + TEXT + LINKS) - set(office.types_of(ENTRY))
if missing:
    print("the desktop entry does not claim", missing)
    bad += 1
system = System(sys.argv[1], False)
for claws, bird in itertools.product((False, True), repeat=2):
    system.install([CLAWS] * claws + [BIRD] * bird)
    got = system.default(MAIL + TEXT + LINKS)
    for t in got:
        if t in MAIL:
            want = CLAWS if claws else BIRD if bird else NOBODY.get(t, "")
        elif t in TEXT:
            want = BIRD if bird else EDITOR
        else:
            want = BIRD if bird else ""
        if got[t] != want:
            print("Claws Mail %s, Thunderbird %s: %s opens in %s, not in %s" %
                  (claws, bird, t, got[t] or "nothing", want or "nothing"))
            bad += 1
sys.exit(bad > 0)
