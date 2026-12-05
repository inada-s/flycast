#!/usr/bin/env python3
"""Rollback netcode test suite. See README.md for what each case covers.

    python gdxsv_tests/rollback/run_suite.py --rom D:\\rom\\gdx-disc2\\gdx-disc2.gdi --old-release gdxsv-1.9.2
    python gdxsv_tests/rollback/run_suite.py --rom ... --cases A1,C1
    python gdxsv_tests/rollback/run_suite.py --list
"""
import argparse
import concurrent.futures
import contextlib
import json
import os
import queue
import re
import subprocess
import sys
import threading
import time
from typing import Callable, Dict, List, Optional, Tuple

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fuzz  # noqa: E402
import rbk_lib as lib  # noqa: E402
from rbk_lib import Match, Settings  # noqa: E402

PASS, FAIL, SKIP, INCONCLUSIVE = "PASS", "FAIL", "SKIP", "INCONCLUSIVE"
Result = Tuple[str, List[str]]

DELAYS = [16, 16, 16, 100]           # one slow sender: rollbacks and timesync on everyone
DELAYS_SPREAD = [50, 16, 80, 100]    # windowed runs: rollbacks on every peer
LAST_FRAME_SLACK = 2


def common(m: Match, peers=None, slack: Optional[int] = None) -> List[str]:
    """Checks every completed match must pass. Returns the failures."""
    peers = peers or m.peers
    bad = []
    if m.timed_out:
        bad.append("timed out")
    if m.stalled:
        bad.append("stalled: " + " ".join(m.stalled))
    for p in peers:
        if not p.finished:
            bad.append(f"p{p.index} did not finish")
        for e in p.errors[:3]:
            bad.append(f"p{p.index}: {e.strip()}")
    # Teardown timing can leave one peer a frame ahead in its last saved state; more than that is suspicious.
    frames = [p.last_frame for p in peers]
    if max(frames) - min(frames) > (LAST_FRAME_SLACK if slack is None else slack):
        bad.append("last frames differ: " + " ".join(f"p{p.index}={p.last_frame}" for p in peers))
    if len({tuple(p.win_teams) for p in peers}) > 1 or not peers[0].win_teams:
        bad.append("round winners differ or missing: " + " ".join(f"p{p.index}={p.win_teams}" for p in peers))
    return bad


def summary(m: Match) -> str:
    return (f"{m.tag}: {m.elapsed:.0f}s, frames={[p.last_frame for p in m.peers]}, "
            f"rounds={len(m.peers[0].win_teams)}, rolled back={[p.rolled_back_frames for p in m.peers]}")


def verdict(bad: List[str], notes: List[str]) -> Result:
    return (FAIL, bad + notes) if bad else (PASS, notes)


# --- A. Regression -----------------------------------------------------------

def a1_basic(s: Settings) -> Result:
    m = lib.run_match(s, "A1", [s.exe] * 4, DELAYS)
    return verdict(common(m), [summary(m)])


DESYNC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "desync.lua")
DESYNC_SIGNS = ("last frames differ", "round winners differ")


def control(bad: List[str], notes: List[str], signs) -> Result:
    """A control passes when its parent's checks fail, on one of the expected signs."""
    hit = [b for b in bad if any(b.startswith(x) or f": {x}" in b for x in signs)]
    return (PASS, ["parent checks fail as expected: " + "; ".join(hit)] + notes) if hit else \
        (FAIL, [f"parent checks did not fail on {list(signs)}: {bad or 'all passed'}"] + notes)


def a1_control(s: Settings) -> Result:
    m = lib.run_match(s, "A1c", [s.exe] * 4, DELAYS, lua={2: DESYNC})
    return control(common(m), [summary(m)], DESYNC_SIGNS)


def a2_long(s: Settings) -> Result:
    m = lib.run_match(s, "A2", [s.exe] * 4, DELAYS, env={"MAXREBATTLE": "20"}, timeout=3600)
    bad = common(m)
    if len(m.peers[0].win_teams) != 20:
        bad.append(f"expected 20 rounds, got {len(m.peers[0].win_teams)}")
    for name, get in (("used MS", lambda p: p.used_ms), ("join frames", lambda p: p.joins)):
        if len({tuple(get(p)) for p in m.peers}) > 1:
            bad.append(f"{name} differ between peers")
    return verdict(bad, [summary(m)])


