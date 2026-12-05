"""Live spectator rig: a 4-player local rollback match streamed through a local
lbs to live spectators, checked against the peers' own replays.

    python gdxsv_tests/rollback/live_rig.py --rom D:\\rom\\gdx-disc2\\gdx-disc2.gdi

The peers run as in run_suite.py (gdxsv:rbk_test, random input); the uplink peer
streams over HTTP (TEST_SPECTATOR_API, TEST_SPECTATOR_TOKEN) to a local
`gdxsv lbs` started with -live_test_battle. Spectators join with gdxsv:spectate
and read that stream. Every instance runs live_det.lua, which logs the battle
state once per sim step.

Checks:
- the lobby's copy of the stream (<tag>_live.pb) is the uplink peer's replay.
- each spectator's per-step battle state against that replay played offline.
"""
import argparse
import glob
import json
import os
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import live_downlink_proxy  # noqa: E402
import rbk_lib as lib  # noqa: E402
from lib.replayfile import Log as load_log  # noqa: E402

LUA = os.path.join(lib.HERE, "live_det.lua")
LBS_PORT = 9876
LBS_HTTP_PORT = 9877
LIVE_API = f"http://127.0.0.1:{LBS_HTTP_PORT}/lbs"
UPLINK_TOKEN = "rig-uplink-token"


def read_det(path):
    steps = {}
    if not os.path.isfile(path):
        return steps
    with open(path) as fp:
        for line in fp:
            if not line.endswith("\n"):
                break  # cut off when the instance was killed
            e = line.split()
            if len(e) == 9 and e[0] == "S":
                # e[4] is the second RNG, which also advances per vblank, so it is not compared.
                steps[(int(e[1]), int(e[2]))] = " ".join([e[3]] + e[5:])
    return steps


def start_lbs(gdxsv_exe, log_path, host=""):
    env = os.environ.copy()
    env.update({"GDXSV_LOBBY_ADDR": f"{host}:{LBS_PORT}", "GDXSV_LOBBY_PUBLIC_ADDR": f"127.0.0.1:{LBS_PORT}",
                "GDXSV_LOBBY_HTTP_ADDR": f"{host}:{LBS_HTTP_PORT}", "GDXSV_BATTLE_ADDR": ":3334", "GDXSV_RELAY_ADDR": ""})
    cwd = os.path.dirname(os.path.abspath(log_path))
    out = open(log_path, "w")
    return subprocess.Popen([gdxsv_exe, "-v=3", f"-live_test_battle=0123456:12345:{UPLINK_TOKEN}", "lbs"], cwd=cwd, env=env,
                            stdout=out, stderr=subprocess.STDOUT)


def start_spectator(s, base, index, pov, config, exe, server="127.0.0.1"):
    d = os.path.join(base, f"s{index}")
    inst = lib.emu.launch(exe, s.rom, d, headless=False, state_dir=s.state_dir, lua=LUA, config=[
        "config:aica.Volume=0",
        "gdxsv:ReplayFourScreen=no",
        f"gdxsv:server={server}",
        "gdxsv:spectate=0123456",
        f"gdxsv:LiveApiUrl=http://{server}:{LBS_HTTP_PORT}/lbs",
        f"gdxsv:ReplayPOV={pov}",
        "log:Verbosity=3",
        "log:LogToFile=1",
        f"window:left={40 + (index % 2) * 660}", f"window:top={40 + (index // 2) * 520}",
        "window:width=640", "window:height=480"] + config)
    return d, inst


def play_replay(s, base, name, replay, pov, exe, timeout=900):
    """Play a replay headless with the probe; its det.txt is the reference state."""
    d = os.path.join(base, name)
    inst = lib.emu.launch(exe, s.rom, d, state_dir=s.state_dir, lua=LUA, config=[
        "config:aica.Volume=0",
        "gdxsv:ReplayFourScreen=no",
        f"gdxsv:replay={os.path.abspath(replay)}",
        f"gdxsv:ReplayPOV={pov}",
        "log:Verbosity=3",
        "log:LogToFile=1"])
    try:
        inst.proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        inst.kill()
    inst.remove_exe()
    return d


