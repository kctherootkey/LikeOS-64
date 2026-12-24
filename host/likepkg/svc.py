"""
svc.py - likepkgd for the tests, and somebody who talks to it

A Service runs $LIKEPKG_DAEMON on the tree of a testlib.System, with login
sessions and callers that the test invents.  A Conn is a caller with a user
id and a process id of its choice, speaking the protocol by hand.

Copyright (C) 2026 The LikeOS Project
"""

import array
import os
import select
import shutil
import signal
import socket
import subprocess
import time
import urllib.parse

from testlib import need

DAEMON = os.environ["LIKEPKG_DAEMON"]
PASSWORD = "Ge heim%=\u00fc1"
MAX = 65536
WAIT = 30       # seconds, for anything that must come


def enc(s):
    b = s.encode() if isinstance(s, str) else s
    return "".join(chr(c) if 0x21 <= c <= 0x7e and c not in b"%="
                   else "%%%02X" % c for c in b)


class Answer:
    """What a request got: the lines before the last one, and that one."""
    def __init__(self, lines):
        self.lines = lines[:-1]
        self.word = lines[-1].split(" ")[0]
        rest = lines[-1].split(" ")[1:]
        self.status = "OK" if self.word == "OK" else rest[0]
        self.text = "" if self.word == "OK" else \
            urllib.parse.unquote(" ".join(rest[1:]))
        self.values = dict(t.split("=", 1) for t in rest if "=" in t)

    def all(self, word):
        """The result lines that begin with it, as dictionaries."""
        out = []
        for l in self.lines:
            t = l.split(" ")
            if t[0] == word:
                out.append({k: urllib.parse.unquote(v) for k, v in
                            (x.split("=", 1) for x in t[1:])})
        return out

    def __repr__(self):
        return "%s %s (%d lines)" % (self.status, self.text or self.values,
                                     len(self.lines))


class Conn:
    count = 0

    def __init__(self, svc, uid=2000, pid=100, hello=True):
        Conn.count += 1
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(WAIT)
        self.s.bind("\0lpd-test.%d.%d.%d-%d" % (uid, pid, os.getpid(),
                                                Conn.count))
        self.s.connect(svc.socket)
        self.buf = b""
        self.events = []
        if hello:
            a = self.ask("HELLO 1")
            need(a.status == "OK" and a.values == {"version": "1"}, a)

    def send(self, line, fds=()):
        data = line.encode() + b"\n" if isinstance(line, str) else line
        if fds:
            n = self.s.sendmsg([data], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                         array.array("i", fds))])
            data = data[n:]
        if data:
            self.s.sendall(data)

    def line(self, wait=WAIT):
        """The next line; "" at the end, None when nothing comes."""
        end = time.monotonic() + wait
        while b"\n" not in self.buf:
            left = end - time.monotonic()
            if left <= 0 or not select.select([self.s], [], [], left)[0]:
                return None
            try:
                d = self.s.recv(65536)
            except ConnectionResetError:
                d = b""
            if not d:
                return ""
            self.buf += d
        l, self.buf = self.buf.split(b"\n", 1)
        need(len(l) < MAX and all(0x20 <= c < 0x7f for c in l), l[:200])
        return l.decode()

    def answer(self):
        lines = []
        while True:
            l = self.line()
            need(l is not None, "no answer after %s" % lines[-3:])
            need(l, "the connection ended after %s" % lines[-3:])
            if l.startswith("EVENT "):
                need(not lines, "an event inside an answer")
                self.events.append(l[6:])
                continue
            lines.append(l)
            if l.startswith("ERR ") or l == "OK" or l.startswith("OK "):
                return Answer(lines)

    def ask(self, line, *fds):
        self.send(line, fds)
        return self.answer()

    def good(self, line, *fds):
        a = self.ask(line, *fds)
        need(a.status == "OK", "%s: %s" % (line, a))
        return a

    def bad(self, status, line, *fds, says=""):
        a = self.ask(line, *fds)
        need(a.status == status and says in a.text and a.text,
             "%s: %s, not %s \"%s\"" % (str(line)[:80], a, status, says))
        return a

    def ended(self):
        """The service closes the connection; the lines before that."""
        lines = []
        while True:
            l = self.line()
            need(l is not None, "the connection stays open")
            if not l:
                return lines
            lines.append(l)

    def event(self, name, wait=WAIT):
        end = time.monotonic() + wait
        while name not in self.events:
            l = self.line(max(0, end - time.monotonic()))
            if not l:
                return False
            need(l.startswith("EVENT "), l)
            self.events.append(l[6:])
        self.events = [e for e in self.events if e != name]
        return True

    def quiet(self, wait=0.6):
        l = self.line(wait)
        need(l is None and not self.events,
             "something came: %r %s" % (l, self.events))

    def auth(self, password=PASSWORD):
        return self.ask("AUTH password=" + enc(password))

    def plan(self, op, *ids, more=""):
        a = self.good("PLAN op=%s%s%s" % (
            op, "".join(" id=org.likeos." + i for i in ids), more))
        return a.values["plan"]

    def commit(self, number):
        return self.good("COMMIT plan=" + number)

    def close(self):
        self.s.close()


