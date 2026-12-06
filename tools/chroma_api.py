#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""chroma-api: talk to a running Chroma (see API.md).

  chroma-api help                               every method, its parameters
  chroma-api call doc.info                      a method; parameters as JSON
  chroma-api call draw.rect '{"rect": [10, 10, 100, 50], "color": "#ff0000"}'
  chroma-api eval script.js                     run JavaScript in Chroma (- reads stdin)
  chroma-api image out.png [--max-side N]       the image (flattened) as a PNG
  chroma-api screenshot view.png [--width W]    the canvas as you see it
  chroma-api watch                              print every change as it happens

Connects to the local socket of the Chroma running on this computer ($CHROMA_API, else
$XDG_RUNTIME_DIR/chroma-api.sock), or with --host/--port to a LAN session as an API client
(password: --password or $CHROMA_PASSWORD).

As a module:  from chroma_api import Chroma;  c = Chroma();  c.call("doc.info")
              c.draw.rect(rect=[0, 0, 10, 10], color="red")  works too.
"""
import base64, hashlib, hmac, json, os, socket, sys


class ChromaError(RuntimeError):
    pass


def default_socket():
    if os.environ.get("CHROMA_API"):
        return os.environ["CHROMA_API"]
    run = os.environ.get("XDG_RUNTIME_DIR") or "/tmp"
    return os.path.join(run, "chroma-api.sock")


class Chroma:
    def __init__(self, path=None, host=None, port=47801, password=None, name=None, timeout=120):
        name = name or os.environ.get("CHROMA_API_NAME") or "chroma-api"
        if host:
            self.sock = socket.create_connection((host, port), timeout=timeout)
        else:
            self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.sock.settimeout(timeout)
            p = path or default_socket()
            try:
                self.sock.connect(p)
            except OSError as e:
                raise ChromaError(f"no Chroma listening on {p} ({e.strerror}); is Chroma running with Collaborate > Local API on?")
        self.buf = b""
        self.next_id = 1
        self.events = []
        if not host:   # (who the steps made through this connection are credited to, in Chroma's History)
            self._send({"name": name})
        else:
            hello = self._read()
            if hello.get("hello") != "chroma":
                raise ChromaError(f"not a Chroma session: {hello}")
            pw = password if password is not None else os.environ.get("CHROMA_PASSWORD", "")
            code = hmac.new(pw.encode(), base64.b64decode(hello["nonce"]), hashlib.sha256).hexdigest()
            self._send({"auth": code, "name": name, "role": "api"})
            w = self._read()
            if not w.get("welcome"):
                raise ChromaError(w.get("error", "not admitted"))

    def _send(self, obj):
        self.sock.sendall(json.dumps(obj, separators=(",", ":")).encode() + b"\n")

    def _read(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(1 << 20)
            if not chunk:
                raise ChromaError("Chroma closed the connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def call(self, method, params=None, **kw):
        rid = self.next_id
        self.next_id += 1
        self._send({"id": rid, "method": method, "params": dict(params or {}, **kw)})
        while True:
            msg = self._read()
            if msg.get("id") == rid:
                if "error" in msg:
                    raise ChromaError(f"{method}: {msg['error']}")
                return msg.get("result")
            if "event" in msg:
                self.events.append(msg)

    def subscribe(self):
        self._send({"id": 0, "subscribe": True})

    def next_event(self):
        if self.events:
            return self.events.pop(0)
        while True:
            msg = self._read()
            if "event" in msg:
                return msg

    def eval(self, code):
        return self.call("script.eval", code=code)

    def __getattr__(self, group):   # c.draw.rect(rect=...) -> call("draw.rect", ...)
        if group.startswith("_"):
            raise AttributeError(group)
        outer = self

        class _Group:
            def __getattr__(self, fn):
                return lambda params=None, **kw: outer.call(f"{group}.{fn}", params, **kw)
        return _Group()

    def close(self):
        self.sock.close()


def main(argv):
    import argparse
    ap = argparse.ArgumentParser(prog="chroma-api", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--socket", help="local socket path")
    ap.add_argument("--host", help="LAN session host (as an API client)")
    ap.add_argument("--port", type=int, default=47801)
    ap.add_argument("--password")
    ap.add_argument("--name", help="who your steps are credited to in Chroma's History (default $CHROMA_API_NAME or chroma-api)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("help")
    c = sub.add_parser("call"); c.add_argument("method"); c.add_argument("params", nargs="?", default="{}")
    e = sub.add_parser("eval"); e.add_argument("file")
    i = sub.add_parser("image"); i.add_argument("out"); i.add_argument("--max-side", type=int, default=0)
    s = sub.add_parser("screenshot"); s.add_argument("out"); s.add_argument("--width", type=int, default=0); s.add_argument("--height", type=int, default=0)
    sub.add_parser("watch")
    a = ap.parse_args(argv)
    try:
        f = Chroma(path=a.socket, host=a.host, port=a.port, password=a.password, name=a.name)
        if a.cmd == "help":
            for m in f.call("api.help"):
                print(f"{m['method']:22} {m['params']}\n{'':22} {m['doc']}")
        elif a.cmd == "call":
            print(json.dumps(f.call(a.method, json.loads(a.params)), indent=1))
        elif a.cmd == "eval":
            code = sys.stdin.read() if a.file == "-" else open(a.file).read()
            r = f.eval(code)
            for line in r.get("log", []):
                print(line)
            if r.get("value") is not None:
                print("=>", json.dumps(r["value"]))
        elif a.cmd in ("image", "screenshot"):   # (base64: works for a remote Chroma too)
            if a.cmd == "image":
                r = f.call("image.get", maxSide=a.max_side)
            else:
                r = f.call("view.screenshot", width=a.width, height=a.height)
            with open(a.out, "wb") as fh:
                fh.write(base64.b64decode(r["png"]))
            print(f"{a.out}: {r['width']}x{r['height']}")
        elif a.cmd == "watch":
            f.subscribe()
            while True:
                ev = f.next_event()
                ev.pop("data", None)
                print(json.dumps(ev), flush=True)
    except ChromaError as ex:
        print(f"chroma-api: {ex}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
