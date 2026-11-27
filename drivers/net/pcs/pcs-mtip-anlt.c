// SPDX-License-Identifier: GPL-2.0
/* Clause 73 autonegotiation library for the MoreThanIP AN/LT block
 *
 * Copyright 2023-2026 NXP
 *
 * This implements &struct phylink_anlt_ops on top of the autonegotiation (MMD
 * 7) registers of the block, for 1000Base-KX. There is no link training, no
 * FEC and no access to the SerDes or to the PCS: the owner of the PCS gives
 * the library a way to access the AN registers (&struct mtip_anlt_access) and
 * reads the link bit of the PCS itself.
 *
 * Next Pages: IEEE 802.3 73.6.9 makes them mandatory, and says that a device
 * with no page to send shall answer the Next Pages of its partner with Null
 * message pages. This library has no page to send and never sets NP in its
 * base page. It leaves the extended next page control bit of the AN control
 * register (7.0.13) clear, and then, according to the reference manual of the
 * block, it answers the Next Pages of the partner with Null pages by itself:
 * the transmit registers (7.22 to 7.24) hold a Null page from reset, and are
 * not writable. So software sends nothing. The last Next Page of the partner
 * can still be read (7.25 to 7.27), and is logged. This was tested with one
 * partner that has Next Pages (a Broadcom BCM56846, which sets NP in its base
 * page and sends an unformatted page): the negotiation completes. If it does
 * not complete with another one, this is the place to look, and the library
 * says so in the message of the timeout.
 *
 * Locking: every operation, and the work that polls the block, take
 * mtip_anlt::lock. None of them takes a lock of phylink or waits for phylink:
 * the only call into phylink is phylink_anlt_change(), which just queues the
 * state resolution. The lock is the outermost of the library, the accessor
 * methods are called with it held.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/ethtool.h>
#include <linux/export.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/linkmode.h>
#include <linux/mdio.h>
#include <linux/mii.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pcs/pcs-mtip-anlt.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

/* The registers are numbered as in IEEE 802.3 Clause 45, MMD 7 */
#define MTIP_AN_CTRL			MDIO_CTRL1		/* 7.0 */
#define MTIP_AN_STAT			MDIO_STAT1		/* 7.1 */
#define MTIP_AN_ADV			MDIO_AN_ADVERTISE	/* 7.16-18 */
#define MTIP_AN_LPA			MDIO_AN_LPA		/* 7.19-21 */
#define MTIP_AN_LP_XNP			25			/* 7.25-27 */

#define MTIP_AN_BP_STAT			48	/* 7.48, Backplane Ethernet status */
#define MTIP_BP_STAT_1GKX		BIT(1)
#define MTIP_BP_STAT_10GKR		BIT(3)
#define MTIP_BP_STAT_25GKR		BIT(13)

#define MTIP_AN_STAT_PDFAULT		BIT(9)	/* 7.1.9, latched high */

#define MTIP_NUM_PAGE_WORDS		3

/* The first word of a Next Page (IEEE 802.3 Annex 73A.1), 7.25: bit 13 tells
 * a message page from an unformatted page, and bits 10:0 hold the message
 * code or the unformatted code field.
 */
#define MTIP_NP_MP			BIT(13)
#define MTIP_NP_CODE			GENMASK(10, 0)

/* The AN state machine takes about 90 ms on the wire to complete (measured on
 * LS2088A against two kinds of partner), so a second is generous.
 */
#define MTIP_AN_PAGE_TIMEOUT		HZ
#define MTIP_TRACE_SIZE			256
#define MTIP_FAST_POLL_MS		10
#define MTIP_FAST_POLL_SPAN		(2 * HZ)
#define MTIP_AN_STUCK_TIMEOUT		(10 * HZ)
#define MTIP_POLL_INTERVAL		(HZ / 4)
#define MTIP_RESET_SLEEP_US		100
#define MTIP_RESET_TIMEOUT_US		100000

struct mtip_trace {
	u64 ns;
	u16 ev;
	u32 arg;
};

/**
 * struct mtip_anlt - one autonegotiation block
 * @anlt: the facet handed out to phylink
 * @dev: device used for messages
 * @access: how to reach the AN registers
 * @ctx: argument of the methods of @access
 * @lock: serialises every operation and the poll work, and protects the
 *	members below
 * @work_off: @work is disabled: it starts that way, and anlt_disable() disables
 *	it, so that nothing can queue it until the next anlt_config()
 * @work: polls AN_STAT, the only reader of that register (page received is
 *	read-to-clear, link is latched low)
 * @configured: the registers of the block hold a configuration from us, which
 *	anlt_disable() has to undo. When false, no register is accessed
 * @an_enabled: the negotiation is running (the Autoneg bit was set)
 * @adv_valid: @adv holds what was last written to the block
 * @adv: the base page we advertise (7.16 to 7.18), without the nonce
 * @nonce: the transmitted nonce of the base page
 * @last_restart: when the negotiation was last (re)started, by us or by the
 *	partner, in jiffies
 * @lpa: link partner base page, valid if @lpa_valid
 * @lpa_valid: a base page was received since the last restart
 * @lp_np: the partner has Next Pages
 * @up: AN complete and AN_STAT link set
 * @complete: AN complete
 * @pardet: AN complete without any page from a partner: the partner does not
 *	run Clause 73 (parallel detection)
 * @pcs_up_seen: the PCS reported the link up while @up was set
 * @pcs_dropped: the PCS link dropped after it was up: restart from the work
 * @timeout_logged: AN has not completed in time after a page, and we said so
 * @xnp_logged: the first Next Page of the partner was logged
 * @trace: ring of timestamped events (PROTO, for the experiments)
 * @trace_head: index of the last event written to @trace
 * @fast_poll: poll period while the negotiation runs, in jiffies (PROTO)
 * @our_restarts: negotiations that we restarted (PROTO)
 * @polls: runs of the poll work (PROTO)
 * @poll_period: the period the poll was last scheduled with, in jiffies (PROTO)
 * @block_restarts: negotiations that the block or the partner restarted (PROTO)
 * @move_mode: who moves the lane when another technology is resolved (PROTO)
 * @cur_iface: the interface of the last anlt_config() or move
 * @rest_iface: the interface that the negotiation started in, where the lane
 *	rests when the link is lost
 * @move_to: interface that the lane has to be moved to, or NA
 * @in_move: a move is in progress
 * @cfg_iface: the interface that phylink configured, by the last anlt_config()
 * @requested: the interface asked of phylink by variant A', so that it is asked once
 * @bp_stat: last value of 7.48, the technology the block says it negotiated
 * @trigger: what the move waits for
 * @ack_reads: partner pages read in a row with Ack set
 * @delay_ms: EXPERIMENT: hold the move this long after the trigger is met
 * @delay_armed: the delay was started
 * @delay_until: when the delay ends
 * @forced_after_move: EXPERIMENT: after a move, enter the new technology with AN off
 * @forced_hw: the block is in that forced state
 * @forced_until: until when the poll tells phylink to look at the PCS link
 * @trigger_since: when the move started to wait for its trigger, 0 if it does not
 * @last_stat: last AN_STAT seen, for the trace
 * @restart_always: restart the negotiation after every move
 * @trigger_wait: the target is known, 7.48 does not name it yet
 * @moved_at: when the lane was last moved, for the liveness rule
 * @catchup_done: variant B told phylink about the interface of the lane (once
 *	per negotiation, whatever phylink does with it)
 */
