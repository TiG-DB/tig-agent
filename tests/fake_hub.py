#!/usr/bin/env python3
"""A stand-in for a TiG hub, for end_to_end_hub.sh.

Usage: fake_hub.py <port file> <directory>

It follows tig-hub's docs/API.md for what the agent uses: enrolment (the device authorisation grant), tokens signed by
the signing key, entities, removing a key, and Git over smart HTTP through `git http-backend` with a token as the
password. It checks requests the way the hub does, but not commits' signatures. The directory holds what the test
changes while it runs, and what it checks afterwards:
  decision      what the person does at /link: approve (the default), deny or expire. The first poll of each code is
                always authorization_pending.
  rate-limit    refuse requests to the named API path with 429
  git-mode      what a push meets: ok (the default), reject (the push checks fail), error (they can't run) or busy (503)
  offset        seconds the hub's clock is ahead of this machine's, 0 if the file is missing
  enrolled      one line per enrolled key: its fingerprint and account
  entities      one line per entity: its ID, account and name
  codes.log     one line per device code asked for: the label and the client
  requests.log  one line per request: the method, the path and the User-Agent
  auth.log      one line per Git request: the Authorization scheme it came with, or "none"
  repos/        the entities' bare repositories
"""
import base64
import calendar
import email.utils
import http.server
import json
import os
import random
import re
import secrets
import subprocess
import sys
import tempfile
import time
import urllib.parse

ACCOUNT = "a_0000000000000000000000000T"
CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
WINDOW = 300
TOKEN_TTL = 900

HOOK = """#!/bin/sh
mode=$(cat '%s/git-mode' 2>/dev/null || echo ok)
case "$mode" in
  reject)
    while read -r old new ref; do
      echo "tig-hub: reject unsigned $new key SHA256:unknown is not in .tig/allowed_signers"
    done
    exit 1 ;;
  error)
    echo "tig-hub: error the push could not be checked; try again later"
    exit 1 ;;
esac
while read -r old new ref; do
  case "$ref" in
    refs/heads/main|refs/tags/tig/sig/*) ;;
    *) echo "tig-hub: reject ref $ref only refs/heads/main and new refs/tags/tig/sig/* tags may be pushed"; exit 1 ;;
  esac
done
"""


def read(directory, name, default):
    try:
        with open(os.path.join(directory, name)) as f:
            return f.read().strip() or default
    except FileNotFoundError:
        return default


def lines(directory, name):
    try:
        with open(os.path.join(directory, name)) as f:
            return [line.split(" ", 2) for line in f.read().splitlines() if line]
    except FileNotFoundError:
        return []


def append(directory, name, text):
    with open(os.path.join(directory, name), "a") as f:
        f.write(text + "\n")


