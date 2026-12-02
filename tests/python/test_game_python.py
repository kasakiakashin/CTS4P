"""Runs on The Sims 4's own Python 3.7 through native/build/Release/py37host.exe.

usage: py37host <Game\\Bin> <base.zip> <srcScripts or cts4p.ts4script> test_game_python.py <winmm.dll> <scratch dir>

Checks, with the game's real interpreter and _ctypes:
  * pure modules (frames, messages) round-trip correctly;
  * the vendored ctypes package works on the game's _ctypes;
  * the ctypes bridge talks to the real winmm.dll (hello, ping/pong, status).
"""
import json
import os
import sys
import time

failures = []


def check(ok, what):
    print("  [{}] {}".format(" OK " if ok else "FAIL", what))
    if not ok:
        failures.append(what)


dll_path, scratch = sys.argv[1], sys.argv[2]
print("python {} at {}".format(sys.version.split()[0], sys.executable or "(embedded)"))

# ------------------------------------------------------------------ pure modules
from cts4p.native import frames  # noqa: E402
from cts4p.net import messages  # noqa: E402
from cts4p.version import VERSION  # noqa: E402

req = frames.encode_request({"op": "ping", "n": 1, "txt": "ação"})
check(req[0] == frames.KIND_REQUEST and json.loads(req[1:].decode("utf-8"))["txt"] == "ação", "request frame encodes UTF-8 JSON")
ns = frames.encode_net_send(messages.COMMAND, b"xyz", "peer1", reliable=False)
check(ns[:4] == bytes([1, 0, messages.COMMAND, 5]) and ns[4:9] == b"peer1" and ns[9:] == b"xyz", "net_send frame layout matches bridge.h")
nr = frames.decode(bytes([frames.KIND_NET_RECV, 34, 2]) + b"ab" + b"payload")
check(isinstance(nr, frames.NetRecv) and nr.msg_type == 34 and nr.sender == "ab" and nr.payload == b"payload", "net_recv frame decodes")
check(frames.decode(b"\x82{bad json") is None and frames.decode(b"") is None, "malformed frames are rejected")
try:
    frames.encode_net_send(5, b"")
    check(False, "non-gameplay type rejected")
except ValueError:
    check(True, "non-gameplay type rejected")

small = messages.encode_game_msg(11, b"hello", 1)
check(len(small) == 1 and small[0][0] == messages.GAME_MSG and messages.decode_game_msg(small[0][1]) == (11, b"hello"), "small game msg is one frame")
big_data = bytes(range(256)) * 4000  # ~1 MB
parts = messages.encode_game_msg(11, big_data, 7)
check(len(parts) > 1 and all(t == messages.GAME_MSG_PART and len(p) <= messages.MAX_PAYLOAD for t, p in parts), "1 MB game msg is fragmented")
r = messages.Reassembler()
result = None
for _, payload in parts:
    result = r.feed(payload) or result
check(result == (11, big_data), "fragments reassemble to the original message")
r2 = messages.Reassembler()
check(r2.feed(parts[1][1]) is None and r2.feed(parts[0][1]) is None, "out-of-order fragment is dropped safely")

# ------------------------------------------------------------------ vendored ctypes on the game's _ctypes
try:
    import ctypes  # noqa: F401
    check(False, "game has no ctypes package (expected; vendored copy needed)")
except ImportError:
    check(True, "game has no ctypes package (expected; vendored copy needed)")
from cts4p.vendor import ctypes as vct  # noqa: E402

buf = vct.create_string_buffer(b"cts4p", 16)
check(vct.string_at(buf, 5) == b"cts4p" and vct.sizeof(vct.c_uint64) == 8, "vendored ctypes works on the game's _ctypes")
check(vct.windll.kernel32.GetCurrentProcessId() == os.getpid(), "vendored ctypes calls Win32 (kernel32)")

# ------------------------------------------------------------------ bridge against the real DLL
os.environ["CTS4P_FORCE"] = "1"
os.environ["CTS4P_MOD_DIR"] = os.path.join(scratch, "py37_mod_dir")
os.environ["CTS4P_DLL"] = dll_path
from cts4p.native.bridge import bridge  # noqa: E402

check(bridge.attach(), "bridge attached to winmm.dll ({})".format(bridge.error or "ok"))