struct mtip_anlt {
	struct phylink_anlt anlt;
	struct device *dev;
	const struct mtip_anlt_access *access;
	void *ctx;
	struct mutex lock;	/* serializes every operation and the poll work */
	struct delayed_work work;
	bool work_off;
	bool configured;
	bool an_enabled;
	bool adv_valid;
	u16 adv[MTIP_NUM_PAGE_WORDS];
	u8 nonce;
	unsigned long last_restart;
	u16 lpa[MTIP_NUM_PAGE_WORDS];
	bool lpa_valid;
	bool lp_np;
	bool up;
	bool complete;
	bool pardet;
	bool pcs_up_seen;
	bool pcs_dropped;
	bool timeout_logged;
	bool xnp_logged;
	/* PROTO, for the experiments */
	struct mtip_trace trace[MTIP_TRACE_SIZE];
	atomic_t trace_head;
	unsigned long fast_poll;	/* jiffies, while the negotiation runs */
	unsigned int our_restarts;
	unsigned int polls;		/* poll runs (PROTO) */
	unsigned long poll_period;	/* last scheduled period, jiffies */
	unsigned int block_restarts;
	enum mtip_anlt_move_mode move_mode;
	phy_interface_t cur_iface;
	phy_interface_t rest_iface;
	phy_interface_t move_to;
	bool in_move;
	phy_interface_t cfg_iface;
	phy_interface_t requested;
	bool catchup_done;
	u16 bp_stat;
	enum mtip_anlt_trigger trigger;
	unsigned int ack_reads;
	unsigned long trigger_since;
	unsigned int delay_ms;
	bool delay_armed;
	ktime_t delay_until;
	bool forced_after_move;
	bool forced_hw;
	unsigned long forced_until;
	u16 last_stat;
	bool restart_always;
	bool trigger_wait;
	unsigned long moved_at;
};

static struct mtip_anlt *to_mtip_anlt(struct phylink_anlt *anlt)
{
	return container_of(anlt, struct mtip_anlt, anlt);
}

static int mtip_anlt_read(struct mtip_anlt *mtip, int reg)
{
	return mtip->access->read(mtip->ctx, reg);
}

static int mtip_anlt_write(struct mtip_anlt *mtip, int reg, u16 val)
{
	return mtip->access->write(mtip->ctx, reg, val);
}

static int mtip_anlt_modify(struct mtip_anlt *mtip, int reg, u16 mask, u16 set)
{
	return mtip->access->modify(mtip->ctx, reg, mask, set);
}

static int mtip_anlt_read_words(struct mtip_anlt *mtip, int reg, u16 *words)
{
	int i, val;

	for (i = 0; i < MTIP_NUM_PAGE_WORDS; i++) {
		val = mtip_anlt_read(mtip, reg + i);
		if (val < 0)
			return val;

		words[i] = val;
	}

	return 0;
}

static int mtip_anlt_write_words(struct mtip_anlt *mtip, int reg,
				 const u16 *words)
{
	int i, err;

	for (i = 0; i < MTIP_NUM_PAGE_WORDS; i++) {
		err = mtip_anlt_write(mtip, reg + i, words[i]);
		if (err)
			return err;
	}

	return 0;
}

void mtip_anlt_trace(struct mtip_anlt *mtip, enum mtip_anlt_event ev, u32 arg)
{
	unsigned int i = atomic_inc_return(&mtip->trace_head) % MTIP_TRACE_SIZE;

	mtip->trace[i].ns = ktime_get_ns();
	mtip->trace[i].ev = ev;
	mtip->trace[i].arg = arg;
}
EXPORT_SYMBOL_GPL(mtip_anlt_trace);

static const char * const mtip_ev_names[MTIP_EV_MAX] = {
	[MTIP_EV_RESTART_OURS] = "restart-ours",
	[MTIP_EV_BLOCK_RESTART] = "restart-block",
	[MTIP_EV_PAGE] = "page-received",
	[MTIP_EV_MOVE_START] = "move-start",
	[MTIP_EV_MOVE_MC] = "move-mc-protocol",
	[MTIP_EV_MOVE_LANE] = "move-lane",
	[MTIP_EV_MOVE_PCS] = "move-pcs",
	[MTIP_EV_MOVE_END] = "move-end",
	[MTIP_EV_REVALIDATE] = "revalidate",
	[MTIP_EV_LINK_UP] = "link-up",
	[MTIP_EV_MAC_CONFIG] = "mac-config",
	[MTIP_EV_MAC_CONFIG_END] = "mac-config-end",
	[MTIP_EV_LINK_DOWN_REPORTED] = "link-down-reported",
	[MTIP_EV_CATCHUP] = "catchup-major-config",
	[MTIP_EV_TRIGGER_TIMEOUT] = "trigger-timeout",
	[MTIP_EV_STAT] = "an-stat-7.1",
	[MTIP_EV_LPA] = "partner-page-w0",
	[MTIP_EV_BPSTAT] = "bp-status-7.48",
	[MTIP_EV_LIVENESS] = "liveness-back-to-rest",
	[MTIP_EV_POLL_PERIOD] = "poll-period-ms",
	[MTIP_EV_FORCED_EXPIRED] = "forced-expired",
};

/* The ring, oldest first, as microseconds since the first entry. The ring is
 * only read while the link is idle, so it is not locked.
 */
void mtip_anlt_trace_show(struct mtip_anlt *mtip, struct seq_file *m)
{
	unsigned int head = atomic_read(&mtip->trace_head);
	unsigned int i, n = min_t(unsigned int, head, MTIP_TRACE_SIZE);
	u64 t0 = 0;

	seq_printf(m, "move_mode %d fast_poll_ms %u our_restarts %u block_restarts %u polls %u\n",
		   mtip_anlt_get_move_mode(mtip),
		   jiffies_to_msecs(mtip->fast_poll), mtip->our_restarts,
		   mtip->block_restarts, mtip->polls);
	for (i = 0; i < n; i++) {
		struct mtip_trace *t =
			&mtip->trace[(head - n + 1 + i) % MTIP_TRACE_SIZE];

		if (!i)
			t0 = t->ns;
		seq_printf(m, "%9llu us  %-20s %x\n", div_u64(t->ns - t0, 1000),
			   t->ev < MTIP_EV_MAX && mtip_ev_names[t->ev] ?
			   mtip_ev_names[t->ev] : "?", t->arg);
	}
}
EXPORT_SYMBOL_GPL(mtip_anlt_trace_show);

