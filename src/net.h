/* net.h - the network game: lobby, lockstep, player commands.
 *
 * Model (docs/NETWORK.md): every machine runs the whole simulation; only the players' commands travel.
 * One machine hosts (TCP, star): clients send their commands for a turn, the host merges the turn of all
 * players and sends it back, everyone executes it at the same cycle. A turn is NET_TURN_CYCLES cycles; a
 * command issued during turn t runs at turn t+delay (delay from the host, measured from the ping).
 * The world hash of every peer is compared by the host every few turns: a difference is a desync.
 *
 * All player orders of the UI go through ncmd(): in a single player game it executes at once, exactly as
 * the cmd_* call did before; in a network game it is queued for the next turn. */
#ifndef NET_H
#define NET_H
#include <stdint.h>
#include "w2.h"

#define NET_PORT          6400
#define NET_MAX_PEERS     8
#define NET_TURN_CYCLES   2
#define NET_PROTO         1

/* ---- player commands ---- */
enum {
	NC_STOP, NC_STAND, NC_MOVE, NC_FOLLOW, NC_ATTACK, NC_ATTACK_AT, NC_ATTACK_GROUND, NC_PATROL,
	NC_HARVEST, NC_REPAIR, NC_UNLOAD, NC_DEMOLISH, NC_CAST, NC_SMART, NC_RETURN, NC_BUILD, NC_TRAIN,
	NC_UPGRADE_TO, NC_RESEARCH, NC_CANCEL, NC_LEAVE, NC_COUNT
};
/* one order of the local player for unit `slot` (target unit or -1, tile, argument: type / upgrade /
 * spell; NC_UNLOAD arg 1 = here). Single player: executed now. Network: sent, executed at its turn. */
void ncmd(int op, int slot, int target, int tx, int ty, int arg);

/* ---- connection + lobby ---- */
enum { NET_OFF, NET_CONNECTING, NET_LOBBY, NET_GAME, NET_RELAY, NET_FAILED };
int  net_state(void);
int  net_host(int port);                       /* start hosting: 0 ok, else net_status() says why */
int  net_join(const char *addr, int port);     /* start joining */
void net_stop(void);                           /* leave everything, close the sockets */
void net_service(void);                        /* every game_tick in every state: sockets in and out */
int  net_is_host(void);
int  net_me(void);                             /* my peer id (host 0) */
const char *net_status(void);                  /* one line for the screen: what is happening / what failed */

typedef struct NetSetup {
	int16_t  builtin;          /* the map: War Data entry or 0 = file path */
	char     map[40];          /* its name (menu list) */
	char     path[96];
	uint32_t crc;              /* CRC-32 of the map file: every peer must have the same */
	uint8_t  maxp;             /* player slots of the map */
	uint8_t  res, units, opp, speed;
	uint8_t  used[NET_MAX_PEERS], race[NET_MAX_PEERS], mapok[NET_MAX_PEERS];  /* race 0 map, 1 human, 2 orc */
	uint16_t ping[NET_MAX_PEERS];
	char     name[NET_MAX_PEERS][16];
} NetSetup;
const NetSetup *net_setup(void);
int  net_setup_serial(void);                   /* changes whenever the setup changed (screen redraw) */
void net_set_map(int builtin, const char *name, const char *path, uint32_t crc, int maxp);   /* host */
void net_set_options(int res, int units, int opp);                                          /* host */
void net_set_race(int race);                   /* my race: 0 map default, 1 human, 2 orc */
void net_set_mapok_at(int ok, int builtin, const char *path);   /* client: the host's map is here (or not) */
int  net_map_lookup_needed(void);              /* client: the host chose a map the menu must look up */
int  net_peers(void);                          /* peers in the lobby / game */
const char *net_can_start(void);               /* host: NULL = ready, else why not */
int  net_start(void);                          /* host: start the game for everyone */
int  net_take_start(W2Setup *s);               /* the game must start now: fills s, returns 1 (once) */

/* ---- in the game ---- */
int  net_active(void);                         /* this game is a network game (lockstep) */
int  net_cycle_ready(void);                    /* game_tick: may w2.cycle run now (runs the turn's commands) */
int  net_stalled_ms(void);                     /* how long we have been waiting for other players */
void net_game_left(void);                      /* the local player left the game (end, quit, defeat) */
int  net_lost(void);                           /* the connection to the game is gone */
void net_set_slots(const int *slot_of_peer, int n);   /* game_start: player slot of every peer */
uint32_t net_world_hash(void);
void     net_dump_world(long tag);             /* PROGDIR:netdump-<tag>.txt: the world as text (desync hunt) */
uint32_t net_crc32(const unsigned char *d, unsigned long n);

/* [netbot.c] test driver: random orders for the local player's units (w2.cfg netbot=1) */
void netbot_tick(void);

#endif
