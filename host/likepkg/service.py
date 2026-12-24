#!/usr/bin/env python3
"""
service.py - the package service, asked by all kinds of callers

Copyright (C) 2026 The LikeOS Project
"""

import json
import os
import random
import socket
import subprocess
import time

from svc import MAX, PASSWORD, Conn, enc, with_service
from testlib import STATE, main, need


def shop(s):
    """Something to install."""
    s.publish("lib.gtk", "3.24.1")
    s.publish("edit", needs=["org.likeos.lib.gtk"], category="Office")
    s.publish("paint")
    s.refresh(icons=["org.likeos.edit"])


def same(s, before):
    """Nothing is different from then."""
    a, b = (set(t.split("\n")) for t in (before, s.digest()))
    need(a == b, "changed: %s" % sorted(a ^ b))


def ids(a, word="PACKAGE"):
    return sorted(p["id"].replace("org.likeos.", "") for p in a.all(word))


# --- every request ----------------------------------------------------------

@with_service()
def t_requests(s, svc):
    shop(s)
    c = Conn(svc)
    need(ids(c.good("LIST what=available")) == ["edit", "paint"], "list")
    need(ids(c.good("LIST what=available libraries=1")) ==
         ["edit", "lib.gtk", "paint"], "libraries")
    a = c.good("LIST what=installed libraries=1 system=1")
    need(ids(a) == ["system"] and
         a.all("PROVIDES")[0]["name"] == "org.likeos.gtk3", a.lines)
    need(ids(c.good("SEARCH text=EDI what=available,installed")) == ["edit"],
         "search")
    need(ids(c.good("SEARCH text=no%20such%0a what=available")) == [], "none")
    need(ids(c.good("LIST what=updates")) == [], "updates")

    a = c.good("INFO id=org.likeos.edit")
    p, = a.all("PACKAGE")
    want = {"id": "org.likeos.edit", "name": "Edit", "version": "1.0",
            "kind": "application", "category": "Office", "installed": "0",
            "available": "1", "available_version": "1.0", "license": "MIT",
            "update": "0", "is_explicit": "0", "installed_version": ""}
    need({k: p[k] for k in want} == want, p)
    need(p["icon_file"].endswith(".png"), p)
    st = os.stat(s.path(p["icon_file"]) if not
                 p["icon_file"].startswith(s.root) else p["icon_file"])
    need(st.st_mode & 0o777 == 0o644, "an icon that not all can read")
    need(a.all("DEP") == [{"id": "org.likeos.edit",
                           "name": "org.likeos.lib.gtk", "version": ""}],
         a.lines)
    c.bad("ENOTFOUND", "INFO id=org.likeos.nothing")
    c.bad("ENOTFOUND", "FILES id=org.likeos.edit")

    a = c.good("STATUS")
    need(a.values["busy"] == "0" and a.values["authorized"] == "0" and
         int(a.values["index"]) > 1600000000, a)

    a = c.good("PLAN op=install id=org.likeos.edit")
    ops = {o["id"]: o for o in a.all("OP")}
    need(set(ops) == {"org.likeos.edit", "org.likeos.lib.gtk"}, ops)
    need(ops["org.likeos.lib.gtk"]["automatic"] == "1" and
         ops["org.likeos.edit"]["automatic"] == "0" and
         ops["org.likeos.edit"]["kind"] == "install", ops)
    need(int(a.values["download"]) == sum(int(o["download"])
                                          for o in ops.values()), a)
    n = a.values["plan"]
    c.bad("EAUTH", "COMMIT plan=" + n)
    a = c.auth()
    need(a.status == "OK" and a.values == {"seconds": "300"}, a)
    a = c.commit(n)
    need({p["phase"] for p in a.all("PROGRESS")} >=
         {"download", "check", "unpack", "commit"}, a.lines)
    need(s.installed() == {"edit": "explicit", "lib.gtk": "automatic"},
         s.installed())
    svc.idle()
    s.check()
    c.bad("ESTALE", "COMMIT plan=" + n)     # it was carried out

    a = c.good("FILES id=org.likeos.edit")
    need(any(f["path"].endswith("/share/hello") for f in a.all("FILE")),
         a.lines)
    a = c.good("INFO id=org.likeos.lib.gtk")
    need(a.all("NEEDEDBY") == [{"id": "org.likeos.edit", "name": "Edit"}],
         a.lines)
    a = c.good("INFO id=org.likeos.system")
    need(a.all("PACKAGE")[0]["kind"] == "system", a.lines)
    need(a.all("PROVIDES") or a.all("PACKAGE")[0]["version"], a.lines)

    c.bad("ENOTHING", "PLAN op=install id=org.likeos.edit")
    c.bad("ENEEDED", "PLAN op=remove id=org.likeos.lib.gtk", says="Edit")
    c.bad("ENOTHING", "PLAN op=autoremove")
    c.bad("ENOTHING", "PLAN op=update")
    s.publish("edit", "2.0", needs=["org.likeos.lib.gtk"])
    s.refresh()
    need(ids(c.good("LIST what=updates")) == ["edit"], "update")
    c.commit(c.plan("update"))
    need(s.version("edit") == "2.0", s.version("edit"))
    c.commit(c.plan("rollback", "edit"))
    need(s.version("edit") == "1.0", s.version("edit"))
    c.commit(c.plan("install", "edit", more=" reinstall=1"))
    a = c.good("PLAN op=remove id=org.likeos.edit keep=1")
    need([o["id"] for o in a.all("OP")] == ["org.likeos.edit"], a.lines)
    a = c.good("PLAN op=remove id=org.likeos.edit")
    need(len(a.all("OP")) == 2, a.lines)
    c.commit(a.values["plan"])
    need(not s.installed(), s.installed())
    c.commit(c.plan("install", "lib.gtk", "paint"))
    a = c.good("PLAN op=remove id=org.likeos.paint")
    need(not a.all("KEPT"), a.lines)
    a = c.good("REFRESH")
    need(int(a.values["time"]) > 1600000000, a)
    c.close()
    svc.idle()
    s.check()