def _mixed(s: Settings, other: str, tag: str) -> Tuple[List[str], List[str]]:
    bad, notes = [], []
    for suffix in ("old-first", "new-first"):
        exes = [other, s.exe, other, s.exe] if suffix == "old-first" else [s.exe, other, s.exe, other]
        m = lib.run_match(s, f"{tag}-{suffix}", exes, DELAYS)
        bad += [f"{suffix}: {b}" for b in common(m)]
        notes.append(summary(m))
    return bad, notes


def a3_mixed_old(s: Settings) -> Result:
    if not s.old_exe:
        return SKIP, ["no --old-exe / --old-release"]
    return verdict(*_mixed(s, s.old_exe, "A3"))


def a4_mixed_older(s: Settings) -> Result:
    if not s.older_exe:
        return SKIP, ["no --older-exe / --older-release"]
    return verdict(*_mixed(s, s.older_exe, "A4"))


# --- B. Rollback -------------------------------------------------------------

def b1_skip_replay(s: Settings) -> Result:
    # TEST_FAKE_TIMESYNC: peer 0 takes a skip every 20 frames, so rollbacks over a skip are certain.
    # Input delay 1: rollbacks of up to 6 frames, long enough to span them.
    m = lib.run_match(s, "B1", [s.exe] * 4, DELAYS,
                      env={"GGPO_TEST_LOG": "1", "TEST_GGPO_DELAY": "1", "TEST_FAKE_TIMESYNC": "20"})
    # Peers stop up to the 100 ms sender's 6 frames apart when the input delay is 1; a desync is ~100 (A1c).
    bad = common(m, slack=8)
    crossings = [(p.index, seek, frm, skip, replayed)
                 for p in m.peers for seek, frm, skip, replayed in lib.skip_crossings(p) if skip > seek]
    notes = [summary(m), f"rollbacks over a skip after the seek frame: {len(crossings)}"]
    if not crossings:
        bad.append("no rollback crossed a skip")
    for c in crossings:
        if not c[4]:
            bad.append("p%d seek=%d from=%d: skip at frame %d not replayed" % c[:4])
    return verdict(bad, notes)


def _b2(s: Settings, tag: str, delays: List[int], env: Dict[str, str]) -> Tuple[List[str], List[str]]:
    m = lib.run_match(s, tag, [s.exe] * 4, delays, headless=False, env=env)
    bad = common(m)
    if not any(p.rolled_back_frames for p in m.peers):
        bad.append("no rollbacks happened")
    return bad, [summary(m)]


def b2_threaded(s: Settings) -> Result:
    return verdict(*_b2(s, "B2", DELAYS_SPREAD, {"MAXREBATTLE": "3"}))


# --- C. Disconnect and session lifecycle --------------------------------------

def c1_peer_drop(s: Settings) -> Result:
    if not lib.IS_WINDOWS:
        return SKIP, ["Windows only (samples window responsiveness)"]
    return verdict(*_c1(s, "C1", False))


def _c1(s: Settings, tag: str, freeze: bool) -> Tuple[List[str], List[str]]:
    samples: List[str] = []

    def drop(m: Match):
        def body():
            if not lib.wait_for_log(m, 1, "LoadEndMsg Join", 120):
                return
            time.sleep(10)  # well into the battle
            lib.kill_peer(m, 4)
            if freeze:  # the control: p1 stops processing messages for 15 s
                pid = m.peers[0].inst.proc.pid
                lib.suspend(pid, True)
                threading.Timer(15, lib.suspend, (pid, False)).start()
            samples.extend(lib.sample_responding(m, [1, 2, 3], 40))
        threading.Thread(target=body, daemon=True).start()

    m = lib.run_match(s, tag, [s.exe] * 4, DELAYS_SPREAD, headless=False, on_start=drop, timeout=240, stall_sec=600)
    hung = [l for l in samples if "HUNG" in l]
    bad = []
    if not samples:
        bad.append("never sampled (battle did not start?)")
    if hung:
        bad.append(f"windows not responding in {len(hung)}/{len(samples)} samples, first: {hung[0]}")
    for p in m.peers[:3]:
        if "GdxsvBackendRollback.Close Done" not in p.log:
            bad.append(f"p{p.index} never closed the session")
        bad += [f"p{p.index}: {e.strip()}" for e in p.errors[:3]]
    return bad, [f"responding samples: {len(samples) - len(hung)}/{len(samples)}"]


