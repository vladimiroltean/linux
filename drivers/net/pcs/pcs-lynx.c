// SPDX-License-Identifier: (GPL-2.0+ OR BSD-3-Clause)
/* Copyright 2020 NXP
 * Lynx PCS MDIO helpers
 */

#include <linux/debugfs.h>
#include <linux/mdio.h>
#include <linux/phylink.h>
#include <linux/pcs-lynx.h>
#include <linux/pcs/pcs-mtip-anlt.h>
#include <linux/property.h>

#define SGMII_CLOCK_PERIOD_NS		8 /* PCS is clocked at 125 MHz */
#define LINK_TIMER_VAL(ns)		((u32)((ns) / SGMII_CLOCK_PERIOD_NS))

#define LINK_TIMER_LO			0x12
#define LINK_TIMER_HI			0x13
#define IF_MODE				0x14
#define IF_MODE_SGMII_EN		BIT(0)
#define IF_MODE_USE_SGMII_AN		BIT(1)
#define IF_MODE_SPEED(x)		(((x) << 2) & GENMASK(3, 2))
#define IF_MODE_SPEED_MSK		GENMASK(3, 2)
#define IF_MODE_HALF_DUPLEX		BIT(4)

/* USXGMII replicator link timer step is 3.2 ns (312.5M XGMII columns per sec)
 * for single port mode. For quad port mode, it is 1/4 of that.
 */
#define LINK_TIMER_VAL_USXGMII(ns)	((u32)((ns) * 10 / 32))
#define LINK_TIMER_VAL_10G_QXGMII(ns)	((u32)((ns) * 10 / 128))

struct lynx_pcs {
	struct phylink_pcs pcs;
	struct mdio_device *mdio;
	struct mtip_anlt *mtip;
	/* The window of the AN block that the library asked for with
	 * lynx_pcs_anlt_window(). LX2160A: the AN registers of every technology
	 * but 1000Base-KX are not where IEEE 802.3 Clause 45 puts them (7.16-7.27,
	 * see lynx_pcs_anlt_reg()).
	 */
	bool lx2160a;
	bool nonstd_an_regs;
	/* The block of 25G and faster technologies answers at an address of
	 * its own on the bus of the PCS (LX2160A: 4 + lane id mod 4, left at its
	 * reset value by the boot flow, given in the firmware node for now).
	 * NULL if there is none.
	 */
	struct mdio_device *anlt_mdio;
	struct mdio_device *an_mdio;
	struct dentry *dbg;
	const struct lynx_lane_ops *lane_ops;
	void *lane_ctx;
};

static struct dentry *lynx_pcs_dbg_root;

/* PROTO: dump of the PCS and AN registers, for the experiments */
static void lynx_pcs_regs_one(struct seq_file *m, struct mdio_device *mdio,
			      bool pcs, bool nonstd)
{
	int reg;

	seq_printf(m, "== addr %d%s\n", mdio->addr, pcs ? " (PCS)" : " (AN/LT)");
	/* 7.1, 3.1 and C22 1 latch (low or high) and clear on read: they have
	 * a single reader, so they are not read here.
	 */
	for (reg = 0; reg < 0x20; reg++) {
		/* 7.48 (15 in the LX2160A map) may be clear on read as well */
		if (reg == MDIO_STAT1 || (nonstd && reg == 15))
			continue;
		seq_printf(m, "MMD7 %02x: %04x\n", reg,
			   (u16)mdiodev_c45_read(mdio, MDIO_MMD_AN, reg));
	}
	if (!pcs)
		return;
	for (reg = 0; reg < 4; reg++) {
		if (reg == MDIO_STAT1)
			continue;
		seq_printf(m, "MMD3 %02x: %04x\n", reg,
			   (u16)mdiodev_c45_read(mdio, MDIO_MMD_PCS, reg));
	}
	for (reg = 0x8000; reg < 0x8018; reg++)
		seq_printf(m, "MMD3 %04x: %04x\n", reg,
			   (u16)mdiodev_c45_read(mdio, MDIO_MMD_PCS, reg));
	for (reg = 0; reg < 0x15; reg++) {
		if (reg == MII_BMSR)
			continue;
		seq_printf(m, "C22 %02x: %04x\n", reg,
			   (u16)mdiodev_read(mdio, reg));
	}
}