def fetch_live(path):
    """The lobby's copy of the upload: magic, then one zlib stream of records (type byte, u32 LE
    length, payload). Returns an object with inputs/start_msg_indexes/start_msg_randoms, or None if
    missing or malformed."""
    import struct
    import types
    import urllib.request
    import zlib
    try:
        data = urllib.request.urlopen(f"{LIVE_API}/live_stream?battle_code=0123456", timeout=30).read()
    except OSError as e:
        print("live stream fetch failed:", e)
        return None
    with open(path, "wb") as fp:
        fp.write(data)
    if data[:4] != b"GDL1":
        print("live stream: bad magic")
        return None
    try:
        plain = zlib.decompressobj().decompress(data[4:])
    except zlib.error as e:
        print("live stream: bad zlib stream:", e)
        return None
    live = types.SimpleNamespace(inputs=[], start_msg_indexes=[], start_msg_randoms=[], close_reason="")
    pos = 0
    while pos + 5 <= len(plain):
        kind, n = struct.unpack_from("<BI", plain, pos)
        body = plain[pos + 5:pos + 5 + n]
        pos += 5 + n
        if kind == 2:
            live.inputs += list(struct.unpack_from(f"<{(n - 4) // 8}Q", body, 4))
        elif kind == 3:
            with open(path + ".rec", "wb") as fp:
                fp.write(body)
            rec = load_log(path + ".rec")
            live.start_msg_indexes = list(rec.start_msg_indexes)
            live.start_msg_randoms = list(rec.start_msg_randoms)
        elif kind == 4:
            live.close_reason = body[4:].decode("utf-8", "replace")
    print(f"live stream: {len(data)} bytes, {len(plain) + 4} before compression, close {live.close_reason!r}")
    return live if pos == len(plain) else None


def compare_inputs(live, peers):
    """The lobby's copy of the stream must be the uplink peer's replay
    (up to the replay's end; the replay may hold a few more inputs from after the uplink stopped).
    Returns the matching peer's name, or None."""
    print(f"live stream: {len(live.inputs)} inputs, starts {list(live.start_msg_indexes)}")
    match = None
    for name, rep in peers:
        same_starts = list(rep.start_msg_indexes) == list(live.start_msg_indexes)
        same_seeds = list(rep.start_msg_randoms) == list(live.start_msg_randoms)
        n = len(live.inputs)
        same_inputs = n <= len(rep.inputs) and list(rep.inputs[:n]) == list(live.inputs)
        exact = same_starts and same_seeds and same_inputs
        print(f"  {name}: starts {list(rep.start_msg_indexes)}, {len(rep.inputs)} inputs"
              + (" <- recorded" if exact and match is None else "" if exact else
                 f" (starts {'same' if same_starts else 'differ'}, inputs {'same' if same_inputs else 'differ'})"))
        if exact and match is None:
            match = name
    if match is None:
        print("  no peer's replay matches the live stream")
    return match


def compare_det(ref, other, name):
    common = sorted(set(ref) & set(other))
    bad = [k for k in common if ref[k] != other[k]]
    print(f"  {name}: {len(other)} steps, {len(common)} shared with the replay, {len(bad)} differ"
          + (f", first {bad[0]}" if bad else ""))
    for k in bad[:2]:
        print(f"     rep  {k}: {ref[k]}")
        print(f"     {name:4} {k}: {other[k]}")
    return not bad