def _c2(s: Settings, tag: str, runs: int, kill: bool) -> Tuple[List[str], List[str]]:
    bad, notes = [], []
    for run in range(1, runs + 1):  # the old crash depended on timing
        def drop(m: Match):
            def body():
                if lib.wait_for_log(m, 4, "Start UdpPingPong Thread", 60):
                    time.sleep(5)  # mid ping test: the others already have its RTT
                    lib.kill_peer(m, 4)
            threading.Thread(target=body, daemon=True).start()

        m = lib.run_match(s, f"{tag}-{run}", [s.exe] * 4, DELAYS, on_start=drop if kill else None,
                          timeout=60, stall_sec=600)
        for p in m.peers[:3]:
            if "StartNetwork timeout" not in p.log:
                bad.append(f"run {run} p{p.index}: no StartNetwork timeout")
            if "GdxsvBackendRollback.Close Done" not in p.log:
                bad.append(f"run {run} p{p.index}: never closed")
            bad += [f"run {run} p{p.index}: {e.strip()}" for e in p.errors[:3]]
        notes.append(f"run {run}: exit codes {[p.exit_code for p in m.peers[:3]]}")
    return bad, notes


def c2_start_timeout(s: Settings) -> Result:
    return verdict(*_c2(s, "C2", 3, True))


def _rebattle_cancel(s: Settings, tag: str, headless: bool, extra_env=None) -> Tuple[List[str], List[str]]:
    env = dict(extra_env or {}, RAND_MASK="06F6", MAXREBATTLE="3", GGPO_TEST_LOG="1")
    m = lib.run_match(s, tag, [s.exe] * 4, DELAYS_SPREAD, env=env, headless=headless)
    bad = common(m)
    cancel_frames = set()
    for p in m.peers:
        sc = lib.scenes(p)
        at_43 = [f for f, scene, _ in sc if scene == "4/3"]
        at_44 = [st for _, scene, st in sc if scene == "4/4"]
        if not at_43:
            return [], [f"{tag}: p{p.index} never reached the re-battle-cancel scene"]
        cancel_frames.add(at_43[0])
        if not at_44 or at_44[0] != 10:  # State::CloseWait
            bad.append(f"{tag} p{p.index}: not in CloseWait at the friend save scene ({at_44})")
    if len(cancel_frames) > 1:
        bad.append(f"{tag}: peers entered the cancel scene on different frames {sorted(cancel_frames)}")
    return bad, [summary(m) + f", cancel scene at frame {sorted(cancel_frames)}"]


def c3_rebattle_cancel(s: Settings) -> Result:
    bad, notes = [], []
    for tag, headless in (("C3-headless", True), ("C3-threaded", False)):
        b, n = _rebattle_cancel(s, tag, headless)
        bad += b
        notes += n
    if not bad and any("never reached" in n for n in notes):
        return INCONCLUSIVE, notes
    return verdict(bad, notes)


def _stopped(p: lib.Peer, sign: str) -> List[str]:
    """The session ended on sign with the GGPO error stop, the process still running."""
    stop = "Flycast has stopped: GGPO error"
    at = p.log.find(sign)
    if at < 0:
        return [f"p{p.index}: no '{sign}'"]
    bad = [] if stop in p.log[at:] else [f"p{p.index}: no '{stop}' after '{sign}'"]
    return bad + [f"p{p.index}: {e.strip()}" for e in p.errors if stop not in e][:3]


def c4_peer_stall(s: Settings) -> Result:
    m = lib.run_match(s, "C4", [s.exe] * 4, DELAYS, timeout=90, stall_sec=600,
                      env={"GGPO_TEST_LOG": "1"}, peer_env={4: {"GGPO_TEST_STALL_FRAME": "1200"}})
    if "RBKTEST stall" not in m.peers[3].log:
        return INCONCLUSIVE, ["p4 never stalled"]
    bad = []
    for p in m.peers[:3]:
        bad += _stopped(p, "prediction barrier not reached")
    return verdict(bad, [summary(m)])