@with_service()
def t_kept(s, svc):
    shop(s)
    s.publish("write", needs=["org.likeos.lib.gtk"])
    s.refresh()
    s.yes("install", "edit", "write")
    a = Conn(svc).good("PLAN op=remove id=org.likeos.edit")
    need(a.all("KEPT") == [{"id": "org.likeos.lib.gtk", "name": "Gtk",
                            "by": "Write"}], a.lines)


@with_service()
def t_malformed(s, svc):
    c = Conn(svc)
    for line in ("HELLO 2", "HELLO", "HELLO 1 1", "hello 1", "NONSENSE",
                 "LIST", "LIST what=", "LIST what=all", "LIST installed",
                 "LIST what=installed what=installed",
                 "LIST what=installed what", "LIST what=installed root=/",
                 "LIST what=installed libraries=2", "LIST what=installed,",
                 "SEARCH what=installed", "INFO", "INFO id=", "INFO id=%",
                 "INFO id=%0", "INFO id=%zz", "INFO id=a%00b",
                 "INFO id=a id=b", "FILES", "PLAN", "PLAN op=install",
                 "PLAN op=eat id=a", "PLAN op=rollback id=a id=b",
                 "PLAN op=autoremove id=a", "PLAN op=remove op=install id=a",
                 "PLAN id=a", "PLANFILE", "PLANFILE reinstall=1",
                 "PLANFILE id=a", "AUTH", "AUTH password", "COMMIT",
                 "COMMIT plan=-1", "COMMIT plan=x", "COMMIT plan=",
                 "COMMIT plan=99999999999999999999", "REFRESH now=1",
                 "STATUS ", " STATUS", "STATUS  ", "", " ", "SUBSCRIBE x",
                 "CANCEL x", "PLAN " + " ".join("id=a" for _ in range(300))):
        c.bad("EPROTO", line)
    for line in (b"STATUS\0\n", b"STATUS\r\n", b"ST\xffATUS\n", b"\0\n",
                 b"INFO id=a\tb\n"):
        c.bad("EPROTO", line)
    for i in ("../../etc/passwd", "/etc/passwd", "org.likeos.a/b", "a" * 5000,
              "org.likeos.%s%n", "' OR 1=1 --", "\u00fc"):
        a = c.ask("INFO id=" + enc(i))
        need(a.status in ("ENOTFOUND", "EINVAL"), a)
        a = c.ask("PLAN op=install id=" + enc(i))
        need(a.status in ("ENOTFOUND", "EINVAL"), a)
    c.bad("ESTALE", "COMMIT plan=1")
    c.bad("EPERM", "PLAN op=remove force=1 id=org.likeos.a", says="root")
    c.send("CANCEL")                        # nothing runs: no answer
    c.good("STATUS")

    # Lines that come in pieces, and many at once.
    for b in b"STATUS\n":
        c.send(bytes([b]))
        time.sleep(0.005)
    need(c.answer().status == "OK", "in pieces")
    c.send(b"STATUS\n" * 50)
    for _ in range(50):
        need(c.answer().status == "OK", "in a row")

    # As long as a line can be, and one byte more.
    room = MAX - len("INFO id=\n")
    a = c.ask("INFO id=" + "a" * room)
    need(a.status in ("ENOTFOUND", "EINVAL"), a)
    c.send(("INFO id=" + "a" * room).encode())
    c.send(b"a")
    need(c.ended()[0].startswith("ERR EPROTO "), "too long")
    # A line without an end does not live longer than its connection.
    c = Conn(svc)
    c.send(b"STATUS")
    c.s.shutdown(socket.SHUT_WR)
    need(c.ended() == [], "half a line was answered")
    # What was asked before the end of the input is still answered.
    c = Conn(svc)
    c.send("STATUS")
    c.s.shutdown(socket.SHUT_WR)
    need(len(c.ended()) == 1, "the last request")


