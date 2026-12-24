#!/usr/bin/env python3
"""
model.py - random packages and operations, compared with a simple model

usage: model.py FIRST-SEED COUNT [STEPS]

The model knows which packages are installed, whether the user asked for
them, and what reaches what; it says which removals are refused and what
goes with a package.  For installations and updates, where several answers
can be right, it checks the promises: every dependency is satisfied, nobody
loses a package, nothing superfluous comes.  After every step testlib's
check() compares disk and database.

Copyright (C) 2026 The LikeOS Project
"""

import os
import random
import re
import shutil
import sys

from mkpkg import PROG
from testlib import Failure, System, need

COUNT = {}
SYSTEM = {"org.likeos.gtk3": "3.24.52"}


def cmp_ok(constraint, version):
    """Versions here are plain numbers, or 3.24.52."""
    v = [int(x) for x in version.split(".")]
    for c in constraint.split():
        op, w = re.match(r"([<>=]+)(.*)", c).groups()
        w = [int(x) for x in w.split(".")]
        if not {">=": v >= w, ">": v > w, "<=": v <= w, "<": v < w,
                "=": v == w}[op]:
            return False
    return True


class Pkg:
    def __init__(self, name, version, needs, gives):
        self.name, self.version = name, version
        self.needs, self.gives = needs, gives

    def satisfies(self, dep):
        n, c = dep
        return (n == "org.likeos." + self.name and cmp_ok(c, self.version)) \
            or any(n == g and cmp_ok(c, v) for g, v in self.gives)


def satisfied(dep, pkgs):
    return any(p.satisfies(dep) for p in pkgs) or \
        (dep[0] in SYSTEM and cmp_ok(dep[1], SYSTEM[dep[0]]))


def reach(pkgs, roots):
    """pkgs: {name: Pkg}; the names reachable from roots, with them."""
    seen, todo = set(roots), list(roots)
    while todo:
        for d in pkgs[todo.pop()].needs:
            for p in pkgs.values():
                if p.name not in seen and p.satisfies(d):
                    seen.add(p.name)
                    todo.append(p.name)
    return seen