def c5_load_fail(s: Settings) -> Result:
    m = lib.run_match(s, "C5", [s.exe] * 4, DELAYS, timeout=45, stall_sec=600,
                      env={"GGPO_TEST_LOG": "1"}, peer_env={1: {"GGPO_TEST_LOAD_FAIL": "1"}})
    return verdict(_stopped(m.peers[0], "load_game_state failed"), [summary(m)])


# --- D. Network robustness ---------------------------------------------------

def d1_fuzz(s: Settings) -> Result:
    return verdict(*_d1(s, "D1", 0))


def _d1(s: Settings, tag: str, port_offset: int) -> Tuple[List[str], List[str]]:
    """port_offset 50 aims the fuzzer at ports no peer listens on."""
    sent = []

    def attack(m: Match):
        base = lib.port_base() + port_offset

        def body():
            if lib.wait_for_log(m, 1, "StartMsg Join", 120):
                sent.append(fuzz.run(45, base))
        threading.Thread(target=body, daemon=True).start()

    m = lib.run_match(s, tag, [s.exe] * 4, DELAYS, on_start=attack, env={"GGPO_TEST_LOG": "1"})
    bad = common(m)
    if not sent:
        bad.append("fuzzer never started")
    # Only relays of malformed messages (fuzz.py kind 5) get past the sender check, to the length checks.
    drops = [p.log.count("RBKTEST malformed drop") for p in m.peers]
    if not any(drops):
        bad.append("no peer dropped a malformed packet")
    return bad, [summary(m), f"malformed packets sent: {sent[0] if sent else 0}, drop log lines per peer: {drops}"]


def _d2(s: Settings, tag: str, env: Dict[str, str]) -> Tuple[List[str], List[str]]:
    m = lib.run_match(s, tag, [s.exe] * 4, [16] * 4, env=dict(env, GGPO_TEST_LOG="1"))
    bad = common(m)
    if "Relay:1" not in m.peers[0].log:
        bad.append("p1 did not pick the relay")
    if "RBKTEST relay forward" not in m.peers[1].log:
        bad.append("p2 forwarded nothing")
    return bad, [summary(m)]


def d2_relay(s: Settings) -> Result:
    return verdict(*_d2(s, "D2", {"TEST_RELAY": "single"}))


def d3_relay_loop(s: Settings) -> Result:
    return verdict(*_d3(s, "D3", "loop"))


def _d3(s: Settings, tag: str, test_relay: str) -> Tuple[List[str], List[str]]:
    env = {"TEST_RELAY": test_relay, "GGPO_TEST_LOG": "1"}
    m = lib.run_match(s, tag, [s.exe] * 4, [16] * 4, env=env, timeout=120, stall_sec=600)
    bad = []
    for p in m.peers[:2]:
        drops = [l for l in p.log.splitlines() if "RBKTEST relay drop-return-to-sender" in l]
        if not drops:
            bad.append(f"p{p.index}: relay loop not cut")
        elif len(drops) > 2:  # logged every 100 drops: more than ~200 means packets kept bouncing
            bad.append(f"p{p.index}: {len(drops)} drop log lines, packets kept bouncing")
    for p in m.peers:
        bad += [f"p{p.index}: {e.strip()}" for e in p.errors[:3]]
    return bad, ["session start is expected to time out: peers 0 and 1 cannot reach peer 3"] if test_relay == "loop" else []


def _with_relays(s: Settings, tag: str, count: int, test_relay: str, dual_stack: bool = False, exes=None):
    """Run a match with local relay servers (gdxsv relay). Returns the match and each relay's log.

    A dual-stack relay listens on every address (IPv4 and IPv6), and peers 0 and 1 reach it over IPv6 (::1).
    """
    ports = [lib.relay_port_base() + i for i in range(count)]
    logs = [os.path.join(s.out, f"{tag}_relay{i}.log") for i in range(count)]
    relays = []
    try:
        for port, path in zip(ports, logs):
            penv = os.environ.copy()
            penv["GDXSV_RELAY_ADDR"] = f":{port}" if dual_stack else f"127.0.0.1:{port}"
            with open(path, "w", encoding="utf-8") as log:
                relays.append(subprocess.Popen([s.relay_exe, "-pprof=0", "-relay_test_session=12345:1234", "relay"],
                                               env=penv, stdout=log, stderr=subprocess.STDOUT))
        env = {"TEST_RELAY_SERVER": ",".join(f"127.0.0.1:{p}" for p in ports),
               "TEST_RELAY_TOKEN": "1234", "GGPO_TEST_LOG": "1"}
        if test_relay:  # none: peers reach each other directly
            env["TEST_RELAY"] = test_relay
        if dual_stack:
            env["TEST_RELAY_IPV6"] = "::1"
        m = lib.run_match(s, tag, exes or [s.exe] * 4, [16] * 4, env=env)
    finally:
        for r in relays:
            lib.kill(r.pid)
            r.wait()
    relay_logs = []
    for path in logs:
        with open(path, encoding="utf-8", errors="replace") as f:
            relay_logs.append(f.read())
    return m, relay_logs