class Service:
    def __init__(self, sys_, sessions=((100, 1), (101, 1), (102, 2)), **env):
        self.sys = sys_
        self.proc = sys_.top + "/proc"
        # A path in a socket's address is short.
        self.dir = os.path.join(os.environ["LIKEPKG_SOCKETS"],
                                "%d" % os.getpid())
        self.socket = self.dir + "/socket"
        self.hold_at = sys_.top + "/hold"
        self.log = sys_.top + "/daemon.log"
        self.env = dict(
            os.environ, LIKEPKGD_TEST_ROOT=sys_.root,
            LIKEPKGD_TEST_SOCKET=self.socket, LIKEPKGD_TEST_PROC=self.proc,
            LIKEPKGD_TEST_HOLD=self.hold_at, LIKEPKGD_TEST_DELAY_MS="50",
            LIKEPKGD_TEST_RESERVE_MB="0", LIKEPKGD_TEST_PASSWORD=PASSWORD)
        self.env.update(("LIKEPKGD_TEST_" + k if k.isupper() and
                         not k.startswith("LIKEPKG") else k, str(v))
                        for k, v in env.items())
        for pid, session in sessions:
            self.process(pid, session)
        self.p = None
        self.start()

    def start(self):
        self.out = open(self.log, "ab")
        self.p = subprocess.Popen([DAEMON, "-f"], env=self.env,
                                  stdin=subprocess.DEVNULL,
                                  stdout=self.out, stderr=self.out)
        end = time.monotonic() + WAIT
        while True:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(self.socket)
                s.close()
                return
            except OSError:
                need(self.p.poll() is None and time.monotonic() < end,
                     "likepkgd does not start\n" + self.said())
                time.sleep(0.02)

    def process(self, pid, session, started=None):
        """Invent a process of a login session (None: of none)."""
        d = "%s/%d" % (self.proc, pid)
        os.makedirs(d, exist_ok=True)
        with open(d + "/stat", "w") as f:
            f.write("%d (a ) b) S %s %d 0 0\n" % (
                pid, " ".join(["1"] * 18), started or pid * 7))
        with open(d + "/sessionid", "w") as f:
            f.write("%d" % (4294967295 if session is None else session))

    def gone(self, pid):
        shutil.rmtree("%s/%d" % (self.proc, pid))

    def said(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def children(self):
        with open("/proc/%d/task/%d/children" % (self.p.pid,
                                                 self.p.pid)) as f:
            return [int(i) for i in f.read().split()]

    def fds(self):
        return len(os.listdir("/proc/%d/fd" % self.p.pid))

    def until(self, what, text):
        end = time.monotonic() + WAIT
        while not what():
            need(time.monotonic() < end, "never: " + text)
            time.sleep(0.02)

    def idle(self):
        """Every process that worked for a request has ended."""
        self.until(lambda: not self.children(), "all processes end")

    # A commit waits where it begins to change the system.

    def hold(self):
        open(self.hold_at + ".wanted", "w").close()

    def held(self):
        self.until(lambda: os.path.exists(self.hold_at + ".reached"),
                   "the commit begins")

    def go(self):
        os.unlink(self.hold_at + ".wanted")
        open(self.hold_at + ".go", "w").close()

    def rearm(self):
        for n in (".wanted", ".reached", ".go"):
            if os.path.exists(self.hold_at + n):
                os.unlink(self.hold_at + n)

    def stop(self):
        """End it as init does; it must have behaved."""
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)
        rc = self.p.wait(WAIT)
        self.out.close()
        out = self.said()
        need("Sanitizer" not in out and "runtime error" not in out, out)
        need(rc == 0, "likepkgd: exit status %d\n%s" % (rc, out))
        need(not os.path.exists(self.socket), "the socket is still there")

    def kill(self):
        if self.p and self.p.poll() is None:
            self.p.kill()
            self.p.wait()


def with_service(**kw):
    """For a test that gets the System and a Service on it."""
    def wrap(fn):
        def test(s):
            svc = Service(s, **kw)
            try:
                fn(s, svc)
                svc.stop()
            except BaseException:
                print("--- likepkgd\n" + svc.said()[-3000:])
                raise
            finally:
                svc.kill()
                shutil.rmtree(svc.dir, ignore_errors=True)
        return test
    return wrap