static u16 mtip_bp_bit(phy_interface_t iface)
{
	switch (iface) {
	case PHY_INTERFACE_MODE_1000BASEKX:
		return MTIP_BP_STAT_1GKX;
	case PHY_INTERFACE_MODE_10GKR:
		return MTIP_BP_STAT_10GKR;
	case PHY_INTERFACE_MODE_25GBASEKR:
		return MTIP_BP_STAT_25GKR;
	default:
		return 0;
	}
}

int mtip_anlt_set_opts(struct mtip_anlt *mtip, enum mtip_anlt_trigger trigger,
		       bool restart_always, unsigned int delay_ms,
		       bool forced_after_move)
{
	mutex_lock(&mtip->lock);
	mtip->trigger = trigger;
	mtip->delay_ms = delay_ms;
	mtip->forced_after_move = forced_after_move;
	mtip->restart_always = restart_always;
	mutex_unlock(&mtip->lock);

	return 0;
}
EXPORT_SYMBOL_GPL(mtip_anlt_set_opts);

enum mtip_anlt_move_mode mtip_anlt_get_move_mode(struct mtip_anlt *mtip)
{
	return mtip->move_mode;
}
EXPORT_SYMBOL_GPL(mtip_anlt_get_move_mode);

/* Only with the link down, i.e. while the negotiation does not run */
int mtip_anlt_set_move_mode(struct mtip_anlt *mtip, enum mtip_anlt_move_mode mode)
{
	int err = 0;

	mutex_lock(&mtip->lock);
	if (mtip->an_enabled)
		err = -EBUSY;
	else
		mtip->move_mode = mode;
	mutex_unlock(&mtip->lock);

	return err;
}
EXPORT_SYMBOL_GPL(mtip_anlt_set_move_mode);

static void mtip_anlt_reset_cache(struct mtip_anlt *mtip)
{
	memset(mtip->lpa, 0, sizeof(mtip->lpa));
	mtip->lpa_valid = false;
	mtip->lp_np = false;
	mtip->xnp_logged = false;
	mtip->up = false;
	mtip->complete = false;
	mtip->pardet = false;
	mtip->pcs_up_seen = false;
	mtip->pcs_dropped = false;
	mtip->timeout_logged = false;
}

/* The base page we advertise is built from the @advertising link modes (the
 * KX bit, and the Pause and Asym_Pause bits, 7.16 bits 10 and 11) plus the
 * selector field of IEEE 802.3 Annex 28A. The nonce is added when it is
 * written, and the acknowledge and echoed nonce fields are driven by the
 * block. Whatever else is in @advertising is not ours to advertise.
 */
static void mtip_anlt_base_page(const unsigned long *advertising, u16 *words)
{
	__ETHTOOL_DECLARE_LINK_MODE_MASK(modes) = {};
	int bit;

	for_each_set_bit(bit, advertising, __ETHTOOL_LINK_MODE_MASK_NBITS) {
		if (bit == ETHTOOL_LINK_MODE_1000baseKX_Full_BIT ||
		    bit == ETHTOOL_LINK_MODE_10000baseKR_Full_BIT ||
		    bit == ETHTOOL_LINK_MODE_25000baseKR_Full_BIT ||
		    bit == ETHTOOL_LINK_MODE_25000baseCR_Full_BIT ||
		    bit == ETHTOOL_LINK_MODE_Pause_BIT ||
		    bit == ETHTOOL_LINK_MODE_Asym_Pause_BIT)
			linkmode_set_bit(bit, modes);
	}

	mii_c73_linkmode_to_adv(modes, words);
	words[0] |= FIELD_PREP(MDIO_AN_C73_0_S_MASK, 1);
}

static int mtip_anlt_write_adv(struct mtip_anlt *mtip)
{
	u16 words[MTIP_NUM_PAGE_WORDS];
	int err;

	memcpy(words, mtip->adv, sizeof(words));
	words[1] |= FIELD_PREP(MDIO_AN_C73_1_T_MASK, mtip->nonce);

	err = mtip_anlt_write_words(mtip, MTIP_AN_ADV, words);
	if (err)
		mtip->adv_valid = false;

	return err;
}

static void mtip_anlt_enable_work(struct mtip_anlt *mtip)
{
	if (mtip->work_off) {
		enable_delayed_work(&mtip->work);
		mtip->work_off = false;
	}
}

/* Reset the block (7.0.15, self-clearing), which stops the negotiation */
static int mtip_anlt_reset(struct mtip_anlt *mtip)
{
	int err, val;

	err = mtip_anlt_modify(mtip, MTIP_AN_CTRL, MDIO_CTRL1_RESET,
			       MDIO_CTRL1_RESET);
	if (err)
		return err;

	err = read_poll_timeout(mtip_anlt_read, val,
				val < 0 || !(val & MDIO_CTRL1_RESET),
				MTIP_RESET_SLEEP_US, MTIP_RESET_TIMEOUT_US,
				false, mtip, MTIP_AN_CTRL);

	return val < 0 ? val : err;
}

/* Start the negotiation over. The block is first stopped, so that the status
 * bits that latch can be discarded without losing a real event, and the pages
 * we send are loaded while it is quiet. Called with the lock held.
 *
 * The block is stopped by resetting it (7.0.15). The reset keeps the base page
 * that we advertise, but it is written again below anyway, since the nonce
 * changes.
 *
 * Notifies phylink when @link_may_be_up, or when the cached state says that
 * the link was up.
 */
static int mtip_anlt_do_restart(struct mtip_anlt *mtip, bool link_may_be_up)
{
	int err;

	link_may_be_up |= mtip->up;

	/* The block needs a nonce that is arbitrary but not the one of its
	 * partner, and resets to 0x0f on every device.
	 */
	do {
		mtip->nonce = get_random_u8() & GENMASK(4, 0);
	} while (!mtip->nonce || mtip->nonce == 0x0f);

	err = mtip_anlt_reset(mtip);
	if (err)
		return err;

	/* Discard the status of the previous negotiation: the work is the
	 * only reader of AN_STAT, and we hold the lock that it needs.
	 */
	err = mtip_anlt_read(mtip, MTIP_AN_STAT);
	if (err < 0)
		return err;

	err = mtip_anlt_write_adv(mtip);
	if (err)
		return err;

	mtip_anlt_reset_cache(mtip);

	err = mtip_anlt_modify(mtip, MTIP_AN_CTRL,
			       MDIO_AN_CTRL1_ENABLE | MDIO_AN_CTRL1_RESTART,
			       MDIO_AN_CTRL1_ENABLE | MDIO_AN_CTRL1_RESTART);
	if (err)
		return err;

	/* The negotiation starts again where the lane rests */
	if (mtip->move_mode != MTIP_MOVE_OFF && !mtip->in_move &&
	    mtip->rest_iface != PHY_INTERFACE_MODE_NA &&
	    mtip->cur_iface != mtip->rest_iface)
		mtip->move_to = mtip->rest_iface;

	mtip->catchup_done = false;
	mtip->requested = PHY_INTERFACE_MODE_NA;
	mtip->bp_stat = 0;
	mtip->ack_reads = 0;
	mtip->trigger_since = 0;
	mtip->delay_armed = false;
	mtip->forced_hw = false;
	mtip->last_restart = jiffies;
	mtip->our_restarts++;
	mtip_anlt_trace(mtip, MTIP_EV_RESTART_OURS, 0);
	mod_delayed_work(system_percpu_wq, &mtip->work, 0);

	/* The link is lost from here until the new negotiation completes, and
	 * anlt_get_state() already says so. Tell phylink now: the work only
	 * reports a change against the state cleared above, so it would not
	 * report the link drop before the negotiation completes again.
	 */
	if (link_may_be_up) {
		mtip_anlt_trace(mtip, MTIP_EV_LINK_DOWN_REPORTED, 0);
		phylink_anlt_change(&mtip->anlt, false);
	}

	return 0;
}