def d4_relay_server(s: Settings) -> Result:
    if not s.relay_exe:
        return SKIP, ["no gdxsv binary (--relay-exe)"]
    return verdict(*_d4(s, "D4", "server"))


def _d4(s: Settings, tag: str, test_relay: Optional[str]) -> Tuple[List[str], List[str]]:
    m, relay_logs = _with_relays(s, tag, 1, test_relay)
    bad = common(m)
    if "Relay:2" not in m.peers[0].log:
        bad.append("p1 did not pick the relay server")
    for p in m.peers:
        if "RBKTEST relay server path" not in p.log:
            bad.append(f"p{p.index} did not send through the relay server")
    bound = relay_logs[0].count("relay peer bound")
    if bound != len(m.peers):
        bad.append(f"relay bound {bound} peers, expected {len(m.peers)}")
    return bad, [summary(m)]


def d5_relay_servers_settle(s: Settings) -> Result:
    if not s.relay_exe:
        return SKIP, ["no gdxsv binary (--relay-exe)"]
    return verdict(*_d5(s, "D5", "server2"))


def _d5(s: Settings, tag: str, test_relay: str) -> Tuple[List[str], List[str]]:
    m, relay_logs = _with_relays(s, tag, 2, test_relay)
    bad = common(m)
    p1, p2 = m.peers[0].log, m.peers[1].log
    # Peer 0 starts on server 1 for peer 1 and moves to server 0, which peer 1 picked.
    if "relay server path queue=1 idx=1" not in p1 or "relay server path queue=1 idx=0" not in p1:
        bad.append("p1 did not move to server 0 for peer 1")
    if "relay server path queue=0 idx=0" not in p2 or "relay server path queue=0 idx=1" in p2:
        bad.append("p2 did not stay on server 0 for peer 0")
    for p in m.peers[2:]:
        if "relay server path queue=0 idx=1" not in p.log:
            bad.append(f"p{p.index} did not answer peer 0 through server 1")
    for i, log in enumerate(relay_logs):
        if log.count("relay peer bound") != len(m.peers):
            bad.append(f"relay {i} bound {log.count('relay peer bound')} peers, expected {len(m.peers)}")
    return bad, [summary(m)]


def d6_relay_server_ipv6(s: Settings) -> Result:
    if not s.relay_exe:
        return SKIP, ["no gdxsv binary (--relay-exe)"]
    return verdict(*_d6(s, "D6", True))


def _d6(s: Settings, tag: str, dual_stack: bool) -> Tuple[List[str], List[str]]:
    m, relay_logs = _with_relays(s, tag, 1, "server", dual_stack=dual_stack)
    bad = common(m)
    if "Relay:2" not in m.peers[0].log:
        bad.append("p1 did not pick the relay server")
    for p in m.peers:
        if "RBKTEST relay server path" not in p.log:
            bad.append(f"p{p.index} did not send through the relay server")
    bound = [l for l in relay_logs[0].splitlines() if "relay peer bound" in l]
    v6 = sum(1 for l in bound if "[::1]" in l)
    v4 = sum(1 for l in bound if "127.0.0.1" in l)
    if (v6, v4) != (2, 2):
        bad.append(f"relay bound {v6} peers over IPv6 and {v4} over IPv4, expected 2 and 2")
    return bad, [summary(m)]


def d7_relay_lower_rtt_wins(s: Settings) -> Result:
    if not s.relay_exe:
        return SKIP, ["no gdxsv binary (--relay-exe)"]
    return verdict(*_d7(s, "D7", "fair"))


