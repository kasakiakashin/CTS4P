"""Console commands (Ctrl+Shift+C). No cheats needed."""
import json

import sims4.commands

from cts4p.native.bridge import bridge
from cts4p.sync import commands, guest, guest_clock, host, savesync
from cts4p.sync.state import state
from cts4p.version import VERSION


@sims4.commands.Command("cts4p.status", command_type=sims4.commands.CommandType.Live)
def cts4p_status(_connection=None):
    out = sims4.commands.CheatOutput(_connection)
    out("CTS4P {} | native: {} | role: {} | room: {}".format(VERSION, "ok" if bridge.available else bridge.error, state.role, state.room or "-"))
    if state.is_host:
        for g in state.guests.values():
            out("  guest {} synced={} msgs={}".format(g.name, g.synced, g.game_msgs_sent))
    if state.is_guest:
        out("  host={} active={} vclient={}".format(state.host_peer, state.guest_active, state.vclient_id))
    out("  forwarded commands: {} ({} unavailable)".format(len(commands._invokers), len(commands.unavailable)))
    for name, reason in commands.unavailable[:10]:
        out("    - {}: {}".format(name, reason[:120]))
    if bridge.available:
        status = json.loads(bridge.status() or "{}")
        sess = status.get("session", {})
        if sess.get("kind") == "iroh" and sess.get("mode") != "idle":
            out("  convite: {} | caminho: {}".format(sess.get("p2p_local_code") or "-", sess.get("iroh_path") or "-"))
        out("  peers: {}".format(", ".join("{} ({})".format(p.get("name"), p.get("state")) for p in status.get("session", {}).get("peers", [])) or "-"))


@sims4.commands.Command("cts4p.resync", command_type=sims4.commands.CommandType.Live)
def cts4p_resync(_connection=None):
    out = sims4.commands.CheatOutput(_connection)
    if state.is_host:
        host.request_save()
        out("CTS4P: enviando o save atual para os convidados")
    elif state.is_guest:
        guest.request_resync()
        out("CTS4P: pedi um save novo ao host")
    else:
        out("CTS4P: nenhuma sessão ativa (INSERT para abrir o painel)")


@sims4.commands.Command("cts4p.unpause", command_type=sims4.commands.CommandType.Live)
def cts4p_unpause(_connection=None):
    """Host: drops every pause the guests are holding (emergency exit if the clock is stuck)."""
    out = sims4.commands.CheatOutput(_connection)
    if not state.is_host:
        out("CTS4P: só o host pode usar este comando")
        return
    for g in list(state.guests.values()):
        guest_clock.release_all(g, "cts4p.unpause")
    savesync.release_pause_by_host()
    out("CTS4P: pausas dos convidados removidas")


# ---------------------------------------------------------------- quick invite (iroh), no server/VPN
@sims4.commands.Command("cts4p.host", command_type=sims4.commands.CommandType.Live)
def cts4p_host(_connection=None):
    """Opens a room and copies the invite (CTS4P-I1-...) to the clipboard."""
    out = sims4.commands.CheatOutput(_connection)
    if not bridge.available:
        out("CTS4P: núcleo nativo indisponível ({})".format(bridge.error))
        return
    bridge.request({"op": "iroh_host"})
    out("CTS4P: gerando convite... ele vai para a área de transferência (Ctrl+V no Discord/WhatsApp)")


@sims4.commands.Command("cts4p.join", command_type=sims4.commands.CommandType.Live)
def cts4p_join(ticket="", _connection=None):
    """cts4p.join [convite]  (sem convite: usa o que estiver copiado)."""
    out = sims4.commands.CheatOutput(_connection)
    if not bridge.available:
        out("CTS4P: núcleo nativo indisponível ({})".format(bridge.error))
        return
    bridge.request({"op": "iroh_join", "ticket": str(ticket or "")})
    out("CTS4P: procurando o host... (acompanhe no painel, tecla INSERT)")


@sims4.commands.Command("cts4p.leave", command_type=sims4.commands.CommandType.Live)
def cts4p_leave(_connection=None):
    out = sims4.commands.CheatOutput(_connection)
    if bridge.available:
        bridge.request({"op": "leave"})
    out("CTS4P: saindo da sala")
