"""Host side: clock pauses requested by guests, tracked per guest.

The game's clock keeps a stack of speed requests per source; UI_MODAL requests
(menus, dialogs) win over GAMEPLAY ones (the speed buttons). If a guest's
"pause" reached the host but its matching "unpause" did not (the guest left,
reloaded the save mid-menu, or the unpause ran locally while it was not yet
active), the host stayed paused forever and its own buttons could not undo it.

So guest pauses are never pushed anonymously: each one is kept on the guest
and removed by exact request. Unpause, picking a speed, leaving and resyncing
all drop that guest's pauses.
"""
from cts4p import log


def _clock_service():
    import services  # game modules: imported lazily so tests can load this file
    return services.game_clock_service()


def _clock_enums():
    from clock import ClockSpeedMode, GameSpeedChangeSource
    return ClockSpeedMode, GameSpeedChangeSource


PAUSE_CMDS = ("clock.request_pause", "clock.pause")
UNPAUSE_CMDS = ("clock.unrequest_pause", "clock.unpause")
TOGGLE_CMD = "clock.toggle_pause_unpause"
SPEED_CMDS = ("clock.setspeed", "clock.setspeed_internal")
_MODAL_HANDLES = ("Layout Manager Set Modal Visible", "Dialog Manager Set Dialog Visible")
_PAUSED_SPEEDS = ("zero", "paused", "0")

# Host menu/dialog pauses we skipped while players were connected. Their matching unpause must be
# skipped too: the game's unpause pops the LAST paused UI_MODAL request, whoever pushed it (Build
# Mode's pause, the save-sync pause...), so an unmatched one would release someone else's pause.
_host_skipped_modal = {}


def host_skip_modal_pause(handle):
    _host_skipped_modal[handle] = _host_skipped_modal.get(handle, 0) + 1


def host_consume_modal_unpause(handle):
    """True if this unpause matches a pause we skipped (so it must be skipped as well)."""
    n = _host_skipped_modal.get(handle, 0)
    if n <= 0:
        return False
    if n == 1:
        del _host_skipped_modal[handle]
    else:
        _host_skipped_modal[handle] = n - 1
    return True


def _source(handle):
    _, source = _clock_enums()
    return source.UI_MODAL if handle in _MODAL_HANDLES else source.GAMEPLAY


def _requests(guest):
    if not hasattr(guest, "pause_requests"):
        guest.pause_requests = []
    return guest.pause_requests


def _push(guest, clock_service, handle):
    request = clock_service.push_speed(_clock_enums()[0].PAUSED, source=_source(handle), reason=handle, immediate=True)
    if request is not None:
        _requests(guest).append((request, _source(handle), handle))


def _remove(clock_service, entry):
    request, source, handle = entry
    clock_service.remove_request(request, source=source, reason=handle, immediate=True)


def _pop(guest, clock_service, handle):
    requests = _requests(guest)
    for i in range(len(requests) - 1, -1, -1):
        if requests[i][2] == handle:
            _remove(clock_service, requests.pop(i))
            return
    if requests:  # handle names differ between pause/unpause: still undo this guest's last pause
        _remove(clock_service, requests.pop())


def release_all(guest, why=""):
    """Removes every pause this guest is holding on the host's clock."""
    requests = _requests(guest)
    if not requests:
        return 0
    clock_service = _clock_service()
    entries, guest.pause_requests = list(requests), []
    if clock_service is None:
        return 0
    for entry in entries:
        try:
            _remove(clock_service, entry)
        except Exception:
            log.exception("removing a pause of {}", guest.name)
    if why:
        log.info("released {} pause(s) held by {} ({})", len(entries), guest.name, why)
    return len(entries)


def is_running():
    clock_service = _clock_service()
    return clock_service is not None and clock_service.clock_speed != _clock_enums()[0].PAUSED


def is_modal_pause(name, args):
    """The automatic pause the game requests while a menu/dialog is open (not the pause button)."""
    return name in PAUSE_CMDS and bool(args) and args[0] in _MODAL_HANDLES


def is_unpause(name, args):
    """True for a deliberate "play" (not the automatic unpause sent when a dialog closes)."""
    if name in UNPAUSE_CMDS:
        return (args[0] if args else "From Command") not in _MODAL_HANDLES
    if name == TOGGLE_CMD:
        return not is_running()
    if name in SPEED_CMDS:
        return (str(args[0]).lower() if args else "one") not in _PAUSED_SPEEDS
    return False


def handle(guest, name, args):
    """Returns True when the command was fully handled here (skip the game's handler)."""
    clock_service = _clock_service()
    if clock_service is None:
        return False
    if name in PAUSE_CMDS:
        if is_modal_pause(name, args):
            return True  # a guest's open menu/dialog never stops the shared clock (only its pause button does)
        _push(guest, clock_service, args[0] if args else "From Command")
        return True
    if name in UNPAUSE_CMDS:
        if (args[0] if args else "") in _MODAL_HANDLES and not any(e[2] == args[0] for e in _requests(guest)):
            return True  # matching modal pause was never applied
        _pop(guest, clock_service, args[0] if args else "From Command")
        return True
    if name == TOGGLE_CMD:
        if _requests(guest):
            release_all(guest)
            return True
        if clock_service.clock_speed == _clock_enums()[0].PAUSED:
            return False  # someone else paused: the game's own toggle unpauses it
        _push(guest, clock_service, args[0] if args else "From Command")
        return True
    if name in SPEED_CMDS:
        speed = str(args[0]).lower() if args else "one"
        if speed not in _PAUSED_SPEEDS:
            release_all(guest)  # the guest chose to play: none of its pauses still applies
        return False
    return False