static void mtip_anlt_get_caps(struct phylink_anlt *anlt,
			       unsigned long *interfaces,
			       unsigned long *linkmodes)
{
	__set_bit(PHY_INTERFACE_MODE_1000BASEKX, interfaces);
	__set_bit(PHY_INTERFACE_MODE_10GKR, interfaces);
	__set_bit(PHY_INTERFACE_MODE_25GBASEKR, interfaces);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, linkmodes);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Pause_BIT, linkmodes);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, linkmodes);
	linkmode_set_bit(ETHTOOL_LINK_MODE_1000baseKX_Full_BIT, linkmodes);
	linkmode_set_bit(ETHTOOL_LINK_MODE_10000baseKR_Full_BIT, linkmodes);
	linkmode_set_bit(ETHTOOL_LINK_MODE_25000baseKR_Full_BIT, linkmodes);
	linkmode_set_bit(ETHTOOL_LINK_MODE_25000baseCR_Full_BIT, linkmodes);
}

/* Autoneg off: the block is stopped, and the link is then whatever the PCS
 * says it is. The PCS is not reset and nothing is written if the block is
 * already in this state, so that a link that is up stays up.
 */
static int mtip_anlt_config_forced(struct mtip_anlt *mtip)
{
	int err;

	mtip_anlt_enable_work(mtip);

	err = mtip_anlt_modify(mtip, MTIP_AN_CTRL, MDIO_AN_CTRL1_ENABLE, 0);
	if (err)
		return err;

	mtip->configured = true;
	mtip->an_enabled = false;
	mtip_anlt_reset_cache(mtip);

	return 0;
}

static int mtip_anlt_revalidate(struct mtip_anlt *mtip, phy_interface_t iface,
				bool force);

static void mtip_anlt_read_bp(struct mtip_anlt *mtip)
{
	int bp = mtip_anlt_read(mtip, MTIP_AN_BP_STAT);

	if (bp < 0)
		return;

	if (bp != mtip->bp_stat) {
		mtip->bp_stat = bp;
		mtip_anlt_trace(mtip, MTIP_EV_BPSTAT, bp);
	}
}

static int mtip_anlt_config(struct phylink_anlt *anlt,
			    phy_interface_t interface,
			    const unsigned long *advertising)
{
	struct mtip_anlt *mtip = to_mtip_anlt(anlt);
	bool changed = false;
	bool switched = false;
	bool moved;
	u16 adv[MTIP_NUM_PAGE_WORDS];
	int err;

	if (interface != PHY_INTERFACE_MODE_1000BASEKX &&
	    interface != PHY_INTERFACE_MODE_10GKR &&
	    interface != PHY_INTERFACE_MODE_25GBASEKR)
		return -EINVAL;

	mutex_lock(&mtip->lock);

	if (mtip->access->window) {
		err = mtip->access->window(mtip->ctx, interface);
		if (err < 0)
			goto out_unlock;
		switched = err > 0;
	}

	moved = mtip->an_enabled && mtip->cur_iface != PHY_INTERFACE_MODE_NA &&
		mtip->cur_iface != interface;
	mtip->cur_iface = interface;
	mtip->cfg_iface = interface;
	mtip->requested = PHY_INTERFACE_MODE_NA;
	if (!mtip->an_enabled)
		mtip->rest_iface = interface;

	if (!linkmode_test_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, advertising)) {
		err = mtip_anlt_config_forced(mtip);
		goto out_unlock;
	}

	mtip_anlt_base_page(advertising, adv);
	if (!mtip->adv_valid || memcmp(adv, mtip->adv, sizeof(adv))) {
		memcpy(mtip->adv, adv, sizeof(adv));
		changed = true;
	}

	if (!mtip->an_enabled) {
		/* From nothing, or from the forced mode: start the
		 * negotiation here, the caller has nothing to restart. In the
		 * forced mode, the link may be up through the PCS.
		 */
		bool forced = mtip->configured;

		mtip_anlt_enable_work(mtip);
		mtip->configured = true;
		err = mtip_anlt_do_restart(mtip, forced);
		if (err) {
			mtip->adv_valid = false;
			goto out_unlock;
		}

		mtip->adv_valid = true;
		mtip->an_enabled = true;
		err = 0;
		goto out_unlock;
	}

	if (changed) {
		/* The new advertisement is sent by the next restart */
		err = mtip_anlt_write_adv(mtip);
		if (err)
			goto out_unlock;

		mtip->adv_valid = true;
	}

	err = changed;

	/* The lane moved, by phylink's major configuration that this is part
	 * of: look at the block through the window of the new interface, and
	 * restart only if the move reset it
	 */
	if (moved && !changed) {
		bool to_rest = interface == mtip->rest_iface;

		mtip->moved_at = jiffies;
		mtip->in_move = true;
		err = mtip_anlt_revalidate(mtip, interface, to_rest || switched);
		mtip->in_move = false;
		mtip_anlt_trace(mtip, MTIP_EV_MOVE_END, err);
		if (err > 0)
			err = 0;
	}

out_unlock:
	mutex_unlock(&mtip->lock);

	return err;
}

static void mtip_anlt_restart(struct phylink_anlt *anlt)
{
	struct mtip_anlt *mtip = to_mtip_anlt(anlt);
	int err;

	mutex_lock(&mtip->lock);

	if (mtip->configured && mtip->an_enabled) {
		err = mtip_anlt_do_restart(mtip, false);
		if (err)
			dev_err(mtip->dev, "Failed to restart autoneg: %pe\n",
				ERR_PTR(err));
	}

	mutex_unlock(&mtip->lock);
}

/* The highest common technology of what we advertise and what the partner
 * does, as an interface: 10GBASE-KR before 1000Base-KX (Table 73-5 priority).
 * PHY_INTERFACE_MODE_NA if there is none, or no partner page yet.
 */
