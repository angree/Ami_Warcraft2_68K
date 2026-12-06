/* net.c - the network game (see net.h and docs/NETWORK.md): TCP star around the host, lobby, lockstep
 * turns, the player command queue, the world hash.
 *
 * Wire format: every message = u16 length (type byte + payload) + u8 type + payload, big-endian numbers.
 * A command = 16 bytes: op, player, slot, slot generation, target, target generation, x, y, argument.
 *
 * Lockstep: turn t covers cycles t*NET_TURN_CYCLES .. +NET_TURN_CYCLES-1. At the first cycle of turn t
 * a peer (host included) needs the merged TURN(t); then it sends its own commands for turn t+delay
 * (CMDS, with its world hash of turn t every few turns) and runs the commands of turn t. Turns below
 * `delay` are empty. The host sends TURN(t) once it has CMDS(t) of every peer still in the game.
 * Plain C, no floats, no sprintf. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "w2.h"
#include "net.h"
#include "w2_net.h"
#include "w2cfg.h"
#include "unit.h"
#include "combat.h"
#include "spells.h"
#include "pud.h"
#include "version.h"
#include "amiga_gfx.h"

void game_net_player_left(int player);    /* game.c */

/* ---------------------------------------------------------------- sizes */
#define RING        32                  /* turns kept (> 2 * max delay) */
#define PEER_CMDS   24                  /* commands of one peer in one turn (the rest waits a turn) */
#define TURN_CMDS   (NET_MAX_PEERS * PEER_CMDS + NET_MAX_PEERS)
#define OUTQ        256
#define WCMD        16
#define INBUF       8192
#define OUTBUF      24576
#define MAX_DELAY   12

enum { M_HELLO = 1, M_WELCOME, M_REFUSE, M_SETUP, M_RACE, M_MAPOK, M_START, M_CMDS, M_TURN, M_LEAVE,
       M_DESYNC, M_PING, M_PONG };
enum { P_FREE, P_HELLO, P_LOBBY, P_GAME, P_GONE };

typedef struct NetCmd { uint8_t op, player; uint16_t slot, sgen, tgt, tgen; int16_t x, y, arg; } NetCmd;
typedef struct Turn { uint32_t t; uint8_t ready; uint16_t n; NetCmd c[TURN_CMDS]; } Turn;
typedef struct Pend { uint32_t t; uint8_t got, n; NetCmd c[PEER_CMDS]; } Pend;
typedef struct Conn { int sock, st; uint8_t *in, *out; int nin, nout; } Conn;

static int g_state = NET_OFF, g_host, g_me, g_lsock = -1, g_port, g_hello_sent;
static Conn g_c[NET_MAX_PEERS];         /* host: [1..7] = clients; client: [0] = the host */
static NetSetup g_set;
static int g_serial = 1;
static char g_status[96];
static unsigned long g_ping_t;
/* client: where the host's map is here */
static int g_my_builtin; static char g_my_path[128];
/* start */
static int g_start_ready;
static uint32_t g_seed;
static int g_delay = 3;
static int g_saved_speed = -1;
/* game */
static int g_game, g_lost, g_left_local;
static int g_npl;                       /* peers in the game */
static int g_peer_of[NET_MAX_PEERS], g_k_of[NET_MAX_PEERS], g_slot[NET_MAX_PEERS], g_kgone[NET_MAX_PEERS];
static int g_mk;                        /* my game index */
static Turn *g_turns;
static Pend *g_pend;                    /* host: [RING][NET_MAX_PEERS] */
static uint32_t g_bt;                   /* host: next turn to send */
static long g_done_turn = -1;
static NetCmd g_q[OUTQ];
static int g_nq;
static int g_leaveq[NET_MAX_PEERS], g_nleave;
static int g_every = 8, g_trace;
static uint32_t g_hv[RING][NET_MAX_PEERS], g_ht[RING][NET_MAX_PEERS];
static uint8_t g_hok[RING][NET_MAX_PEERS];
static long g_dump_turn = -1;
static unsigned long g_stall_t0;
static int g_stalling;
static unsigned long g_stat_stall_ms, g_stat_stalls, g_stat_t;
static unsigned long g_desyncs, g_stat_cmds;
static long g_break = -1;               /* test: w2.cfg net_break=N changes this machine's world at cycle N */

/* ---------------------------------------------------------------- helpers */
static void status(const char *s) { snprintf(g_status, sizeof g_status, "%s", s); g_serial++; }
const char *net_status(void) { return g_status; }
int net_state(void) { return g_state; }
int net_is_host(void) { return g_host; }
int net_me(void) { return g_me; }
const NetSetup *net_setup(void) { return &g_set; }
int net_setup_serial(void) { return g_serial; }
int net_active(void) { return g_game; }
int net_lost(void) { return g_lost; }

static void p16(uint8_t *b, unsigned v) { b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v; }
static void p32(uint8_t *b, uint32_t v) { b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v; }
static unsigned g16(const uint8_t *b) { return ((unsigned)b[0] << 8) | b[1]; }
static uint32_t g32(const uint8_t *b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3]; }

static void put_cmd(uint8_t *b, const NetCmd *c)
{
	b[0] = c->op; b[1] = c->player;
	p16(b + 2, c->slot); p16(b + 4, c->sgen); p16(b + 6, c->tgt); p16(b + 8, c->tgen);
	p16(b + 10, (uint16_t)c->x); p16(b + 12, (uint16_t)c->y); p16(b + 14, (uint16_t)c->arg);
}

static void get_cmd(const uint8_t *b, NetCmd *c)
{
	c->op = b[0]; c->player = b[1];
	c->slot = (uint16_t)g16(b + 2); c->sgen = (uint16_t)g16(b + 4); c->tgt = (uint16_t)g16(b + 6); c->tgen = (uint16_t)g16(b + 8);
	c->x = (int16_t)g16(b + 10); c->y = (int16_t)g16(b + 12); c->arg = (int16_t)g16(b + 14);
}