def wait_event(name, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        for f in bridge.poll():
            if isinstance(f, frames.Event) and f.name == name:
                return f.data
        time.sleep(0.02)
    return None


hello = wait_event("hello")
check(hello is not None and hello.get("native") == VERSION, "native answered hello with matching version ({})".format(hello and hello.get("native")))
check(hello is not None and "saves_dir" in hello and hello.get("mode") == "idle", "hello carries saves_dir and session mode")
t0 = time.perf_counter()
bridge.request({"op": "ping", "n": 42})
pong = wait_event("pong")
rtt_ms = (time.perf_counter() - t0) * 1000
check(pong is not None and pong.get("n") == 42, "ping/pong through the IPC rings ({:.2f} ms)".format(rtt_ms))

lat = []
for i in range(200):
    t0 = time.perf_counter()
    bridge.request({"op": "ping", "n": i})
    got = None
    while got is None and time.perf_counter() - t0 < 2:
        for f in bridge.poll():
            if isinstance(f, frames.Event) and f.name == "pong" and f.data.get("n") == i:
                got = f
    lat.append((time.perf_counter() - t0) * 1000)
lat.sort()
check(len(lat) == 200 and lat[-1] < 2000, "200 IPC round trips: median {:.3f} ms, p99 {:.3f} ms".format(lat[100], lat[197]))

status = json.loads(bridge.status())
br = status.get("bridge", {})
check(br.get("python_attached") is True and br.get("python_version", "").startswith("3.7"), "native sees the Python side attached (python {})".format(br.get("python_version")))
check(bridge.send_net(messages.COMMAND, b"{}"), "net_send frame accepted with no session (dropped natively)")

# ------------------------------------------------------------------ regression: commands._decorator_kwargs (no UnboundLocalError)
import types  # noqa: E402
_fake_sims4 = types.ModuleType("sims4")
_fake_cmds = types.ModuleType("sims4.commands")
_fake_common = types.ModuleType("sims4.common")
_fake_cmds.CommandType = type("CommandType", (), {"Live": 1, "Automation": 2})
_fake_cmds.CommandRestrictionFlags = type("CommandRestrictionFlags", (), {"UNRESTRICTED": 0, "RESTRICT_SAVE_UNLOCKED": 4})
_fake_common.Pack = type("Pack", (), {"EP01": 10})
_fake_sims4.commands = _fake_cmds
_fake_sims4.common = _fake_common
sys.modules["sims4"] = _fake_sims4
sys.modules["sims4.commands"] = _fake_cmds
sys.modules["sims4.common"] = _fake_common
sys.modules["cts4p.sync.routing"] = types.ModuleType("cts4p.sync.routing")
from cts4p.sync import commands as _sync_commands  # noqa: E402
_kw_plain = _sync_commands._decorator_kwargs({})
_kw_full = _sync_commands._decorator_kwargs({"command_restrictions": ["RESTRICT_SAVE_UNLOCKED"], "pack": "EP01"})
check(_kw_plain == {"command_type": 1}, "commands._decorator_kwargs works without UnboundLocalError")
check(_kw_full.get("command_restrictions") == 4 and _kw_full.get("pack") == 10, "commands._decorator_kwargs preserves restrictions and pack")

# ------------------------------------------------------------------ regression: guest pauses never freeze the host
class _FakeClock:
    def __init__(self):
        self.requests = []
        self.clock_speed = 1

    def _update(self):
        self.clock_speed = 0 if self.requests else 1

    def push_speed(self, speed, source=2, reason="", immediate=False):
        req = object()
        self.requests.append(req)
        self._update()
        return req

    def remove_request(self, request, source=2, reason="", immediate=False):
        if request in self.requests:
            self.requests.remove(request)
        self._update()


_fake_clock = _FakeClock()
_fake_services = types.ModuleType("services")
_fake_services.game_clock_service = lambda: _fake_clock
_fake_clock_mod = types.ModuleType("clock")
_fake_clock_mod.ClockSpeedMode = type("ClockSpeedMode", (), {"PAUSED": 0, "NORMAL": 1})
_fake_clock_mod.GameSpeedChangeSource = type("GameSpeedChangeSource", (), {"UI_MODAL": 1, "GAMEPLAY": 2})
sys.modules["services"] = _fake_services
sys.modules["clock"] = _fake_clock_mod
from cts4p.sync import guest_clock as _gc  # noqa: E402
from cts4p.sync.state import GuestInfo as _GuestInfo  # noqa: E402
_g = _GuestInfo("p1", "ana")
_gc.handle(_g, "clock.request_pause", ["Layout Manager Set Modal Visible"])
check(_fake_clock.clock_speed == 1 and not _g.pause_requests, "guest menu/dialog pause does not stop the host")
_gc.handle(_g, "clock.unrequest_pause", ["Layout Manager Set Modal Visible"])
check(_fake_clock.clock_speed == 1, "guest menu close is harmless")
_gc.handle(_g, "clock.request_pause", ["From Command"])
_gc.handle(_g, "clock.request_pause", ["Pause Button"])
check(_fake_clock.clock_speed == 0 and len(_g.pause_requests) == 2, "guest pause button is pushed and tracked per guest")
_gc.handle(_g, "clock.unrequest_pause", ["Pause Button"])
check(len(_g.pause_requests) == 1 and _fake_clock.clock_speed == 0, "guest unpause removes only its own matching pause")
_gc.release_all(_g, "left")
check(_fake_clock.clock_speed == 1 and not _g.pause_requests, "guest leaving/resync drops all its pauses (host not frozen)")
_gc.handle(_g, "clock.request_pause", ["From Command"])
check(_gc.handle(_g, "clock.setspeed", ["one"]) is False and _fake_clock.clock_speed == 1, "guest picking a speed drops its pauses")
_gc.host_skip_modal_pause("Layout Manager Set Modal Visible")
check(_gc.host_consume_modal_unpause("Layout Manager Set Modal Visible"), "host unpause matching a skipped menu pause is skipped")
check(not _gc.host_consume_modal_unpause("Layout Manager Set Modal Visible"), "an unmatched host unpause still runs normally")
check(_gc.is_modal_pause("clock.request_pause", ["Dialog Manager Set Dialog Visible"]) and not _gc.is_modal_pause("clock.request_pause", ["From Command"]), "modal pauses recognized")
check(not _gc.is_unpause("clock.unrequest_pause", ["Dialog Manager Set Dialog Visible"]), "auto unpause on dialog close is not a deliberate play")
check(_gc.is_unpause("clock.setspeed", ["two"]) and not _gc.is_unpause("clock.setspeed", ["zero"]), "speed buttons recognized as play/pause")

print("test_game_python: {} ({} failure{})".format("FAILED" if failures else "PASSED", len(failures), "" if len(failures) == 1 else "s"))
sys.stdout.flush()
raise SystemExit(1 if failures else 0)
