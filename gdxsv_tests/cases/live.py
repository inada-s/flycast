"""Live spectating: rollback/live_rig.py as a case (one peer streams to a local lobby, one spectator),
also with the spectator or the peers on the previous release."""

import os
import re
import subprocess
import sys

from lib import assets, recheck, servers
from lib.case import Skip, case, result
from cases.input import MATCH_LOCK

RIG = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "rollback", "live_rig.py")
# Input delay 3 with 30-80 ms between peers: the peers roll back, and the uplink streams only confirmed steps.
LIVE = ["--rounds", "2", "--delays", "30,50,60,80", "--input-delay", "3"]


def rig(ctx, tag: str, args: list, timeout: int) -> str:
    if recheck.ACTIVE:  # the rig's saved output
        try:
            with open(os.path.join(ctx.out, tag, "rig.log"), encoding="utf-8") as f:
                return f.read()
        except OSError:
            recheck.CASE.missing.append(os.path.join(tag, "rig.log"))
            return ""
    exe = servers.server_exe()
    if exe is None:
        raise Skip("no GDXSV_SERVER_EXE (gdxsv with -live_test_battle)")
    rom = ctx.rom("dc2")
    out = os.path.join(ctx.out, tag)
    os.makedirs(out, exist_ok=True)
    cmd = [sys.executable, RIG, "--rom", rom, "--exe", ctx.exe, "--gdxsv", exe, "--state-dir", assets.state_dir(rom),
           "--out", out, "--timeout", str(timeout)] + args
    env = dict(os.environ, TEST_FAKE_TIMESYNC="20")
    with servers.LOBBY_LOCK, MATCH_LOCK:
        p = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout + 300)
    text = p.stdout.decode("utf-8", "replace")
    with open(os.path.join(out, "rig.log"), "w", encoding="utf-8") as f:
        f.write(text)
    return text


def checks(text: str) -> list:
    uplinks = re.search(r"uplink started on: \[(.*)\]", text)
    spec = re.search(r"^  s1: (\d+) steps, (\d+) shared with the replay, (\d+) differ", text, re.M)
    shared, differ = (int(spec.group(2)), int(spec.group(3))) if spec else (0, None)
    return [
        {"what": "a peer started its uplink", "got": uplinks.group(1) if uplinks else None,
         "ok": bool(uplinks and uplinks.group(1))},
        {"what": "lobby's copy of the stream equals one peer's replay", "ok": "<- recorded" in text},
        {"what": "spectator's state per step equals the replay played offline (>1000 steps shared, 0 differ)",
         "shared": shared, "differ": differ, "ok": shared > 1000 and differ == 0},
        {"what": "live_rig.py RESULT PASS", "ok": "RESULT PASS" in text},
    ]


@case("S1", "live spectating: a peer streams to a local lobby, the stream is that peer's replay, "
            "a spectator follows it step by step (local gdxsv)")
def live_spectate(ctx):
    text = rig(ctx, "S1", LIVE, 900)
    return result(checks(text), detail=text.splitlines()[-25:])