def check_freezes(path, limit_ms, name):
    """Longest run of frames without a battle step, past each round's first 3 s (catch-up)."""
    rounds = {}
    for line in open(path):
        r, _, vblank = (int(x) for x in line.split())
        rounds.setdefault(r, []).append(vblank)
    longest = 0
    for vblanks in rounds.values():
        vblanks = [v for v in vblanks if v >= vblanks[0] + 180]
        longest = max([longest] + [b - a for a, b in zip(vblanks, vblanks[1:])])
    longest_ms = longest * 1000 / 59.94
    ok = 0 < len(rounds) and longest_ms <= limit_ms
    print(f"  {name}: longest battle freeze {longest_ms:.0f} ms, impairment delays up to {limit_ms:.0f} ms"
          f"{'' if ok else ' FAIL'}")
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rom", required=True)
    ap.add_argument("--exe", default=os.path.join(lib.REPO, "cmake-build-relwithdebinfo", lib.EXE_NAME))
    ap.add_argument("--gdxsv", default=os.path.join(lib.REPO, "..", "gdxsv", "bin", "gdxsv.exe"))
    ap.add_argument("--state-dir", default=os.path.join(lib.REPO, "work", "state"))
    ap.add_argument("--out", default=os.path.join(lib.HERE, "out"))
    ap.add_argument("--tag", default="live")
    ap.add_argument("--seed", type=int, default=55)
    ap.add_argument("--vital", default="60")
    ap.add_argument("--rounds", default="3", help="MAXREBATTLE")
    ap.add_argument("--delays", default="16,16,16,16", help="GGPO_NETWORK_DELAY per peer, ms")
    ap.add_argument("--input-delay", default="", help="TEST_GGPO_DELAY: fixed input delay frames, so latency means prediction")
    ap.add_argument("--spectators", default="1:0", help="comma separated pov:join_delay_sec")
    ap.add_argument("--spectator-extra", default="", help="extra flycast args for spectators, space separated")
    ap.add_argument("--timeout", type=int, default=1500)
    ap.add_argument("--no-uplink", action="store_true", help="peers get no TEST_SPECTATOR_API (control: nothing to watch)")
    ap.add_argument("--peer-exe", help="exe of the 4 peers (default --exe), e.g. a release")
    ap.add_argument("--spectator-exe", help="exe of the spectators and of the reference replay play (default --exe)")
    ap.add_argument("--impair", help="spectators reach lbs through live_downlink_proxy.py with these args ('' for its "
                    "defaults) and fail on a battle freeze longer than its largest delay")
    a = ap.parse_args()

    s = lib.Settings(exe=a.exe, rom=a.rom, out=a.out, state_dir=a.state_dir)
    lib.ensure_state(s.state_dir, s.rom)
    delays = [int(x) for x in a.delays.split(",")]
    env = {"VITAL": a.vital, "MAXREBATTLE": a.rounds, "RBK_SAVE_REPLAY": "1"}
    if a.input_delay:
        env["TEST_GGPO_DELAY"] = a.input_delay
    base = os.path.join(a.out, a.tag)

    for f in glob.glob(os.path.join(a.out, f"{a.tag}_live.pb*")):
        os.remove(f)
    impair = live_downlink_proxy.ap.parse_args(a.impair.split()) if a.impair is not None else None
    lbs = start_lbs(os.path.abspath(a.gdxsv), os.path.join(a.out, f"{a.tag}_lbs.log"),
                    host="127.0.0.1" if impair else "")
    proxy = None
    if impair:
        proxy = subprocess.Popen([sys.executable, os.path.join(lib.HERE, "live_downlink_proxy.py"),
                                  "--http-port", str(LBS_HTTP_PORT)] + a.impair.split(),
                                 stdout=open(os.path.join(a.out, f"{a.tag}_proxy.log"), "w"), stderr=subprocess.STDOUT)
    time.sleep(2)

    if not a.no_uplink:
        env["TEST_SPECTATOR_API"] = LIVE_API
        env["TEST_SPECTATOR_TOKEN"] = UPLINK_TOKEN
    specs = []
    plan = [tuple(int(x) for x in p.split(":")) for p in a.spectators.split(",") if p]
    spec_config = [x for x in a.spectator_extra.split() if x != "--config"] if a.spectator_extra else []
    spec_exe = a.spectator_exe or s.exe

    def on_start(_match):
        def launch():
            t0 = time.time()
            for i, (pov, delay) in enumerate(sorted(plan, key=lambda p: p[1])):
                time.sleep(max(0, delay - (time.time() - t0)))
                specs.append(start_spectator(s, base, i + 1, pov, spec_config, spec_exe,
                                             "127.0.0.2" if impair else "127.0.0.1"))
        threading.Thread(target=launch, daemon=True).start()

    try:
        m = lib.run_match(s, a.tag, [a.peer_exe or s.exe] * lib.N, delays, seed=a.seed, env=env, lua=LUA,
                          timeout=a.timeout, on_start=on_start)
        print("match elapsed", round(m.elapsed), "timed_out", m.timed_out, "stalled", m.stalled)
        for p in m.peers:
            print(f"  p{p.index} finished={p.finished} win={p.win_teams} errors={p.errors[:3]}")
        # Let the spectators play out the buffered tail.
        time.sleep(15)
    finally:
        for _, p in specs:
            p.kill()
        live = fetch_live(os.path.join(a.out, f"{a.tag}_live.pb"))
        lbs.terminate()
        if proxy:
            proxy.kill()

    uplinks = []
    for p in range(1, lib.N + 1):
        with open(os.path.join(base, f"p{p}", "flycast.log"), encoding="utf-8", errors="replace") as fp:
            if any("live uplink ended" in line for line in fp):
                uplinks.append(f"p{p}")
    print(f"uplink started on: {uplinks}")

    ok = True
    peers = []
    for p in range(1, lib.N + 1):
        path = os.path.join(base, f"p{p}", "data", "replays", "0123456.pb")
        if os.path.isfile(path):
            peers.append((f"p{p}", load_log(path)))
    recorded = None
    if live is not None and peers:
        recorded = compare_inputs(live, peers)
    else:
        print("missing live stream or peer replays")
    ok &= recorded is not None

    # Reference: the recorded peer's replay played back offline. The peers' own det.txt is
    # only a rough check - a rollback need not rewrite every step it reran.
    replay = os.path.join(base, recorded or "p1", "data", "replays", "0123456.pb")
    ref = read_det(os.path.join(play_replay(s, base, "r1", replay, 1, spec_exe), "det.txt")) if os.path.isfile(replay) else {}
    print(f"battle state: replay {len(ref)} steps")
    for p in range(1, lib.N + 1):
        compare_det(ref, read_det(os.path.join(base, f"p{p}", "det.txt")), f"p{p}")
    for d, _ in specs:
        ok &= compare_det(ref, read_det(os.path.join(d, "det.txt")), os.path.basename(d))
        with open(os.path.join(d, "flycast.log"), encoding="utf-8", errors="replace") as fp:
            held = sum(1 for line in fp if "StartMsg held" in line)
        print(f"  {os.path.basename(d)}: StartMsg held for a round start {held} time(s)")
        if impair:
            ok &= check_freezes(os.path.join(d, "steps.txt"), live_downlink_proxy.max_delay_ms(impair),
                                os.path.basename(d))
    print("RESULT", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