@with_service()
def t_noise(s, svc):
    """Lines made of the protocol's own words, and plain noise."""
    shop(s)
    r = random.Random(int(os.environ.get("LIKEPKG_TEST_SEED", "1")))
    words = ["LIST", "SEARCH", "INFO", "FILES", "PLAN", "PLANFILE", "COMMIT",
             "STATUS", "SUBSCRIBE", "CANCEL", "HELLO", "1", "what=", "id=",
             "installed", "available", ",", "op=", "install", "remove",
             "org.likeos.edit", "org.likeos.lib.gtk", "plan=", "1", "%", "%41",
             "=", "text=", "keep=1", "force=1", "reinstall=1", "\n", "\n",
             "\n", " ", " ", " ", " ", " ", " "]
    before = svc.fds()
    for _ in range(40):
        c = Conn(svc, uid=3000 + r.randrange(9), pid=r.choice((100, 102, 9)))
        if r.randrange(4):
            data = "".join(r.choice(words) for _ in range(r.randrange(300)))
            data = data.encode()
        else:
            data = bytes(r.randrange(256) for _ in range(r.randrange(3000)))
        try:
            c.send(data + b"\nSTATUS\n")
            if r.randrange(2):
                c.s.shutdown(socket.SHUT_WR)
                for l in c.ended():
                    need(l.split(" ")[0] in (
                        "OK", "ERR", "PACKAGE", "DEP", "FILE", "OP", "KEPT",
                        "PROVIDES", "NEEDEDBY", "EVENT", "WARNING"), l)
        except (BrokenPipeError, ConnectionResetError):
            pass
        c.close()
    Conn(svc).good("STATUS")
    need(not s.installed(), "noise installed something")
    svc.idle()
    svc.until(lambda: svc.fds() <= before + 1, "descriptors are closed")


# --- the password ---------------------------------------------------------------

@with_service()
def t_grant_belongs_to_session(s, svc):
    shop(s)
    svc.process(103, None)
    svc.process(104, None)
    a = Conn(svc, 2000, 100)
    a.bad("EDENIED", "AUTH password=" + enc("wrong"), says="wrong")
    a.bad("EAUTH", "COMMIT plan=" + a.plan("install", "paint"))
    need(a.auth().status == "OK", "right password")

    def left(uid, pid):
        c = Conn(svc, uid, pid)
        n = int(c.good("STATUS").values["authorized"])
        c.close()
        return n
    need(290 < left(2000, 100) <= 300, "the same process")
    need(left(2000, 101) > 0, "another program of the session")
    need(left(2000, 102) == 0, "another session of the user")
    need(left(2001, 101) == 0, "another user")
    need(left(2000, 103) == 0, "no session")
    need(left(2000, 555) == 0, "a process that is not there")
    need(left(0, 555) == 300, "root")
    b = Conn(svc, 2001, 101)
    b.bad("EAUTH", "COMMIT plan=" + b.plan("install", "paint"))

    # Without a session it is good for the connection, and for no other.
    c = Conn(svc, 2000, 103)
    need(c.auth().status == "OK", "without a session")
    need(int(c.good("STATUS").values["authorized"]) > 290, "its own")
    need(left(2000, 103) == 0 and left(2000, 104) == 0, "went around")

    # The process that connected ends, and its number is used again.
    svc.process(105, 1)
    c = Conn(svc, 2000, 105)
    need(int(c.good("STATUS").values["authorized"]) > 0, "in the session")
    svc.process(105, 1, started=999999)
    need(c.good("STATUS").values["authorized"] == "0", "another process")
    svc.gone(105)
    need(c.good("STATUS").values["authorized"] == "0", "no process")
    # It moves to another session.
    svc.process(100, 9)
    need(a.good("STATUS").values["authorized"] == "0", "left the session")


@with_service(AUTH_SECONDS=1)
def t_grant_expires(s, svc):
    shop(s)
    c = Conn(svc)
    n = c.plan("install", "paint")
    need(c.auth().values == {"seconds": "1"}, "how long")
    time.sleep(1.2)
    need(c.good("STATUS").values["authorized"] == "0", "expired")
    c.bad("EAUTH", "COMMIT plan=" + n)
    c.auth()
    c.commit(n)             # the plan is still the one that was shown


@with_service(DELAY_MS=700, LOCKOUT_MS=1500)
def t_wrong_passwords(s, svc):
    c, d = Conn(svc), Conn(svc, 2001, 102)
    start = time.monotonic()
    c.send("AUTH password=wrong")
    # Meanwhile the others are served, and one check at a time is made.
    while time.monotonic() - start < 0.4:
        t = time.monotonic()
        d.good("STATUS")
        need(time.monotonic() - t < 0.3, "a wrong password holds up others")
    Conn(svc).bad("ELOCKED", "AUTH password=" + enc(PASSWORD), says="again")
    need(c.answer().status == "EDENIED", "wrong")
    need(time.monotonic() - start >= 0.7, "no delay")
    # A connection that is closed early does not save the attempt.
    for i in range(3):
        e = Conn(svc)
        e.send("AUTH password=wrong")
        e.close()
        svc.until(lambda: svc.said().count("gave a wrong") == i + 2,
                  "the attempt counts")
    c.bad("EDENIED", "AUTH password=wrong")
    for x in (c, Conn(svc, 2000, 102)):
        a = x.bad("ELOCKED", "AUTH password=" + enc(PASSWORD),
                  says="too many wrong")
        need("seconds" in a.text, a)
    need(d.auth().status == "OK", "another user is locked out, too")
    time.sleep(1.6)
    need(c.auth().status == "OK", "locked out for ever")
    need(svc.said().count("wrong administrator password") == 5, svc.said())
    need("wrong administrator" in svc.said() and PASSWORD not in svc.said(),
         "the password is in the log")


@with_service(DELAY_MS=1, LOCKOUT_MS=60000)
def t_many_guessers(s, svc):
    for uid in range(3000, 3005):
        c = Conn(svc, uid, 555)
        for _ in range(5):
            c.bad("EDENIED", "AUTH password=x")
        c.close()
    Conn(svc, 3005, 555).bad("ELOCKED", "AUTH password=" + enc(PASSWORD),
                             says="too many")
    # Root is not asked, and whoever has a grant keeps it.
    need(Conn(svc, 0, 555).auth("nonsense").status == "OK", "root")