static phy_interface_t mtip_anlt_hcd(struct mtip_anlt *mtip)
{
	__ETHTOOL_DECLARE_LINK_MODE_MASK(ours) = {};
	__ETHTOOL_DECLARE_LINK_MODE_MASK(theirs) = {};

	if (!mtip->lpa_valid || !mtip->adv_valid)
		return PHY_INTERFACE_MODE_NA;

	mii_c73_mod_linkmode(ours, mtip->adv);
	mii_c73_mod_linkmode(theirs, mtip->lpa);

	if (linkmode_test_bit(ETHTOOL_LINK_MODE_25000baseKR_Full_BIT, ours) &&
	    linkmode_test_bit(ETHTOOL_LINK_MODE_25000baseKR_Full_BIT, theirs))
		return PHY_INTERFACE_MODE_25GBASEKR;
	if (linkmode_test_bit(ETHTOOL_LINK_MODE_10000baseKR_Full_BIT, ours) &&
	    linkmode_test_bit(ETHTOOL_LINK_MODE_10000baseKR_Full_BIT, theirs))
		return PHY_INTERFACE_MODE_10GKR;
	if (linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseKX_Full_BIT, ours) &&
	    linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseKX_Full_BIT, theirs))
		return PHY_INTERFACE_MODE_1000BASEKX;

	return PHY_INTERFACE_MODE_NA;
}

/* Called from the work, with the lock held. Digests AN_STAT, and the base
 * page of the partner if there is a new one, into the state served by
 * anlt_get_state(). Returns whether phylink has to look at the link again.
 */
static bool mtip_anlt_process_stat(struct mtip_anlt *mtip, u16 stat)
{
	bool up = (stat & MDIO_AN_STAT1_COMPLETE) && (stat & MDIO_STAT1_LSTATUS);
	bool complete = !!(stat & MDIO_AN_STAT1_COMPLETE);
	bool changed = false;
	bool restart = false;
	bool pardet;
	u16 lpa[MTIP_NUM_PAGE_WORDS];
	int err;

	if (stat != mtip->last_stat) {
		mtip->last_stat = stat;
		mtip_anlt_trace(mtip, MTIP_EV_STAT, stat);
	}

	/* The page received bit is read-to-clear: if reading the page failed,
	 * try again as long as the partner says it has one
	 */
	if ((stat & MDIO_AN_STAT1_PAGE) ||
	    (complete && !mtip->lpa_valid && (stat & MDIO_AN_STAT1_LPABLE))) {
		err = mtip_anlt_read_words(mtip, MTIP_AN_LPA, lpa);
		if (err) {
			dev_err_ratelimited(mtip->dev,
					    "Failed to read the partner page: %pe\n",
					    ERR_PTR(err));
			return false;
		}

		mtip_anlt_trace(mtip, MTIP_EV_LPA, lpa[0]);
		if (lpa[0] & MDIO_AN_C73_0_ACK)
			mtip->ack_reads++;
		else
			mtip->ack_reads = 0;

		if (!mtip->lpa_valid || memcmp(lpa, mtip->lpa, sizeof(lpa))) {
			memcpy(mtip->lpa, lpa, sizeof(lpa));
			mtip->lpa_valid = true;
			changed = true;
			mtip_anlt_trace(mtip, MTIP_EV_PAGE, lpa[1]);
		}

		mtip->lp_np = !!(lpa[0] & MDIO_AN_C73_0_NP);
	}

	/* The block says that autonegotiation is complete, but no page was
	 * ever received and the partner is not able of autonegotiation: this
	 * is the parallel detection of Clause 73, a partner that just sends
	 * 1000Base-X code words. There is nothing to resolve, and the link is
	 * up if the PCS says so. AN_STAT bit 6 is read-to-clear, so it is the
	 * flag of the received base page, and not the bit, that counts.
	 */
	pardet = complete && !mtip->lpa_valid &&
		 !(stat & (MDIO_AN_STAT1_LPABLE | MTIP_AN_STAT_PDFAULT));

	/* Remote fault (7.1.4, latched high, cleared by the read of AN_STAT) */
	if (stat & MDIO_AN_STAT1_RFAULT)
		dev_warn_ratelimited(mtip->dev,
				     "Remote fault reported by the link partner\n");

	if (complete && mtip->lp_np && !mtip->xnp_logged) {
		u16 xnp[MTIP_NUM_PAGE_WORDS];

		mtip->xnp_logged = true;
		/* The block only holds the last page that the partner sent */
		if (!mtip_anlt_read_words(mtip, MTIP_AN_LP_XNP, xnp))
			dev_info(mtip->dev,
				 "Partner last Next Page %04x:%04x:%04x, %s code 0x%x\n",
				 xnp[2], xnp[1], xnp[0],
				 xnp[0] & MTIP_NP_MP ? "message" : "unformatted",
				 (u32)FIELD_GET(MTIP_NP_CODE, xnp[0]));
	}

	/* The negotiation was complete and is not any more: the partner
	 * started it over, so the time it takes counts from now.
	 */
	if (mtip->complete && !complete) {
		mtip->last_restart = jiffies;
		mtip->timeout_logged = false;
	}

	if (!complete && mtip->lpa_valid && !mtip->timeout_logged &&
	    time_after(jiffies, mtip->last_restart + MTIP_AN_PAGE_TIMEOUT)) {
		mtip->timeout_logged = true;
		dev_warn(mtip->dev,
			 "Autoneg not complete %u ms after the base page (partner has Next Pages: %d, AN_STAT 0x%04x, partner page %04x:%04x:%04x)\n",
			 jiffies_to_msecs(jiffies - mtip->last_restart),
			 mtip->lp_np, stat, mtip->lpa[2], mtip->lpa[1],
			 mtip->lpa[0]);
	}

	if (mtip->complete && !complete) {
		mtip->block_restarts++;
		mtip_anlt_trace(mtip, MTIP_EV_BLOCK_RESTART, stat);
	}

	if (mtip->up != up || mtip->complete != complete ||
	    mtip->pardet != pardet)
		changed = true;

	/* Two states in which the block completed but there is nothing to
	 * bring the link up with, and nobody will restart the negotiation for
	 * us: restart when the partner has no 1000Base-KX in common with us,
	 * and when the block says it completed but we got neither a base page
	 * nor a parallel detection (the partner page could not be read, or the
	 * parallel detection faulted). Both are rate limited, since a restart
	 * clears the state they depend on.
	 */
	if (mtip->an_enabled && complete && mtip->lpa_valid) {
		restart = mtip_anlt_hcd(mtip) == PHY_INTERFACE_MODE_NA &&
			  time_after(jiffies,
				     mtip->last_restart + MTIP_AN_PAGE_TIMEOUT);
	} else if (mtip->an_enabled && complete && !mtip->lpa_valid && !pardet) {
		restart = time_after(jiffies,
				     mtip->last_restart + MTIP_AN_STUCK_TIMEOUT);
	}

	if (restart) {
		err = mtip_anlt_do_restart(mtip, false);
		if (err)
			dev_err_ratelimited(mtip->dev,
					    "Failed to restart autoneg: %pe\n",
					    ERR_PTR(err));
		return true;
	}

	/* The negotiation resolved to another technology than the one that the
	 * lane runs: have the lane moved by whoever the mode says.
	 */
	if (mtip->move_mode != MTIP_MOVE_OFF && !mtip->in_move &&
	    mtip->an_enabled) {
		phy_interface_t hcd = mtip_anlt_hcd(mtip);

		mtip->trigger_wait = false;
		if (hcd != PHY_INTERFACE_MODE_NA && hcd != mtip->cur_iface) {
			/* AN GOOD CHECK: the block says that it negotiated the
			 * technology (7.48), i.e. both ends finished their
			 * pages. Leaving earlier strands the partner.
			 */
			bool go = true;

			switch (mtip->trigger) {
			case MTIP_TRIGGER_BP:
				/* The bit of the RESOLVED technology: it is
				 * not the technology that the lane is in, so
				 * a stale value does not satisfy it. Waiting
				 * for it is what the downstream driver does
				 * before it acts on a page (AN_GOOD_CHECK).
				 */
				go = mtip->bp_stat & mtip_bp_bit(hcd);
				break;
			case MTIP_TRIGGER_ACK:
				go = mtip->ack_reads >= 1;
				break;
			case MTIP_TRIGGER_ACK2:
				go = mtip->ack_reads >= 2;
				break;
			default:
				break;
			}

			/* EXPERIMENT: hold the move after the trigger is met */
			if (go && mtip->delay_ms) {
				if (!mtip->delay_armed) {
					mtip->delay_armed = true;
					mtip->delay_until =
						ktime_add_ms(ktime_get(),
							     mtip->delay_ms);
				}
				if (ktime_before(ktime_get(), mtip->delay_until))
					go = false;
			}

			/* Never wait for ever for a signal that may not come:
			 * a second for 7.48, 50 ms for the ack of the partner
			 * (it is not there any more, or never acks). Say so in
			 * the trace, or a premature move looks like a good one.
			 */
			if (!go && mtip->trigger != MTIP_TRIGGER_PAGE) {
				if (!mtip->trigger_since)
					mtip->trigger_since = jiffies;
				if (time_after(jiffies, mtip->trigger_since +
					       (mtip->trigger == MTIP_TRIGGER_BP ?
						HZ : msecs_to_jiffies(50)))) {
					mtip_anlt_trace(mtip,
							MTIP_EV_TRIGGER_TIMEOUT,
							mtip->trigger);
					go = true;
				}
			}

			if (go) {
				mtip->trigger_since = 0;
				mtip->delay_armed = false;
				mtip->move_to = hcd;
			} else {
				mtip->trigger_wait = true;
			}
		} else {
			/* No move is pending */
			mtip->trigger_since = 0;
		}
	}

	/* The link was up and the block says it is not any more: have it
	 * exchange pages again, as it does not go back to sending pages by
	 * itself while the partner is quiet.
	 */
	if (mtip->up && !up && mtip->an_enabled) {
		err = mtip_anlt_do_restart(mtip, false);
		if (err)
			dev_err_ratelimited(mtip->dev,
					    "Failed to restart autoneg: %pe\n",
					    ERR_PTR(err));
		return true;
	}

	mtip->up = up;
	mtip->complete = complete;
	mtip->pardet = pardet;

	return changed;
}