uint32_t net_crc32(const unsigned char *d, unsigned long n)
{
	static uint32_t tab[256];
	static int made;
	uint32_t c = 0xFFFFFFFFu;
	if (!made) {
		uint32_t i, k, v;
		for (i = 0; i < 256; i++) { v = i; for (k = 0; k < 8; k++) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1; tab[i] = v; }
		made = 1;
	}
	while (n--) c = tab[(c ^ *d++) & 0xFF] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

/* ---------------------------------------------------------------- connections */
static int conn_open(Conn *c, int sock)
{
	if (!c->in) c->in = (uint8_t *)malloc(INBUF);
	if (!c->out) c->out = (uint8_t *)malloc(OUTBUF);
	if (!c->in || !c->out) { wnet_close(sock); return -1; }
	c->sock = sock; c->nin = 0; c->nout = 0; c->st = P_HELLO;
	return 0;
}

static void conn_close(Conn *c)
{
	if (c->st != P_FREE && c->sock >= 0) wnet_close(c->sock);
	c->sock = -1; c->st = P_FREE; c->nin = 0; c->nout = 0;
}

static void conn_flush(Conn *c)
{
	int r;
	while (c->st != P_FREE && c->nout > 0) {
		r = wnet_send(c->sock, c->out, c->nout);
		if (r < 0) { c->st = P_GONE; return; }
		if (r == 0) return;
		memmove(c->out, c->out + r, (size_t)(c->nout - r));
		c->nout -= r;
	}
}

static void send_msg(Conn *c, int type, const uint8_t *p, int n)
{
	if (c->st == P_FREE || c->st == P_GONE) return;
	if (c->nout + n + 3 > OUTBUF) conn_flush(c);
	if (c->nout + n + 3 > OUTBUF) { w2_log("net: send buffer full - connection dropped"); c->st = P_GONE; return; }
	p16(c->out + c->nout, (unsigned)(n + 1));
	c->out[c->nout + 2] = (uint8_t)type;
	if (n) memcpy(c->out + c->nout + 3, p, (size_t)n);
	c->nout += n + 3;
}

static void to_clients(int type, const uint8_t *p, int n, int min_st)
{
	int i;
	for (i = 1; i < NET_MAX_PEERS; i++) if (g_c[i].st >= min_st && g_c[i].st != P_GONE) send_msg(&g_c[i], type, p, n);
}

/* ---------------------------------------------------------------- setup broadcast */
static void send_setup(void)
{
	uint8_t b[512];
	int i, n = 0;
	p16(b, (uint16_t)g_set.builtin); n = 2;
	memcpy(b + n, g_set.map, 40); n += 40;
	memcpy(b + n, g_set.path, 96); n += 96;
	p32(b + n, g_set.crc); n += 4;
	b[n++] = g_set.maxp; b[n++] = g_set.res; b[n++] = g_set.units; b[n++] = g_set.opp; b[n++] = g_set.speed;
	for (i = 0; i < NET_MAX_PEERS; i++) {
		b[n++] = g_set.used[i]; b[n++] = g_set.race[i]; b[n++] = g_set.mapok[i];
		p16(b + n, g_set.ping[i]); n += 2;
		memcpy(b + n, g_set.name[i], 16); n += 16;
	}
	g_serial++;
	if (g_host) to_clients(M_SETUP, b, n, P_LOBBY);
}

static void read_setup(const uint8_t *b, int n)
{
	int i, k = 0;
	uint32_t oldcrc = g_set.crc;
	char oldmap[40];
	if (n < 2 + 40 + 96 + 4 + 5 + NET_MAX_PEERS * 21) return;
	memcpy(oldmap, g_set.map, 40);
	g_set.builtin = (int16_t)g16(b); k = 2;
	memcpy(g_set.map, b + k, 40); g_set.map[39] = 0; k += 40;
	memcpy(g_set.path, b + k, 96); g_set.path[95] = 0; k += 96;
	g_set.crc = g32(b + k); k += 4;
	g_set.maxp = b[k++]; g_set.res = b[k++]; g_set.units = b[k++]; g_set.opp = b[k++]; g_set.speed = b[k++];
	for (i = 0; i < NET_MAX_PEERS; i++) {
		g_set.used[i] = b[k++]; g_set.race[i] = b[k++]; g_set.mapok[i] = b[k++];
		g_set.ping[i] = (uint16_t)g16(b + k); k += 2;
		memcpy(g_set.name[i], b + k, 16); g_set.name[i][15] = 0; k += 16;
	}
	if (oldcrc != g_set.crc || memcmp(oldmap, g_set.map, 40)) g_my_builtin = -1;   /* the menu looks it up again */
	g_serial++;
}

/* ---------------------------------------------------------------- lobby API */
static void reset_all(void)
{
	int i;
	for (i = 0; i < NET_MAX_PEERS; i++) { if (g_c[i].st != P_FREE) conn_close(&g_c[i]); g_c[i].sock = -1; }
	if (g_lsock >= 0) wnet_close(g_lsock);
	g_lsock = -1;
	memset(&g_set, 0, sizeof g_set);
	g_host = 0; g_me = 0; g_start_ready = 0; g_game = 0; g_lost = 0; g_left_local = 0; g_nq = 0; g_nleave = 0;
	g_my_builtin = -1; g_my_path[0] = 0; g_hello_sent = 0;
	g_serial++;
}

static const char *my_name(void)
{
	const char *n = w2cfg_extra("net_name");
	return n && *n ? n : "Player";
}

int net_host(int port)
{
	net_stop();
	if (wnet_init()) { status(wnet_error()); g_state = NET_FAILED; return -1; }
	reset_all();
	g_port = port > 0 ? port : NET_PORT;
	g_lsock = wnet_listen(g_port);
	if (g_lsock < 0) { status(wnet_error()); wnet_shutdown(); g_state = NET_FAILED; return -1; }
	g_host = 1; g_me = 0;
	g_set.used[0] = 1; g_set.mapok[0] = 1;
	snprintf(g_set.name[0], 16, "%s", my_name());
	g_set.speed = (uint8_t)w2_cfg.game_speed;
	g_state = NET_LOBBY;
	{ char b[64]; snprintf(b, sizeof b, "Waiting for players on port %d.", g_port); status(b); }
	w2_log("net: hosting on port %d", g_port);
	return 0;
}

int net_join(const char *addr, int port)
{
	int s;
	net_stop();
	if (wnet_init()) { status(wnet_error()); g_state = NET_FAILED; return -1; }
	reset_all();
	g_port = port > 0 ? port : NET_PORT;
	s = wnet_connect(addr, g_port);
	if (s < 0) { status(wnet_error()); wnet_shutdown(); g_state = NET_FAILED; return -1; }
	if (conn_open(&g_c[0], s)) { status("Out of memory."); wnet_shutdown(); g_state = NET_FAILED; return -1; }
	g_c[0].st = P_HELLO;
	g_state = NET_CONNECTING;
	{ char b[96]; snprintf(b, sizeof b, "Connecting to %.40s...", addr); status(b); }
	w2_log("net: joining %s port %d", addr, g_port);
	return 0;
}

static void free_game(void)
{
	free(g_turns); g_turns = NULL;
	free(g_pend); g_pend = NULL;
	g_game = 0;
	if (g_saved_speed > 0) { w2_cfg.game_speed = g_saved_speed; g_saved_speed = -1; }
}

void net_stop(void)
{
	int i;
	if (g_state == NET_OFF) return;
	if (!g_host && g_c[0].st >= P_LOBBY && g_c[0].st != P_GONE) { send_msg(&g_c[0], M_LEAVE, NULL, 0); conn_flush(&g_c[0]); }
	for (i = 0; i < NET_MAX_PEERS; i++) {
		if (g_c[i].st != P_FREE) conn_close(&g_c[i]);
		free(g_c[i].in); free(g_c[i].out); g_c[i].in = g_c[i].out = NULL;
	}
	free_game();
	reset_all();
	wnet_shutdown();
	g_state = NET_OFF;
	w2_log("net: stopped");
}

void net_set_map(int builtin, const char *name, const char *path, uint32_t crc, int maxp)
{
	if (!g_host) return;
	g_set.builtin = (int16_t)builtin;
	snprintf(g_set.map, sizeof g_set.map, "%s", name ? name : "");
	snprintf(g_set.path, sizeof g_set.path, "%s", path ? path : "");
	g_set.crc = crc;
	g_set.maxp = (uint8_t)maxp;
	memset(g_set.mapok + 1, 0, NET_MAX_PEERS - 1);
	g_set.mapok[0] = 1;
	g_my_builtin = builtin;
	snprintf(g_my_path, sizeof g_my_path, "%s", path ? path : "");
	send_setup();
}

void net_set_options(int res, int units, int opp)
{
	if (!g_host) return;
	if (g_set.res == res && g_set.units == units && g_set.opp == opp) return;
	g_set.res = (uint8_t)res; g_set.units = (uint8_t)units; g_set.opp = (uint8_t)opp;
	send_setup();
}

void net_set_race(int race)
{
	uint8_t b[1];
	if (g_state != NET_LOBBY) return;
	g_set.race[g_me] = (uint8_t)race;
	g_serial++;
	if (g_host) send_setup();
	else { b[0] = (uint8_t)race; send_msg(&g_c[0], M_RACE, b, 1); }
}

/* client: the menu found the host's map (builtin entry or path) or did not */
void net_set_mapok_at(int ok, int builtin, const char *path)
{
	uint8_t b[1];
	g_my_builtin = ok ? builtin : -2;
	snprintf(g_my_path, sizeof g_my_path, "%s", ok && path ? path : "");
	if (g_host) return;
	g_set.mapok[g_me] = (uint8_t)(ok != 0);
	b[0] = (uint8_t)(ok != 0);
	send_msg(&g_c[0], M_MAPOK, b, 1);
	g_serial++;
}
int net_map_lookup_needed(void) { return !g_host && g_state == NET_LOBBY && g_my_builtin == -1 && g_set.map[0]; }

int net_peers(void)
{
	int i, n = 0;
	for (i = 0; i < NET_MAX_PEERS; i++) if (g_set.used[i]) n++;
	return n;
}

const char *net_can_start(void)
{
	int i, n = net_peers();
	if (!g_host || g_state != NET_LOBBY) return "Only the host starts the game.";
	if (!g_set.map[0]) return "Select a map.";
	if (n < 2) return "Waiting for players.";
	if (n > g_set.maxp) return "The map has fewer player slots.";
	for (i = 0; i < NET_MAX_PEERS; i++) if (g_set.used[i] && !g_set.mapok[i]) return "A player does not have the map.";
	return NULL;
}

static unsigned long tick_ms_at(int speed)
{
	static const unsigned char ms[5] = { 47, 33, 27, 20, 16 };
	return ms[(speed < 1 ? 1 : speed > 5 ? 5 : speed) - 1];
}

int net_start(void)
{
	uint8_t b[8];
	int i, maxping = 0, turn_ms;
	if (net_can_start()) return -1;
	for (i = 0; i < NET_MAX_PEERS; i++) if (g_set.used[i] && g_set.ping[i] > maxping) maxping = g_set.ping[i];
	turn_ms = (int)(NET_TURN_CYCLES * tick_ms_at(g_set.speed));
	g_delay = 2 + (maxping + turn_ms - 1) / turn_ms;
	if (w2cfg_extra_int("net_delay", 0) > 0) g_delay = w2cfg_extra_int("net_delay", 0);
	if (g_delay > MAX_DELAY) g_delay = MAX_DELAY;
	if (g_delay < 1) g_delay = 1;
	g_seed = (uint32_t)amigagfx_millis() * 2654435761u + 1u;
	if (w2cfg_extra_int("seed", 0)) g_seed = (uint32_t)w2cfg_extra_int("seed", 0);
	send_setup();
	p32(b, g_seed); b[4] = (uint8_t)g_delay; b[5] = g_set.speed;
	to_clients(M_START, b, 6, P_LOBBY);
	for (i = 1; i < NET_MAX_PEERS; i++) if (g_c[i].st == P_LOBBY) g_c[i].st = P_GAME;
	g_start_ready = 1;
	w2_log("net: start, %d players, delay %d turns (max ping %d ms), seed %lu", net_peers(), g_delay, maxping, (unsigned long)g_seed);
	return 0;
}

/* ---------------------------------------------------------------- game start */
static int alloc_game(void)
{
	free_game();
	g_turns = (Turn *)calloc(RING, sizeof(Turn));
	g_pend = g_host ? (Pend *)calloc(RING * NET_MAX_PEERS, sizeof(Pend)) : NULL;
	if (!g_turns || (g_host && !g_pend)) { free_game(); return -1; }
	return 0;
}

int net_take_start(W2Setup *s)
{
	int i, k = 0;
	if (!g_start_ready) return 0;
	g_start_ready = 0;
	if (alloc_game()) { status("Out of memory."); return 0; }
	memset(s, 0, sizeof *s);
	s->builtin_pud = g_my_builtin > 0 ? g_my_builtin : 0;
	snprintf(s->pud_path, sizeof s->pud_path, "%s", g_my_path);
	s->local_player = -1; s->local_race = -1;
	s->resources = g_set.res; s->units = g_set.units;
	s->opponents = g_set.opp == 0 ? -1 : g_set.opp == 255 ? 0 : g_set.opp;   /* lobby: 0 none, 255 all */
	s->seed = g_seed;
	for (i = 0; i < NET_MAX_PEERS; i++) {
		g_k_of[i] = -1;
		if (!g_set.used[i]) continue;
		g_peer_of[k] = i; g_k_of[i] = k;
		s->net_race[k] = (int8_t)(g_set.race[i] == 1 ? 0 : g_set.race[i] == 2 ? 1 : -1);
		if (i == g_me) g_mk = k;
		k++;
	}
	g_npl = k;
	s->net_peers = k; s->net_me = g_mk;
	g_saved_speed = w2_cfg.game_speed;
	w2_cfg.game_speed = g_set.speed ? g_set.speed : 3;
	memset(g_kgone, 0, sizeof g_kgone);
	memset(g_hok, 0, sizeof g_hok);
	g_done_turn = -1; g_bt = (uint32_t)g_delay; g_nq = 0; g_nleave = 0; g_lost = 0; g_left_local = 0;
	g_every = w2cfg_extra_int("net_hash_every", 8); if (g_every < 1) g_every = 1;
	g_trace = w2cfg_extra_int("net_trace", 0);
	g_dump_turn = w2cfg_extra_int("net_dump_turn", -1);
	g_break = w2cfg_extra_int("net_break", -1);
	g_stalling = 0; g_stat_stall_ms = 0; g_stat_stalls = 0; g_stat_t = amigagfx_millis(); g_desyncs = 0;
	g_game = 1;
	g_state = NET_GAME;
	w2_log("net: game start, me %d of %d, delay %d, speed %d", g_mk, g_npl, g_delay, w2_cfg.game_speed);
	return 1;
}

void net_set_slots(const int *slot, int n)
{
	int k;
	for (k = 0; k < n && k < NET_MAX_PEERS; k++) g_slot[k] = slot[k];
	for (k = 0; k < n; k++) w2_log("net: peer %d (%s) = player %d", g_peer_of[k], g_set.name[g_peer_of[k]], g_slot[k]);
}

/* ---------------------------------------------------------------- commands */
static void exec_cmd(const NetCmd *c)
{
	int s = c->slot, t, x = c->x, y = c->y;
	W2Unit *u;
	if (c->op == NC_LEAVE) { game_net_player_left(c->player); return; }
	if (s >= W2_MAX_UNITS || !unit_same(s, c->sgen)) return;
	u = &w2.unit[s];
	if (u->owner != c->player || !(u->flags & W2_UF_ALIVE) || (u->flags & W2_UF_DYING)) return;
	t = (c->tgt < W2_MAX_UNITS && unit_same(c->tgt, c->tgen)) ? c->tgt : -1;
	switch (c->op) {
	case NC_STOP: cmd_stop(s); break;
	case NC_STAND: cmd_stand(s); break;
	case NC_MOVE: cmd_move(s, x, y); break;
	case NC_FOLLOW: if (t >= 0 && t != s) cmd_follow(s, t); else cmd_move(s, x, y); break;
	case NC_ATTACK: if (t >= 0 && t != s) { cmd_attack(s, t); break; }
		/* fall through: no unit there (any more) */
	case NC_ATTACK_AT: if (!(pud_wall_at(x, y) && cmd_attack_wall(s, x, y))) cmd_attack_move(s, x, y); break;
	case NC_ATTACK_GROUND: cmd_attack_ground(s, x, y); break;
	case NC_PATROL: cmd_patrol(s, x, y); break;
	case NC_HARVEST: cmd_harvest(s, t, x, y); break;
	case NC_REPAIR: if (t >= 0) cmd_repair(s, t); break;
	case NC_UNLOAD: unit_set_order(s, W2_ORD_UNLOAD, W2_NO_UNIT, c->arg ? u->tx : x, c->arg ? u->ty : y); break;
	case NC_DEMOLISH: unit_set_order(s, W2_ORD_DEMOLISH, t >= 0 ? t : W2_NO_UNIT, x, y); break;
	case NC_CAST: if (c->tgt == s) { x = u->tx; y = u->ty; } cmd_cast(s, c->arg, t, x, y); break;
	case NC_SMART: cmd_smart(s, x, y, t); break;
	case NC_RETURN: cmd_return(s); break;
	case NC_BUILD: cmd_build(s, c->arg, x, y); break;
	case NC_TRAIN: cmd_train(s, c->arg); break;
	case NC_UPGRADE_TO: cmd_upgrade_to(s, c->arg); break;
	case NC_RESEARCH: cmd_research(s, c->arg); break;
	case NC_CANCEL: cmd_cancel(s); break;
	default: break;
	}
}

void ncmd(int op, int slot, int target, int tx, int ty, int arg)
{
	NetCmd c;
	if (slot < 0 || slot >= W2_MAX_UNITS || op < 0 || op >= NC_COUNT || op == NC_LEAVE) return;
	c.op = (uint8_t)op; c.player = w2.local_player;
	c.slot = (uint16_t)slot; c.sgen = unit_gen(slot);
	c.tgt = (uint16_t)(target >= 0 && target < W2_MAX_UNITS ? target : W2_NO_UNIT);
	c.tgen = target >= 0 && target < W2_MAX_UNITS ? unit_gen(target) : 0;
	c.x = (int16_t)tx; c.y = (int16_t)ty; c.arg = (int16_t)arg;
	if (!g_game) { exec_cmd(&c); return; }
	if (g_left_local || g_lost) return;
	if (g_nq < OUTQ) g_q[g_nq++] = c;
}

/* ---------------------------------------------------------------- world hash */
#define MIX(v) (h = ((h << 5) | (h >> 27)) + (uint32_t)(v))
uint32_t net_world_hash(void)
{
	uint32_t h = 0x57324E54u;
	int p, s;
	MIX(w2.cycle); MIX(w2.rng); MIX(w2.unit_hi); MIX(w2.map.version);
	for (p = 0; p < 8; p++) {
		const W2Player *pl = &w2.player[p];
		MIX(pl->gold); MIX(pl->wood); MIX(pl->oil);
		MIX(((uint32_t)(uint16_t)pl->food_supply << 16) | (uint16_t)pl->food_used);
		MIX(pl->upgrades);
		MIX(((uint32_t)pl->control << 16) | ((uint32_t)pl->defeated << 8) | pl->race);
	}
	for (s = 0; s < w2.unit_hi; s++) {
		const W2Unit *u = &w2.unit[s];
		if (!(u->flags & (W2_UF_ALIVE | W2_UF_DYING))) continue;
		MIX(((uint32_t)s << 16) | (u->flags & (uint16_t)~W2_UF_SELECTED));
		MIX(((uint32_t)u->type << 24) | ((uint32_t)u->owner << 16) | ((uint32_t)u->tx << 8) | u->ty);
		MIX(((uint32_t)(uint8_t)u->ox << 24) | ((uint32_t)(uint8_t)u->oy << 16) | ((uint32_t)u->dir << 8) | u->order);
		MIX(((uint32_t)u->order_state << 24) | ((uint32_t)u->mana << 16) | u->hp);
		MIX(((uint32_t)u->target << 16) | u->timer);
		MIX(((uint32_t)u->goal_tx << 24) | ((uint32_t)u->goal_ty << 16) | ((uint32_t)u->kills));
		MIX(((uint32_t)u->progress << 16) | ((uint32_t)u->res_kind << 8) | u->queue_type);
		MIX(((uint32_t)u->anim_kind << 16) | ((uint32_t)u->anim_step << 8) | u->anim_wait);
		MIX(u->res_left); MIX(u->res_amount);
	}
	return h;
}

void net_dump_world(long turn)
{
	char name[64];
	FILE *f;
	int s, p;
	snprintf(name, sizeof name, "PROGDIR:netdump-%ld.txt", turn);
	f = fopen(name, "w");
	if (!f) return;
	fprintf(f, "turn %ld cycle %lu rng %08lx hash %08lx unit_hi %d mapver %lu\n", turn, (unsigned long)w2.cycle,
	        (unsigned long)w2.rng, (unsigned long)net_world_hash(), w2.unit_hi, (unsigned long)w2.map.version);
	{   /* map layers as checksums: terrain flags, wood, occupation, fog */
		uint32_t hf = 0, hw = 0, ho = 0, ha = 0, he = 0, hv = 0;
		int i, n = w2.map.w * w2.map.h;
		for (i = 0; i < n; i++) {
			hf = hf * 31u + w2.map.flags[i]; hw = hw * 31u + w2.map.wood[i];
			ho = ho * 31u + w2.map.occ_ground[i]; ha = ha * 31u + w2.map.occ_air[i];
			he = he * 31u + w2.map.explored[i]; hv = hv * 31u + w2.map.visible[i];
		}
		fprintf(f, "map flags %08lx wood %08lx occ %08lx air %08lx explored %08lx visible %08lx\n", (unsigned long)hf,
		        (unsigned long)hw, (unsigned long)ho, (unsigned long)ha, (unsigned long)he, (unsigned long)hv);
	}
	{   /* building tiles whose occupant is not a building (or no occupant), and the reverse */
		int x, y;
		for (y = 0; y < w2.map.h; y++)
			for (x = 0; x < w2.map.w; x++) {
				int i = y * w2.map.w + x, b = (w2.map.flags[i] & W2_TF_BUILDING) != 0;
				unsigned o = w2.map.occ_ground[i];
				int ob = o < W2_MAX_UNITS && (w2.unit[o].flags & W2_UF_BUILDING) && (w2.unit[o].flags & W2_UF_ALIVE);
				if (b != ob) fprintf(f, "tile %d,%d building flag %d occ %u\n", x, y, b, o);
			}
	}
	for (p = 0; p < 8; p++)
		fprintf(f, "P%d ctl %d def %d g %ld w %ld o %ld food %d/%d upg %08lx\n", p, w2.player[p].control, w2.player[p].defeated,
		        (long)w2.player[p].gold, (long)w2.player[p].wood, (long)w2.player[p].oil, w2.player[p].food_used,
		        w2.player[p].food_supply, (unsigned long)w2.player[p].upgrades);
	for (s = 0; s < w2.unit_hi; s++) {
		const W2Unit *u = &w2.unit[s];
		if (!(u->flags & (W2_UF_ALIVE | W2_UF_DYING))) continue;
		fprintf(f, "U%d f%04x t%d o%d %d,%d %+d,%+d d%d ord %d/%d goal %d,%d hp %d mp %d tg %d tm %d pr %d q %d an %d/%d/%d res %d/%d/%lu\n",
		        s, u->flags & ~W2_UF_SELECTED, u->type, u->owner, u->tx, u->ty, u->ox, u->oy, u->dir, u->order, u->order_state, u->goal_tx, u->goal_ty,
		        u->hp, u->mana, u->target, u->timer, u->progress, u->queue_type, u->anim_kind, u->anim_step, u->anim_wait,
		        u->res_kind, u->res_amount, (unsigned long)u->res_left);
	}
	fclose(f);
	w2_log("net: world dump of turn %ld written", turn);
}

/* ---------------------------------------------------------------- hashes (host) */
static void hash_arrived(int k, uint32_t ht, uint32_t hv)
{
	int r = (int)(ht % RING), j;
	g_hv[r][k] = hv; g_ht[r][k] = ht; g_hok[r][k] = 1;
	for (j = 0; j < g_npl; j++) {
		if (j == k || !g_hok[r][j] || g_ht[r][j] != ht) continue;
		if (g_hv[r][j] != hv) {
			uint8_t b[5];
			long dt = (long)g_bt + 1;
			g_desyncs++;
			w2_log("net: DESYNC at turn %lu (cycle %lu): player %d %08lx, player %d %08lx - dump at turn %ld",
			       (unsigned long)ht, (unsigned long)ht * NET_TURN_CYCLES, g_slot[j], (unsigned long)g_hv[r][j],
			       g_slot[k], (unsigned long)hv, dt);
			ui_message("Desync: the game is out of step!");
			p32(b, (uint32_t)dt); b[4] = (uint8_t)k;
			to_clients(M_DESYNC, b, 5, P_GAME);
			if (g_dump_turn < 0 && !g_left_local && g_desyncs == 1) g_dump_turn = dt;   /* the first one only */
			g_hok[r][k] = 0;            /* one report per turn */
			for (j = 0; j < g_npl; j++) g_hok[r][j] = 0;
		}
		break;
	}
}

/* ---------------------------------------------------------------- turns */
static void host_try_send(void)
{
	while (g_game || g_state == NET_RELAY) {
		uint32_t t = g_bt;
		int r = (int)(t % RING), k, i, n = 0;
		Turn *T = &g_turns[r];
		uint8_t *b;
		int live = 0;
		for (k = 0; k < g_npl; k++) {
			Pend *P = &g_pend[r * NET_MAX_PEERS + k];
			if (g_kgone[k]) continue;
			live++;
			if (P->t != t || !P->got) return;
		}
		/* nobody left to wait for: one last turn carries the pending leaves, then stop (without this
		 * the relay built empty turns forever once its last player had gone - a frozen host) */
		if (!live && !g_nleave) return;
		T->t = t; T->n = 0;
		for (k = 0; k < g_npl; k++) {
			Pend *P = &g_pend[r * NET_MAX_PEERS + k];
			if (P->t != t || !P->got) continue;
			for (i = 0; i < P->n && T->n < TURN_CMDS; i++) { T->c[T->n] = P->c[i]; T->c[T->n].player = (uint8_t)g_slot[k]; T->n++; }
			P->got = 0;
		}
		for (i = 0; i < g_nleave && T->n < TURN_CMDS; i++) {
			NetCmd *c = &T->c[T->n++];
			memset(c, 0, sizeof *c);
			c->op = NC_LEAVE; c->player = (uint8_t)g_slot[g_leaveq[i]];
		}
		g_nleave = 0;
		T->ready = 1;
		b = (uint8_t *)malloc(6 + (size_t)T->n * WCMD);
		if (b) {
			p32(b, t); p16(b + 4, T->n); n = 6;
			for (i = 0; i < T->n; i++, n += WCMD) put_cmd(b + n, &T->c[i]);
			to_clients(M_TURN, b, n, P_GAME);
			free(b);
		}
		g_bt++;
	}
}

static void submit(uint32_t t, int hashed, uint32_t ht, uint32_t hv)
{
	int n = g_nq > PEER_CMDS ? PEER_CMDS : g_nq, i;
	if (g_host) {
		Pend *P = &g_pend[(t % RING) * NET_MAX_PEERS + g_mk];
		P->t = t; P->n = (uint8_t)n;
		for (i = 0; i < n; i++) P->c[i] = g_q[i];
		P->got = 1;
		if (hashed) hash_arrived(g_mk, ht, hv);
	} else {
		uint8_t b[13 + PEER_CMDS * WCMD];
		p32(b, t); b[4] = (uint8_t)hashed; p32(b + 5, ht); p32(b + 9, hv); b[13] = (uint8_t)n;
		for (i = 0; i < n; i++) put_cmd(b + 14 + i * WCMD, &g_q[i]);
		send_msg(&g_c[0], M_CMDS, b, 14 + n * WCMD);
		conn_flush(&g_c[0]);
	}
	if (n) memmove(g_q, g_q + n, (size_t)(g_nq - n) * sizeof(NetCmd));
	g_nq -= n;
	if (g_host) host_try_send();
}

int net_cycle_ready(void)
{
	uint32_t t, hv = 0;
	int hashed, i;
	Turn *T;
	if (!g_game) return 1;
	if (g_lost) return 0;
	if (w2.cycle % NET_TURN_CYCLES) return 1;
	t = w2.cycle / NET_TURN_CYCLES;
	if ((long)t == g_done_turn) return 1;
	T = &g_turns[t % RING];
	if (t >= (uint32_t)g_delay && (!T->ready || T->t != t)) {
		if (!g_stalling) { g_stalling = 1; g_stall_t0 = amigagfx_millis(); g_stat_stalls++; }
		return 0;
	}
	if (g_stalling) { g_stalling = 0; g_stat_stall_ms += amigagfx_millis() - g_stall_t0; }
	if (g_dump_turn >= 0 && (long)t == g_dump_turn) { net_dump_world((long)t); g_dump_turn = -1; }
	hashed = (t % (uint32_t)g_every) == 0 || g_trace;
	if (g_break >= 0 && w2.cycle >= (uint32_t)g_break) { w2.player[w2.local_player].gold += 1; g_break = -1; w2_log("net: TEST - world changed on purpose"); }
	if (hashed) hv = net_world_hash();
	if (g_trace) w2_log("net: T %lu %08lx", (unsigned long)t, (unsigned long)hv);
	submit(t + (uint32_t)g_delay, hashed, t, hv);
	if (t >= (uint32_t)g_delay) {
		for (i = 0; i < T->n; i++) {
			if (g_trace > 1) w2_log("net: C %lu op %d pl %d s %d/%d t %d/%d %d,%d a %d", (unsigned long)t, T->c[i].op, T->c[i].player,
			                        T->c[i].slot, T->c[i].sgen, T->c[i].tgt, T->c[i].tgen, T->c[i].x, T->c[i].y, T->c[i].arg);
			exec_cmd(&T->c[i]);
		}
		g_stat_cmds += T->n;
		T->ready = 0;
	}
	g_done_turn = (long)t;
	if (amigagfx_millis() - g_stat_t >= 30000) {
		w2_log("net: turn %lu, delay %d, %lu stalls %lu ms, %lu commands in 30 s, queue %d, desyncs %lu", (unsigned long)t, g_delay,
		       g_stat_stalls, g_stat_stall_ms, g_stat_cmds, g_nq, g_desyncs);
		g_stat_stalls = 0; g_stat_cmds = 0; g_stat_stall_ms = 0; g_stat_t = amigagfx_millis();
	}
	return 1;
}

int net_stalled_ms(void) { return g_stalling ? (int)(amigagfx_millis() - g_stall_t0) : 0; }

/* the host loses a peer during the game: its player leaves at the next turn that is not sent yet */
static void host_peer_gone(int id)
{
	int k = g_k_of[id];
	if (k < 0 || g_kgone[k]) return;
	g_kgone[k] = 1;
	if (g_nleave < NET_MAX_PEERS) g_leaveq[g_nleave++] = k;
	w2_log("net: peer %d (player %d) left the game", id, g_slot[k]);
}

void net_game_left(void)
{
	int i, any = 0;
	if (!g_game) return;
	g_left_local = 1;
	w2_log("net: local player left the game at cycle %lu", (unsigned long)w2.cycle);
	if (!g_host) { net_stop(); return; }
	host_peer_gone(0);
	for (i = 1; i < NET_MAX_PEERS; i++) if (g_c[i].st == P_GAME) any = 1;
	g_game = 0;
	if (g_saved_speed > 0) { w2_cfg.game_speed = g_saved_speed; g_saved_speed = -1; }
	if (any) { g_state = NET_RELAY; w2_log("net: relaying for the other players"); host_try_send(); }
	else net_stop();
}

/* ---------------------------------------------------------------- receive */
static void on_msg_host(int id, int type, const uint8_t *p, int n)
{
	Conn *c = &g_c[id];
	switch (type) {
	case M_HELLO: {
		uint8_t b[64];
		char ver[17];
		if (c->st != P_HELLO) break;
		if (n < 37 || memcmp(p, "W2NT", 4) || p[4] != NET_PROTO) {
			snprintf((char *)b, sizeof b, "Not a Warcraft II 68K network game.");
			send_msg(c, M_REFUSE, b, (int)strlen((char *)b) + 1); c->st = P_GONE; break;
		}
		memcpy(ver, p + 5, 16); ver[16] = 0;
		if (strcmp(ver, W2_VERSION)) {
			snprintf((char *)b, sizeof b, "The host has version %s, you %.16s.", W2_VERSION, ver);
			send_msg(c, M_REFUSE, b, (int)strlen((char *)b) + 1); c->st = P_GONE; break;
		}
		if (g_state != NET_LOBBY) {
			snprintf((char *)b, sizeof b, "The game has already started.");
			send_msg(c, M_REFUSE, b, (int)strlen((char *)b) + 1); c->st = P_GONE; break;
		}
		c->st = P_LOBBY;
		g_set.used[id] = 1; g_set.race[id] = 0; g_set.mapok[id] = 0; g_set.ping[id] = 0;
		memcpy(g_set.name[id], p + 21, 16); g_set.name[id][15] = 0;
		b[0] = (uint8_t)id;
		send_msg(c, M_WELCOME, b, 1);
		w2_log("net: peer %d '%s' joined", id, g_set.name[id]);
		send_setup();
		break;
	}
	case M_RACE: if (n >= 1 && c->st == P_LOBBY) { g_set.race[id] = p[0] > 2 ? 0 : p[0]; send_setup(); } break;
	case M_MAPOK: if (n >= 1 && c->st == P_LOBBY) { g_set.mapok[id] = p[0] ? 1 : 0; send_setup(); } break;
	case M_PONG: if (n >= 4) { g_set.ping[id] = (uint16_t)(amigagfx_millis() - g32(p)); } break;
	case M_LEAVE: c->st = P_GONE; break;
	case M_CMDS: {
		uint32_t t;
		int k = g_k_of[id], cnt, i;
		Pend *P;
		if (c->st != P_GAME || k < 0 || n < 14 || !g_pend) break;
		t = g32(p); cnt = p[13];
		if (cnt > PEER_CMDS || n < 14 + cnt * WCMD) break;
		if (t < g_bt || t >= g_bt + RING - 1) { w2_log("net: peer %d sent turn %lu out of the window (next %lu)", id, (unsigned long)t, (unsigned long)g_bt); break; }
		P = &g_pend[(t % RING) * NET_MAX_PEERS + k];
		P->t = t; P->n = (uint8_t)cnt;
		for (i = 0; i < cnt; i++) get_cmd(p + 14 + i * WCMD, &P->c[i]);
		P->got = 1;
		if (p[4]) hash_arrived(k, g32(p + 5), g32(p + 9));
		host_try_send();
		break;
	}
	default: break;
	}
}

static void on_msg_client(int type, const uint8_t *p, int n)
{
	switch (type) {
	case M_WELCOME:
		if (n >= 1) { g_me = p[0]; g_c[0].st = P_LOBBY; g_state = NET_LOBBY; status("Connected. Waiting for the host to start."); w2_log("net: joined as peer %d", g_me); }
		break;
	case M_REFUSE: {
		char t[80];
		snprintf(t, sizeof t, "%.*s", n > 79 ? 79 : n, (const char *)p);
		status(t); w2_log("net: refused: %s", t);
		g_c[0].st = P_GONE;
		break;
	}
	case M_SETUP: read_setup(p, n); break;
	case M_PING: if (n >= 4) send_msg(&g_c[0], M_PONG, p, 4); break;
	case M_START:
		if (n < 6) break;
		g_seed = g32(p); g_delay = p[4]; g_set.speed = p[5];
		if (g_delay < 1 || g_delay > MAX_DELAY) g_delay = 3;
		g_c[0].st = P_GAME;
		g_start_ready = 1;
		w2_log("net: start from the host, delay %d, seed %lu", g_delay, (unsigned long)g_seed);
		break;
	case M_TURN: {
		uint32_t t;
		int cnt, i;
		Turn *T;
		if (n < 6 || !g_turns) break;
		t = g32(p); cnt = (int)g16(p + 4);
		if (cnt > TURN_CMDS || n < 6 + cnt * WCMD) break;
		T = &g_turns[t % RING];
		T->t = t; T->n = (uint16_t)cnt;
		for (i = 0; i < cnt; i++) get_cmd(p + 6 + i * WCMD, &T->c[i]);
		T->ready = 1;
		break;
	}
	case M_DESYNC:
		if (n >= 5) {
			g_desyncs++;
			w2_log("net: DESYNC reported by the host (peer index %d) - dump at turn %lu", p[4], (unsigned long)g32(p));
			ui_message("Desync: the game is out of step!");
			if (g_dump_turn < 0 && g_desyncs == 1) g_dump_turn = (long)g32(p);
		}
		break;
	default: break;
	}
}

static void pump(int id)
{
	Conn *c = &g_c[id];
	int r, len;
	for (;;) {
		if (c->st == P_FREE || c->st == P_GONE) return;
		r = wnet_recv(c->sock, c->in + c->nin, INBUF - c->nin);
		if (r < 0) { c->st = P_GONE; return; }
		c->nin += r;
		while (c->nin >= 3) {
			len = (int)g16(c->in);
			if (len < 1 || len + 2 > INBUF) { w2_log("net: bad message length %d", len); c->st = P_GONE; return; }
			if (c->nin < len + 2) break;
			if (g_host) on_msg_host(id, c->in[2], c->in + 3, len - 1);
			else on_msg_client(c->in[2], c->in + 3, len - 1);
			if (c->st == P_FREE) return;
			memmove(c->in, c->in + len + 2, (size_t)(c->nin - len - 2));
			c->nin -= len + 2;
		}
		if (r == 0 || c->nin == INBUF) return;
	}
}

void net_service(void)
{
	int i;
	if (g_state == NET_OFF || g_state == NET_FAILED) return;
	if (g_host) {
		int s;
		while ((s = wnet_accept(g_lsock)) >= 0) {
			for (i = 1; i < NET_MAX_PEERS && g_c[i].st != P_FREE; i++) ;
			if (i >= NET_MAX_PEERS || g_state != NET_LOBBY) { wnet_close(s); continue; }
			if (conn_open(&g_c[i], s)) continue;
			w2_log("net: connection %d accepted", i);
		}
		for (i = 1; i < NET_MAX_PEERS; i++) {
			if (g_c[i].st == P_FREE) continue;
			pump(i);
			conn_flush(&g_c[i]);
			if (g_c[i].st == P_GONE) {
				int was = g_set.used[i];
				conn_close(&g_c[i]);
				if (g_game || g_state == NET_RELAY) host_peer_gone(i);
				if (g_state == NET_LOBBY && was) { g_set.used[i] = 0; w2_log("net: peer %d left the lobby", i); send_setup(); }
			}
		}
		if (g_state == NET_LOBBY && amigagfx_millis() - g_ping_t >= 1000) {
			uint8_t b[4];
			g_ping_t = amigagfx_millis();
			p32(b, (uint32_t)g_ping_t);
			to_clients(M_PING, b, 4, P_LOBBY);
			send_setup();
		}
		if (g_game || g_state == NET_RELAY) host_try_send();
		if (g_state == NET_RELAY) {
			int any = 0;
			for (i = 1; i < NET_MAX_PEERS; i++) if (g_c[i].st == P_GAME) any = 1;
			if (!any) { w2_log("net: relay done - every player left"); net_stop(); }
		}
		return;
	}
	/* client */
	if (g_state == NET_CONNECTING && g_c[0].st == P_HELLO && !g_hello_sent) {
		int r = wnet_connected(g_c[0].sock);
		if (r < 0) { status(wnet_error()); g_c[0].st = P_GONE; }
		else if (r > 0) {
			uint8_t b[40];
			memset(b, 0, sizeof b);
			memcpy(b, "W2NT", 4); b[4] = NET_PROTO;
			snprintf((char *)b + 5, 16, "%s", W2_VERSION);
			snprintf((char *)b + 21, 16, "%s", my_name());
			send_msg(&g_c[0], M_HELLO, b, 37);
			g_hello_sent = 1;          /* still CONNECTING until the WELCOME */
			status("Connected, waiting for the host...");
		} else return;
	}
	if (g_c[0].st != P_FREE) {
		pump(0);
		conn_flush(&g_c[0]);
		if (g_c[0].st == P_GONE) {
			w2_log("net: connection to the host lost (%s)", wnet_error());
			if (g_game) { g_lost = 1; ui_message("The connection to the host was lost."); }
			else if (g_state != NET_FAILED) {
				if (g_status[0] == 0 || g_state == NET_LOBBY) status("The host closed the game.");
			}
			conn_close(&g_c[0]);
			if (!g_game) g_state = NET_FAILED;
		}
	}
}