@with_service(PAM="crash")
def t_broken_check(s, svc):
    c = Conn(svc)
    c.bad("EIO", "AUTH password=" + enc(PASSWORD))
    need(c.good("STATUS").values["authorized"] == "0", "let in")


@with_service()
def t_password_is_wiped(s, svc):
    """Nothing of it stays in the memory of the service."""
    word = "Xyzzy-Plugh-4711"
    c = Conn(svc)
    for p in (word, word + "%41", word):
        c.send("AUTH password=" + p)
        c.answer()
    c.send("AUTH password=" + word + " more=1")
    c.answer()
    c.send("AUTH  password=" + word)
    c.answer()
    with open("/proc/%d/maps" % svc.p.pid) as f:
        maps = [l.split() for l in f]
    found = other = 0
    try:
        mem = open("/proc/%d/mem" % svc.p.pid, "rb", 0)
    except PermissionError:
        print("note: the memory of a process cannot be read here")
        return
    with mem:
        for m in maps:
            if not m[1].startswith("rw") or len(m) > 5 and \
                    m[5].startswith("[v"):
                continue
            lo, hi = (int(x, 16) for x in m[0].split("-"))
            if hi - lo > 1 << 28:       # the sanitizer's own
                continue
            while lo < hi:
                n = min(hi - lo, 1 << 24)
                try:
                    mem.seek(lo)
                    data = mem.read(n) or b""
                    found += data.count(word.encode()[1:])
                    other += data.count(svc.socket.encode())
                except (OSError, OverflowError, ValueError):
                    break
                lo += n
    need(other, "this test does not see the memory")
    need(not found, "the password is still in memory %d times" % found)


# --- plans --------------------------------------------------------------------------

@with_service()
def t_plan_is_what_was_shown(s, svc):
    shop(s)
    c, d = Conn(svc), Conn(svc)
    c.auth()
    n = c.plan("install", "paint")
    d.bad("ESTALE", "COMMIT plan=" + n)             # another connection's
    c.bad("ESTALE", "COMMIT plan=%d" % (int(n) + 1))
    m = c.plan("install", "edit")
    c.bad("ESTALE", "COMMIT plan=" + n)             # replaced
    s.yes("install", "paint")                       # root was faster
    c.bad("ESTALE", "COMMIT plan=" + m)
    need(s.installed() == {"paint": "explicit"}, s.installed())
    m = c.plan("install", "edit")
    # A plan that is replaced by a request that fails is gone, too.
    c.bad("ENOTFOUND", "PLAN op=install id=org.likeos.none")
    c.bad("ESTALE", "COMMIT plan=" + m)
    # The index changes after the plan was shown.
    m = c.plan("install", "edit")
    s.publish("edit", "6.6", needs=["org.likeos.lib.gtk"])
    s.refresh()
    a = c.ask("COMMIT plan=" + m)
    need(a.status != "OK" or s.version("edit") == "1.0",
         "installed something that was not shown")
    svc.idle() if a.status == "OK" else None
    # Only asked, never told: the process ends with the connection.
    c.plan("install", "edit") if a.status != "OK" else None
    c.close()
    d.close()
    svc.idle()
    s.check()


@with_service()
def t_package_file(s, svc):
    shop(s)
    p = s.make("tool", files={"share/hello": os.urandom(100000)})
    c = Conn(svc)
    cache = s.path(STATE + "/cache/packages")

    def cached():
        return os.listdir(cache) if os.path.isdir(cache) else []
    with open(p, "rb") as f:
        a = c.good("PLANFILE", f.fileno())
        need(ids(a) == ["tool"] and ids(a, "OP") == ["tool"], a.lines)
        # What was checked is a copy: this comes too late.
        os.chmod(p, 0o644)
        with open(p, "r+b") as g:
            g.write(b"x" * 90000)
        # One at a time for a user, whichever connection.
        d = Conn(svc)
        d.bad("ELOCKED", "PLANFILE", f.fileno())
        Conn(svc, 2001, 102).bad("EFORMAT", "PLANFILE", f.fileno())
    c.auth()
    c.commit(a.values["plan"])
    need(s.installed() == {"tool": "explicit"}, s.installed())
    s.make("tool", files={"share/hello": os.urandom(100000)})
    p = "%s/%d-tool.lpkg" % (s.top, s.files)
    with open(p, "rb") as f:
        # Installed already: described all the same.
        a = c.bad("ENOTHING", "PLANFILE", f.fileno())
        need(ids(a) == ["tool"], a.lines)
        a = c.good("PLANFILE reinstall=1", f.fileno())
        # Another plan, or the end of the connection, lets go of the copy.
        c.plan("install", "paint")
        svc.until(lambda: len(svc.children()) == 1, "the file's process ends")
        a = d.good("PLANFILE reinstall=1", f.fileno())
        d.close()
        svc.until(lambda: len(svc.children()) == 1, "the file's process ends")
        c.good("PLANFILE reinstall=1", f.fileno())
        # A process that is killed leaves nothing either.
        for i in svc.children():
            os.kill(i, 9)
        svc.idle()
        c.bad("ESTALE", "COMMIT plan=1")
    svc.idle()
    need(not cached(), "left in the cache: %s" % cached())
    # What needs something that is nowhere is described, too.
    with open(s.make("odd", needs=["org.likeos.nowhere"]), "rb") as f:
        a = c.bad("EDEPENDS", "PLANFILE", f.fileno(), says="nowhere")
        need(ids(a) == ["odd"], a.lines)
    with open(s.make("evil", sig=lambda b: b.replace(b"sig ", b"sig A")),
              "rb") as f:
        a = c.ask("PLANFILE", f.fileno())
        need(a.status in ("ESIGNATURE", "EFORMAT") and not a.lines, a)
    s.check()


