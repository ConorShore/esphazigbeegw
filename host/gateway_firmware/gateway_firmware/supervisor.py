# SPDX-License-Identifier: AGPL-3.0-or-later
"""The Supervisor's API, as little of it as possible: state, stop and start of the one configured Zigbee
app, whether it is installed, our own state, and the login of the MQTT broker. The role "manager" would allow far more."""
import http.client
import json
import re
import urllib.error
import urllib.request

URL = "http://supervisor"
RUNNING = ("startup", "started")
INFO_TIMEOUT, STOP_TIMEOUT = 10, 60
START_TIMEOUT = 150  # the answer to "start" comes only after the app's health check, up to 120 s
ANSWER_LIMIT = 4 * 1024 * 1024


class SupervisorError(Exception):
    """status: of HTTP, or None if there was no answer."""

    def __init__(self, message, status=None):
        self.status = status
        super().__init__(message)


class Supervisor:
    def __init__(self, zigbee_app, token="", url=URL):
        if not re.fullmatch(r"[a-z0-9_]+", zigbee_app):
            raise ValueError("not the slug of an app")
        self._app, self._token, self._url = zigbee_app, token, url.rstrip("/")
        self._opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def _request(self, method, path, timeout):
        request = urllib.request.Request(self._url + path, method=method,  # noqa: S310  the fixed http:// URL above
                                         headers={"Authorization": f"Bearer {self._token}"})
        try:
            try:
                with self._opener.open(request, timeout=timeout) as answer:
                    status, body = answer.status, answer.read(ANSWER_LIMIT)
            except urllib.error.HTTPError as e:
                with e:
                    status, body = e.code, e.read(ANSWER_LIMIT)
        except (OSError, http.client.HTTPException) as e:
            raise SupervisorError(f"no answer from the Supervisor ({type(e).__name__})") from None
        try:
            answer = json.loads(body)
        except (ValueError, RecursionError):
            answer = None
        if status != 200 or not isinstance(answer, dict) or answer.get("result") != "ok":
            message = answer.get("message") if isinstance(answer, dict) else None
            raise SupervisorError(f"the Supervisor answered {status}: {str(message or 'no reason given')[:200]}",
                                  status)
        data = answer.get("data")
        return data if isinstance(data, dict) else {}

    def info(self):
        """Of the Zigbee app: "state" ("startup", "started", "stopped", "error", "unknown"), "options" ..."""
        return self._request("GET", f"/addons/{self._app}/info", INFO_TIMEOUT)

    def is_installed(self):
        """Whether there is such an app. info() of one that is missing is an error like any other."""
        apps = self._request("GET", "/addons", INFO_TIMEOUT).get("addons")
        if not isinstance(apps, list):
            raise SupervisorError("the Supervisor's answer has no list of apps")
        return any(isinstance(app, dict) and app.get("slug") == self._app for app in apps)

    def stop(self):
        """Stop the Zigbee app. Blocks. The Supervisor treats it as stopped by hand: its watchdog does not
        start the app again."""
        self._request("POST", f"/addons/{self._app}/stop", STOP_TIMEOUT)

    def start(self):
        """Start the Zigbee app. Blocks until it is healthy, so watch info() at the same time."""
        self._request("POST", f"/addons/{self._app}/start", START_TIMEOUT)

    def self_info(self):
        return self._request("GET", "/addons/self/info", INFO_TIMEOUT)

    def mqtt(self):
        """"host", "port", "username", "password", "ssl" of the broker. SupervisorError while there is none."""
        return self._request("GET", "/services/mqtt", INFO_TIMEOUT)
