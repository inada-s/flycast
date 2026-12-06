#!/usr/bin/env python3
"""Crash reports wait for the player's answer before the first upload (Windows).

Needs a build configured with -DUSE_BREAKPAD=ON -DSENTRY_UPLOAD_URL=http://127.0.0.1:18765/upload.
Each case starts Flycast with a pending dump in its own TMP and counts the uploads.

    python gdxsv_tests/rollback/crash_report_ask.py --exe build/flycast.exe --out out/crash_report_ask
"""
import argparse
import http.server
import os
import shutil
import subprocess
import sys
import threading
import time

PORT = 18765

SECRET_KEY = "E2ECRASH01"
SECRET_PATH = r"C:\Users\crashtest\roms"


def settings_ok(body):
    """A minidump upload whose emu.cfg copy keeps the settings but not the login key or folder paths."""
    return (b"upload_file_minidump" in body and b"UploadCrashLogs" in body
            and SECRET_KEY.encode() not in body and b"crashtest" not in body)


# name: (UploadCrashLogs, gdxsv:CrashReportAsked, uploads expected, dump kept)
CASES = {
    "not_asked": ("yes", "no", 0, True),
    "asked_send": ("yes", "yes", 1, False),
    "asked_dont_send": ("no", "yes", 0, False),
    "off_not_asked": ("no", "no", 0, False),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--seconds", type=float, default=12)
    args = ap.parse_args()

    uploads = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
            uploads.append(body)
            self.send_response(200)
            self.end_headers()

        def log_message(self, *a):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    failed = 0
    for name, (upload, asked, want_uploads, want_kept) in CASES.items():
        d = os.path.abspath(os.path.join(args.out, name))
        shutil.rmtree(d, ignore_errors=True)
        tmp = os.path.join(d, "tmp")
        os.makedirs(tmp)
        exe = os.path.join(d, "flycast.exe")
        shutil.copy(args.exe, exe)
        with open(os.path.join(d, "emu.cfg"), "w") as f:
            f.write(f"[config]\nUploadCrashLogs = {upload}\nDreamcast.ContentPath = {SECRET_PATH}\n\n"
                    f"[gdxsv]\nCrashReportAsked = {asked}\nloginkey = {SECRET_KEY}\n"
                    "LiveApiUrl = http://127.0.0.1:1\nReplayApiUrl = http://127.0.0.1:1\n")
        dump = os.path.join(tmp, "test.dmp")
        with open(dump, "wb") as f:
            f.write(b"MDMP" + b"\0" * 60)
        with open(os.path.join(tmp, "test.log"), "w") as f:
            f.write("Version: test\n")
        with open(os.path.join(tmp, "flycast-gdxsv-crashes.txt"), "w") as f:
            f.write(dump + "\n")

        before = len(uploads)
        proc = subprocess.Popen([exe], cwd=d, env=dict(os.environ, TMP=tmp, TEMP=tmp))
        time.sleep(args.seconds)
        proc.kill()
        proc.wait()
        got_uploads = len(uploads) - before
        kept = os.path.exists(dump)
        ok = got_uploads == want_uploads and kept == want_kept and all(map(settings_ok, uploads[before:]))
        failed += not ok
        print(f"{'PASS' if ok else 'FAIL'}  {name}: uploads {got_uploads} (want {want_uploads}), dump kept {kept} (want {want_kept})")

    server.shutdown()
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