@with_service(RESERVE_MB=1000000000)
def t_package_file_leaves_room(s, svc):
    with open(s.make("big"), "rb") as f:
        Conn(svc).bad("ESPACE", "PLANFILE", f.fileno())


@with_service()
def t_descriptors(s, svc):
    shop(s)
    good = open(s.make("tool"), "rb")
    before = svc.fds()
    c = Conn(svc)
    r, w = os.pipe()
    null = os.open("/dev/null", os.O_RDONLY)
    folder = os.open(s.top, os.O_RDONLY)
    wo = os.open(s.top + "/wo", os.O_WRONLY | os.O_CREAT)
    path = os.open(good.name, os.O_PATH)
    c.bad("EFORMAT", "PLANFILE", r)
    c.bad("EFORMAT", "PLANFILE", null)
    c.bad("EFORMAT", "PLANFILE", folder)
    c.bad("EFORMAT", "PLANFILE", wo)
    c.bad("EFORMAT", "PLANFILE", path)
    c.bad("EFORMAT", "PLANFILE", os.open("/dev/zero", os.O_RDONLY))
    big = os.open(s.top + "/big", os.O_RDWR | os.O_CREAT)
    c.bad("EFORMAT", "PLANFILE", big)               # empty
    os.ftruncate(big, 3 << 30)                      # and huge
    t = time.monotonic()
    a = c.ask("PLANFILE", big)
    need(a.status != "OK" and time.monotonic() - t < 5, a)
    c.bad("EPROTO", "STATUS", good.fileno())        # with the wrong request
    c.good("STATUS")
    # More than one, or more than fit: the connection ends, all are closed.
    for n in (2, 8, 9, 100, 250):
        d = Conn(svc)
        d.send("PLANFILE", [good.fileno()] * n)
        need(d.ended()[0].startswith("ERR EPROTO "), "too many files")
    d = Conn(svc)
    d.send(b"PLAN", [good.fileno()])
    d.send(b"FILE", [good.fileno()])
    need(d.ended()[0].startswith("ERR EPROTO "), "two for one request")
    # One that waits for a line that never comes.
    d = Conn(svc)
    d.send(b"PLANFILE", [good.fileno()])
    d.close()
    # The offset of the sender's descriptor does not matter.
    good.seek(0, 2)
    c.good("PLANFILE", good.fileno())
    c.close()
    svc.idle()
    svc.until(lambda: svc.fds() <= before, "all descriptors are closed")


# --- while something is changed ---------------------------------------------------------

@with_service()
def t_commit_does_not_hold_up_others(s, svc):
    shop(s)
    c, d, e = Conn(svc), Conn(svc), Conn(svc, 2001, 102)
    c.auth()
    d.good("SUBSCRIBE")
    n, m = c.plan("install", "paint"), d.plan("install", "edit")
    svc.hold()
    c.send("COMMIT plan=" + n)
    svc.held()
    for x in (d, e):
        t = time.monotonic()
        need(x.good("STATUS").values["busy"] == "1", "not busy")
        need(ids(x.good("LIST what=available")) == ["edit", "paint"], "list")
        x.good("INFO id=org.likeos.edit")
        need(time.monotonic() - t < 5, "held up")
    e.bad("ENOTHING", "PLAN op=autoremove")
    a = d.ask("COMMIT plan=" + m)
    need(a.status == "ELOCKED", a)
    a = d.ask("REFRESH")
    need(a.status in ("OK", "ELOCKED"), a)
    # Other words than CANCEL wait for the end.
    c.send("STATUS")
    svc.go()
    need(c.answer().status == "OK", "commit")
    need(c.answer().values["busy"] == "0", "still busy")
    need(d.event("changed"), "no event")
    # The plan made before is not what would happen now.
    a = d.ask("COMMIT plan=" + m)
    need(a.status in ("ESTALE", "OK"), a)
    need("paint" in s.installed(), s.installed())
    d.close()
    svc.idle()
    s.check()


@with_service()
def t_cancel_commit(s, svc):
    """Too late, once the first file was changed."""
    shop(s)
    c = Conn(svc)
    c.auth()
    n = c.plan("install", "paint")
    svc.hold()
    c.send("COMMIT plan=" + n)
    svc.held()
    c.send("CANCEL")
    c.send("CANCEL")
    time.sleep(0.2)
    svc.go()
    need(c.answer().status == "OK", "stopped in the middle")
    need(s.installed() == {"paint": "explicit"}, s.installed())
    c.good("STATUS")
    c.quiet(0.2)
    s.check()


