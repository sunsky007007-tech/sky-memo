#!/usr/bin/env python3
"""Huawei WS852 / Honor Router A1 admin helper.

The router hides every /api/ntwk/* endpoint behind a 404 until a session is
established, so nothing can be inspected without logging in first. Login is a
two-round SCRAM-SHA256 exchange, reverse-engineered from /js/login.js:

  1. GET  /api/system/deviceinfo            -> csrf_param, csrf_token
  2. POST system/user_login_nonce           -> salt, iterations, servernonce
  3. POST system/user_login_proof           -> serversignature
  4. verify serversignature, session cookie is then usable

The router locks the account after 3 wrong passwords (maxfailtimes: 3), which is
why this script reports the remaining attempts instead of retrying on its own.

Usage:
  hw_login.py <password>              show login state and the client list
  hw_login.py <password> --macs       print every known station MAC
  hw_login.py <password> --find MAC   look for one MAC in the device lists
"""

import base64
import hashlib
import hmac
import json
import os
import sys

import requests
import urllib3

urllib3.disable_warnings()

BASE = "http://192.168.3.1"

# Read-only objectives worth trying once logged in. The router answers 404 for
# paths that do not exist and 404 for paths it will not show anonymously, so the
# only way to learn which are real is to be authenticated.
READ_ENDPOINTS = [
    "ntwk/wlanhostinfo",
    "ntwk/hostinfo",
    "ntwk/wlandeviceinfo",
    "ntwk/wlan_macfilter",
    "ntwk/wlanmacfilter",
    "ntwk/macfilter",
    "ntwk/wlan_filter",
    "ntwk/wlanguest",
    "ntwk/wlanradio",
    "wlan/macfilter",
]


def pbkdf2(password, salt, iterations, keylen=32):
    return hashlib.pbkdf2_hmac("sha256", password.encode(), salt, iterations, keylen)


def xor(a, b):
    return bytes(x ^ y for x, y in zip(a, b))


def scram_proofs(password, salt_hex, iterations, first_nonce, server_nonce):
    """Reproduce CryptoJS.SCRAM exactly as the router's login.js does.

    CryptoJS builds the auth message as firstnonce,finalnonce,finalnonce -- the
    middle term is *not* the client nonce repeated, and getting that wrong yields
    a proof that looks well-formed but is always rejected.
    """
    salt = bytes.fromhex(salt_hex)
    salted = pbkdf2(password, salt, iterations)

    client_key = hmac.new(salted, b"Client Key", hashlib.sha256).digest()
    stored_key = hashlib.sha256(client_key).digest()
    server_key = hmac.new(salted, b"Server Key", hashlib.sha256).digest()

    auth_msg = f"{first_nonce},{server_nonce},{server_nonce}".encode()
    client_sig = hmac.new(stored_key, auth_msg, hashlib.sha256).digest()
    client_proof = xor(client_key, client_sig)
    server_sig = hmac.new(server_key, auth_msg, hashlib.sha256).hexdigest()
    return client_proof.hex(), server_sig, server_key


class Huawei:
    def __init__(self, password):
        self.password = password
        self.s = requests.Session()
        self.s.verify = False
        self.csrf_param = ""
        self.csrf_token = ""
        self.level = None
        self.fails_left = None

    def refresh_csrf(self):
        r = self.s.get(f"{BASE}/api/system/deviceinfo", timeout=10)
        d = r.json()
        self.csrf_param = d.get("csrf_param", "")
        self.csrf_token = d.get("csrf_token", "")
        return d

    def post(self, obj, data):
        body = {
            "csrf": {"csrf_param": self.csrf_param, "csrf_token": self.csrf_token},
            "data": data,
        }
        r = self.s.post(
            f"{BASE}/api/{obj}",
            data=json.dumps(body),
            headers={
                "Content-Type": "application/json",
                "Referer": f"{BASE}/html/index.html",
            },
            timeout=15,
        )
        try:
            j = r.json()
        except Exception:
            j = {"_raw": r.text[:300], "_code": r.status_code}
        if isinstance(j, dict) and j.get("csrf_param"):
            self.csrf_param = j["csrf_param"]
            self.csrf_token = j.get("csrf_token", "")
        return j

    def get(self, obj):
        try:
            r = self.s.get(f"{BASE}/api/{obj}", timeout=10)
            if r.status_code != 200:
                return None
            return r.json()
        except Exception:
            return None

    def login(self):
        self.refresh_csrf()
        first_nonce = base64.b64encode(os.urandom(24)).decode().rstrip("=")

        step1 = self.post(
            "system/user_login_nonce",
            {"username": "admin", "firstnonce": first_nonce},
        )
        if step1.get("err") not in (0, "0"):
            return {"ok": False, "stage": "nonce", "resp": step1}

        proof, expected_sig, _ = scram_proofs(
            self.password,
            step1["salt"],
            step1["iterations"],
            first_nonce,
            step1["servernonce"],
        )

        step2 = self.post(
            "system/user_login_proof",
            {"clientproof": proof, "finalnonce": step1["servernonce"]},
        )
        if step2.get("err") not in (0, "0"):
            if "count" in step2 and "maxfailtimes" in step2:
                self.fails_left = step2["maxfailtimes"] - step2["count"]
            return {"ok": False, "stage": "proof", "resp": step2}

        if step2.get("serversignature", "") != expected_sig:
            return {"ok": False, "stage": "verify", "resp": step2}

        self.level = step2.get("level")
        return {"ok": True, "level": self.level}

    def harvest(self):
        """Dump every endpoint that answers once authenticated."""
        found = {}
        for ep in READ_ENDPOINTS:
            j = self.get(ep)
            if j is not None:
                found[ep] = j
        return found


def walk_macs(node, path=""):
    """Collect MAC-shaped strings anywhere in a nested response."""
    out = []
    if isinstance(node, dict):
        for k, v in node.items():
            out += walk_macs(v, f"{path}.{k}" if path else k)
    elif isinstance(node, list):
        for i, v in enumerate(node):
            out += walk_macs(v, f"{path}[{i}]")
    elif isinstance(node, str):
        s = node.strip().upper().replace("-", ":")
        parts = s.split(":")
        if len(parts) == 6 and all(len(p) == 2 for p in parts):
            try:
                [int(p, 16) for p in parts]
                out.append((path, s))
            except ValueError:
                pass
    return out


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)

    h = Huawei(sys.argv[1])
    res = h.login()
    print(json.dumps(res, indent=2, ensure_ascii=False))

    if not res["ok"]:
        if h.fails_left is not None:
            print(f"\n!! {h.fails_left} attempt(s) left before the router locks the "
                  f"account for a few minutes.")
        sys.exit(1)

    found = h.harvest()
    print(f"\nendpoints that answered: {len(found)}")
    for ep, j in found.items():
        body = json.dumps(j, ensure_ascii=False)
        print(f"  {ep}  ({len(body)} bytes)")
        macs = walk_macs(j)
        for path, mac in macs:
            print(f"      {mac}  <- {path}")
        if not macs:
            print(f"      {body[:200]}")