def _d7(s: Settings, tag: str, test_relay: str) -> Tuple[List[str], List[str]]:
    m, _ = _with_relays(s, tag, 1, test_relay)
    bad = common(m)
    picks = [l for l in m.peers[0].log.splitlines() if "Peer3 " in l and "Relay:" in l]
    if not picks or "Relay:2" not in picks[-1]:
        bad.append("p1 did not pick the relay server over the slower relaying peer: " + (picks[-1].strip() if picks else "no Peer3 line"))
    return bad, [summary(m)] + [p.strip() for p in picks[-1:]]


def d8_relay_server_symmetric_nat(s: Settings) -> Result:
    if not s.relay_exe:
        return SKIP, ["no gdxsv binary (--relay-exe)"]
    m, _ = _with_relays(s, "D8", 1, "nat")
    bad, picks = _d8_paths(m)
    bad = common(m) + bad
    notes = [summary(m)] + picks
    if s.old_exe:
        # The NAT peer on the previous release learns no relay RTTs from peer 3, so it starts through peer 3 and
        # must move to the relay server once packets from peers 1 and 3 reach it that way.
        m, _ = _with_relays(s, "D8-old", 1, "nat", exes=[s.exe, s.old_exe, s.exe, s.exe])
        bad += [f"old: {b}" for b in common(m)]
        for src in (0, 2):
            lines = [l.strip() for l in m.peers[src].log.splitlines() if "Peer1 " in l and "Relay:" in l]
            if not lines or "Relay:2" not in lines[-1]:
                bad.append(f"old: p{src + 1} did not reach p2 through the relay server")
        if "RBKTEST relay server path" not in m.peers[1].log:
            bad.append("old: p2 did not answer through the relay server")
        notes.append("old: " + summary(m))
    return verdict(bad, notes)


def _d8_paths(m: Match, pairs=((0, 1), (2, 1), (1, 0), (1, 2))) -> Tuple[List[str], List[str]]:
    """Paths to and from the NAT peer (peer 1) must go through the relay server."""
    bad, picks = [], []
    for src, dst in pairs:
        lines = [l.strip() for l in m.peers[src].log.splitlines() if f"Peer{dst} " in l and "Relay:" in l]
        picks += lines[-1:]
        if not lines or "Relay:2" not in lines[-1]:
            bad.append(f"p{src + 1} did not reach p{dst + 1} through the relay server: " + (lines[-1] if lines else f"no Peer{dst} line"))
    return bad, picks


_ISOLATED_PAIRS = ((0, 1), (2, 1), (3, 1), (1, 0), (1, 2), (1, 3))


def _rtts_by_relay(log: str) -> List[int]:
    lines = re.findall(r"RTTS BY RELAY \[(\d+) (\d+) (\d+) (\d+)\]", log)
    return [int(v) for v in lines[-1]] if lines else [0] * 4


def d9_relay_server_isolated(s: Settings) -> Result:
    """Peer 1 reaches no peer directly, only the relay server: the peers send their RTT rows through it."""
    if not s.relay_exe:
        return SKIP, ["no gdxsv binary (--relay-exe)"]
    m, _ = _with_relays(s, "D9", 1, "isolated")
    bad, picks = _d8_paths(m, _ISOLATED_PAIRS)
    bad = common(m) + bad
    for src, dst in _ISOLATED_PAIRS:
        if _rtts_by_relay(m.peers[src].log)[dst] == 0:
            bad.append(f"p{src + 1} got no RTT rows from p{dst + 1} through the relay server")
    notes = [summary(m)] + picks
    if s.old_exe:
        # Peer 0 on the previous release sends no RTT rows through the relay server and ignores those sent to it;
        # peer 1 still learns its relay RTTs from peers 2 and 3.
        m, _ = _with_relays(s, "D9-old", 1, "isolated", exes=[s.old_exe, s.exe, s.exe, s.exe])
        old_bad, old_picks = _d8_paths(m, ((1, 0), (1, 2), (1, 3)))
        bad += [f"old: {b}" for b in common(m) + old_bad]
        notes += ["old: " + summary(m)] + old_picks
    return verdict(bad, notes)


# --- E. Input delay ------------------------------------------------------------