class World:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.s = System("model-%d" % seed)
        self.offer, self.every = {}, {}
        self.names = ["app%d" % i for i in range(3)] + \
            ["lib.l%d" % i for i in range(6)]
        for n in self.names:
            self.publish(n, 1)
        self.s.refresh()
        self.log = []

    def publish(self, name, version):
        r = self.r
        needs = []
        for _ in range(r.choice((0, 1, 1, 2, 3))):
            k = r.random()
            if k < 0.12:
                d = ("org.likeos.virtual", r.choice(("", ">=2")))
            elif k < 0.2:
                d = ("org.likeos.gtk3", ">=3.24")
            else:
                n = r.choice(self.names[3:] if r.random() < 0.9
                             else self.names)
                d = ("org.likeos." + n, r.choice(
                    ("", "", "", ">=%d" % version, "<%d" % (version + 2))))
            if d[0] != "org.likeos." + name and \
                    d[0] not in [x[0] for x in needs]:
                needs.append(d)
        gives = []
        if name.startswith("lib") and r.random() < 0.3:
            gives.append(("org.likeos.virtual", str(r.randint(1, 3))))
        short = name.split(".")[-1]
        puts = [("link", "/usr/bin/" + short, "bin/x")]
        if r.random() < 0.5:
            puts.append(("config", "/etc/shared/%s.conf" % short, "conf"))
        if r.random() < 0.5:
            puts.append(("copy", "/usr/share/man/man1/%s.1" % short, "conf"))
        if r.random() < 0.4:
            puts.append(("shortcut", short + ".desktop", "conf"))
        files = {"bin/x": ("%s %s" % (name, version), PROG),
                 "conf": "conf %s %d\n" % (name, r.randint(0, 2)),
                 "d%d/f" % r.randint(0, 3): "f"}
        self.s.publish(name, str(version), files, needs=needs, gives=gives,
                       puts=puts)
        self.offer[name] = Pkg(name, str(version), needs, gives)
        self.every[name, str(version)] = self.offer[name]

    def now(self):
        """What the database says: {name: Pkg}, the explicit names."""
        rows = self.s.sql("SELECT package_id, version, install_reason "
                          "FROM packages")
        pkgs, asked = {}, set()
        for i, v, reason in rows:
            n = i.replace("org.likeos.", "", 1)
            pkgs[n] = self.every[n, v]
            if reason == "explicit":
                asked.add(n)
        return pkgs, asked

    def run(self, *args):
        self.log.append(" ".join(args))
        return self.s.yes(*args, rc=None)

    def step(self):
        r, s = self.r, self.s
        before, asked = self.now()
        tree = s.digest()
        op = r.choice(("install",) * 4 + ("remove",) * 4 + ("keep",) +
                      ("publish",) * 2 + ("update",) * 2 +
                      ("autoremove", "rollback", "reinstall"))
        if op == "publish":
            for n in r.sample(self.names, 3):
                self.publish(n, int(self.offer[n].version) + 1)
            self.log.append("publish")
            s.refresh()
            out, targets = "", []
        elif op in ("install", "reinstall"):
            targets = r.sample(self.names, r.choice((1, 1, 2)))
            out = self.run("install", *targets,
                           *(["--reinstall"] if op == "reinstall" else []))
        elif op in ("remove", "keep", "rollback"):
            if not before:
                return
            k = 1 if op == "rollback" else min(len(before),
                                               r.choice((1, 1, 2)))
            targets = r.sample(sorted(before), k)
            out = self.run({"keep": "remove"}.get(op, op), *targets,
                           *(["--keep-dependencies"] if op == "keep"
                             else []))
        else:
            targets = []
            out = self.run(op)
        after, asked2 = self.now()
        failed = "likepkg: " in out and "Done." not in out
        idle = "Nothing to do" in out
        k = op + (" refused" if failed else " idle" if idle else "")
        COUNT[k] = COUNT.get(k, 0) + 1
        if failed or idle:
            need(set(before) == set(after) and asked == asked2 and
                 tree == s.digest(), "changed something: " + out)
        for p in after.values():
            for d in p.needs:
                need(satisfied(d, after.values()),
                     "%s lost %s\n%s" % (p.name, d, out))
        if op in ("remove", "keep"):
            self.removal(op, before, asked, set(targets), after, asked2,
                         failed, out)
        elif op == "autoremove":
            need(set(after) == reach(before, asked), out)
        elif op in ("install", "reinstall", "update", "rollback"):
            need(set(before) <= set(after), "took something away: " + out)
            if not failed and op != "rollback":
                for n, p in before.items():
                    need(int(after[n].version) >= int(p.version),
                         "went back: " + out)
            if failed:
                return self.may_fail(op, targets, before, out)
            want = asked | set(targets if "install" in op else ())
            need(asked2 == want, "asked for %s, not %s\n%s" % (
                asked2, want, out))
            if op == "update":
                self.nothing_forgotten(after, out)
            # What came is needed by somebody.
            need(set(after) - set(before) <= reach(after, asked2 |
                                                   set(before)), out)

    def nothing_forgotten(self, after, out):
        """No package is left that could have been updated by itself."""
        for n, p in after.items():
            new = self.offer[n]
            if int(new.version) <= int(p.version):
                continue
            then = [new if q is p else q for q in after.values()]
            need(any(not satisfied(d, then) for q in then for d in q.needs),
                 "%s was not updated to %s\n%s" % (n, new.version, out))

    def may_fail(self, op, targets, before, out):
        """An installation into nothing fails only when it must: some
        dependency is offered by nobody."""
        if op != "install" or before:
            return
        have, todo = dict(self.offer), list(targets)
        seen, ok = set(todo), True
        while todo:
            for d in have[todo.pop()].needs:
                # The package of that name, or anyone who provides it
                p = [q for q in have.values() if q.satisfies(d)]
                ok &= bool(p) or satisfied(d, ())
                for q in p:
                    if q.name not in seen:
                        seen.add(q.name)
                        todo.append(q.name)
        need(not ok, "refused without need: " + out)

    def removal(self, op, before, asked, gone, after, asked2, failed, out):
        idle = set(before) - reach(before, asked)
        rest = {n: p for n, p in before.items() if n not in gone}
        stay = reach(rest, (asked | idle) - gone)
        refuse = any(not satisfied(d, rest.values())
                     for n in stay for d in rest[n].needs)
        need(failed == refuse, "refused: %s, should be: %s\n%s" % (
            failed, refuse, out))
        if refuse:
            return
        if op == "keep":
            stay = set(rest)
            while True:
                bad = {n for n in stay for d in rest[n].needs
                       if not satisfied(d, [rest[m] for m in stay])}
                if not bad:
                    break
                stay -= bad
        need(set(after) == stay, "left %s, not %s\n%s" % (
            sorted(after), sorted(stay), out))
        need(asked2 == asked - gone, out)


def main():
    first, count = int(sys.argv[1]), int(sys.argv[2])
    steps = int(sys.argv[3]) if len(sys.argv) > 3 else 25
    for seed in range(first, first + count):
        w = World(seed)
        try:
            for _ in range(steps):
                w.step()
            w.s.run("verify")
            left = sorted(w.now()[0])
            if left:
                w.s.yes("remove", *left)
            need(set(w.s.walk()) == w.s.base, "not empty at the end")
        except Failure as e:
            print("FAIL seed %d: %s" % (seed, e))
            for p in sorted(w.every.values(), key=lambda p: p.name):
                print("   %s %s needs %s gives %s" % (
                    p.name, p.version, p.needs, p.gives))
            print("   " + "\n   ".join(w.log))
            sys.exit(1)
        shutil.rmtree(w.s.top)
    print("model: seeds %d to %d, %d steps each" % (
        first, first + count - 1, steps))
    print("   " + ", ".join("%s %d" % c for c in sorted(COUNT.items())))


main()