@with_service()
def t_disconnect_in_commit(s, svc):
    """A commit that has begun is completed though its client goes."""
    shop(s)
    before = s.digest()
    for how in ("close", "half"):
        c = Conn(svc)
        c.auth()
        svc.rearm()
        svc.hold()
        c.send("COMMIT plan=" + c.plan("install", "paint"))
        svc.held()
        if how == "half":
            c.s.shutdown(socket.SHUT_WR)
        else:
            c.close()
        time.sleep(0.1)
        w = Conn(svc)
        need(w.good("STATUS").values["busy"] == "1", "gave up")
        svc.go()
        svc.idle()
        s.check()
        need(s.installed() == {"paint": "explicit"}, s.installed())
        s.yes("remove", "paint")
        same(s, before)
        need(w.good("STATUS").values["busy"] == "0", "still busy")


@with_service()
def t_disconnect_late(s, svc):
    """The same, when the client goes after the first change."""
    s.publish("many", files={"share/%d" % i: "%d\n" % i for i in range(20)},
              puts=[("link", "/usr/share/many%d" % i, "share/%d" % i)
                    for i in range(20)])
    s.refresh()
    c = Conn(svc)
    c.auth()
    c.send("COMMIT plan=" + c.plan("install", "many"))
    while True:
        l = c.line()
        need(l.startswith("PROGRESS "), l)
        if "phase=commit" in l and "done=0" not in l or "phase=finish" in l:
            break
    c.close()
    svc.idle()
    need(s.installed() == {"many": "explicit"}, s.installed())
    s.check()


@with_service()
def t_shutdown(s, svc):
    shop(s)
    c, d = Conn(svc), Conn(svc)
    c.auth()
    n = c.plan("install", "paint")
    d.plan("install", "edit")           # waits for an answer for ever
    svc.hold()
    c.send("COMMIT plan=" + n)
    svc.held()
    svc.p.terminate()
    time.sleep(0.3)
    need(svc.p.poll() is None, "left a commit alone")
    svc.go()
    need(svc.p.wait(20) == 0, "exit status")
    s.check()
    need(s.installed() == {"paint": "explicit"}, s.installed())
    # And again: a new one starts, on the old address.
    svc.rearm()
    svc.start()
    Conn(svc).good("STATUS")


@with_service()
def t_killed(s, svc):
    """The commit's process dies in the middle: completed by another."""
    shop(s)
    c = Conn(svc)
    c.auth()
    svc.hold()
    c.send("COMMIT plan=" + c.plan("install", "paint"))
    svc.held()
    svc.rearm()
    for i in svc.children():
        os.kill(i, 9)
    need(c.answer().status == "EIO", "no word")
    svc.idle()
    s.check()
    need(s.installed() == {"paint": "explicit"}, s.installed())
    # The service dies with it; the next one does that when it starts.
    svc.hold()
    c.send("COMMIT plan=" + c.plan("remove", "paint"))
    svc.held()
    children = svc.children()
    svc.kill()
    for i in children:
        os.kill(i, 9)
    svc.rearm()
    svc.start()
    svc.until(lambda: svc.said().count("put in order") == 2, "recovery")
    svc.idle()
    s.check()
    need(not s.installed(), s.installed())


@with_service()
def t_events(s, svc):
    shop(s)
    time.sleep(0.5)                         # the shop was opened just now
    c, d = Conn(svc), Conn(svc, 2001, 102)
    c.good("SUBSCRIBE")
    c.good("LIST what=installed")
    c.quiet()
    s.yes("install", "paint")               # root's command line
    need(c.event("changed"), "not told of a change by others")
    need(ids(c.good("LIST what=installed")) == ["paint"], "list")
    s.refresh()
    need(c.event("index"), "not told of a new index")
    s.run("list")
    c.quiet()                               # looking changes nothing
    need(d.good("STATUS") and not d.events, "told without asking")
    d.quiet(0.1)


# --- limits -------------------------------------------------------------------------------

@with_service(STALL_MS=700)
def t_slow_reader(s, svc):
    for i in range(30):
        s.publish("app%d" % i, description="long " * 1500,
                  files={"share/a": "a"})
    s.refresh()
    c, d = Conn(svc), Conn(svc, 2001, 102)
    c.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    size = len("".join(c.good("LIST what=available").lines))
    need(size > 200000, "too little to be slow with: %d" % size)

    def rss():
        with open("/proc/%d/statm" % svc.p.pid) as f:
            return int(f.read().split()[1]) * 4096
    before = rss()
    # Reads slowly, but reads: gets everything.
    c.send(b"LIST what=available\n" * 6)
    got = b""
    while got.count(b"\nOK\n") + got.startswith(b"OK\n") < 6:
        d1 = c.s.recv(30000)
        need(d1, "given up though it was reading")
        got += d1
        time.sleep(0.005)
        if len(got) < 60000:
            d.good("STATUS")
    # Reads nothing any more: ends, and nobody else notices.
    c.send(b"LIST what=available\n" * 6)
    t = time.monotonic()
    while time.monotonic() - t < 0.5:
        d.good("STATUS")
    need(rss() - before < 40 << 20, "memory: %d" % (rss() - before))
    svc.until(lambda: len(svc.children()) == 0, "given up")
    svc.idle()