def fingerprint(key):
    with tempfile.NamedTemporaryFile("w", suffix=".pub") as f:
        f.write(key + "\n")
        f.flush()
        return subprocess.run(["ssh-keygen", "-l", "-E", "sha256", "-f", f.name], capture_output=True,
                              text=True).stdout.split()[1]


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, *args):
        pass

    def now(self):
        return int(time.time()) + int(read(self.server.directory, "offset", "0"))

    def date_time_string(self, timestamp=None):
        return email.utils.formatdate(self.now(), usegmt=True)

    def send(self, status, body=b"", content_type="application/json", headers=()):
        self.send_response(status)
        if body:
            self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        for name, value in headers:
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def json(self, status, value, headers=()):
        self.send(status, json.dumps(value).encode(), headers=headers)

    def error(self, status, code, message, headers=()):
        self.json(status, {"error": code, "message": message}, headers)

    def body(self):
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            data = b""
            while True:
                size = int(self.rfile.readline().split(b";")[0], 16)
                if size == 0:
                    self.rfile.readline()
                    return data
                data += self.rfile.read(size)
                self.rfile.readline()
        return self.rfile.read(int(self.headers.get("Content-Length", "0")))

    def read_json(self, body):
        if self.headers.get("Content-Type") != "application/json":
            return None
        try:
            value = json.loads(body)
        except ValueError:
            return None
        return value if isinstance(value, dict) else None

    def bearer(self, scope="api"):
        auth = self.headers.get("Authorization", "")
        token = self.server.tokens.get(auth[7:]) if auth.startswith("Bearer ") else None
        if token is None or token["scope"] != scope or token["expires"] < self.now():
            self.error(401, "bad_token", "The token isn't a valid api token from this hub.")
            return None
        if not any(fp == token["key"] for fp, _ in lines(self.server.directory, "enrolled")):
            self.error(401, "bad_token", "The token's key is no longer enrolled.")
            return None
        return token

    def handle_request(self, method):
        directory = self.server.directory
        append(directory, "requests.log", "%s %s %s" % (method, self.path, self.headers.get("User-Agent", "")))
        body = self.body() if method in ("POST", "PUT", "PATCH") else b""
        path = urllib.parse.urlsplit(self.path).path

        if path == read(directory, "rate-limit", ""):
            return self.error(429, "rate_limited", "Try again later.", [("Retry-After", "1")])
        if path.startswith("/git/"):
            return self.git(method, body)
        if method == "POST" and path == "/api/v1/device/code":
            return self.device_code(body)
        if method == "POST" and path == "/api/v1/device/token":
            return self.device_token(body)
        if method == "POST" and path == "/api/v1/token":
            return self.token(body)
        if method == "POST" and path == "/api/v1/entities":
            return self.create_entity(body)
        match = re.fullmatch(r"/api/v1/entities/(e_[0-9A-Z]{26})", path)
        if method == "GET" and match:
            return self.entity(match.group(1))
        match = re.fullmatch(r"/api/v1/keys/([^/]+)", path)
        if method == "DELETE" and match:
            return self.delete_key(urllib.parse.unquote(match.group(1)))
        self.error(404, "not_found", "No such endpoint.")

    def do_GET(self):
        self.handle_request("GET")

    def do_POST(self):
        self.handle_request("POST")

    def do_DELETE(self):
        self.handle_request("DELETE")

    def device_code(self, body):
        req = self.read_json(body)
        if req is None or set(req) != {"key", "client", "label"}:
            return self.error(400, "bad_request", "The request body isn't the JSON this endpoint expects.")
        if not re.fullmatch(r"ssh-ed25519 [A-Za-z0-9+/=]+", req["key"]):
            return self.error(400, "bad_key", "key must be one ssh-ed25519 public key, with no comment.")
        for field in ("client", "label"):
            if not 0 < len(req[field]) <= 64 or any(ord(c) < 32 for c in req[field]):
                return self.error(400, "bad_request", field + " must be up to 64 characters.")
        code = secrets.token_urlsafe(32)
        user_code = "".join(random.choice("BCDFGHJKLMNPQRSTVWXZ") for _ in range(8))
        user_code = user_code[:4] + "-" + user_code[4:]
        self.server.codes[code] = {"key": req["key"], "polls": 0, "expires": self.now() + 900}
        append(self.server.directory, "codes.log", "%s|%s" % (req["label"], req["client"]))
        link = "http://%s:%d/link" % self.server.server_address
        self.json(200, {"device_code": code, "user_code": user_code, "verification_uri": link,
                        "verification_uri_complete": link + "?code=" + user_code, "expires_in": 900, "interval": 1})

    def device_token(self, body):
        req = self.read_json(body)
        if req is None or set(req) != {"device_code"}:
            return self.error(400, "bad_request", "The request body isn't the JSON this endpoint expects.")
        code = self.server.codes.get(req["device_code"])
        if code is None:
            return self.error(400, "invalid_grant", "No such device code.")
        code["polls"] += 1
        if code["polls"] == 1:
            return self.error(400, "authorization_pending", "Waiting for the request to be approved.")
        del self.server.codes[req["device_code"]]
        decision = read(self.server.directory, "decision", "approve")
        if decision == "deny":
            return self.error(400, "access_denied", "The request was refused.")
        if decision == "expire":
            return self.error(400, "expired_token", "The request has expired. Start again.")
        fp = fingerprint(code["key"])
        enrolled = lines(self.server.directory, "enrolled")
        if not any(line[0] == fp for line in enrolled):
            append(self.server.directory, "enrolled", "%s %s" % (fp, ACCOUNT))
        self.json(200, {"account": ACCOUNT, "key": fp})

    def token(self, body):
        if self.headers.get("Content-Type") != "text/plain":
            return self.error(400, "bad_request", "Content-Type must be text/plain.")
        marker = b"-----BEGIN SSH SIGNATURE-----"
        at = body.find(marker)
        if at <= 0 or body[at - 1:at] != b"\n":
            return self.error(400, "bad_request", "no signature")
        fields = {}
        for line in body[:at].decode().rstrip("\n").split("\n"):
            name, sep, value = line.partition(": ")
            if not sep:
                return self.error(400, "bad_request", "bad line %r" % line)
            if name in fields:
                return self.error(400, "bad_request", name + " given twice")
            fields[name] = value
        scope = fields.get("Scope")
        if (fields.get("TiG-Token-Request") != "1" or not fields.get("Key", "").startswith("ssh-ed25519 ")
                or not re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ", fields.get("Time", ""))
                or scope not in ("api", "pull", "push") or (scope == "api") != ("Entity" not in fields)):
            return self.error(400, "bad_request", "bad request")

        with tempfile.TemporaryDirectory() as work:
            with open(os.path.join(work, "allowed"), "w") as f:
                f.write('device namespaces="tig-hub" %s\n' % fields["Key"])
            with open(os.path.join(work, "request.sig"), "wb") as f:
                f.write(body[at:])
            verified = subprocess.run(["ssh-keygen", "-q", "-Y", "verify", "-f", os.path.join(work, "allowed"), "-I",
                                       "device", "-n", "tig-hub", "-s", os.path.join(work, "request.sig")],
                                      input=body[:at], capture_output=True)
        if verified.returncode != 0:
            return self.error(400, "bad_signature", "The signature must be by Key, in the tig-hub namespace.")
        asked = calendar.timegm(time.strptime(fields["Time"], "%Y-%m-%dT%H:%M:%SZ"))
        if abs(asked - self.now()) > WINDOW:
            return self.error(422, "clock_skew", "Time is more than 5 minutes from the hub's clock.")
        fp = fingerprint(fields["Key"])
        account = next((a for f, a in lines(self.server.directory, "enrolled") if f == fp), None)
        if account is None:
            return self.error(401, "not_enrolled", "This key isn't enrolled on any account. Enrol it first.")
        entity = fields.get("Entity")
        if entity is not None and not any(e == entity and a == account
                                          for e, a, _ in lines(self.server.directory, "entities")):
            return self.error(403, "wrong_account", "That entity isn't on this key's account.")
        token = "v4.public." + secrets.token_urlsafe(48)
        self.server.tokens[token] = {"scope": scope, "entity": entity, "account": account, "key": fp,
                                     "expires": self.now() + TOKEN_TTL}
        self.json(200, {"token": token, "expires": time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                                                 time.gmtime(self.now() + TOKEN_TTL))})

    def entity_json(self, entity, name):
        return {"id": entity, "name": name, "git": "http://%s:%d/git/%s.git" % (self.server.server_address + (entity,))}

    def create_entity(self, body):
        token = self.bearer()
        if token is None:
            return
        req = self.read_json(body)
        if req is None or set(req) != {"name"}:
            return self.error(400, "bad_request", "The request body isn't the JSON this endpoint expects.")
        if not 0 < len(req["name"]) <= 64:
            return self.error(400, "bad_name", "The name must be 1 to 64 characters.")
        entity = "e_" + "".join(random.choice(CROCKFORD) for _ in range(26))
        repo = os.path.join(self.server.directory, "repos", entity + ".git")
        subprocess.run(["git", "init", "-q", "--bare", "-b", "main", repo], check=True)
        subprocess.run(["git", "-C", repo, "config", "receive.denyNonFastForwards", "true"], check=True)
        subprocess.run(["git", "-C", repo, "config", "receive.denyDeletes", "true"], check=True)
        hook = os.path.join(repo, "hooks", "pre-receive")
        with open(hook, "w") as f:
            f.write(HOOK % self.server.directory)
        os.chmod(hook, 0o755)
        append(self.server.directory, "entities", "%s %s %s" % (entity, token["account"], req["name"]))
        self.json(201, self.entity_json(entity, req["name"]), [("Location", "/api/v1/entities/" + entity)])

    def entity(self, entity):
        token = self.bearer()
        if token is None:
            return
        for e, account, name in lines(self.server.directory, "entities"):
            if e == entity and account == token["account"]:
                return self.json(200, self.entity_json(entity, name))
        self.error(404, "not_found", "No such entity on this account.")

    def delete_key(self, fp):
        token = self.bearer()
        if token is None:
            return
        if fp != token["key"]:
            return self.error(403, "not_this_key", "A device may remove only its own key.")
        enrolled = lines(self.server.directory, "enrolled")
        with open(os.path.join(self.server.directory, "enrolled"), "w") as f:
            for line in enrolled:
                if line[0] != fp:
                    f.write(" ".join(line) + "\n")
        self.send(204)

    def git(self, method, body):
        directory = self.server.directory
        auth = self.headers.get("Authorization", "")
        append(directory, "auth.log", auth.split(" ")[0] if auth else "none")
        match = re.match(r"/git/(e_[0-9A-Z]{26})\.git(/.*)$", urllib.parse.urlsplit(self.path).path)
        if match is None:
            return self.send(404, b"not found\n", "text/plain")
        entity, rest = match.groups()
        token = None
        if auth.startswith("Basic "):
            _, _, password = base64.b64decode(auth[6:]).decode().partition(":")
            token = self.server.tokens.get(password)
        if token is None or token["expires"] < self.now() or token["scope"] not in ("pull", "push"):
            return self.send(401, b"a token is needed\n", "text/plain", [("WWW-Authenticate", 'Basic realm="TiG hub"')])
        pushing = "git-receive-pack" in self.path
        if token["entity"] != entity or (pushing and token["scope"] != "push"):
            return self.send(403, b"not for this token\n", "text/plain")
        if pushing and read(directory, "git-mode", "ok") == "busy":
            return self.send(503, b"the hub is busy\n", "text/plain", [("Retry-After", "60")])

        query = urllib.parse.urlsplit(self.path).query
        env = dict(os.environ, GIT_PROJECT_ROOT=os.path.join(directory, "repos"), GIT_HTTP_EXPORT_ALL="1",
                   PATH_INFO="/%s.git%s" % (entity, rest), REQUEST_METHOD=method, QUERY_STRING=query,
                   REMOTE_USER="tig", REMOTE_ADDR="127.0.0.1", CONTENT_TYPE=self.headers.get("Content-Type", ""),
                   CONTENT_LENGTH=str(len(body)))
        if self.headers.get("Content-Encoding"):
            env["HTTP_CONTENT_ENCODING"] = self.headers["Content-Encoding"]
        if self.headers.get("Git-Protocol"):
            env["GIT_PROTOCOL"] = self.headers["Git-Protocol"]
        out = subprocess.run(["git", "http-backend"], input=body, env=env, capture_output=True).stdout
        head, _, payload = out.partition(b"\r\n\r\n")
        if not _:
            head, _, payload = out.partition(b"\n\n")
        status = 200
        headers = []
        content_type = "application/octet-stream"
        for line in head.decode().splitlines():
            name, _, value = line.partition(": ")
            if name.lower() == "status":
                status = int(value.split()[0])
            elif name.lower() == "content-type":
                content_type = value
            elif name.lower() != "content-length":
                headers.append((name, value))
        self.send(status, payload, content_type, headers)


port_file, directory = sys.argv[1:3]
os.makedirs(os.path.join(directory, "repos"), exist_ok=True)
server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
server.directory = directory
server.codes = {}
server.tokens = {}
with open(port_file, "w") as f:
    f.write(str(server.server_address[1]))
server.serve_forever()