def e1_rollback_budget(s: Settings) -> Result:
    """From fresh directories: every peer uses the default budget 1.00, and the session end saves the update."""
    m = lib.run_match(s, "E1", [s.exe] * 4, DELAYS)
    bad, notes = common(m), [summary(m)]
    for p in m.peers:
        used = re.findall(r"max_rtt=[\d.]+ rollback_budget=([\d.]+) delay=\d+", p.log)
        update = re.findall(r"rollback budget: fits ([\d.]+) frames \((\d+) frames\), budget ([\d.]+) -> ([\d.]+)", p.log)
        with open(os.path.join(p.inst.config_dir, "emu.cfg"), encoding="utf-8") as f:
            saved = re.findall(r"^RollbackBudget\s*=\s*([\d.]+)", f.read(), re.M)
        notes.append(f"p{p.index}: used {used}, update {update}, saved {saved}")
        if used != ["1.00"]:
            bad.append(f"p{p.index}: did not use the default budget 1.00: {used}")
        if len(update) != 1:
            bad.append(f"p{p.index}: no budget update at the session end")
            continue
        fits, frames, old, new = float(update[0][0]), int(update[0][1]), float(update[0][2]), float(update[0][3])
        want = 0.5 * old + 0.5 * min(max(fits - 1, 0.0), 1.5)
        if frames < 1800 or abs(new - want) > 0.01:
            bad.append(f"p{p.index}: update {update[0]}, expected {want:.2f} over at least 1800 frames")
        if not saved or abs(float(saved[-1]) - new) > 0.005:
            bad.append(f"p{p.index}: emu.cfg RollbackBudget {saved}, logged {new:.2f}")
    return verdict(bad, notes)


# Cases that run release builds, which always use the default ports, so they never run alongside each other.
DEFAULT_PORT_CASES = {"A3", "A4"}