@with_service()
def t_limits(s, svc):
    shop(s)
    mine = [Conn(svc) for _ in range(8)]
    c = Conn(svc, hello=False)
    need(c.ended()[0].startswith("ERR ELOCKED "), "a ninth connection")
    other = Conn(svc, 2001, 102)
    other.good("STATUS")
    # Root is served, however many connections it has, ...
    roots = [Conn(svc, 0, 555) for _ in range(12)]
    roots[-1].good("STATUS")
    # ... until there are too many of all.
    rest = []
    for i in range(64 - 8 - 1 - 12):
        rest.append(Conn(svc, 4000 + i // 8, 555))
    c = Conn(svc, 5000, 555, hello=False)
    need(c.ended()[0].startswith("ERR ELOCKED "), "too many connections")
    for x in rest:
        x.close()
    svc.until(lambda: svc.fds() < 40, "closed ones are forgotten")
    # Everybody at once.
    for _ in range(3):
        for x in mine + roots:
            x.send("PLAN op=install id=org.likeos.edit")
        for x in mine + roots:
            a = x.answer()
            need(a.status == "OK", a)
    need(len(svc.children()) <= 20, svc.children())
    for x in mine + roots:
        x.close()
    svc.idle()
    # Again and again: nothing adds up.
    before = svc.fds()
    for i in range(100):
        c = Conn(svc)
        c.send("LIST what=available")
        c.close()
    svc.idle()
    svc.until(lambda: svc.fds() <= before, "closed ones are forgotten")


@with_service()
def t_second_service(s, svc):
    p = subprocess.run([os.environ["LIKEPKG_DAEMON"], "-f"], env=svc.env,
                       stderr=subprocess.PIPE, timeout=20)
    need(p.returncode == 1 and b"another likepkgd is running" in p.stderr,
         p.stderr)
    Conn(svc).good("STATUS")


# --- the client library, and the command ------------------------------------------------------

def client(svc, *args, uid=2000, pid=100, rc=0, **env):
    e = dict(svc.env, LIKEPKG_TEST_SOCKET=svc.socket,
             LIKEPKG_TEST_PEER="%d.%d" % (uid, pid),
             LIKEPKG_TEST_ROOT=svc.sys.root, **env)
    p = subprocess.run(args, env=e, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                       timeout=60)
    out = p.stdout.decode(errors="replace")
    need("Sanitizer" not in out and "runtime error" not in out, out)
    need(p.returncode == rc, "%s: exit status %d\n%s" % (
        args[1:], p.returncode, out))
    return out


@with_service()
def t_library(s, svc):
    shop(s)
    tool = s.make("tool")
    bad = s.make("tool", needs=["org.likeos.nowhere"])
    out = client(svc, os.environ["LIKEPKG_CLIENT"], "all", tool, bad)
    need("client: passed" in out, out)
    svc.idle()
    s.check()


class Liar:
    """Something that speaks almost the protocol."""
    def __init__(self, top, r):
        self.path = os.path.join(os.environ["LIKEPKG_SOCKETS"],
                                 "liar-%d" % os.getpid())
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.bind(self.path)
        self.s.listen(8)
        self.r = r

    def lines(self):
        r = self.r
        good = ["PACKAGE id=org.a name=A version=1 kind=library installed=1",
                "PACKAGE id=org.b kind=application description=%41%0a",
                "DEP id=org.a name=org.b version=%3E1",
                "PROVIDES id=org.b name=x version=1",
                "NEEDEDBY id=org.c name=C", "FILE path=/a%20b",
                "OP kind=remove id=org.a name=A version= old=1 change=-5",
                "KEPT id=org.a name=A by=B%0aC", "WARNING text=w",
                "PROGRESS phase=commit id=a name=A done=1 total=2",
                "EVENT changed", "EVENT index",
                "OK plan=1 download=2 change=-3", "OK", "OK time=5",
                "ERR EPERM no", "ERR EAUTH", "ERR"]
        out = []
        for _ in range(r.randrange(8)):
            l = bytearray(r.choice(good).encode())
            for _ in range(r.choice((0, 0, 1, 4))):
                at = r.randrange(len(l) + 1)
                k = r.randrange(3)
                if k == 0:
                    l[at:at] = r.choice((b"%", b"=", b" ", b"\0", b"\xff",
                                         b"id=", b"kind=", b"%00", b"\n"))
                elif k == 1:
                    del l[at:at + r.randrange(6)]
                elif at < len(l):
                    l[at] = r.randrange(256)
            out.append(bytes(l))
        if r.randrange(3):
            out.append(r.choice((b"OK", b"OK plan=1", b"ERR EIO x")))
        return b"\n".join(out) + b"\n" * r.randrange(1, 3)

    def serve(self, n):
        for _ in range(n):
            c, _ = self.s.accept()
            c.settimeout(5)
            try:
                c.recv(65536)
                c.sendall(b"OK version=1\n" if self.r.randrange(8)
                          else self.lines())
                while c.recv(65536):
                    c.sendall(self.lines())
                    if not self.r.randrange(6):
                        break
                    if not self.r.randrange(60):
                        c.sendall(b"x" * MAX)
            except OSError:
                pass
            c.close()


def t_lying_service(s):
    n = 300
    liar = Liar(s.top, random.Random(
        int(os.environ.get("LIKEPKG_TEST_SEED", "1"))))
    e = dict(os.environ, LIKEPKG_TEST_SOCKET=liar.path)
    with open(s.top + "/out", "w+b") as out:
        p = subprocess.Popen([os.environ["LIKEPKG_CLIENT"], "endure", str(n)],
                             env=e, stdout=out, stderr=out)
        liar.s.settimeout(20)
        try:
            liar.serve(n)
        except TimeoutError:
            pass
        rc = p.wait(20)
        os.unlink(liar.path)
        out.seek(0)
        text = out.read().decode(errors="replace")
        need(rc == 0 and "client: passed" in text, text[-3000:])


class Terminal:
    """The command as a user of the terminal has it."""
    def __init__(self, svc, *args):
        self.pid, self.fd = os.forkpty()
        if not self.pid:
            e = dict(svc.env, LIKEPKG_TEST_SOCKET=svc.socket,
                     LIKEPKG_TEST_PEER="2000.100",
                     LIKEPKG_TEST_ROOT=svc.sys.root)
            os.execve(os.environ["LIKEPKG_BIN"],
                      (os.environ["LIKEPKG_BIN"],) + args, e)
        self.out = ""
        self.at = 0             # what was expected already

    def expect(self, text):
        while text not in self.out[self.at:]:
            try:
                d = os.read(self.fd, 4096)
            except OSError:
                d = b""
            need(d, "\"%s\" never came:\n%s" % (text, self.out))
            self.out += d.decode(errors="replace")
        self.at = self.out.index(text, self.at) + len(text)

    def type(self, text):
        os.write(self.fd, text.encode())

    def end(self):
        while True:
            try:
                d = os.read(self.fd, 4096)
            except OSError:
                break
            if not d:
                break
            self.out += d.decode(errors="replace")
        os.close(self.fd)
        st = os.waitstatus_to_exitcode(os.waitpid(self.pid, 0)[1])
        need("Sanitizer" not in self.out, self.out)
        return st


@with_service()
def t_command(s, svc):
    shop(s)
    b = os.environ["LIKEPKG_BIN"]
    out = client(svc, b, "list", "--available")
    need("org.likeos.edit" in out and "gtk" not in out, out)
    out = client(svc, b, "search", "pai")
    need("org.likeos.paint" in out, out)
    need("Needs:         org.likeos.lib.gtk" in client(svc, b, "info", "edit"),
         "info")
    tool = s.make("tool")
    need("org.likeos.tool" in client(svc, b, "info", tool), "file info")
    need("no terminal" in client(svc, b, "--yes", "install", "paint", rc=1),
         "asked nobody")

    t = Terminal(svc, "install", "edit")
    t.expect("Continue? [y/N]")
    t.type("y\n")
    t.expect("Administrator password:")
    t.type("nonsense\n")
    t.expect("wrong")
    t.expect("Administrator password:")
    t.type(PASSWORD + "\n")
    need(t.end() == 0 and "Done." in t.out, t.out)
    need(PASSWORD not in t.out and "nonsense" not in t.out,
         "the password was shown: " + t.out)
    need("edit" in s.installed(), s.installed())
    out = client(svc, b, "list")
    need("org.likeos.edit" in out, out)
    hello = s.sql("SELECT file_path FROM files WHERE file_path LIKE "
                  "'%edit%/share/hello'")[0][0]
    need("edit" in client(svc, b, "owner", hello), "owner")
    client(svc, b, "verify")
    need(hello in client(svc, b, "files", "edit"), "files")
    # Now it is known for a while.
    need("Done." in client(svc, b, "--yes", "install", tool), "from a file")
    need("one package file at a time" in client(
        svc, b, "--yes", "install", tool, "paint", rc=1), "two")
    need("only root" in client(svc, b, "--yes", "--force", "remove", "tool",
                               rc=1), "force")
    out = client(svc, b, "--yes", "--reinstall", "install", tool)
    need("Done." in out, out)
    need("Done." in client(svc, b, "--yes", "remove", "edit", "tool"), "gone")
    client(svc, b, "refresh")
    client(svc, b, "--json", "list")
    json.loads(client(svc, b, "--json", "info", "paint"))
    svc.idle()
    s.check()


@with_service()
def t_command_wrong_and_interrupted(s, svc):
    shop(s)
    t = Terminal(svc, "--yes", "install", "paint")
    for _ in range(3):
        t.expect("Administrator password:")
        t.type("x\n")
    need(t.end() == 1 and "wrong" in t.out, t.out)
    t = Terminal(svc, "--yes", "install", "paint")
    t.expect("Administrator password:")
    t.type("\x03")
    need(t.end() == 1 and "cancel" in t.out, t.out)
    svc.hold()
    t = Terminal(svc, "--yes", "install", "paint")
    t.expect("Administrator password:")
    t.type(PASSWORD + "\n")
    svc.held()
    t.type("\x03")
    time.sleep(0.5)
    svc.go()
    # Too late for that, and it says so.
    need(t.end() == 0 and "Done." in t.out and s.installed(), t.out)
    svc.idle()
    s.check()


def t_command_without_service(s):
    shop(s)
    e = dict(os.environ, LIKEPKG_TEST_SOCKET=s.top + "/none",
             LIKEPKG_TEST_ROOT=s.root)
    b = os.environ["LIKEPKG_BIN"]
    p = subprocess.run([b, "--yes", "install", "paint"], env=e,
                       stderr=subprocess.PIPE, stdout=subprocess.PIPE)
    need(p.returncode == 1 and b"is not running" in p.stderr, p.stderr)


if __name__ == "__main__":
    main(globals())
