"""Run the native viewer against a synthetic TailRTC peer on loopback."""

import argparse
import json
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path


class MockHost(BaseHTTPRequestHandler):
    timeout = 3

    def log_message(self, *args):
        pass  # Do not log request data.

    def reply(self, status, body=None, login=False):
        data = json.dumps(body or {}).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        if login:
            self.send_header("Set-Cookie", f"{self.server.cookie}; HttpOnly; SameSite=Lax; Path=/")
        self.end_headers()
        self.wfile.write(data)

    def handle_api(self):
        host = self.server
        route = (self.command, self.path)
        session = f"test-{host.deleted + 1}"
        answer = host.folder / f"{session}.answer.sdp"
        if host.deleted >= 2:
            return self.reply(409)
        if self.command != "GET" and self.headers.get("Origin") != host.origin:
            return self.reply(403)
        if self.command == "POST":
            try:
                size = int(self.headers.get("Content-Length", "0"))
                if not 0 < size <= 1024 * 1024:
                    return self.reply(400)
                body = json.loads(self.rfile.read(size))
                if not isinstance(body, dict):
                    return self.reply(400)
            except ValueError:
                return self.reply(400)
            if self.path == "/api/auth":
                if host.cookie or body.get("token") != "123456":
                    return self.reply(401)
                host.cookie = f"tr_direct={session}"
                return self.reply(200, login=True)

        cookies = self.headers.get("Cookie", "").split(";")
        if not host.cookie or host.cookie not in (c.strip() for c in cookies):
            return self.reply(401, {"authRequired": True})
        if route == ("GET", "/api/status"):
            host.status_seen = True
            return self.reply(200, {
                "platform": "windows", "codecs": ["H264"],
                **({"gameInput": 1} if host.deleted else {}),
                "displays": [{"id": "primary", "width": 320, "height": 180, "primary": True}],
            })
        if route == ("POST", "/api/offer"):
            if (not host.status_seen or len(host.peers) != host.deleted or body.get("displayID") != "primary"
                    or body.get("audio") is not True or not isinstance(body.get("sdp"), str)):
                return self.reply(400)
            offer = host.folder / f"{session}.offer.sdp"
            offer.write_bytes(body["sdp"].encode())
            cmd = [host.args.peer, offer, answer, host.args.idr]
            if not host.deleted:
                cmd.append("--legacy")
            peer = subprocess.Popen(cmd)
            host.peers.append(peer)
            deadline = time.monotonic() + 5
            while not answer.exists():
                if peer.poll() is not None or time.monotonic() >= deadline:
                    return self.reply(502)
                time.sleep(0.01)
            return self.reply(200, {"sessionID": session, "sdp": answer.read_bytes().decode()})
        if route == ("DELETE", f"/api/sessions/{session}") and answer.exists():
            answer.unlink()
            host.deleted += 1
            host.cookie, host.status_seen = None, False
            return self.reply(200)
        return self.reply(404)

    do_GET = do_POST = do_DELETE = handle_api


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("peer", "client", "idr"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder, HTTPServer(("127.0.0.1", 0), MockHost) as host:
        host.args, host.folder, host.peers = args, Path(folder), []
        host.cookie, host.status_seen, host.deleted = None, False, 0
        host.origin = f"http://127.0.0.1:{host.server_port}"
        worker = threading.Thread(target=host.serve_forever, args=(0.05,))
        worker.start()
        try:
            # Inherit stdout so both programs report their own measurements.
            result = subprocess.run([args.client, host.origin], timeout=50)
        finally:
            host.shutdown()
            worker.join()
            for peer in host.peers:
                try:
                    peer.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    peer.kill()
                    peer.wait()
        result.check_returncode()
        if host.deleted != 2 or any(peer.returncode != 0 for peer in host.peers):
            raise SystemExit("Peer failed or session lifecycle incomplete")


if __name__ == "__main__":
    main()
