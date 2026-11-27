/* SPDX-License-Identifier: (GPL-2.0+ OR BSD-3-Clause) */
/* Copyright 2020 NXP
 * Lynx PCS helpers
 */

#ifndef __LINUX_PCS_LYNX_H
#define __LINUX_PCS_LYNX_H

#include <linux/mdio.h>
#include <linux/pcs/pcs-mtip-anlt.h>
#include <linux/phylink.h>

struct phylink_pcs *lynx_pcs_create_mdiodev(struct mii_bus *bus, int addr);
struct phylink_pcs *lynx_pcs_create_fwnode(struct fwnode_handle *node);

struct phylink_anlt *lynx_pcs_to_anlt(struct phylink_pcs *pcs);

/**
 * struct lynx_lane_ops - what the MAC lets the PCS driver do with the lanes
 * @set_mode: put the SerDes lanes and the MAC in the mode of @interface
 *
 * PROTO. Handed by the MAC to the PCS driver before phylink_create(), so
 * that the PCS driver can move the lanes on behalf of a Clause 73
 * negotiation that resolved to another technology (variant B). Shaped as
 * the object that link training will need (configure and get_status of the
 * lanes would be added here).
 */
struct lynx_lane_ops {
	int (*set_mode)(void *ctx, phy_interface_t interface);
};

void lynx_pcs_set_lane_ops(struct phylink_pcs *pcs,
			   const struct lynx_lane_ops *ops, void *ctx);
void lynx_pcs_trace(struct phylink_pcs *pcs, enum mtip_anlt_event ev, u32 arg);

void lynx_pcs_destroy(struct phylink_pcs *pcs);

#endif /* __LINUX_PCS_LYNX_H */