CASES: Dict[str, Tuple[str, Callable[[Settings], Result], int, bool]] = {
    # id: (title, function, rough minutes, long-running)
    "A1": ("basic 4-player match", a1_basic, 1, False),
    "A1c": ("control: A1 with peer 2 desynced (desync.lua), A1's checks fail", a1_control, 1, False),
    "A2": ("20-round match", a2_long, 21, True),
    "A3": ("mixed with --old-exe, both peer 0 sides", a3_mixed_old, 2, False),
    "A4": ("mixed with --older-exe, both peer 0 sides", a4_mixed_older, 2, False),
    "B1": ("timesync skip replayed across a rollback", b1_skip_replay, 1, False),
    "B2": ("threaded rendering, windowed, 3 rounds", b2_threaded, 4, False),
    "C1": ("peer drops mid-battle, windows stay responsive", c1_peer_drop, 3, False),
    "C2": ("GGPO session start times out, x3", c2_start_timeout, 3, False),
    "C3": ("re-battle cancel ends the match (4/3 -> 4/4)", c3_rebattle_cancel, 3, False),
    "C4": ("peer stalls but keeps sending: the others end the session", c4_peer_stall, 2, False),
    "C5": ("a state that fails to load ends the session", c5_load_fail, 1, False),
    "D1": ("malformed packet fuzzing during a match", d1_fuzz, 1, False),
    "D2": ("relay path in use", d2_relay, 1, False),
    "D3": ("relay loop is cut", d3_relay_loop, 2, False),
    "D4": ("relay server path, peers answer through it", d4_relay_server, 1, False),
    "D5": ("two relay servers, peers settle on the earlier one", d5_relay_servers_settle, 1, False),
    "D6": ("relay server between IPv6 and IPv4 peers", d6_relay_server_ipv6, 1, False),
    "D7": ("relaying peer and relay server: the lower RTT wins", d7_relay_lower_rtt_wins, 1, False),
    "D8": ("symmetric NAT peer reached through the relay server", d8_relay_server_symmetric_nat, 1, False),
    "D9": ("isolated peer: RTT rows through the relay server", d9_relay_server_isolated, 1, False),
    "E1": ("rollback budget updated and saved at the battle end", e1_rollback_budget, 1, False),
}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", default=os.path.join(lib.REPO, "cmake-build-relwithdebinfo", lib.EXE_NAME),
                    help="build under test")
    ap.add_argument("--rom", default=os.environ.get("ROM"), help="Disc 2 GDI (or set ROM)")
    ap.add_argument("--out", default=os.path.join(lib.HERE, "out"), help="work/output directory")
    ap.add_argument("--state-dir", default=os.path.join(lib.REPO, "work", "state"),
                    help="where <rom>_99.state lives; downloaded if missing")
    ap.add_argument("--old-exe", help="previous release executable, for A3")
    ap.add_argument("--old-release", help="previous release tag to download instead, e.g. gdxsv-1.9.2")
    ap.add_argument("--older-exe", help="an older release executable, for A4")
    ap.add_argument("--older-release", help="older release tag to download instead")
    ap.add_argument("--relay-exe", default=os.path.join(lib.REPO, "..", "gdxsv", "bin",
                                                         "gdxsv.exe" if os.name == "nt" else "gdxsv"),
                    help="gdxsv binary serving the relay, for D4")
    ap.add_argument("--cases", help="comma-separated case ids (default: all but long ones)")
    ap.add_argument("--long", action="store_true", help="include long-running cases")
    ap.add_argument("--list", action="store_true", help="list cases and exit")
    ap.add_argument("--jobs", type=int, default=1,
                    help="cases to run at once; each gets its own ports (TEST_PORT_BASE), A3/A4 share the default ones")
    a = ap.parse_args()

    if a.list:
        for cid, (title, _, minutes, long_) in CASES.items():
            print(f"{cid}  ~{minutes:>2}min  {title}{'  (long)' if long_ else ''}")
        return 0
    if not a.rom or not os.path.isfile(a.rom):
        ap.error("--rom must point at the Disc 2 GDI")
    if not os.path.isfile(a.exe):
        ap.error(f"no build at {a.exe}")

    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    s = Settings(exe=os.path.abspath(a.exe), rom=os.path.abspath(a.rom), out=out,
                 state_dir=os.path.abspath(a.state_dir), old_exe=a.old_exe, older_exe=a.older_exe,
                 relay_exe=os.path.abspath(a.relay_exe) if os.path.isfile(a.relay_exe) else None)
    if a.old_release:
        s.old_exe = lib.fetch_release(a.old_release, out)
    if a.older_release:
        s.older_exe = lib.fetch_release(a.older_release, out)
    lib.ensure_state(s.state_dir, s.rom)

    ids = a.cases.split(",") if a.cases else [c for c, v in CASES.items() if a.long or not v[3]]
    results = {}
    print_lock = threading.Lock()
    default_lane = threading.Lock()
    free_bases = queue.Queue()
    for slot in range(1, max(1, a.jobs) + 1):
        free_bases.put(lib.DEFAULT_PORT_BASE + 100 * slot)

    def run_case(cid: str) -> None:
        title, fn, minutes, _ = CASES[cid]
        default_ports = a.jobs <= 1 or cid in DEFAULT_PORT_CASES
        base = lib.DEFAULT_PORT_BASE if default_ports else free_bases.get()
        lane = default_lane if default_ports else contextlib.nullcontext()
        with lane:
            lib.set_port_base(base)
            if a.jobs <= 1:
                print(f"=== {cid} {title} (~{minutes} min)", flush=True)
            try:
                status, lines = fn(s)
            except Exception as e:  # keep going; one broken case must not hide the rest
                status, lines = FAIL, [f"harness error: {e!r}"]
        if not default_ports:
            free_bases.put(base)
        results[cid] = {"title": title, "status": status, "details": lines}
        with print_lock:
            if a.jobs > 1:
                print(f"=== {cid} {title} (~{minutes} min)", flush=True)
            print(f"    {status}", flush=True)
            for line in lines:
                print(f"      {line}", flush=True)

    if a.jobs <= 1:
        for cid in ids:
            run_case(cid)
    else:
        # Longest first, so the slowest case is not left running alone at the end.
        order = sorted(ids, key=lambda c: -CASES[c][2])
        with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as pool:
            list(pool.map(run_case, order))
        results = {cid: results[cid] for cid in ids}

    print("\n=== summary")
    for cid, r in results.items():
        print(f"{r['status']:<13}{cid}  {r['title']}")
    with open(os.path.join(out, "summary.json"), "w", encoding="utf-8") as f:
        json.dump(results, f, indent=2, ensure_ascii=False)
    return 1 if any(r["status"] == FAIL for r in results.values()) else 0


if __name__ == "__main__":
    sys.exit(main())
