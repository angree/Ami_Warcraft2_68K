/* netbot.c - test driver for the network game (w2.cfg netbot=1): every few cycles it gives random orders
 * to random units of the local player, through ncmd() exactly like the interface does. Its randomness
 * is private (never w2_rand: every machine has its own bot). It exercises the whole command path: move,
 * attack, harvest, build, train, research, upgrade, cancel, spells, transports, demolish.
 * netbot_rate=N: one decision every N cycles (default 6). Plain C, no floats. */
#include <stdlib.h>
#include "w2.h"
#include "net.h"
#include "unit.h"
#include "w2cfg.h"

static uint32_t g_r;
static int g_rate, g_init;

static uint32_t rnd(void)
{
	g_r = g_r * 1103515245u + 12345u;
	return (g_r >> 16) & 0x7FFF;
}

static int pick_own(void)
{
	int s, n = 0, k;
	for (s = 0; s < w2.unit_hi; s++)
		if ((w2.unit[s].flags & W2_UF_ALIVE) && !(w2.unit[s].flags & (W2_UF_DYING | W2_UF_INSIDE)) && w2.unit[s].owner == w2.local_player) n++;
	if (!n) return -1;
	k = (int)(rnd() % (uint32_t)n);
	for (s = 0; s < w2.unit_hi; s++)
		if ((w2.unit[s].flags & W2_UF_ALIVE) && !(w2.unit[s].flags & (W2_UF_DYING | W2_UF_INSIDE)) && w2.unit[s].owner == w2.local_player && k-- == 0) return s;
	return -1;
}

/* any live unit (enemy, neutral mine, own), or -1 */
static int pick_any(void)
{
	int tries;
	for (tries = 0; tries < 8 && w2.unit_hi; tries++) {
		int s = (int)(rnd() % w2.unit_hi);
		if ((w2.unit[s].flags & W2_UF_ALIVE) && !(w2.unit[s].flags & W2_UF_DYING)) return s;
	}
	return -1;
}

static void near_tile(int s, int r, int *tx, int *ty)
{
	int x = w2.unit[s].tx + (int)(rnd() % (uint32_t)(2 * r + 1)) - r, y = w2.unit[s].ty + (int)(rnd() % (uint32_t)(2 * r + 1)) - r;
	if (x < 0) x = 0;
	if (y < 0) y = 0;
	if (x >= w2.map.w) x = w2.map.w - 1;
	if (y >= w2.map.h) y = w2.map.h - 1;
	*tx = x; *ty = y;
}

static void decide(void)
{
	int s = pick_own(), t, x, y, k;
	unsigned nb;
	const w2_button *b;
	if (s < 0) return;
	b = w2_unit_buttons(w2.unit[s].type, &nb);
	near_tile(s, (rnd() & 3) ? 6 : 24, &x, &y);
	t = (rnd() & 1) ? pick_any() : -1;
	if (!b || !nb || (rnd() % 5) == 0) {          /* a right click */
		ncmd(NC_SMART, s, t, x, y, 0);
		return;
	}
	k = (int)(rnd() % nb);
	switch (b[k].action) {
	case W2B_MOVE: ncmd(NC_FOLLOW, s, (rnd() & 3) ? -1 : t, x, y, 0); break;
	case W2B_STOP: ncmd(NC_STOP, s, -1, 0, 0, 0); break;
	case W2B_STAND_GROUND: ncmd(NC_STAND, s, -1, 0, 0, 0); break;
	case W2B_ATTACK: ncmd(NC_ATTACK, s, t, x, y, 0); break;
	case W2B_PATROL: ncmd(NC_PATROL, s, -1, x, y, 0); break;
	case W2B_ATTACK_GROUND: ncmd(NC_ATTACK_GROUND, s, -1, x, y, 0); break;
	case W2B_HARVEST: ncmd(NC_HARVEST, s, t, x, y, 0); break;
	case W2B_RETURN_GOODS: ncmd(NC_RETURN, s, -1, 0, 0, 0); break;
	case W2B_REPAIR: ncmd(NC_REPAIR, s, t >= 0 ? t : s, x, y, 0); break;
	case W2B_BUILD: near_tile(s, 8, &x, &y); ncmd(NC_BUILD, s, -1, x, y, b[k].arg); break;
	case W2B_TRAIN_UNIT: ncmd(NC_TRAIN, s, -1, 0, 0, b[k].arg); break;
	case W2B_UPGRADE_TO: ncmd(NC_UPGRADE_TO, s, -1, 0, 0, b[k].arg); break;
	case W2B_RESEARCH: ncmd(NC_RESEARCH, s, -1, 0, 0, b[k].arg); break;
	case W2B_CAST_SPELL: ncmd(NC_CAST, s, (rnd() & 1) ? s : t, x, y, b[k].arg); break;
	case W2B_UNLOAD: ncmd(NC_UNLOAD, s, -1, x, y, (int)(rnd() & 1)); break;
	case W2B_DEMOLISH: if ((rnd() % 8) == 0) ncmd(NC_DEMOLISH, s, t, x, y, 0); break;
	case W2B_CANCEL_UPGRADE: case W2B_CANCEL_TRAIN_UNIT: case W2B_CANCEL_BUILD:
		if ((rnd() % 4) == 0) ncmd(NC_CANCEL, s, -1, 0, 0, 0);
		break;
	default: ncmd(NC_SMART, s, t, x, y, 0); break;
	}
}

void netbot_tick(void)
{
	if (!g_init) {
		g_init = 1;
		g_r = (uint32_t)w2cfg_extra_int("netbot_seed", 777) * 2654435761u + w2.local_player * 977u + 1u;
		g_rate = w2cfg_extra_int("netbot_rate", 6);
		if (g_rate < 1) g_rate = 1;
	}
	if (w2.cycle % (uint32_t)g_rate) return;
	decide();
	if ((rnd() & 3) == 0) decide();
}
