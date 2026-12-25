import base64, binascii, hashlib, ipaddress, json, os, re, socket, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
FILES = {
    "/": ("page.html", "text/html; charset=utf-8"),
    "/page.css": ("page.css", "text/css; charset=utf-8"),
    "/page.js": ("page.js", "text/javascript; charset=utf-8"),
    "/hanken-grotesk.woff2": ("hanken-grotesk.woff2", "font/woff2"),
}


class Page(BaseHTTPRequestHandler):
    station = None
    signed_in = {}
    guessing = threading.Lock()

    def allowed_host(self):
        host = re.sub(r":\d+$", "", self.headers.get("Host", "")).strip("[]").lower()
        name = socket.gethostname().lower()
        if host in ("localhost", name, name + ".local"):
            return True
        try:
            ipaddress.ip_address(host)
            return True
        except ValueError:
            return False

    def allowed_user(self):
        settings = self.station.settings
        if not settings.password:
            return True
        header = self.headers.get("Authorization", "")
        if not header.startswith("Basic "):
            return False
        key = hashlib.sha256(header.encode()).digest()
        if self.signed_in.get(key) == settings.password:
            return True
        try:
            password = base64.b64decode(header[6:], validate=True).decode().partition(":")[2]
        except (binascii.Error, UnicodeDecodeError):
            return False
        with self.guessing:
            if settings.password_matches(password):
                self.signed_in.clear()
                self.signed_in[key] = settings.password
                return True
            time.sleep(1)
        return False

    def answer(self, code, body, kind="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        if code == 401:
            self.send_header("WWW-Authenticate", 'Basic realm="Station", charset="UTF-8"')
        self.end_headers()
        self.wfile.write(data)

    def refused(self):
        if not self.allowed_host():
            self.answer(403, {"error": "unknown host name"})
        elif not self.allowed_user():
            self.answer(401, {"error": "wrong password"})
        else:
            return False
        return True

    def do_GET(self):
        if self.refused():
            return
        if self.path in FILES:
            name, kind = FILES[self.path]
            with open(os.path.join(HERE, name), "rb") as f:
                self.answer(200, f.read(), kind)
        elif self.path == "/status":
            self.answer(200, self.station.status())
        elif self.path == "/meters":
            self.answer(200, self.station.meters() or {})
        elif self.path == "/events":
            self.answer(200, list(self.station.events))
        else:
            self.answer(404, {"error": "not found"})

    def do_POST(self):
        if self.refused():
            return
        size = int(self.headers.get("Content-Length") or 0)
        if self.headers.get("Content-Type") != "application/json":
            self.answer(403, {"error": "not allowed"})
        elif self.path not in ("/settings", "/password") or not 0 < size <= 8192:
            self.answer(400, {"error": "bad request"})
        else:
            try:
                body = json.loads(self.rfile.read(size))
                if not isinstance(body, dict):
                    raise ValueError("expected settings")
                if self.path == "/settings":
                    self.station.update(body)
                else:
                    with self.station.lock:
                        self.station.settings.set_password(body.get("password"))
                self.answer(200, self.station.status())
            except ValueError as e:
                self.answer(400, {"error": str(e)})

    def log_message(self, *args):
        pass


def serve(station, port):
    Page.station = station
    server = ThreadingHTTPServer(("0.0.0.0", port), Page)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
