#!/usr/bin/env python3
"""
https.py - repositories on a server, honest and otherwise

The server runs here, on the loopback address, with certificates of an
authority made for the occasion; the test build of the engine trusts that
one ($LIKEPKG_TEST_CA).

Copyright (C) 2026 The LikeOS Project
"""

import datetime
import http.server
import ipaddress
import os
import ssl
import threading
import time

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID

from svc import Conn, with_service
from testlib import main, need


# --- certificates -------------------------------------------------------------

class Authority:
    def __init__(self, name):
        self.key = ec.generate_private_key(ec.SECP256R1())
        self.name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
        self.cert = self.sign(self.name, self.key, ca=True)

    def sign(self, name, key, hosts=(), days=(-1, 30), ca=False):
        now = datetime.datetime.now(datetime.timezone.utc)
        b = x509.CertificateBuilder().subject_name(name) \
            .issuer_name(self.name).public_key(key.public_key()) \
            .serial_number(x509.random_serial_number()) \
            .not_valid_before(now + datetime.timedelta(days[0])) \
            .not_valid_after(now + datetime.timedelta(days[1])) \
            .add_extension(x509.BasicConstraints(ca, None), True)
        if hosts:
            b = b.add_extension(x509.SubjectAlternativeName(
                [x509.IPAddress(ipaddress.ip_address(h)) if h[0].isdigit()
                 else x509.DNSName(h) for h in hosts]), False)
        return b.sign(self.key, hashes.SHA256())

    def write(self, path):
        with open(path, "wb") as f:
            f.write(self.cert.public_bytes(serialization.Encoding.PEM))
        return path

    def server(self, path, hosts=("localhost",), days=(-1, 30)):
        """A server's certificate and key, in one file."""
        key = ec.generate_private_key(ec.SECP256R1())
        cert = self.sign(x509.Name([x509.NameAttribute(
            NameOID.COMMON_NAME, hosts[0])]), key, hosts, days)
        with open(path, "wb") as f:
            f.write(key.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.PKCS8,
                serialization.NoEncryption()))
            f.write(cert.public_bytes(serialization.Encoding.PEM))
        return path


# --- the server ---------------------------------------------------------------------

class Server:
    """Serves a directory; odd[path] is a function (handler, data) that
    answers instead."""
    def __init__(self, folder, pem=None):
        srv = self
        srv.odd, srv.asked, srv.agents = {}, [], set()
        srv.stopping = False

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            timeout = 20

            def log_message(self, *args):
                pass

            def do_GET(self):
                name = self.path.lstrip("/")
                srv.asked.append(name)
                srv.agents.add(self.headers.get("User-Agent"))
                try:
                    with open(os.path.join(folder, name), "rb") as f:
                        data = f.read()
                except OSError:
                    data = None
                try:
                    if name in srv.odd:
                        srv.odd[name](self, data)
                    elif data is None:
                        self.send_error(404)
                    else:
                        self.give(data)
                except OSError:         # the client has gone
                    self.close_connection = True

            def give(self, data, length=None):
                self.send_response(200)
                self.send_header("Content-Length",
                                 str(len(data) if length is None else length))
                self.end_headers()
                self.wfile.write(data)

        class Quiet(http.server.ThreadingHTTPServer):
            daemon_threads = True

            def handle_error(self, request, address):
                pass            # a handshake the client did not finish

        self.http = Quiet(("127.0.0.1", 0), Handler)
        if pem:
            c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            c.load_cert_chain(pem)
            self.http.socket = c.wrap_socket(
                self.http.socket, server_side=True,
                do_handshake_on_connect=False)
        self.port = self.http.server_address[1]
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def url(self, host="localhost", scheme="https"):
        return "%s://%s:%d/" % (scheme, host, self.port)

    def close(self):
        self.stopping = True
        self.http.shutdown()
        self.http.server_close()


def use(s, url):
    s.write("/etc/likeos/packages/repositories.conf", "url = %s\n" % url)


def fill(s):
    s.publish("app", files={"share/a": os.urandom(300000)})
    s.publish("small")
    s.refresh(icons=["org.likeos.app"])     # from the directory


def with_server(fn):
    """fn(s, server, authority), with an honest server in use."""
    def test(s):
        fill(s)
        ca = Authority("Test authority")
        env = {"LIKEPKG_TEST_CA": ca.write(s.top + "/ca.pem")}
        srv = Server(s.repo, ca.server(s.top + "/good.pem"))
        run = s.run
        s.run = lambda *a, **k: run(*a, env=dict(env, **k.pop("env", {})),
                                    **k)
        os.environ.update(env)
        use(s, srv.url())
        try:
            fn(s, srv, ca)
        finally:
            srv.close()
    return test


