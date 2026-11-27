/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright 2023-2026 NXP */

#ifndef __LINUX_PCS_MTIP_ANLT_H
#define __LINUX_PCS_MTIP_ANLT_H

#include <linux/phy.h>
#include <linux/types.h>

struct device;
struct mtip_anlt;
struct phylink_anlt;
struct seq_file;

/* PROTO: events of the trace ring of the block, for the experiments. The
 * argument is explained next to each event.
 */
enum mtip_anlt_event {
	MTIP_EV_RESTART_OURS,	/* we restarted the negotiation */
	MTIP_EV_BLOCK_RESTART,	/* the block (or the partner) restarted it */
	MTIP_EV_PAGE,		/* partner base page seen (T0), arg: word 1 */
	MTIP_EV_MOVE_START,	/* arg: target interface */
	MTIP_EV_MOVE_MC,	/* MAC: dpmac_set_protocol() done, arg: error */
	MTIP_EV_MOVE_LANE,	/* MAC: phy_set_mode_ext() done, arg: error */
	MTIP_EV_MOVE_PCS,	/* provider: PCS configured for the move */
	MTIP_EV_MOVE_END,	/* arg: error */
	MTIP_EV_REVALIDATE,	/* arg: 1 block was reset, 2 advertisement lost */
	MTIP_EV_LINK_UP,	/* phylink: pcs_link_up() */
	MTIP_EV_MAC_CONFIG,	/* MAC: mac_config() entered, arg: interface */
	MTIP_EV_MAC_CONFIG_END,	/* MAC: mac_config() done */
	MTIP_EV_LINK_DOWN_REPORTED, /* phylink_anlt_change(down) */
	MTIP_EV_TRIGGER_TIMEOUT, /* the trigger did not come in time, arg: trigger */
	MTIP_EV_STAT,		/* 7.1 changed, arg: its value */
	MTIP_EV_LPA,		/* partner base page read, arg: word 0 (Ack = bit 14) */
	MTIP_EV_BPSTAT,		/* 7.48 changed, arg: its value */
	MTIP_EV_LIVENESS,	/* away from rest without a link, going back */
	MTIP_EV_POLL_PERIOD,	/* the poll period changed, in ms */
	MTIP_EV_FORCED_EXPIRED,	/* forced entry gave up without a PCS link */
	MTIP_EV_CATCHUP,	/* B: phylink told the new interface, arg: it */
	MTIP_EV_MAX,
};

/* PROTO: who moves the SerDes lane when the negotiation resolves to another
 * technology than the one the lane runs.
 */
enum mtip_anlt_move_mode {
	MTIP_MOVE_OFF,	/* nobody: the link stays down until the partner agrees */
	MTIP_MOVE_A,	/* phylink, with a major configuration */
	MTIP_MOVE_A2,	/* the same, asked for asynchronously */
	MTIP_MOVE_B,	/* the PCS driver, through the move() method */
};

/**
 * struct mtip_anlt_access - access to the registers of the AN block
 * @read: read an Autoneg MMD (MMD 7) register. Returns the value or a
 *	negative error code.
 * @write: write an Autoneg MMD register. Returns 0 or a negative error code.
 * @modify: read-modify-write of an Autoneg MMD register, which must skip the
 *	write if the value does not change. Returns 0 or a negative error code.
 * @window: select the window (the block, its address and its register map)
 *	of the technology that the library is about to run. Called with the
 *	lock held by anlt_config(). Whoever moves the lane while the library
 *	runs has to call it again for the new interface before the library
 *	accesses the block. Optional: the registers of every technology are in
 *	the same place if it is NULL. Returns 1 if the window is another block or
 *	another register map than the one of the previous call (the block that
 *	the library is about to use has not been configured by it), 0 if not, or
 *	a negative error code.
 *
 * The registers are numbered as in IEEE 802.3 Clause 45 (for example 0 is
 * the AN control register and 1 the AN status register), so that the PCS
 * driver, which knows how the block is reached, does not have to translate
 * them. The methods are called with the lock of the block held, from process
 * context, and may sleep.
 */
struct mtip_anlt_access {
	int (*read)(void *ctx, int reg);
	int (*write)(void *ctx, int reg, u16 val);
	int (*modify)(void *ctx, int reg, u16 mask, u16 set);
	int (*window)(void *ctx, phy_interface_t interface);
	int (*move)(void *ctx, phy_interface_t interface);
};

struct mtip_anlt *mtip_anlt_create(struct device *dev,
				   const struct mtip_anlt_access *access,
				   void *ctx);
void mtip_anlt_destroy(struct mtip_anlt *mtip);
struct phylink_anlt *mtip_anlt_to_phylink(struct mtip_anlt *mtip);
void mtip_anlt_trace(struct mtip_anlt *mtip, enum mtip_anlt_event ev, u32 arg);
void mtip_anlt_trace_show(struct mtip_anlt *mtip, struct seq_file *m);
/* PROTO: what the move waits for */
enum mtip_anlt_trigger {
	MTIP_TRIGGER_PAGE,	/* the partner base page */
	MTIP_TRIGGER_BP,	/* 7.48 names the target technology */
	MTIP_TRIGGER_ACK,	/* the partner page has Ack set */
	MTIP_TRIGGER_ACK2,	/* two partner pages in a row with Ack set */
};

int mtip_anlt_set_opts(struct mtip_anlt *mtip, enum mtip_anlt_trigger trigger,
		       bool restart_always, unsigned int delay_ms,
		       bool forced_after_move);
int mtip_anlt_set_move_mode(struct mtip_anlt *mtip,
			    enum mtip_anlt_move_mode mode);
enum mtip_anlt_move_mode mtip_anlt_get_move_mode(struct mtip_anlt *mtip);

#endif /* __LINUX_PCS_MTIP_ANLT_H */
