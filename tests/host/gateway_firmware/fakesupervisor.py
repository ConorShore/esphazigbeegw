# SPDX-License-Identifier: AGPL-3.0-or-later
"""A Supervisor over HTTP with one Zigbee app that does nothing, for tests and for development:

  python fakesupervisor.py --port 8099 --device /dev/cu.usbmodemXXXX --broker 127.0.0.1:1883
  python -m gateway_firmware service --fake-supervisor http://127.0.0.1:8099 --port /dev/cu.usbmodemXXXX --data DIR

/control?state=started|stopped, ?fail=stop,start and ?delay=SECONDS (of the answers to stop and start) change its
behaviour. The app never opens the port, so every job ends after 120 s with "has not reconnected yet"."""
import argparse
import http.server
import json
import socketserver
import threading
import time
import urllib.parse

APP = "3ccd9485_ziggurat"


class FakeSupervisor(socketserver.ThreadingTCPServer):
    """Not http.server's class: that one asks the resolver for the name of this machine."""
    daemon_threads = allow_reuse_address = True

    def __init__(self, device, broker=None, port=0, state="started", token=""):
        super().__init__(("127.0.0.1", port), Handler)
        self.options = {"device": device, "baudrate": "921600", "flow_control": "none"}
        self.broker, self.state, self.token = broker, state, token
        self.fail, self.delay, self.requests, self.raw = [], 0.0, [], None
        self.installed = True

    @property
    def url(self):
        return f"http://127.0.0.1:{self.server_address[1]}"

    def __enter__(self):
        threading.Thread(target=self.serve_forever, args=(0.02,), daemon=True).start()
        return self

    def __exit__(self, *_):
        self.shutdown()
        self.server_close()


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def _answer(self, status, body):
        body = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _ok(self, data=None):
        self._answer(200, {"result": "ok", "data": data or {}})

    def _error(self, status, message):
        self._answer(status, {"result": "error", "message": message})

    def do_GET(self):
        s, url = self.server, urllib.parse.urlsplit(self.path)
        s.requests.append(("GET", url.path))
        if url.path == "/control":
            query = dict(urllib.parse.parse_qsl(url.query, keep_blank_values=True))
            s.state = query.get("state", s.state)
            s.fail = query["fail"].split(",") if "fail" in query else s.fail
            s.delay = float(query.get("delay", s.delay))
            return self._ok({"state": s.state, "fail": s.fail, "delay": s.delay})
        if s.token and self.headers.get("Authorization") != "Bearer " + s.token:
            return self._error(401, "unauthorized")
        if s.raw is not None:
            return self._answer(200, s.raw)
        if url.path == f"/addons/{APP}/info":
            if not s.installed:
                return self._error(400, "App is not installed")
            return self._ok({"state": s.state, "options": s.options})
        if url.path == "/addons":
            return self._ok({"addons": [{"slug": "core_mosquitto"}, *([{"slug": APP}] if s.installed else [])]})
        if url.path == "/addons/self/info":
            return self._ok({"watchdog": True, "state": "started"})
        if url.path == "/services/mqtt":
            if s.broker:
                host, _, port = s.broker.rpartition(":")
                return self._ok({"host": host, "port": int(port), "ssl": False, "username": "", "password": ""})
            return self._error(400, "Service not enabled")
        return self._error(403, "forbidden")

    def do_POST(self):
        s = self.server
        s.requests.append(("POST", self.path))
        action = {f"/addons/{APP}/stop": "stop", f"/addons/{APP}/start": "start"}.get(self.path)
        if not action:
            return self._error(403, "forbidden")
        time.sleep(s.delay)
        if action in s.fail:
            return self._error(400, f"{action} failed")
        s.state = "stopped" if action == "stop" else "started"
        return self._ok()


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", type=int, default=8099)
    p.add_argument("--device", required=True, help="what the Zigbee app has as its serial device")
    p.add_argument("--broker", metavar="HOST:PORT")
    p.add_argument("--state", default="started")
    a = p.parse_args()
    FakeSupervisor(a.device, a.broker, a.port, a.state).serve_forever()