# --- certificates that are good, and others -------------------------------------------

@with_server
def t_good(s, srv, ca):
    s.run("refresh")
    need("index.json" in srv.asked and "index.json.sig" in srv.asked,
         srv.asked)
    need(srv.agents == {"likepkg/1"}, "says more than needed: %s" % srv.agents)
    s.yes("install", "app")
    need("app.lpkg" in srv.asked, srv.asked)
    need(s.installed() == {"app": "explicit"}, s.installed())


@with_server
def t_bad_certificates(s, srv, ca):
    s.run("refresh")
    old = s.serial
    s.publish("new")
    other = Authority("Test authority")     # the same name, another key
    for what, pem, host in (
            ("another host", ca.server(s.top + "/1.pem", ("example.org",)),
             "localhost"),
            ("a longer name", ca.server(s.top + "/2.pem",
                                        ("localhost.example.org",)),
             "localhost"),
            ("an address", srv, "127.0.0.1"),
            ("expired", ca.server(s.top + "/3.pem", days=(-9, -1)),
             "localhost"),
            ("not valid yet", ca.server(s.top + "/4.pem", days=(1, 9)),
             "localhost"),
            ("unknown authority", other.server(s.top + "/5.pem"),
             "localhost"),
            ("no encryption", None, "localhost")):
        x = srv if pem is srv else Server(s.repo, pem)
        asked = len(x.asked)
        use(s, x.url(host))
        s.run("refresh", rc=1, says="likepkg: ")
        s.refuse("--reinstall", "install", "app")
        need(len(x.asked) == asked, "%s: asked for %s" % (what, x.asked))
        if x is not srv:
            x.close()
    # Known to nobody but the test: the usual authorities do not help.
    use(s, srv.url())
    s.run("refresh", rc=1, env={"LIKEPKG_TEST_CA": "/dev/null"})
    s.run("refresh")
    need(old == s.serial, "the repository was not touched")
    s.run("list", "--available", says="org.likeos.app")


def t_plain_http_refused(s):
    fill(s)
    srv = Server(s.repo)
    for url in (srv.url(scheme="http"), srv.url(scheme="ftp"),
                "file://" + s.repo[1:]):
        use(s, url)
        s.run("refresh", rc=1)
    need(not srv.asked, srv.asked)
    srv.close()


# --- answers ------------------------------------------------------------------------------

def redirect(to):
    def answer(h, data):
        h.send_response(302)
        h.send_header("Location", to)
        h.send_header("Content-Length", "0")
        h.end_headers()
    return answer


@with_server
def t_redirects(s, srv, ca):
    s.run("refresh")
    plain = Server(s.repo)
    more = Server(s.repo, ca.server(s.top + "/more.pem"))
    wrong = Server(s.repo, ca.server(s.top + "/wrong.pem", ("a.example",)))
    for to in (plain.url(scheme="http") + "app.lpkg",
               "file://%s/app.lpkg" % s.repo, wrong.url() + "app.lpkg",
               srv.url() + "app.lpkg"):     # for ever
        srv.odd["app.lpkg"] = redirect(to)
        s.refuse("install", "app")
    need(not plain.asked and not wrong.asked, "followed")
    srv.odd["app.lpkg"] = redirect(more.url() + "app.lpkg")
    s.yes("install", "app")                 # to another place, safely
    need(more.asked == ["app.lpkg"], more.asked)
    srv.odd["index.json"] = redirect(plain.url(scheme="http") + "index.json")
    s.run("refresh", rc=1)
    need(not plain.asked, "followed")
    for x in (plain, more, wrong):
        x.close()