/* After a move the block may have been reset by the lane mode change: look
 * at its registers through the window of the new interface, and restart the
 * negotiation only if it lost its configuration (or if @force).
 */
static int mtip_anlt_revalidate(struct mtip_anlt *mtip, phy_interface_t iface,
				bool force)
{
	__ETHTOOL_DECLARE_LINK_MODE_MASK(cur) = {};
	__ETHTOOL_DECLARE_LINK_MODE_MASK(exp) = {};
	u16 words[MTIP_NUM_PAGE_WORDS];
	u32 flags = 0;
	int ctrl, err;

	if (mtip->access->window) {
		err = mtip->access->window(mtip->ctx, iface);
		if (err < 0)
			return err;
		/* Another block than the one we negotiated in: the exchange of
		 * the two ends only meets if both restart
		 */
		force |= err > 0;
	}

	ctrl = mtip_anlt_read(mtip, MTIP_AN_CTRL);
	if (ctrl < 0)
		return ctrl;

	err = mtip_anlt_read_words(mtip, MTIP_AN_ADV, words);
	if (err)
		return err;

	mii_c73_mod_linkmode(cur, words);
	mii_c73_mod_linkmode(exp, mtip->adv);

	if (!(ctrl & MDIO_AN_CTRL1_ENABLE))
		flags |= 1;
	if (!linkmode_equal(cur, exp))
		flags |= 2;

	mtip_anlt_trace(mtip, MTIP_EV_REVALIDATE, flags);

	/* EXPERIMENT: enter the new technology with AN off, so that a partner
	 * in AN GOOD CHECK only has to wait for the PCS link of this end
	 */
	if (mtip->forced_after_move && iface != mtip->rest_iface) {
		err = mtip_anlt_modify(mtip, MTIP_AN_CTRL, MDIO_AN_CTRL1_ENABLE, 0);
		if (err)
			return err;
		mtip_anlt_reset_cache(mtip);
		mtip->forced_hw = true;
		mtip->forced_until = jiffies + 2 * HZ;
		/* No restart here, but the partner is about to answer: poll
		 * fast, and now: the work may be waiting for the slow period
		 * that it was scheduled with when the block reported its link
		 */
		mtip->last_restart = jiffies;
		mod_delayed_work(system_percpu_wq, &mtip->work, mtip->fast_poll);
		return 0;
	}

	if (flags || force || mtip->restart_always)
		return mtip_anlt_do_restart(mtip, false);

	/* The negotiation goes on, in the block of the new technology. What
	 * was learned from the block of the old one (link up, completion,
	 * partner page) is not about it: read it again, or the first status
	 * of the new block looks like a link loss.
	 */
	mtip_anlt_reset_cache(mtip);

	return 0;
}

/* Called from the work with the lock held, returns with it held */
static void mtip_anlt_do_move(struct mtip_anlt *mtip, phy_interface_t target)
{
	bool to_rest = target == mtip->rest_iface;
	int err = 0;

	mtip->in_move = true;
	mtip_anlt_trace(mtip, MTIP_EV_MOVE_START, target);

	if (mtip->move_mode == MTIP_MOVE_A) {
		/* phylink takes its own locks and calls anlt_config(), which
		 * takes ours
		 */
		mutex_unlock(&mtip->lock);
		phylink_anlt_resolved(&mtip->anlt, target);
		mutex_lock(&mtip->lock);
	} else if (mtip->access->move) {
		err = mtip->access->move(mtip->ctx, target);
		if (!err)
			mtip->cur_iface = target;
	} else {
		err = -EOPNOTSUPP;
	}

	mtip->moved_at = jiffies;
	if (!err && mtip->an_enabled && mtip->cur_iface == target)
		err = mtip_anlt_revalidate(mtip, target, to_rest);

	mtip_anlt_trace(mtip, MTIP_EV_MOVE_END, err);
	mtip->in_move = false;
}

