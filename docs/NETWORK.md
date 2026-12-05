# Network game (0.7.0)

Our own protocol over TCP/IP between copies of Warcraft II 68K (AmigaOS 3.x, AROS, MorphOS - the 68k
binary and the native MorphOS binary - and the host test build). It does not talk to the original PC or
Mac game: that would need a bit-exact copy of their simulation and their IPX/Battle.net protocol.

## Model: deterministic lockstep

Every machine runs the whole simulation. Only the players' commands travel. The world must therefore
evolve identically everywhere: same map file, same version, same random seed (sent by the host), the
same commands executed at the same cycle, and no simulation code that depends on the machine (frame
rate, clock, local player, uninitialised memory, byte order).

- **Star around the host.** Clients connect to the host (port 6400, `net_port=` in w2.cfg). The host
  relays: it collects the commands of every player for a turn and sends the merged turn back.
- **Turn** = 2 game cycles (`NET_TURN_CYCLES`). At the first cycle of turn *t* a machine needs the merged
  turn *t*. It then sends its own commands for turn *t + delay* and runs the commands of turn *t*.
  Turns below `delay` are empty. If turn *t* is not there yet the machine waits (it keeps drawing and
  takes input); after 2 s the game says "Waiting for the other players...".
- **Delay** = 2 + (largest lobby ping / turn length) turns, at most 12; `net_delay=N` overrides it.
  With 30 cycles/s and a LAN that is 2-3 turns, about 130-200 ms from click to order.
- **Speed** = the host's game speed for everyone (the in-game slider shows it and changes nothing).
- **In-game menu** does not pause a network game.

## Commands (`ncmd`, src/net.c)

All player orders of the interface go through `ncmd(op, unit, target, x, y, arg)`. In a single player
game it runs the `cmd_*` function at once, exactly as before. In a network game it is queued and sent.
A command is 16 bytes: op, player, unit slot + generation, target slot + generation, x, y, argument.
When it runs, a unit that died (or whose slot holds a newcomer: different generation) or does not
belong to the player is skipped; a dead target turns into the tile order (attack -> attack-move,
follow -> move). Decisions the interface made on the screen state (wall or attack-move, unload here)
are taken again at the turn, on the world state of that cycle.

## Desync detection

Every 8 turns (`net_hash_every=`) each machine sends a 32-bit hash of the world at the start of the
turn: cycle, random state, players' resources/upgrades/state, every live unit (position, offset,
direction, order, state, hp, mana, target, timers, animation, resources, goal). The host compares the
hashes of all players for the same turn. A difference is logged (`net: DESYNC at turn ...`), shown on
screen, and every machine writes `PROGDIR:netdump-<turn>.txt` (the whole world as text, plus checksums
of the map layers) at the same later turn, so the two files can be compared line by line.

## Leaving

A player who leaves (Quit to Menu, defeat, end of the game, closed connection) leaves at the next turn
that is not sent yet: their units are removed on every machine at the same cycle. If the host's own
game ends first it keeps relaying the others' turns in the background (the main menu says so) until
they leave or the host quits the program. A client that loses the host returns to the menu.

## Lobby

Main menu -> Multi Player Game: type the host's address (name or a.b.c.d; kept in w2.cfg as
`net_address`), then Host Game or Join Game. The host picks the scenario, resources, units and computer
players (None / Map Default); everyone picks a race. A client finds the host's map in its own maps by
name and CRC-32 of the file ("no map" otherwise). Players get the map's human slots in joining order,
then its computer slots. The host starts when everyone has the map and the map has enough slots.

## Requirements on Amiga

Any bsdsocket.library stack: Roadshow, AmiTCP/Genesis, Miami, AROSTCP, MorphOS NetStack. The library is
opened only when the Multi Player screen is used. WinUAE: `bsdsocket_emu=true` gives the guest the
host's network (the guest reaches the PC as 127.0.0.1).

## Testing (no network hardware needed)

- `build/build-host-win.sh` builds the host test program on Windows (w64devkit gcc, Winsock).
- `w2.cfg` test keys: `net_autohost=N` + `autostart=<map>` hosts and starts when N clients are in;
  `net_autojoin=<address>` joins; `netbot=1` gives random orders to random own units through `ncmd`
  (move, attack, harvest, build, train, research, upgrade, cancel, spells, unload, demolish) with its
  own random numbers; `net_trace=1` logs every turn's hash, `=2` also every command; `net_break=N`
  changes the world on purpose at cycle N (checks the detector); `hash_log=N` + `dump_at=N` log the
  world hash every N cycles / dump it at cycle N in any game (single player determinism test across
  machines).
- Fast tests: `turbo=N` runs N game cycles per drawn frame with no speed limit, `quit_cycle=N` leaves
  the program at game cycle N (or when the own game is over and nobody needs the host's relay). With the
  host build's virtual clock (no `W2_REALTIME`) and `net_delay=2` a network game of 100 000 cycles
  (about 55 minutes of play) between 2-4 copies on one PC takes about 15 s; an Amiga in WinUAE sets the
  pace for everyone (68020, CPU throttled: about 6x real time).
