#!/usr/bin/env python3
"""Install a SmartSwitch firmware image (.ssw) over the board's HTTP API, from the cabinet RPi
(or any PC on the same LAN). Python 3 standard library only.

    python3 rpi_fota.py IMAGE.ssw --ip 192.168.0.223 [--expect 0.12.4] [--upload-only]

The web password is read from the environment variable SMARTSWITCH_WEB_PASSWORD, or from the
file given with --password-file (first line). It is never printed or logged.

Steps: check the board is idle -> login -> upload (the board verifies SHA-256) -> apply ->
the board reboots and the bootloader installs -> wait until the new version is confirmed
(about 60 s after boot) or the bootloader rolled back. Guide: docs/remote-link-protocol.md 15.

Exit codes: 0 committed, 2 rolled back / install failed, 3 upload rejected, 1 other error.
"""
import argparse, json, os, sys, time, urllib.error, urllib.request

OP = urllib.request.build_opener(urllib.request.ProxyHandler({}))   # LAN only, never a proxy


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def call(ip, method, path, body=None, raw=None, timeout=10):
    data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
    req = urllib.request.Request(f"http://{ip}{path}", data=data, method=method)
    req.add_header("Content-Type", "application/octet-stream" if raw is not None else "application/json")
    req.add_header("Connection", "close")
    try:
        with OP.open(req, timeout=timeout) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"{}")
        except ValueError:
            return e.code, {}


def fw_status(ip, timeout=5):
    try:
        code, st = call(ip, "GET", "/api/fw/status", timeout=timeout)
        return st if code == 200 else None
    except (OSError, ValueError):
        return None          # rebooting / not reachable


def main():
    ap = argparse.ArgumentParser(description="SmartSwitch FOTA over HTTP")
    ap.add_argument("image", help=".ssw firmware image")
    ap.add_argument("--ip", required=True, help="board IP on the cabinet LAN")
    ap.add_argument("--password-file", help="file holding the web password (default: env SMARTSWITCH_WEB_PASSWORD)")
    ap.add_argument("--expect", help="abort unless the uploaded image has this version, e.g. 0.12.4")
    ap.add_argument("--upload-only", action="store_true", help="upload and verify, do not install")
    ap.add_argument("--timeout", type=int, default=300, help="seconds to wait for the result after apply")
    a = ap.parse_args()

    if a.password_file:
        with open(a.password_file, encoding="utf-8") as f:
            pw = f.readline().strip()
    else:
        pw = os.environ.get("SMARTSWITCH_WEB_PASSWORD", "")
    if not pw:
        log("no password: set SMARTSWITCH_WEB_PASSWORD or use --password-file"); return 1
    with open(a.image, "rb") as f:
        img = f.read()

    st = fw_status(a.ip)
    if st is None:
        log(f"board {a.ip} not reachable"); return 1
    run = st["running"]
    log(f"running {run['version']} confirmed={run['confirmed']} boot={st['boot']['state']} bootloader={st['bootloader']}")
    if not st["bootloader"]:
        log("board has no bootloader: FOTA not possible"); return 1
    if not run["confirmed"] or st["boot"]["state"] != "IDLE" or st.get("reboot_pending"):
        log("board is busy with an earlier update (trial / pending): try again later"); return 1

    code, r = call(a.ip, "POST", "/api/login", {"password": pw})
    if code != 200 or "csrf" not in r:
        log(f"login failed: HTTP {code} {r.get('error', '')} (429 = locked after wrong passwords, wait)"); return 1
    tok = r["csrf"]

    log(f"uploading {len(img)} bytes")
    code, r = call(a.ip, "POST", f"/api/fw/upload?token={tok}", raw=img, timeout=180)
    if code != 200:
        log(f"upload rejected: HTTP {code} {r}"); return 3
    st = fw_status(a.ip)
    slot = st["slot"] if st else {}
    log(f"slot {slot.get('state')} version {slot.get('version')} build {slot.get('build')}")
    if slot.get("state") != "VALID":
        log("image not valid on the board"); return 3
    if a.expect and slot.get("version") != a.expect:
        log(f"version {slot.get('version')} is not the expected {a.expect}: not installing"); return 3
    if slot.get("version") == run["version"]:
        log("note: same version as running (reinstall)")
    if a.upload_only:
        call(a.ip, "POST", "/api/logout", {"token": tok})
        log("upload only: done, not installed"); return 0

    code, r = call(a.ip, "POST", "/api/fw/apply", {"token": tok, "password": pw})
    pw = None
    if code != 200:
        log(f"apply refused: HTTP {code} {r}"); return 1
    target = slot.get("version")
    log(f"rebooting to install {target}")

    end, seen_down, last = time.time() + a.timeout, False, None
    while time.time() < end:
        time.sleep(3)
        st = fw_status(a.ip, timeout=3)
        if st is None:
            if not seen_down: log("board offline (installing)")
            seen_down = True
            continue
        run, boot = st["running"], st["boot"]
        res = boot["last_result"]
        if res in ("ROLLED_BACK", "INSTALL_FAILED") and run["version"] != target:
            log(f"FAILED: {res}, running {run['version']} again"); return 2
        if run["version"] == target and run["confirmed"] and boot["state"] == "IDLE":
            log(f"COMMITTED: running {target}, confirmed"); return 0
        if run["version"] == target and boot["trial_boots"] != last:
            last = boot["trial_boots"]
            log(f"running {target}, trial {last}/{boot['trial_max']}, waiting for confirm (~60 s)")
    log("timeout: check /api/fw/status and the FIRMWARE event"); return 1


if __name__ == "__main__":
    sys.exit(main())