static void mtip_anlt_poll(struct work_struct *work)
{
	struct mtip_anlt *mtip = container_of(work, struct mtip_anlt,
					      work.work);
	unsigned long period;
	bool changed = false;
	int stat, i;

	mutex_lock(&mtip->lock);

	if (!mtip->configured || !mtip->an_enabled)
		goto out_unlock;

	if (mtip->forced_hw) {
		/* The PCS is read by phylink: have it look, until it saw the
		 * link or gave up
		 */
		if (time_before(jiffies, mtip->forced_until)) {
			phylink_anlt_change(&mtip->anlt, true);
			goto out_resched;
		}

		/* No PCS link within the window: the partner did not follow.
		 * Leave the forced mode and negotiate again; the liveness
		 * below then takes the lane back to rest if nobody answers
		 */
		if (!mtip->up) {
			int err;

			mtip_anlt_trace(mtip, MTIP_EV_FORCED_EXPIRED, 0);
			err = mtip_anlt_do_restart(mtip, false);
			if (err)
				dev_err_ratelimited(mtip->dev,
						    "Failed to restart autoneg: %pe\n",
						    ERR_PTR(err));
		}
		goto out_resched;
	}

	mtip_anlt_read_bp(mtip);
	stat = mtip_anlt_read(mtip, MTIP_AN_STAT);

	/* Restart the negotiation when the link of the PCS drops after the
	 * negotiation completed: the block does not go back to exchanging pages
	 * by itself. The PCS is read by its owner, which
	 * gives us the link in anlt_get_state(). Not when a base page arrived
	 * meanwhile: then the partner is renegotiating, and the PCS link drops
	 * because of that.
	 */
	if (stat >= 0 && mtip->pcs_dropped && !(stat & MDIO_AN_STAT1_PAGE)) {
		int err = mtip_anlt_do_restart(mtip, false);

		if (err)
			dev_err_ratelimited(mtip->dev,
					    "Failed to restart autoneg: %pe\n",
					    ERR_PTR(err));
		goto out_resched;
	}

	mtip->pcs_dropped = false;

	if (stat < 0)
		dev_err_ratelimited(mtip->dev, "Failed to read AN_STAT: %pe\n",
				    ERR_PTR(stat));
	else
		changed = mtip_anlt_process_stat(mtip, stat);

	if (changed)
		phylink_anlt_change(&mtip->anlt, mtip->up);

	/* The target technology is known but 7.48 does not name it yet: look at
	 * the block every millisecond or so until it does (the poll period is
	 * a jiffy, 4 ms, and the work would also have to be queued again)
	 */
	for (i = 0; mtip->trigger_wait && mtip->an_enabled && i < 600; i++) {
		mutex_unlock(&mtip->lock);
		usleep_range(100, 200);
		mutex_lock(&mtip->lock);
		if (!mtip->an_enabled)
			break;
		mtip_anlt_read_bp(mtip);
		stat = mtip_anlt_read(mtip, MTIP_AN_STAT);
		if (stat >= 0 && mtip_anlt_process_stat(mtip, stat))
			phylink_anlt_change(&mtip->anlt, mtip->up);
	}

	/* Liveness: the lane left the resting interface and nothing came of
	 * it within about twice link_fail_inhibit_timer plus the training time
	 * of the technology, and no page of a partner was seen in the new block:
	 * go back to where a partner that rests there can be heard.
	 */
	if (mtip->an_enabled && mtip->move_mode != MTIP_MOVE_OFF &&
	    mtip->rest_iface != PHY_INTERFACE_MODE_NA &&
	    mtip->cur_iface != mtip->rest_iface && !mtip->in_move &&
	    mtip->move_to == PHY_INTERFACE_MODE_NA && !mtip->up &&
	    !mtip->lpa_valid && !mtip->forced_hw &&
	    time_after(jiffies, mtip->moved_at + 2 * HZ) &&
	    time_after(jiffies, mtip->last_restart + 2 * HZ)) {
		mtip_anlt_trace(mtip, MTIP_EV_LIVENESS, mtip->rest_iface);
		mtip->move_to = mtip->rest_iface;
		mtip->moved_at = jiffies;
	}

	/* Variant B: the lane moved, and phylink still has the interface that
	 * it configured. Tell it once the block reports the link up: its major
	 * configuration finds the lane already in the mode (the MC protocol is
	 * set again), and then get_state() stops saying the link is down.
	 */
	if (mtip->move_mode == MTIP_MOVE_B && mtip->up && !mtip->catchup_done &&
	    mtip->cur_iface != mtip->cfg_iface && !mtip->in_move) {
		phy_interface_t iface = mtip->cur_iface;

		mtip->catchup_done = true;
		mtip_anlt_trace(mtip, MTIP_EV_CATCHUP, iface);
		mutex_unlock(&mtip->lock);
		phylink_anlt_resolved(&mtip->anlt, iface);
		mutex_lock(&mtip->lock);
	}

	if (mtip->move_to != PHY_INTERFACE_MODE_NA) {
		phy_interface_t target = mtip->move_to;

		mtip->move_to = PHY_INTERFACE_MODE_NA;
		if (mtip->an_enabled && mtip->move_mode == MTIP_MOVE_A2) {
			/* phylink does it from its resolve work, and calls
			 * anlt_config() for the new interface from there
			 */
			if (target != mtip->requested) {
				mtip->requested = target;
				mtip_anlt_trace(mtip, MTIP_EV_MOVE_START, target);
				phylink_anlt_request_interface(&mtip->anlt, target);
			}
		} else if (mtip->an_enabled) {
			mtip_anlt_do_move(mtip, target);
		}
	}

out_resched:
	mtip->polls++;
	/* Fast until the block reports the link, so that a page and the link
	 * are seen within a few ms and not within a quarter of a second (the
	 * block completes before its link bit rises: 250 ms later on
	 * 1000Base-KX), but only for a couple of seconds after a restart:
	 * without a partner it would run for ever */
	period = mtip->up || time_after(jiffies, mtip->last_restart +
					MTIP_FAST_POLL_SPAN) ?
		 MTIP_POLL_INTERVAL : mtip->fast_poll;
	if (period != mtip->poll_period) {
		mtip->poll_period = period;
		mtip_anlt_trace(mtip, MTIP_EV_POLL_PERIOD,
				jiffies_to_msecs(period));
	}
	schedule_delayed_work(&mtip->work, period);

out_unlock:
	mutex_unlock(&mtip->lock);
}

/* Complements the state that phylink got from the PCS. Does not read any
 * register: AN_STAT has a single reader, the work, so this serves the result
 * of its last run, and the PCS driver is the only one to read the link bit of
 * the PCS.
 *
 * When the negotiation is stopped, by anlt_config() with Autoneg off, the link
 * is the one of the PCS, forced to 1000Base-KX full duplex. When the block was
 * never configured, or after anlt_disable(), the state is not touched.
 */
static void mtip_anlt_get_state(struct phylink_anlt *anlt,
				struct phylink_link_state *state)
{
	struct mtip_anlt *mtip = to_mtip_anlt(anlt);
	__ETHTOOL_DECLARE_LINK_MODE_MASK(kx) = {};
	bool tx_pause, rx_pause;

	mutex_lock(&mtip->lock);

	if (!mtip->configured)
		goto out_unlock;

