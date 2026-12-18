#!/usr/bin/env python3
"""Minimal GCS XML API mock for the gcs-binary-cache-store NixOS test.

This mock implements only, what that store needs and doubles as the OAuth2 token endpoint so the
authorized_user ADC flow can be tested end-to-end without faking signatures.
"""

import argparse
import base64
import hashlib
import json
import sys
import threading
import uuid
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

OBJECTS: dict[str, dict[str, bytes]] = {}
UPLOADS: dict[str, dict] = {}
LOCK = threading.Lock()

# The access token currently accepted and handed out. `POST /_rotate` arms
# a rotation, which happens on the next NAR request, so that all
# requests still using the old token get 401 (as if it had expired).
TOKEN = {"current": "", "generation": 0, "rotate_armed": False}
STATS = {"token_requests": 0, "metadata_requests": 0, "multipart_aborts": 0}


def make_handler(args):
    # Hold an early request until a later one arrives. A sequential
    # implementation must fail the test rather than silently pass it.
    second_part = threading.Event()
    third_range = threading.Event()
    range_fault = None

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def _parse(self):
            u = urlsplit(self.path)
            parts = u.path.lstrip("/").split("/", 1)
            bucket = parts[0]
            key = parts[1] if len(parts) > 1 else ""
            return bucket, key, parse_qs(u.query, keep_blank_values=True)

        def _authed(self, bucket: str) -> bool:
            if bucket in args.public_buckets:
                return True
            got = self.headers.get("Authorization", "")
            # The federated token is accepted directly (WIF without impersonation).
            # The SA token is yielded by impersonation.
            with LOCK:
                current = TOKEN["current"]
            return got in (f"Bearer {current}", f"Bearer {args.federated_token}")

        def _maybe_rotate(self, key: str):
            with LOCK:
                if TOKEN["rotate_armed"] and key.startswith("nar/"):
                    TOKEN["generation"] += 1
                    TOKEN["current"] = f"{args.token}-{TOKEN['generation']}"
                    TOKEN["rotate_armed"] = False

        def _denied(self, bucket: str, key: str) -> bool:
            """Reject reads like GCS does for a principal without storage.objects.get.

            nix-cache-info is exempt, as if the client had it cached already, so
            the test reaches the narinfo lookups.
            """
            if bucket not in args.denied_buckets or key == "nix-cache-info":
                return False
            body = (
                "<?xml version='1.0' encoding='UTF-8'?><Error><Code>AccessDenied</Code>"
                "<Message>Access denied.</Message><Details>test@example.iam.gserviceaccount.com "
                "does not have storage.objects.get access to the Google Cloud Storage object."
                "</Details></Error>"
            ).encode()
            self._send(403, body, {"Content-Type": "application/xml"})
            return True

        def _send(self, code: int, body: bytes = b"", headers: dict | None = None):
            self.send_response(code)
            for k, v in (headers or {}).items():
                self.send_header(k, v)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _body(self) -> bytes:
            n = int(self.headers.get("Content-Length", "0"))
            return self.rfile.read(n) if n else b""

        def log_message(self, fmt, *a):
            # Include the user-project header so the test can assert it was forwarded.
            up = self.headers.get("x-goog-user-project", "-")
            print(f"[gcs-mock] {fmt % a} user-project={up}", file=sys.stderr, flush=True)

        # OAuth2 token endpoint (authorized_user refresh and service_account JWT flows).
        # The "impersonation-source" principal gets a token that can only be used
        # for impersonation, not for bucket access.
        def _maybe_token_endpoint(self) -> bool:
            if urlsplit(self.path).path != "/token":
                return False
            form = parse_qs(self._body().decode())
            principal = form.get("client_id", [""])[0]
            if "jwt-bearer" in form.get("grant_type", [""])[0]:
                # Decode the assertion's claims; the signature is not checked.
                claims_b64 = form["assertion"][0].split(".")[1]
                claims = json.loads(base64.urlsafe_b64decode(claims_b64 + "=" * (-len(claims_b64) % 4)))
                principal = claims["iss"].split("@")[0]
                with LOCK:
                    STATS["last_jwt"] = {"iss": claims["iss"], "scope": claims["scope"]}
            if principal == "unavailable":
                # Simulates an outage of the token endpoint.
                return self._send(503) or True
            with LOCK:
                STATS["token_requests"] += 1
                current = args.source_token if principal == "impersonation-source" else TOKEN["current"]
            self._send(
                200,
                json.dumps(
                    {
                        "access_token": current,
                        "expires_in": 3600,
                        "token_type": "Bearer",
                    }
                ).encode(),
                {"Content-Type": "application/json"},
            )
            return True

        # GCE metadata server: the default service account's token. Like the
        # real one, it refuses requests without `Metadata-Flavor: Google`.
        def _maybe_metadata_endpoint(self) -> bool:
            if urlsplit(self.path).path != "/computeMetadata/v1/instance/service-accounts/default/token":
                return False
            if self.headers.get("Metadata-Flavor") != "Google":
                return self._send(403) or True
            with LOCK:
                STATS["metadata_requests"] += 1
                current = TOKEN["current"]
            self._send(
                200,
                json.dumps(
                    {
                        "access_token": current,
                        "expires_in": 3600,
                        "token_type": "Bearer",
                    }
                ).encode(),
                {"Content-Type": "application/json", "Metadata-Flavor": "Google"},
            )
            return True

        # Workload identity federation (external_account)
        def _maybe_wif_endpoint(self) -> bool:
            path = urlsplit(self.path).path
            if path == "/sts":
                # RFC 8693 token exchange: require a subject token, hand back a federated access token.
                form = parse_qs(self._body().decode())
                ok = (
                    "token-exchange" in form.get("grant_type", [""])[0]
                    and form.get("subject_token", [""])[0] != ""
                )
                if not ok:
                    return self._send(400) or True
                self._send(
                    200,
                    json.dumps(
                        {
                            "access_token": args.federated_token,
                            "expires_in": 3600,
                            "token_type": "Bearer",
                        }
                    ).encode(),
                    {"Content-Type": "application/json"},
                )
                return True
            if path.endswith(":generateAccessToken"):
                # Impersonation: a federated or source token returns a service-account token.
                authed = self.headers.get("Authorization") in (
                    f"Bearer {args.federated_token}",
                    f"Bearer {args.source_token}",
                )
                body = self._body()
                with LOCK:
                    STATS["last_impersonation"] = json.loads(body or b"{}")
                if not authed:
                    return self._send(401) or True
                self._send(
                    200,
                    json.dumps(
                        {"accessToken": TOKEN["current"], "expireTime": "2099-01-01T00:00:00Z"}
                    ).encode(),
                    {"Content-Type": "application/json"},
                )
                return True
            return False

        # GCS XML API
        # Test control endpoints
        def _maybe_control_endpoint(self) -> bool:
            nonlocal range_fault
            path = urlsplit(self.path).path
            if path in ("/_wrong_range", "/_changed_etag") and self.command == "POST":
                with LOCK:
                    range_fault = path
                self._send(204)
                return True
            if path == "/_rotate" and self.command == "POST":
                with LOCK:
                    TOKEN["rotate_armed"] = True
                self._send(204)
                return True
            if path == "/_stats" and self.command == "GET":
                with LOCK:
                    body = json.dumps(STATS).encode()
                self._send(200, body, {"Content-Type": "application/json"})
                return True
            return False

        def do_HEAD(self):
            bucket, key, _ = self._parse()
            self._maybe_rotate(key)
            if not self._authed(bucket):
                return self._send(401)
            if self._denied(bucket, key):
                return
            with LOCK:
                obj = OBJECTS.get(bucket, {}).get(key)
            self._send(200 if obj is not None else 404)

        def do_GET(self):
            nonlocal range_fault
            if self._maybe_control_endpoint() or self._maybe_metadata_endpoint():
                return
            bucket, key, _ = self._parse()
            self._maybe_rotate(key)
            if not self._authed(bucket):
                return self._send(401)
            if self._denied(bucket, key):
                return
            with LOCK:
                obj = OBJECTS.get(bucket, {}).get(key)
            if obj is None:
                return self._send(404)
            if bucket == "parallel-cache" and key.startswith("nar/"):
                if not self.headers.get("Range", "").startswith("bytes="):
                    return self._send(400)
                start, end = map(int, self.headers["Range"][6:].split("-"))
                etag = '"test-version"'
                if start and self.headers.get("If-Match") != etag:
                    return self._send(412)
                if start == 0:
                    third_range.clear()
                if start == 16 << 20:
                    if not third_range.wait(timeout=10):
                        return self._send(400)
                    with LOCK:
                        fault, range_fault = range_fault, None
                    if fault == "/_changed_etag":
                        etag = '"other-version"'
                    if fault == "/_wrong_range":
                        start, end = 0, (16 << 20) - 1
                if start == 32 << 20:
                    third_range.set()
                return self._send(
                    206,
                    obj[start : end + 1],
                    {"ETag": etag, "Content-Range": f"bytes {start}-{end}/{len(obj)}"},
                )
            self._send(200, obj, {"Content-Type": "application/octet-stream"})

        def do_PUT(self):
            bucket, key, q = self._parse()
            if not self._authed(bucket):
                return self._send(401)
            body = self._body()
            if "partNumber" in q and "uploadId" in q:
                digest = hashlib.md5(body, usedforsecurity=False).digest()
                if self.headers.get("Content-MD5") != base64.b64encode(digest).decode():
                    return self._send(400, b"BadDigest")
                if bucket == "broken-parts":
                    # A non-transient failure, so that the upload is aborted right away.
                    return self._send(400)
                uid = q["uploadId"][0]
                part_number = int(q["partNumber"][0])
                if bucket == "parallel-cache":
                    if part_number == 1 and not second_part.wait(timeout=10):
                        return self._send(400)
                    if part_number == 2:
                        second_part.set()
                with LOCK:
                    UPLOADS[uid]["parts"][part_number] = body
                return self._send(200, headers={"ETag": f'"etag-{part_number}"'})
            if bucket == "parallel-cache" and key.startswith("nar/"):
                return self._send(400)
            with LOCK:
                OBJECTS.setdefault(bucket, {})[key] = body
            self._send(200)

        def do_POST(self):
            if self._maybe_token_endpoint() or self._maybe_wif_endpoint() or self._maybe_control_endpoint():
                return
            bucket, key, q = self._parse()
            if not self._authed(bucket):
                return self._send(401)
            body = self._body()
            if "uploads" in q:
                if "Content-MD5" in self.headers:
                    return self._send(400, b"Unexpected checksum on multipart initiation")
                uid = uuid.uuid4().hex
                with LOCK:
                    UPLOADS[uid] = {"bucket": bucket, "key": key, "parts": {}}
                xml = (
                    "<InitiateMultipartUploadResult>"
                    f"<Bucket>{bucket}</Bucket><Key>{key}</Key>"
                    f"<UploadId>{uid}</UploadId>"
                    "</InitiateMultipartUploadResult>"
                )
                return self._send(
                    200, xml.encode(), {"Content-Type": "application/xml"}
                )
            if "uploadId" in q:
                uid = q["uploadId"][0]
                with LOCK:
                    up = UPLOADS.pop(uid)
                    if bucket == "parallel-cache":
                        parts = ET.fromstring(body).findall("Part")
                        actual = [(p.findtext("PartNumber"), p.findtext("ETag")) for p in parts]
                        expected = [(str(i), f'"etag-{i}"') for i in sorted(up["parts"])]
                        if actual != expected:
                            return self._send(400)
                    blob = b"".join(up["parts"][i] for i in sorted(up["parts"]))
                    OBJECTS.setdefault(up["bucket"], {})[up["key"]] = blob
                return self._send(
                    200,
                    b"<CompleteMultipartUploadResult/>",
                    {"Content-Type": "application/xml"},
                )
            self._send(400)

        def do_DELETE(self):
            bucket, key, q = self._parse()
            if not self._authed(bucket):
                return self._send(401)
            if "uploadId" in q:
                with LOCK:
                    UPLOADS.pop(q["uploadId"][0], None)
                    STATS["multipart_aborts"] += 1
                return self._send(204)
            with LOCK:
                OBJECTS.get(bucket, {}).pop(key, None)
            self._send(204)

    return Handler


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--port", type=int, default=4443)
    p.add_argument("--token", default="test-access-token")
    p.add_argument("--federated-token", default="federated-access-token")
    p.add_argument("--source-token", default="source-access-token")
    p.add_argument(
        "--public-bucket", dest="public_buckets", action="append", default=[]
    )
    p.add_argument(
        "--denied-bucket", dest="denied_buckets", action="append", default=[]
    )
    args = p.parse_args()
    TOKEN["current"] = args.token
    for bucket in args.denied_buckets:
        OBJECTS.setdefault(bucket, {})["nix-cache-info"] = b"StoreDir: /nix/store\n"
    ThreadingHTTPServer(("0.0.0.0", args.port), make_handler(args)).serve_forever()


if __name__ == "__main__":
    main()