static int lynx_pcs_regs_show(struct seq_file *m, void *unused)
{
	struct lynx_pcs *lynx = m->private;

	seq_printf(m, "nonstd_an_regs %d, an window addr %d\n",
		   lynx->nonstd_an_regs, lynx->an_mdio->addr);
	lynx_pcs_regs_one(m, lynx->mdio, true, lynx->nonstd_an_regs);
	if (lynx->anlt_mdio)
		lynx_pcs_regs_one(m, lynx->anlt_mdio, false, lynx->nonstd_an_regs);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(lynx_pcs_regs);

static int lynx_pcs_trace_show(struct seq_file *m, void *unused)
{
	struct lynx_pcs *lynx = m->private;

	mtip_anlt_trace_show(lynx->mtip, m);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(lynx_pcs_trace);

static ssize_t lynx_pcs_move_mode_write(struct file *file,
					const char __user *buf, size_t count,
					loff_t *ppos)
{
	struct lynx_pcs *lynx = file->private_data;
	char name[8];
	int err;

	if (count >= sizeof(name))
		return -EINVAL;
	if (copy_from_user(name, buf, count))
		return -EFAULT;
	name[count] = 0;
	strim(name);

	if (!strcmp(name, "off"))
		err = mtip_anlt_set_move_mode(lynx->mtip, MTIP_MOVE_OFF);
	else if (!strcmp(name, "A"))
		err = mtip_anlt_set_move_mode(lynx->mtip, MTIP_MOVE_A);
	else if (!strcmp(name, "A2"))
		err = mtip_anlt_set_move_mode(lynx->mtip, MTIP_MOVE_A2);
	else if (!strcmp(name, "B"))
		err = mtip_anlt_set_move_mode(lynx->mtip, MTIP_MOVE_B);
	else
		err = -EINVAL;

	return err ? err : count;
}

static ssize_t lynx_pcs_opts_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	struct lynx_pcs *lynx = file->private_data;
	char s[48];
	int err;

	if (count >= sizeof(s))
		return -EINVAL;
	if (copy_from_user(s, buf, count))
		return -EFAULT;
	s[count] = 0;

	/* "trigger=bp|page restart=always|auto" */
	err = mtip_anlt_set_opts(lynx->mtip,
				 strstr(s, "trigger=ack2") ? MTIP_TRIGGER_ACK2 :
				 strstr(s, "trigger=ack") ? MTIP_TRIGGER_ACK :
				 strstr(s, "trigger=bp") ? MTIP_TRIGGER_BP :
				 MTIP_TRIGGER_PAGE,
				 !!strstr(s, "restart=always"),
				 strstr(s, "delay=") ?
				 simple_strtoul(strstr(s, "delay=") + 6, NULL, 10) : 0,
				 !!strstr(s, "forced=1"));

	return err ? err : count;
}

static const struct file_operations lynx_pcs_opts_fops = {
	.open = simple_open,
	.write = lynx_pcs_opts_write,
};

static const struct file_operations lynx_pcs_move_mode_fops = {
	.open = simple_open,
	.write = lynx_pcs_move_mode_write,
};

enum sgmii_speed {
	SGMII_SPEED_10		= 0,
	SGMII_SPEED_100		= 1,
	SGMII_SPEED_1000	= 2,
	SGMII_SPEED_2500	= 2,
};

#define phylink_pcs_to_lynx(pl_pcs) container_of((pl_pcs), struct lynx_pcs, pcs)
#define lynx_to_phylink_pcs(lynx) (&(lynx)->pcs)

static unsigned int lynx_pcs_inband_caps(struct phylink_pcs *pcs,
					 phy_interface_t interface)
{
	switch (interface) {
	case PHY_INTERFACE_MODE_1000BASEX:
	case PHY_INTERFACE_MODE_2500BASEX:
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_QSGMII:
		return LINK_INBAND_DISABLE | LINK_INBAND_ENABLE;

	case PHY_INTERFACE_MODE_10GBASER:
	case PHY_INTERFACE_MODE_25GBASER:
		return LINK_INBAND_DISABLE;

	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10G_QXGMII:
		return LINK_INBAND_ENABLE;

	case PHY_INTERFACE_MODE_1000BASEKX:
	case PHY_INTERFACE_MODE_10GKR:
	case PHY_INTERFACE_MODE_25GBASEKR:
		/* Clause 73 negotiates the medium, there is no MAC-PCS in-band
		 * exchange to enable or disable.
		 */
		return 0;

	default:
		return 0;
	}
}

static void lynx_pcs_get_state_usxgmii(struct mdio_device *pcs,
				       struct phylink_link_state *state)
{
	struct mii_bus *bus = pcs->bus;
	int addr = pcs->addr;
	int status, lpa;

	status = mdiobus_c45_read(bus, addr, MDIO_MMD_VEND2, MII_BMSR);
	if (status < 0)
		return;

	state->link = !!(status & MDIO_STAT1_LSTATUS);
	state->an_complete = !!(status & MDIO_AN_STAT1_COMPLETE);
	if (!state->link || !state->an_complete)
		return;

	lpa = mdiobus_c45_read(bus, addr, MDIO_MMD_VEND2, MII_LPA);
	if (lpa < 0)
		return;

	phylink_decode_usxgmii_word(state, lpa);
}

static void lynx_pcs_get_state_kx(struct mdio_device *pcs,
				  struct phylink_link_state *state)
{
	int bmsr;

	bmsr = mdiodev_read(pcs, MII_BMSR);
	if (bmsr < 0) {
		state->link = false;
		return;
	}

	state->link = !!(bmsr & BMSR_LSTATUS);
	if (state->link) {
		state->speed = SPEED_1000;
		state->duplex = DUPLEX_FULL;
	}
}

static void lynx_pcs_get_state(struct phylink_pcs *pcs, unsigned int neg_mode,
			       struct phylink_link_state *state)
{
	struct lynx_pcs *lynx = phylink_pcs_to_lynx(pcs);

	switch (state->interface) {
	case PHY_INTERFACE_MODE_1000BASEX:
	case PHY_INTERFACE_MODE_2500BASEX:
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_QSGMII:
		phylink_mii_c22_pcs_get_state(lynx->mdio, neg_mode, state);
		break;
	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10G_QXGMII:
		lynx_pcs_get_state_usxgmii(lynx->mdio, state);
		break;
	case PHY_INTERFACE_MODE_10GBASER:
	case PHY_INTERFACE_MODE_10GKR:
	case PHY_INTERFACE_MODE_25GBASER:
	case PHY_INTERFACE_MODE_25GBASEKR:
		phylink_mii_c45_pcs_get_state(lynx->mdio, state);
		break;
	case PHY_INTERFACE_MODE_1000BASEKX:
		lynx_pcs_get_state_kx(lynx->mdio, state);
		break;
	default:
		break;
	}

	dev_dbg(&lynx->mdio->dev,
		"mode=%s/%s/%s link=%u an_complete=%u\n",
		phy_modes(state->interface),
		phy_speed_to_str(state->speed),
		phy_duplex_to_str(state->duplex),
		state->link, state->an_complete);
}

static int lynx_pcs_config_giga(struct mdio_device *pcs,
				phy_interface_t interface,
				const unsigned long *advertising,
				unsigned int neg_mode)
{
	int link_timer_ns;
	u32 link_timer;
	u16 if_mode;
	int err;

	link_timer_ns = phylink_get_link_timer_ns(interface);
	if (link_timer_ns > 0) {
		link_timer = LINK_TIMER_VAL(link_timer_ns);

		mdiodev_write(pcs, LINK_TIMER_LO, link_timer & 0xffff);
		mdiodev_write(pcs, LINK_TIMER_HI, link_timer >> 16);
	}

	if (interface == PHY_INTERFACE_MODE_1000BASEX ||
	    interface == PHY_INTERFACE_MODE_2500BASEX) {
		if_mode = 0;
	} else {
		/* SGMII and QSGMII */
		if_mode = IF_MODE_SGMII_EN;
		if (neg_mode == PHYLINK_PCS_NEG_INBAND_ENABLED)
			if_mode |= IF_MODE_USE_SGMII_AN;
	}

	err = mdiodev_modify(pcs, IF_MODE,
			     IF_MODE_SGMII_EN | IF_MODE_USE_SGMII_AN,
			     if_mode);
	if (err)
		return err;

	return phylink_mii_c22_pcs_config(pcs, interface, advertising,
					  neg_mode);
}

static int lynx_pcs_config_kx(struct mdio_device *pcs,
			      phy_interface_t interface,
			      const unsigned long *advertising,
			      unsigned int neg_mode)
{
	int err;

	/* 1G speed, no SGMII, no SGMII AN: IF_MODE = 0x0008, as step 3 of the
	 * 1000Base-KX initialization sequence in the SerDes chapter of the
	 * LS2088A reference manual. Programmed on every call: the lane mode
	 * change that precedes it resets the block.
	 */
	err = mdiodev_modify(pcs, IF_MODE,
			     IF_MODE_SGMII_EN | IF_MODE_USE_SGMII_AN |
			     IF_MODE_SPEED_MSK,
			     IF_MODE_SPEED(SGMII_SPEED_1000));
	if (err)
		return err;

	/* Clause 37 stays off (neg_mode is NONE). No PCS reset here: it
	 * would restart the Clause 73 negotiation.
	 */
	return phylink_mii_c22_pcs_config(pcs, interface, advertising,
					  neg_mode);
}

static int lynx_pcs_config_usxgmii(struct mdio_device *pcs,
				   phy_interface_t interface,
				   const unsigned long *advertising,
				   unsigned int neg_mode)
{
	struct mii_bus *bus = pcs->bus;
	int addr = pcs->addr;
	int link_timer_ns;
	u32 link_timer;
	int ret;

	if (neg_mode != PHYLINK_PCS_NEG_INBAND_ENABLED) {
		dev_err(&pcs->dev, "%s only supports in-band AN for now\n",
			phy_modes(interface));
		return -EOPNOTSUPP;
	}

	/* Configure device ability for the USXGMII Replicator */
	ret = mdiobus_c45_write(bus, addr, MDIO_MMD_VEND2, MII_ADVERTISE,
				MDIO_USXGMII_10G | MDIO_USXGMII_LINK |
				MDIO_USXGMII_FULL_DUPLEX |
				ADVERTISE_SGMII | ADVERTISE_LPACK);
	if (ret < 0) {
		dev_err(&pcs->dev, "could not set USXGMII replicator config\n");
		return ret;
	}

	link_timer_ns = phylink_get_link_timer_ns(interface);
	if (link_timer_ns > 0) {
		if (interface == PHY_INTERFACE_MODE_10G_QXGMII)
			link_timer = LINK_TIMER_VAL_10G_QXGMII(link_timer_ns);
		else
			link_timer = LINK_TIMER_VAL_USXGMII(link_timer_ns);

		ret = mdiobus_c45_write(bus, addr, MDIO_MMD_VEND2,
					LINK_TIMER_LO, link_timer & 0xffff);
		if (ret < 0) {
			dev_err(&pcs->dev, "could not set USXGMII Link Timer 1\n");
			return ret;
		}

		ret = mdiobus_c45_write(bus, addr, MDIO_MMD_VEND2,
					LINK_TIMER_HI, (link_timer >> 16) & 0x1f);
		if (ret < 0) {
			dev_err(&pcs->dev, "could not set USXGMII Link Timer 2\n");
			return ret;
		}
	}

	/* Configure autonegotiation */
	ret = mdiobus_c45_write(bus, addr, MDIO_MMD_VEND2, MII_BMCR,
				BMCR_RESET | BMCR_ANENABLE | BMCR_ANRESTART);
	if (ret < 0) {
		dev_err(&pcs->dev, "could not set USXGMII replicator control config\n");
		return ret;
	}

	return ret;
}

static int lynx_pcs_config(struct phylink_pcs *pcs, unsigned int neg_mode,
			   phy_interface_t ifmode,
			   const unsigned long *advertising, bool permit)
{
	struct lynx_pcs *lynx = phylink_pcs_to_lynx(pcs);

	switch (ifmode) {
	case PHY_INTERFACE_MODE_1000BASEX:
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_QSGMII:
	case PHY_INTERFACE_MODE_2500BASEX:
		return lynx_pcs_config_giga(lynx->mdio, ifmode, advertising,
					    neg_mode);
	case PHY_INTERFACE_MODE_1000BASEKX:
		return lynx_pcs_config_kx(lynx->mdio, ifmode, advertising,
					  neg_mode);
	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10G_QXGMII:
		return lynx_pcs_config_usxgmii(lynx->mdio, ifmode, advertising,
					       neg_mode);
	case PHY_INTERFACE_MODE_10GBASER:
	case PHY_INTERFACE_MODE_10GKR:
	case PHY_INTERFACE_MODE_25GBASER:
	case PHY_INTERFACE_MODE_25GBASEKR:
		/* Nothing to do here for 10GBASER, 10GKR, 25GBASER, 25GBASEKR */
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static void lynx_pcs_an_restart(struct phylink_pcs *pcs)
{
	struct lynx_pcs *lynx = phylink_pcs_to_lynx(pcs);

	phylink_mii_c22_pcs_an_restart(lynx->mdio);
}

static void lynx_pcs_link_up_sgmii(struct mdio_device *pcs,
				   unsigned int neg_mode,
				   int speed, int duplex)
{
	u16 if_mode = 0, sgmii_speed;

	/* The PCS needs to be configured manually only
	 * when not operating on in-band mode
	 */
	if (neg_mode == PHYLINK_PCS_NEG_INBAND_ENABLED)
		return;

	if (duplex == DUPLEX_HALF)
		if_mode |= IF_MODE_HALF_DUPLEX;

	switch (speed) {
	case SPEED_1000:
		sgmii_speed = SGMII_SPEED_1000;
		break;
	case SPEED_100:
		sgmii_speed = SGMII_SPEED_100;
		break;
	case SPEED_10:
		sgmii_speed = SGMII_SPEED_10;
		break;
	case SPEED_UNKNOWN:
		/* Silently don't do anything */
		return;
	default:
		dev_err(&pcs->dev, "Invalid PCS speed %d\n", speed);
		return;
	}
	if_mode |= IF_MODE_SPEED(sgmii_speed);

	mdiodev_modify(pcs, IF_MODE,
		       IF_MODE_HALF_DUPLEX | IF_MODE_SPEED_MSK,
		       if_mode);
}

static void lynx_pcs_link_up(struct phylink_pcs *pcs, unsigned int neg_mode,
			     phy_interface_t interface,
			     int speed, int duplex)
{
	struct lynx_pcs *lynx = phylink_pcs_to_lynx(pcs);

	mtip_anlt_trace(lynx->mtip, MTIP_EV_LINK_UP, interface);

	switch (interface) {
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_QSGMII:
		lynx_pcs_link_up_sgmii(lynx->mdio, neg_mode, speed, duplex);
		break;
	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10G_QXGMII:
		/* At the moment, only in-band AN is supported for USXGMII
		 * so nothing to do in link_up
		 */
		break;
	default:
		break;
	}
}

static const struct phylink_pcs_ops lynx_pcs_phylink_ops = {
	.pcs_inband_caps = lynx_pcs_inband_caps,
	.pcs_get_state = lynx_pcs_get_state,
	.pcs_config = lynx_pcs_config,
	.pcs_an_restart = lynx_pcs_an_restart,
	.pcs_link_up = lynx_pcs_link_up,
};

static const phy_interface_t lynx_interfaces[] = {
	PHY_INTERFACE_MODE_SGMII,
	PHY_INTERFACE_MODE_QSGMII,
	PHY_INTERFACE_MODE_1000BASEX,
	PHY_INTERFACE_MODE_1000BASEKX,
	PHY_INTERFACE_MODE_2500BASEX,
	PHY_INTERFACE_MODE_10GBASER,
	PHY_INTERFACE_MODE_10GKR,
	PHY_INTERFACE_MODE_25GBASER,
	PHY_INTERFACE_MODE_25GBASEKR,
	PHY_INTERFACE_MODE_USXGMII,
	PHY_INTERFACE_MODE_10G_QXGMII,
};

/* The Clause 73 block answers at the address of the PCS, in the Auto-Negotiation
 * MMD, once the lane is in 1000Base-KX. Its registers are not accessed before
 * phylink configures the link.
 */
/* The library numbers the registers as Clause 45 does. On LX2160A, the block
 * of every technology but 1000Base-KX has its advertisement, link partner
 * ability and link partner next page registers at 7.2-7.4, 7.5-7.7 and
 * 7.12-7.14 instead of 7.16-7.18, 7.19-7.21 and 7.25-7.27. 7.0 and 7.1 are the
 * same. This is an NXP SoC property that the PCS driver, which knows the SoC
 * and the configured interface, hides from the library.
 */
static int lynx_pcs_anlt_reg(struct lynx_pcs *lynx, int reg)
{
	if (!lynx->nonstd_an_regs)
		return reg;

	if (reg >= MDIO_AN_ADVERTISE && reg < MDIO_AN_ADVERTISE + 3)
		return 2 + reg - MDIO_AN_ADVERTISE;
	if (reg >= MDIO_AN_LPA && reg < MDIO_AN_LPA + 3)
		return 5 + reg - MDIO_AN_LPA;
	if (reg >= 25 && reg < 28)
		return 12 + reg - 25;
	if (reg == 48)
		return 15;

	return reg;
}

static int lynx_pcs_anlt_read(void *ctx, int reg)
{
	struct lynx_pcs *lynx = ctx;

	return mdiodev_c45_read(lynx->an_mdio, MDIO_MMD_AN,
				lynx_pcs_anlt_reg(lynx, reg));
}

static int lynx_pcs_anlt_write(void *ctx, int reg, u16 val)
{
	struct lynx_pcs *lynx = ctx;

	return mdiodev_c45_write(lynx->an_mdio, MDIO_MMD_AN,
				 lynx_pcs_anlt_reg(lynx, reg), val);
}

static int lynx_pcs_anlt_modify(void *ctx, int reg, u16 mask, u16 val)
{
	struct lynx_pcs *lynx = ctx;

	return mdiodev_c45_modify(lynx->an_mdio, MDIO_MMD_AN,
				  lynx_pcs_anlt_reg(lynx, reg), mask, val);
}

/* The library asks for the window of the technology it is about to run, at
 * anlt_config() and after every lane move. One window per technology: only
 * the register map differs for now (the mdio_device and the MMD are the PCS's
 * own at 1G and 10G).
 */
static int lynx_pcs_config(struct phylink_pcs *pcs, unsigned int neg_mode,
			   phy_interface_t ifmode,
			   const unsigned long *advertising, bool permit);

static int lynx_pcs_anlt_window(void *ctx, phy_interface_t interface);

/* Variant B: the negotiation resolved to another technology. The MAC puts
 * the lanes and the MAC in the mode, the PCS side of the move is ours.
 */
static int lynx_pcs_anlt_move(void *ctx, phy_interface_t interface)
{
	__ETHTOOL_DECLARE_LINK_MODE_MASK(none) = {};
	struct lynx_pcs *lynx = ctx;
	int err;

	if (!lynx->lane_ops)
		return -EOPNOTSUPP;

	err = lynx->lane_ops->set_mode(lynx->lane_ctx, interface);
	if (err)
		return err;

	err = lynx_pcs_config(&lynx->pcs, PHYLINK_PCS_NEG_NONE, interface, none,
			      true);
	mtip_anlt_trace(lynx->mtip, MTIP_EV_MOVE_PCS, err);

	/* The window is selected by the revalidation that follows: its first
	 * AN access asks window(), which then returns 1 and forces the restart
	 */
	return err;
}

void lynx_pcs_set_lane_ops(struct phylink_pcs *pcs,
			   const struct lynx_lane_ops *ops, void *ctx)
{
	struct lynx_pcs *lynx = phylink_pcs_to_lynx(pcs);

	lynx->lane_ops = ops;
	lynx->lane_ctx = ctx;
}
EXPORT_SYMBOL_GPL(lynx_pcs_set_lane_ops);

void lynx_pcs_trace(struct phylink_pcs *pcs, enum mtip_anlt_event ev, u32 arg)
{
	mtip_anlt_trace(phylink_pcs_to_lynx(pcs)->mtip, ev, arg);
}
EXPORT_SYMBOL_GPL(lynx_pcs_trace);

static int lynx_pcs_anlt_window(void *ctx, phy_interface_t interface)
{
	struct lynx_pcs *lynx = ctx;
	struct mdio_device *an_mdio = lynx->mdio;
	bool nonstd = false;

	switch (interface) {
	case PHY_INTERFACE_MODE_1000BASEKX:
		break;
	case PHY_INTERFACE_MODE_10GKR:
		nonstd = lynx->lx2160a;
		break;
	case PHY_INTERFACE_MODE_25GBASEKR:
		if (!lynx->anlt_mdio)
			return -ENODEV;
		nonstd = lynx->lx2160a;
		an_mdio = lynx->anlt_mdio;
		break;
	default:
		return -EOPNOTSUPP;
	}

	/* 1 if this is another block or another register map than before */
	if (an_mdio == lynx->an_mdio && nonstd == lynx->nonstd_an_regs)
		return 0;

	lynx->nonstd_an_regs = nonstd;
	lynx->an_mdio = an_mdio;

	return 1;
}

static const struct mtip_anlt_access lynx_pcs_anlt_access = {
	.window = lynx_pcs_anlt_window,
	.move = lynx_pcs_anlt_move,
	.read = lynx_pcs_anlt_read,
	.write = lynx_pcs_anlt_write,
	.modify = lynx_pcs_anlt_modify,
};

struct phylink_anlt *lynx_pcs_to_anlt(struct phylink_pcs *pcs)
{
	return mtip_anlt_to_phylink(phylink_pcs_to_lynx(pcs)->mtip);
}
EXPORT_SYMBOL_GPL(lynx_pcs_to_anlt);

static struct phylink_pcs *lynx_pcs_create(struct mdio_device *mdio)
{
	struct lynx_pcs *lynx;
	int i;

	lynx = kzalloc_obj(*lynx);
	if (!lynx)
		return ERR_PTR(-ENOMEM);

	mdio_device_get(mdio);
	lynx->mdio = mdio;
	lynx->an_mdio = mdio;
	lynx->pcs.ops = &lynx_pcs_phylink_ops;
	lynx->pcs.poll = true;

	lynx->mtip = mtip_anlt_create(&mdio->dev, &lynx_pcs_anlt_access, lynx);
	if (IS_ERR(lynx->mtip)) {
		struct phylink_pcs *err = ERR_CAST(lynx->mtip);

		mdio_device_put(mdio);
		kfree(lynx);

		return err;
	}

	for (i = 0; i < ARRAY_SIZE(lynx_interfaces); i++)
		__set_bit(lynx_interfaces[i], lynx->pcs.supported_interfaces);

	if (!lynx_pcs_dbg_root)
		lynx_pcs_dbg_root = debugfs_create_dir("lynx-pcs", NULL);
	lynx->dbg = debugfs_create_dir(dev_name(&mdio->dev), lynx_pcs_dbg_root);
	debugfs_create_file("regs", 0444, lynx->dbg, lynx, &lynx_pcs_regs_fops);
	debugfs_create_file("trace", 0444, lynx->dbg, lynx, &lynx_pcs_trace_fops);
	debugfs_create_file("opts", 0200, lynx->dbg, lynx, &lynx_pcs_opts_fops);
	debugfs_create_file("move_mode", 0200, lynx->dbg, lynx,
			    &lynx_pcs_move_mode_fops);

	return lynx_to_phylink_pcs(lynx);
}

struct phylink_pcs *lynx_pcs_create_mdiodev(struct mii_bus *bus, int addr)
{
	struct mdio_device *mdio;
	struct phylink_pcs *pcs;

	mdio = mdio_device_create(bus, addr);
	if (IS_ERR(mdio))
		return ERR_CAST(mdio);

	pcs = lynx_pcs_create(mdio);

	/* lynx_create() has taken a refcount on the mdiodev if it was
	 * successful. If lynx_create() fails, this will free the mdio
	 * device here. In any case, we don't need to hold our reference
	 * anymore, and putting it here will allow mdio_device_put() in
	 * lynx_destroy() to automatically free the mdio device.
	 */
	mdio_device_put(mdio);

	return pcs;
}
EXPORT_SYMBOL(lynx_pcs_create_mdiodev);

/*
 * lynx_pcs_create_fwnode() creates a lynx PCS instance from the fwnode
 * device indicated by node.
 *
 * Returns:
 *  -ENODEV if the fwnode is marked unavailable
 *  -EPROBE_DEFER if we fail to find the device
 *  -ENOMEM if we fail to allocate memory
 *  pointer to a phylink_pcs on success
 */
struct phylink_pcs *lynx_pcs_create_fwnode(struct fwnode_handle *node)
{
	struct mdio_device *mdio;
	struct phylink_pcs *pcs;

	if (!fwnode_device_is_available(node))
		return ERR_PTR(-ENODEV);

	mdio = fwnode_mdio_find_device(node);
	if (!mdio)
		return ERR_PTR(-EPROBE_DEFER);

	pcs = lynx_pcs_create(mdio);
	if (!IS_ERR(pcs)) {
		struct lynx_pcs *lynx = phylink_pcs_to_lynx(pcs);
		u32 addr;

		lynx->lx2160a = fwnode_device_is_compatible(node, "fsl,lx2160a-lynx-pcs");
		if (!fwnode_property_read_u32(node, "fsl,anlt-mdio-address", &addr)) {
			lynx->anlt_mdio = mdio_device_create(mdio->bus, addr);
			if (IS_ERR(lynx->anlt_mdio))
				lynx->anlt_mdio = NULL;
		}
	}

	/* lynx_create() has taken a refcount on the mdiodev if it was
	 * successful. If lynx_create() fails, this will free the mdio
	 * device here. In any case, we don't need to hold our reference
	 * anymore, and putting it here will allow mdio_device_put() in
	 * lynx_destroy() to automatically free the mdio device.
	 */
	mdio_device_put(mdio);

	return pcs;
}
EXPORT_SYMBOL_GPL(lynx_pcs_create_fwnode);

void lynx_pcs_destroy(struct phylink_pcs *pcs)
{
	struct lynx_pcs *lynx = phylink_pcs_to_lynx(pcs);

	debugfs_remove(lynx->dbg);
	mtip_anlt_destroy(lynx->mtip);
	/* After the library: stopping the block still writes AN_CTRL */
	if (lynx->anlt_mdio)
		mdio_device_free(lynx->anlt_mdio);
	mdio_device_put(lynx->mdio);
	kfree(lynx);
}
EXPORT_SYMBOL(lynx_pcs_destroy);

MODULE_DESCRIPTION("NXP Lynx PCS phylink library");
MODULE_LICENSE("Dual BSD/GPL");