	switch (state->interface) {
	case PHY_INTERFACE_MODE_25GBASEKR:
		state->speed = SPEED_25000;
		break;
	case PHY_INTERFACE_MODE_10GKR:
		state->speed = SPEED_10000;
		break;
	default:
		state->speed = SPEED_1000;
		break;
	}
	state->duplex = DUPLEX_FULL;

	/* Forced entry: the poll does not read the status, so the link that
	 * the PCS reported is what tells the poll that the window succeeded
	 */
	if (mtip->forced_hw && state->link)
		mtip->up = true;

	if (!mtip->an_enabled || mtip->forced_hw)
		goto out_unlock;

	state->an_complete = mtip->complete;
	if (!mtip->up)
		state->link = false;

	/* state->link is still the one of the PCS here */
	if (mtip->up && state->link) {
		mtip->pcs_up_seen = true;
	} else if (mtip->up && mtip->pcs_up_seen && !state->link) {
		mtip->pcs_up_seen = false;
		mtip->pcs_dropped = true;
		mod_delayed_work(system_percpu_wq, &mtip->work, 0);
	}

	if (mtip->pardet) {
		state->pause = MLO_PAUSE_NONE;
		goto out_unlock;
	}

	if (!mtip->lpa_valid) {
		state->link = false;
		goto out_unlock;
	}

	mii_c73_mod_linkmode(state->lp_advertising, mtip->lpa);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, state->lp_advertising);

	/* No technology in common, whatever the block says */
	linkmode_zero(kx);
	linkmode_set_bit(ETHTOOL_LINK_MODE_1000baseKX_Full_BIT, kx);
	linkmode_set_bit(ETHTOOL_LINK_MODE_10000baseKR_Full_BIT, kx);
	linkmode_set_bit(ETHTOOL_LINK_MODE_25000baseKR_Full_BIT, kx);
	linkmode_set_bit(ETHTOOL_LINK_MODE_25000baseCR_Full_BIT, kx);
	linkmode_and(kx, kx, state->advertising);
	linkmode_and(kx, kx, state->lp_advertising);
	if (linkmode_empty(kx))
		state->link = false;

	/* The negotiation resolved to another technology than the one that
	 * the lane runs: the link is not up until the lane has followed.
	 */
	if (mtip_anlt_hcd(mtip) != state->interface)
		state->link = false;

	state->pause = MLO_PAUSE_NONE;
	linkmode_resolve_pause(state->advertising, state->lp_advertising,
			       &tx_pause, &rx_pause);
	if (tx_pause)
		state->pause |= MLO_PAUSE_TX;
	if (rx_pause)
		state->pause |= MLO_PAUSE_RX;

out_unlock:
	mutex_unlock(&mtip->lock);
}

/* Stops the block and the work, and returns only after the work has finished.
 * Can be called at any time and any number of times, and does not access the
 * block if it was not configured. The work is disabled rather than cancelled,
 * so that an operation that races with this one cannot queue it again, and it
 * is enabled again by the next anlt_config().
 *
 * What anlt_get_state() returns afterwards is a harmless state: it leaves what
 * the PCS reported alone, so the link is the one of the PCS.
 */
static void mtip_anlt_disable(struct phylink_anlt *anlt)
{
	struct mtip_anlt *mtip = to_mtip_anlt(anlt);
	bool disable_work;
	int err;

	mutex_lock(&mtip->lock);

	if (mtip->configured && mtip->an_enabled) {
		err = mtip_anlt_modify(mtip, MTIP_AN_CTRL,
				       MDIO_AN_CTRL1_ENABLE, 0);
		if (err)
			dev_dbg(mtip->dev, "Failed to stop autoneg: %pe\n",
				ERR_PTR(err));
	}

	mtip->configured = false;
	mtip->an_enabled = false;
	mtip->adv_valid = false;
	mtip_anlt_reset_cache(mtip);

	disable_work = !mtip->work_off;
	mtip->work_off = true;

	mutex_unlock(&mtip->lock);

	/* The work takes the lock, so this cannot be done with it held. The
	 * disable count is raised once, by whoever finds the work enabled.
	 */
	if (disable_work)
		disable_delayed_work_sync(&mtip->work);
	else
		cancel_delayed_work_sync(&mtip->work);
}

static const struct phylink_anlt_ops mtip_anlt_ops = {
	.anlt_get_caps = mtip_anlt_get_caps,
	.anlt_config = mtip_anlt_config,
	.anlt_restart = mtip_anlt_restart,
	.anlt_get_state = mtip_anlt_get_state,
	.anlt_disable = mtip_anlt_disable,
};

/**
 * mtip_anlt_create() - create the object of an autonegotiation block
 * @dev: device for messages, which must outlive the object
 * @access: how to reach the AN registers, which must outlive the object
 * @ctx: argument to the methods of @access
 *
 * Does not access the block, which may not be visible yet (on Layerscape it
 * is only there when the SerDes lane runs 1000Base-KX).
 *
 * Return: the object, or an ERR_PTR().
 */
struct mtip_anlt *mtip_anlt_create(struct device *dev,
				   const struct mtip_anlt_access *access,
				   void *ctx)
{
	struct mtip_anlt *mtip;

	if (!access || !access->read || !access->write || !access->modify)
		return ERR_PTR(-EINVAL);

	mtip = kzalloc_obj(*mtip);
	if (!mtip)
		return ERR_PTR(-ENOMEM);

	mtip->anlt.ops = &mtip_anlt_ops;
	mtip->dev = dev;
	mtip->access = access;
	mtip->ctx = ctx;
	mutex_init(&mtip->lock);
	INIT_DELAYED_WORK(&mtip->work, mtip_anlt_poll);
	mtip->move_to = PHY_INTERFACE_MODE_NA;
	mtip->fast_poll = max(1UL, msecs_to_jiffies(MTIP_FAST_POLL_MS));
	disable_delayed_work(&mtip->work);
	mtip->work_off = true;

	return mtip;
}
EXPORT_SYMBOL_GPL(mtip_anlt_create);

/**
 * mtip_anlt_destroy() - free the object of an autonegotiation block
 * @mtip: the object, which was returned by mtip_anlt_create()
 *
 * Stops the block and the work if that was not done yet. Must be called after
 * phylink_destroy() of the phylink instance the facet was passed to.
 */
void mtip_anlt_destroy(struct mtip_anlt *mtip)
{
	mtip_anlt_disable(&mtip->anlt);
	mutex_destroy(&mtip->lock);
	kfree(mtip);
}
EXPORT_SYMBOL_GPL(mtip_anlt_destroy);

/**
 * mtip_anlt_to_phylink() - the facet to put in &phylink_config.anlt
 * @mtip: the object, which was returned by mtip_anlt_create()
 */
struct phylink_anlt *mtip_anlt_to_phylink(struct mtip_anlt *mtip)
{
	return &mtip->anlt;
}
EXPORT_SYMBOL_GPL(mtip_anlt_to_phylink);

MODULE_AUTHOR("Vladimir Oltean <vladimir.oltean@nxp.com>");
MODULE_DESCRIPTION("MoreThanIP Clause 73 autonegotiation library");
MODULE_LICENSE("GPL");
