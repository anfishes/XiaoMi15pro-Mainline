// SPDX-License-Identifier: GPL-2.0-only
/*
 * haotian_front_cam_dtbo.c — Live Device Tree Overlay loader for Xiaomi 15 Pro
 * (haotian / SM8750) front-facing OV32B40 camera (i2c9 @ 0x10 -> CSIPHY4).
 *
 * Dynamically resolves live-DT phandles (assigning unused phandles to PM8010M
 * L1M/L3M/L5M if the base DTB omitted them) so no base-DTB /__symbols__ table
 * or boot.img reflash is required. Automatically skips if port@4 already exists
 * in the base DTB.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>

#include "haotian_front_cam_dtbo_blob.h"

struct phandle_fixup {
	u32 sentinel;
	const char *path;
	struct device_node *np;
	bool assigned_phandle;
	u32 resolved;
};

static struct phandle_fixup g_fixups[] = {
	{ 0x50000001U, "/soc@0/pinctrl@f100000",                   NULL, false, 0 },
	{ 0x50000002U, "/soc@0/clock-controller@ade0000",          NULL, false, 0 },
	{ 0x50000003U, "/soc@0/clock-controller@1760000",          NULL, false, 0 },
	{ 0x50000004U, "/soc@0/rsc@16500000/regulators-5/ldo1",    NULL, false, 0 },
	{ 0x50000005U, "/soc@0/rsc@16500000/regulators-5/ldo3",    NULL, false, 0 },
	{ 0x50000006U, "/soc@0/rsc@16500000/regulators-5/ldo5",    NULL, false, 0 },
};

static int g_ovcs_id = -1;

static u32 alloc_unused_phandle(u32 *cursor)
{
	for (;;) {
		u32 cand = (*cursor)++;
		struct device_node *np = of_find_node_by_phandle(cand);

		if (!np)
			return cand;
		of_node_put(np);
	}
}

static void release_fixup_nodes(void)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(g_fixups); i++) {
		if (g_fixups[i].np) {
			if (g_fixups[i].assigned_phandle) {
				g_fixups[i].np->phandle = 0;
				g_fixups[i].assigned_phandle = false;
			}
			of_node_put(g_fixups[i].np);
			g_fixups[i].np = NULL;
		}
		g_fixups[i].resolved = 0;
	}
}

static int __init haotian_front_cam_dtbo_init(void)
{
	struct device_node *existing;
	u8 *fdt_copy;
	size_t fdt_size = sizeof(haotian_front_cam_dtbo_data);
	u32 next_ph;
	size_t i, off;
	int ret;

	/* Skip cleanly if base DTB already defines CSIPHY4 front camera */
	existing = of_find_node_by_path("/soc@0/isp@ad27000/ports/port@4");
	if (existing) {
		of_node_put(existing);
		pr_info("haotian_front_cam_dtbo: port@4 already in base DTB, skipping overlay\n");
		return 0;
	}

	next_ph = 0x4000;

	for (i = 0; i < ARRAY_SIZE(g_fixups); i++) {
		struct device_node *np = of_find_node_by_path(g_fixups[i].path);

		if (!np) {
			pr_err("haotian_front_cam_dtbo: missing DT node %s\n", g_fixups[i].path);
			release_fixup_nodes();
			return -ENODEV;
		}
		g_fixups[i].np = np;
		if (!np->phandle) {
			np->phandle = alloc_unused_phandle(&next_ph);
			g_fixups[i].assigned_phandle = true;
		}
		g_fixups[i].resolved = np->phandle;
		pr_info("haotian_front_cam_dtbo: %s -> phandle 0x%x%s\n",
			g_fixups[i].path, g_fixups[i].resolved,
			g_fixups[i].assigned_phandle ? " (assigned)" : "");
	}

	fdt_copy = kmemdup(haotian_front_cam_dtbo_data, fdt_size, GFP_KERNEL);
	if (!fdt_copy) {
		release_fixup_nodes();
		return -ENOMEM;
	}

	/* Patch 4-byte aligned big-endian sentinel phandles inside the FDT copy */
	for (off = 0; off + 4 <= fdt_size; off += 4) {
		__be32 *cell = (__be32 *)(fdt_copy + off);
		u32 val = be32_to_cpu(*cell);

		for (i = 0; i < ARRAY_SIZE(g_fixups); i++) {
			if (val == g_fixups[i].sentinel) {
				*cell = cpu_to_be32(g_fixups[i].resolved);
				break;
			}
		}
	}

	ret = of_overlay_fdt_apply(fdt_copy, (u32)fdt_size, &g_ovcs_id, NULL);
	kfree(fdt_copy);
	if (ret) {
		pr_err("haotian_front_cam_dtbo: of_overlay_fdt_apply failed: %d\n", ret);
		g_ovcs_id = -1;
		release_fixup_nodes();
		return ret;
	}

	pr_info("haotian_front_cam_dtbo: applied front camera OV32B40 DT overlay (ovcs_id=%d)\n",
		g_ovcs_id);
	return 0;
}

static void __exit haotian_front_cam_dtbo_exit(void)
{
	if (g_ovcs_id >= 0) {
		of_overlay_remove(&g_ovcs_id);
		g_ovcs_id = -1;
	}
	release_fixup_nodes();
}

module_init(haotian_front_cam_dtbo_init);
module_exit(haotian_front_cam_dtbo_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Haotian Mainline");
MODULE_DESCRIPTION("Xiaomi 15 Pro (haotian) live DT overlay for front camera OV32B40");