@with_server
def t_damaged(s, srv, ca):
    s.run("refresh")

    def cut(h, data):
        h.give(data[:len(data) // 2], len(data))
        h.close_connection = True

    def short(h, data):
        h.give(data[:-1])

    def altered(h, data):
        h.give(data[:5000] + bytes([data[5000] ^ 1]) + data[5001:])

    def longer(h, data):
        h.give(data + b"x")

    def endless(h, data):
        h.send_response(200)
        h.send_header("Connection", "close")
        h.end_headers()
        h.close_connection = True
        while not srv.stopping:
            h.wfile.write(data)

    def swapped(h, data):
        with open(s.repo + "/small.lpkg", "rb") as f:
            h.give(f.read())

    def error(h, data):
        h.send_error(500)

    def nothing(h, data):
        h.close_connection = True

    def older(h, data):
        h.give(before)
    for odd in (cut, short, altered, longer, endless, swapped, error,
                nothing):
        srv.odd = {"app.lpkg": odd}
        s.refuse("install", "app")
    for odd in (cut, short, altered, endless, error, nothing):
        for name in ("index.json", "index.json.sig"):
            srv.odd = {name: odd}
            if odd is altered and name.endswith("sig"):
                continue        # it is shorter than that
            s.run("refresh", rc=1)
            s.run("list", "--available", says="org.likeos.app")
    # The packages are still what the first list said.
    srv.odd = {}
    s.yes("install", "app")
    with open(s.repo + "/index.json", "rb") as f:
        before = f.read()
    with open(s.repo + "/index.json.sig", "rb") as f:
        sig = f.read()
    # An older list, honestly signed, is not taken back.
    s.publish("app", "2.0")
    s.refresh()
    srv.odd = {"index.json": older,
               "index.json.sig": lambda h, d: h.give(sig)}
    s.run("refresh", rc=1)
    s.run("list", "--updates", says="2.0")


@with_server
def t_pieces(s, srv, ca):
    """Without a length, in pieces."""
    def pieces(h, data):
        h.send_response(200)
        h.send_header("Transfer-Encoding", "chunked")
        h.end_headers()
        for i in range(0, len(data), 7001):
            p = data[i:i + 7001]
            h.wfile.write(b"%x\r\n%s\r\n" % (len(p), p))
        h.wfile.write(b"0\r\n\r\n")
    srv.odd = {n: pieces for n in ("index.json", "index.json.sig",
                                   "app.lpkg")}
    s.run("refresh")
    s.yes("install", "app")


# --- through the service ----------------------------------------------------------------------

def slowly(srv):
    """A little at a time, for longer than any test waits."""
    def answer(h, data):
        h.send_response(200)
        h.send_header("Content-Length", str(len(data)))
        h.end_headers()
        for i in range(0, len(data), 50):
            if srv.stopping:
                return
            h.wfile.write(data[i:i + 50])
            time.sleep(0.05)
    return answer


@with_server
def t_cancel_download(s, srv, ca):
    s.run("refresh")
    before = s.digest()

    @with_service()
    def inner(s, svc):
        c, d = Conn(svc), Conn(svc, 2001, 102)
        c.auth()
        n = c.plan("install", "app")
        srv.odd["app.lpkg"] = slowly(srv)

        def begin():
            c.send("COMMIT plan=" + n)
            while True:
                l = c.line()
                need(l.startswith("PROGRESS phase=download"), l)
                if "done=0 " not in l:
                    return
        begin()
        t = time.monotonic()
        need(d.good("STATUS").values["busy"] == "1", "not busy")
        d.good("LIST what=available")
        d.plan("install", "small")
        need(time.monotonic() - t < 3, "a download holds up others")
        c.send("CANCEL")
        t = time.monotonic()
        need(c.answer().status == "ECANCELLED", "not cancelled")
        need(time.monotonic() - t < 3, "took long to cancel")
        need(d.good("STATUS").values["busy"] == "0", "still busy")
        # The same plan again; and the user turns the machine off.
        begin()
        c.close()
        d.close()
        svc.idle()
        # A new list.
        c = Conn(svc)
        srv.odd["index.json"] = slowly(srv)
        c.send("REFRESH")
        time.sleep(0.2)
        c.send("CANCEL")
        need(c.answer().status == "ECANCELLED", "refresh not cancelled")
        c.send("REFRESH")
        time.sleep(0.2)
        c.close()
        svc.idle()
        # At last without haste.
        srv.odd = {}
        c = Conn(svc)
        c.good("REFRESH")
        n = c.plan("install", "app")
        # A shutdown does not wait for a slow server.
        srv.odd["app.lpkg"] = slowly(srv)
        c.auth()
        begin()
        svc.p.terminate()
        t = time.monotonic()
        need(svc.p.wait(20) == 0 and time.monotonic() - t < 3,
             "took long to end")
        svc.start()
        svc.idle()
        need(s.digest() == before, "traces are left")
        s.check()
        srv.odd = {}
        c = Conn(svc)
        c.auth()
        c.commit(c.plan("install", "app"))
        need(s.installed() == {"app": "explicit"}, s.installed())
    inner(s)


if __name__ == "__main__":
    main(globals())
