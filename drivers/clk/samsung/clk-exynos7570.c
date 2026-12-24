// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Clock Driver for Samsung Exynos 7570
 */

#include <linux/clk-provider.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include "clk.h"

#define EXYNOS7570_NR_CLKS	600
#define EXYNOS7570_CPUCL0_BASE	0x10900000

struct exynos7570_cpu_pll {
	struct clk_hw hw;
	void __iomem *base;
};

static const struct {
	unsigned long rate;
	u8 m, p, s;
} cpucl0_pms[] = {
	/* Enabled CPUCL0 levels from ECT PLL block (table_ver 6). */
	{  344500000UL, 159, 3, 2 },
	{  448500000UL, 207, 3, 2 },
	{  546000000UL, 126, 3, 1 },
	{  676000000UL, 156, 3, 1 },
	{  756600000UL, 291, 5, 1 },
	{  828750000UL, 255, 4, 1 },
	{  962000000UL, 222, 3, 1 },
	{ 1040000000UL, 120, 3, 0 },
	{ 1144000000UL, 132, 3, 0 },
	{ 1274000000UL, 147, 3, 0 },
	{ 1378000000UL, 159, 3, 0 },
	{ 1430000000UL, 165, 3, 0 },
};

static unsigned long cpucl0_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct exynos7570_cpu_pll *pll = container_of(hw, struct exynos7570_cpu_pll, hw);
	u32 con0 = readl(pll->base + 0x100);
	u32 m = (con0 >> 16) & 0x3ff;
	u32 p = (con0 >> 8) & 0x3f;
	u32 s = con0 & 0x7;

	if (!p)
		return 0;
	return ((26000000ULL * m) / p) >> s;
}

static long cpucl0_round_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long *parent_rate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(cpucl0_pms); i++) {
		if (cpucl0_pms[i].rate >= rate)
			return cpucl0_pms[i].rate;
	}
	return cpucl0_pms[ARRAY_SIZE(cpucl0_pms) - 1].rate;
}

static int cpucl0_set_rate(struct clk_hw *hw, unsigned long rate,
			   unsigned long parent_rate)
{
	struct exynos7570_cpu_pll *pll = container_of(hw, struct exynos7570_cpu_pll, hw);
	u32 con0, old_con0, old_lock, mux;
	int i, tries;
	u8 m, p, s;

	for (i = 0; i < ARRAY_SIZE(cpucl0_pms); i++) {
		if (cpucl0_pms[i].rate >= rate) {
			m = cpucl0_pms[i].m;
			p = cpucl0_pms[i].p;
			s = cpucl0_pms[i].s;
			break;
		}
	}
	if (i == ARRAY_SIZE(cpucl0_pms)) {
		pr_err("cpucl0: unsupported rate %lu\n", rate);
		return -EINVAL;
	}

	mux = readl(pll->base + 0x200);
	old_con0 = readl(pll->base + 0x100);
	old_lock = readl(pll->base + 0x000);

	/* Bypass to OSCCLK (mux bit 12 = 0) while relocking PLL */
	writel(mux & ~BIT(12), pll->base + 0x200);
	for (tries = 0; tries < 10000; tries++) {
		if (((readl(pll->base + 0x600) >> 12) & 0x3) == 1)
			break;
		cpu_relax();
	}
	if (tries == 10000) {
		pr_err("cpucl0: bypass switch timeout\n");
		writel(mux, pll->base + 0x200);
		return -ETIMEDOUT;
	}

	writel((u32)p * 150, pll->base + 0x000);
	con0 = old_con0;
	con0 &= ~((0x3ff << 16) | (0x3f << 8) | 0x7 | BIT(26));
	con0 |= (m << 16) | (p << 8) | s | BIT(5) | BIT(31);
	writel(con0, pll->base + 0x100);

	for (tries = 0; tries < 100000; tries++) {
		if (readl(pll->base + 0x100) & BIT(29))
			break;
		cpu_relax();
	}
	if (tries == 100000) {
		pr_err("cpucl0: PLL lock timeout for %lu (m=%u p=%u s=%u)\n",
		       rate, m, p, s);
		/* Restore the previous configuration and stay on its clock. */
		writel(old_lock, pll->base + 0x000);
		writel(old_con0, pll->base + 0x100);
		if (old_con0 & BIT(31)) {
			for (tries = 0; tries < 100000; tries++) {
				if (readl(pll->base + 0x100) & BIT(29))
					break;
				cpu_relax();
			}
			if (tries == 100000) {
				pr_err("cpucl0: old PLL did not relock, staying on OSCCLK\n");
				writel(mux & ~BIT(12), pll->base + 0x200);
				return -ETIMEDOUT;
			}
		}
		writel(mux | BIT(12), pll->base + 0x200);
		for (tries = 0; tries < 10000; tries++) {
			if (((readl(pll->base + 0x600) >> 12) & 0x3) == 2)
				break;
			cpu_relax();
		}
		return -ETIMEDOUT;
	}

	writel(mux | BIT(12), pll->base + 0x200);
	for (tries = 0; tries < 10000; tries++) {
		if (((readl(pll->base + 0x600) >> 12) & 0x3) == 2)
			break;
		cpu_relax();
	}
	if (tries == 10000) {
		pr_warn("cpucl0: mux switch timeout\n");
		return -ETIMEDOUT;
	}
	return 0;
}

static const struct clk_ops exynos7570_cpucl0_ops = {
	.recalc_rate = cpucl0_recalc_rate,
	.round_rate = cpucl0_round_rate,
	.set_rate = cpucl0_set_rate,
};

struct exynos7570_g3d_clk {
	struct clk_hw hw;
	void __iomem *mif;
	void __iomem *g3d;
};

static unsigned long exynos7570_pll14170_rate(void __iomem *con0)
{
	u32 val = readl(con0);
	u32 m = (val >> 16) & 0x3ff;
	u32 p = (val >> 8) & 0x3f;
	u32 s = val & 0x7;

	if (!p || !(val & BIT(31)))
		return 0;
	return ((26000000ULL * m) / p) >> s;
}

static unsigned long g3d_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct exynos7570_g3d_clk *g3d = container_of(hw, struct exynos7570_g3d_clk, hw);
	u32 user_mux, mux, div_cmu, div_bus;
	unsigned long pll_rate;

	user_mux = readl(g3d->g3d + 0x0204);
	if (!(user_mux & BIT(12)))
		return 26000000UL;

	mux = (readl(g3d->mif + 0x0228) >> 12) & 0x3;
	if (mux > 2)
		mux = 0;
	pll_rate = exynos7570_pll14170_rate(g3d->mif + 0x0100 + mux * 0x20);
	if (!pll_rate)
		return 26000000UL;

	div_cmu = (readl(g3d->mif + 0x0424) & 0xf) + 1;
	div_bus = (readl(g3d->g3d + 0x0400) & 0x7) + 1;
	return pll_rate / div_cmu / div_bus;
}

static void g3d_find_best(struct exynos7570_g3d_clk *g3d, unsigned long target,
			  u32 *best_mux, u32 *best_div_cmu, u32 *best_div_bus,
			  unsigned long *best_rate)
{
	unsigned long pll[3];
	unsigned long best_diff = ULONG_MAX;
	unsigned long lowest = ULONG_MAX;
	u32 m, dc, db, low_mux = 0, low_dc = 0, low_db = 0;

	for (m = 0; m < 3; m++)
		pll[m] = exynos7570_pll14170_rate(g3d->mif + 0x0100 + m * 0x20);

	*best_mux = 0;
	*best_div_cmu = 0;
	*best_div_bus = 0;
	*best_rate = 26000000UL;

	/*
	 * Pick the highest rate not exceeding the OPP target so the actual
	 * clock never exceeds the frequency the ECT voltage point covers.
	 * Remember the lowest realizable rate as a fallback when the target is
	 * below every candidate.
	 */
	for (m = 0; m < 3; m++) {
		if (!pll[m])
			continue;
		for (dc = 0; dc < 16; dc++) {
			for (db = 0; db < 8; db++) {
				unsigned long r = pll[m] / (dc + 1) / (db + 1);
				unsigned long diff;

				if (r > 1100000000UL)
					continue;
				if (r < lowest) {
					lowest = r;
					low_mux = m;
					low_dc = dc;
					low_db = db;
				}
				if (r > target)
					continue;
				diff = target - r;
				if (diff < best_diff) {
					best_diff = diff;
					*best_mux = m;
					*best_div_cmu = dc;
					*best_div_bus = db;
					*best_rate = r;
				}
			}
		}
	}

	if (best_diff == ULONG_MAX && lowest != ULONG_MAX) {
		*best_mux = low_mux;
		*best_div_cmu = low_dc;
		*best_div_bus = low_db;
		*best_rate = lowest;
	}
}

static long g3d_round_rate(struct clk_hw *hw, unsigned long rate,
			   unsigned long *parent_rate)
{
	struct exynos7570_g3d_clk *g3d = container_of(hw, struct exynos7570_g3d_clk, hw);
	u32 mux, dc, db;
	unsigned long best_rate;

	g3d_find_best(g3d, rate, &mux, &dc, &db, &best_rate);
	return best_rate;
}

static int g3d_set_rate(struct clk_hw *hw, unsigned long rate,
			unsigned long parent_rate)
{
	struct exynos7570_g3d_clk *g3d = container_of(hw, struct exynos7570_g3d_clk, hw);
	u32 mux, dc, db, val;
	unsigned long best_rate;

	g3d_find_best(g3d, rate, &mux, &dc, &db, &best_rate);

	writel(readl(g3d->mif + 0x0830) | BIT(0), g3d->mif + 0x0830);
	writel(readl(g3d->g3d + 0x0804) | 0x1ff, g3d->g3d + 0x0804);
	writel(readl(g3d->g3d + 0x0808) | 0x7f, g3d->g3d + 0x0808);

	val = (readl(g3d->g3d + 0x0404) & ~0x7) | 0x3;
	writel(val, g3d->g3d + 0x0404);

	val = (readl(g3d->mif + 0x0228) & ~(0x3 << 12)) | (mux << 12);
	writel(val, g3d->mif + 0x0228);

	val = (readl(g3d->mif + 0x0424) & ~0xf) | dc;
	writel(val, g3d->mif + 0x0424);

	val = (readl(g3d->g3d + 0x0400) & ~0x7) | db;
	writel(val, g3d->g3d + 0x0400);

	writel(readl(g3d->g3d + 0x0204) | BIT(12), g3d->g3d + 0x0204);
	return 0;
}

static const struct clk_ops exynos7570_g3d_ops = {
	.recalc_rate = g3d_recalc_rate,
	.round_rate = g3d_round_rate,
	.set_rate = g3d_set_rate,
};

struct exynos7570_mmc_clk {
	struct clk_hw hw;
	void __iomem *mif;
};

/* MMC0 CIU source: SHARED0/2 (mux=0) or SHARED2/2 (mux=1), then 10-bit div. */
static unsigned long mmc0_ciu_recalc_rate(struct clk_hw *hw,
					  unsigned long parent_rate)
{
	struct exynos7570_mmc_clk *mc = container_of(hw, struct exynos7570_mmc_clk, hw);
	u32 mux = readl(mc->mif + 0x024c);
	u32 con0 = (mux & BIT(12)) ? 0x0140 : 0x0100;
	unsigned long pll = exynos7570_pll14170_rate(mc->mif + con0);
	u32 ratio = (readl(mc->mif + 0x0448) & GENMASK(9, 0)) + 1;

	if (!pll)
		return 0;
	return pll / 2 / ratio;
}

static void mmc0_ciu_find_best(struct exynos7570_mmc_clk *mc,
			       unsigned long target, u32 *best_mux,
			       u32 *best_ratio, unsigned long *best_rate)
{
	unsigned long rates[2], best = 0, lowest = ULONG_MAX;
	u32 bmux = 0, bratio = 1, lmux = 0, lratio = 1;
	int m;
	u32 r;

	rates[0] = exynos7570_pll14170_rate(mc->mif + 0x0100) / 2;
	rates[1] = exynos7570_pll14170_rate(mc->mif + 0x0140) / 2;

	for (m = 0; m < 2; m++) {
		if (!rates[m])
			continue;
		for (r = 1; r <= 1024; r++) {
			unsigned long val = rates[m] / r;

			if (!val)
				break;
			if (val < lowest) {
				lowest = val;
				lmux = m;
				lratio = r;
			}
			if (val <= target) {
				if (val > best) {
					best = val;
					bmux = m;
					bratio = r;
				}
				break;
			}
		}
	}
	if (!best) {
		best = lowest;
		bmux = lmux;
		bratio = lratio;
	}
	*best_mux = bmux;
	*best_ratio = bratio;
	*best_rate = best;
}

static long mmc0_ciu_round_rate(struct clk_hw *hw, unsigned long rate,
				unsigned long *parent_rate)
{
	struct exynos7570_mmc_clk *mc = container_of(hw, struct exynos7570_mmc_clk, hw);
	u32 mux, ratio;
	unsigned long best;

	mmc0_ciu_find_best(mc, rate, &mux, &ratio, &best);
	return best;
}

static void mmc0_ciu_write_div(struct exynos7570_mmc_clk *mc, u32 ratio)
{
	u32 val = readl(mc->mif + 0x0448);
	int timeout;

	writel((val & ~GENMASK(9, 0)) | (ratio - 1), mc->mif + 0x0448);
	for (timeout = 0; timeout < 10000; timeout++) {
		if (!(readl(mc->mif + 0x0448) & BIT(25)))
			break;
		cpu_relax();
	}
}

static int mmc0_ciu_set_rate(struct clk_hw *hw, unsigned long rate,
			     unsigned long parent_rate)
{
	struct exynos7570_mmc_clk *mc = container_of(hw, struct exynos7570_mmc_clk, hw);
	u32 old_mux, new_mux, ratio, old_ratio, val;
	unsigned long best;
	int timeout;

	mmc0_ciu_find_best(mc, rate, &new_mux, &ratio, &best);
	old_mux = (readl(mc->mif + 0x024c) & BIT(12)) ? 1 : 0;
	old_ratio = (readl(mc->mif + 0x0448) & GENMASK(9, 0)) + 1;

	/* Keep muxgate and root gate enabled while reprogramming. */
	val = readl(mc->mif + 0x024c);
	if (!(val & BIT(21)))
		writel(val | BIT(21), mc->mif + 0x024c);
	val = readl(mc->mif + 0x0854);
	if (!(val & BIT(0)))
		writel(val | BIT(0), mc->mif + 0x0854);

	/*
	 * When changing source, lower the rate first (bigger ratio)
	 * before flipping the mux, then apply the final ratio.
	 */
	if (new_mux != old_mux && ratio > old_ratio)
		mmc0_ciu_write_div(mc, ratio);

	if (new_mux != old_mux) {
		val = readl(mc->mif + 0x024c);
		val = (val & ~BIT(12)) | (new_mux << 12);
		writel(val, mc->mif + 0x024c);
		for (timeout = 0; timeout < 10000; timeout++) {
			if (((readl(mc->mif + 0x064c) >> 12) & 0x3) ==
			    (1U << new_mux))
				break;
			cpu_relax();
		}
	}

	if (ratio != old_ratio || new_mux != old_mux) {
		if (!(new_mux != old_mux && ratio > old_ratio))
			mmc0_ciu_write_div(mc, ratio);
	}
	return 0;
}

static const struct clk_ops exynos7570_mmc_ciu_ops = {
	.recalc_rate = mmc0_ciu_recalc_rate,
	.round_rate = mmc0_ciu_round_rate,
	.set_rate = mmc0_ciu_set_rate,
};

static struct clk_hw_onecell_data *exynos7570_clk_data;

static void __init exynos7570_cmu_init(struct device_node *np)
{
	void __iomem *reg_base;
	struct clk_hw *osc_hw;
	int i;

	reg_base = of_iomap(np, 0);
	if (!reg_base) {
		pr_err("%s: failed to map registers\n", __func__);
		return;
	}

	exynos7570_clk_data = kzalloc(struct_size(exynos7570_clk_data, hws,
						  EXYNOS7570_NR_CLKS), GFP_KERNEL);
	if (!exynos7570_clk_data)
		return;

	exynos7570_clk_data->num = EXYNOS7570_NR_CLKS;

	osc_hw = clk_hw_register_fixed_rate(NULL, "oscclk", NULL, 0, 26000000);
	if (IS_ERR(osc_hw)) {
		pr_err("%s: failed to register oscclk\n", __func__);
		return;
	}

	for (i = 0; i < EXYNOS7570_NR_CLKS; i++)
		exynos7570_clk_data->hws[i] = osc_hw;

	exynos7570_clk_data->hws[2] = clk_hw_register_fixed_rate(NULL, "usb_phy_60m", NULL, 0, 60000000);
	{
		struct exynos7570_mmc_clk *mc = kzalloc(sizeof(*mc), GFP_KERNEL);

		if (mc) {
			struct clk_init_data init = {
				.name = "mmc0_ciu",
				.ops = &exynos7570_mmc_ciu_ops,
			};
			mc->mif = reg_base;
			mc->hw.init = &init;
			if (clk_hw_register(NULL, &mc->hw) == 0)
				exynos7570_clk_data->hws[3] = &mc->hw;
			else
				exynos7570_clk_data->hws[3] = clk_hw_register_fixed_rate(NULL, "mmc0_ciu", NULL, 0, 698750000);
		}
	}
	exynos7570_clk_data->hws[6] = clk_hw_register_fixed_rate(NULL, "usb_phy_20m", NULL, 0, 20000000);
	{
		void __iomem *cpu_base = ioremap(EXYNOS7570_CPUCL0_BASE, 0x1000);
		struct exynos7570_cpu_pll *pll = kzalloc(sizeof(*pll), GFP_KERNEL);

		if (cpu_base && pll) {
			struct clk_init_data init = {
				.name = "cpucl0_pll",
				.ops = &exynos7570_cpucl0_ops,
			};
			pll->base = cpu_base;
			pll->hw.init = &init;
			if (clk_hw_register(NULL, &pll->hw) == 0)
				exynos7570_clk_data->hws[4] = &pll->hw;
		}
	}
	{
		void __iomem *g3d_base = ioremap(0x11460000, 0x1000);
		struct exynos7570_g3d_clk *g3d = kzalloc(sizeof(*g3d), GFP_KERNEL);

		if (g3d_base && g3d) {
			struct clk_init_data init = {
				.name = "g3d_clk",
				.ops = &exynos7570_g3d_ops,
			};
			g3d->mif = reg_base;
			g3d->g3d = g3d_base;
			g3d->hw.init = &init;
			if (clk_hw_register(NULL, &g3d->hw) == 0) {
				exynos7570_clk_data->hws[5] = &g3d->hw;
				pr_info("G3D: shared0=%lu shared1=%lu shared2=%lu cur=%lu\n",
					exynos7570_pll14170_rate(reg_base + 0x0100),
					exynos7570_pll14170_rate(reg_base + 0x0120),
					exynos7570_pll14170_rate(reg_base + 0x0140),
					g3d_recalc_rate(&g3d->hw, 0));
			}
		}
	}

	of_clk_add_hw_provider(np, of_clk_hw_onecell_get, exynos7570_clk_data);
	writel(readl(reg_base + 0x024C) | BIT(21), reg_base + 0x024C);
	writel(readl(reg_base + 0x0854) | BIT(0), reg_base + 0x0854);
	/* USB20DRD refclk: MIF mux source 1, div 10 (20MHz), gate on */
	writel((readl(reg_base + 0x0254) | BIT(12) | BIT(21)) & ~BIT(27),
	       reg_base + 0x0254);
	writel((readl(reg_base + 0x0450) & ~GENMASK(3, 0)) | 9, reg_base + 0x0450);
	writel(readl(reg_base + 0x085C) | BIT(0), reg_base + 0x085C);
	{
		void __iomem *fsys = ioremap(0x13730000, 0x2000);
		if (fsys) {
			/*
			 * Drive WPLL_USB from the AP branch before the PHY selects
			 * CLKCORE. Stock does this via pwrcal when the PHY enables
			 * the usb_pll clock; without it CLKCORE has no 20MHz and
			 * the PHY never enumerates.
			 */
			{
				u32 con1 = readl(fsys + 0x1004);
				u32 tcxo = 0;
				void __iomem *pmu = ioremap(0x11c80000, 0x9000);

				if (pmu) {
					tcxo = readl(pmu + 0x7824);
					iounmap(pmu);
				}
				con1 |= BIT(0);		/* SEL=1: AP branch */
				if (tcxo & BIT(8))
					con1 |= BIT(3);	/* 52MHz FREF */
				else
					con1 &= ~BIT(3);	/* 26MHz FREF */
				con1 |= BIT(1);		/* WPLL_EN */
				writel(con1, fsys + 0x1004);
				udelay(20);
				con1 |= BIT(2);		/* AFC_START */
				writel(con1, fsys + 0x1004);
				udelay(60);
				/* Release the WLBT request while AP owns WPLL. */
				writel(readl(fsys + 0x1000) & ~BIT(0), fsys + 0x1000);
			}
			/* USBPLL_CON0 is status/request (REQ/ACK), not a control reg. */
			/* PHY clock user mux: source 1 (60MHz), clear low-power source 0 */
			writel((readl(fsys + 0x0230) | BIT(12)) & ~BIT(27), fsys + 0x0230);
			writel(readl(fsys + 0x0804) | 0x01ffffff, fsys + 0x0804);
			writel(readl(fsys + 0x0814) | BIT(0), fsys + 0x0814);
			writel(readl(fsys + 0x0828) | BIT(0), fsys + 0x0828);
			writel(readl(fsys + 0x0830) | BIT(0), fsys + 0x0830);
			writel(readl(fsys + 0x083C) | BIT(0), fsys + 0x083C);
			/* MIF_BUSD bit 5 = ACLK_PDMA0 (DMAC used by I2S). */
			{
				void __iomem *mif = ioremap(0x10460000, 0x1000);
				if (mif) {
					writel(readl(mif + 0x0810) | BIT(5), mif + 0x0810);
					iounmap(mif);
				}
			}
			/* Enable GPIO_NFC (bit 8, 139c0000) and all I2C gates in CMU_PERI */
			{
				void __iomem *peri = ioremap(0x101F0000, 0x1000);
				if (peri) {
					writel(readl(peri + 0x0810) | 0x03fc0100, peri + 0x0810);
					iounmap(peri);
				}
			}
		}
	}
	pr_info("exynos7570-clock: minimal CMU registered at %p\n", reg_base);
	{
		/* TEMP: audio clock/power state; never touch an IP with its gate off. */
		void __iomem *aud = ioremap(0x148D0000, 0x1000);
		void __iomem *pmu = ioremap(0x11C80000, 0x8000);

		if (aud) {
			/*
			 * TEMP until the real CMU driver exists: AUD_PLL is left
			 * at 98.304 MHz by the bootloader, MI2S divider is 1.
			 * Give I2S 12.288 MHz so 48 kHz works with the fixed
			 * clock the DT hands to snd-soc-samsung.
			 */
			writel((readl(aud + 0x040C) & ~0xf) | 0x3, aud + 0x040C);
			pr_info("AUDREG: pll_con0=%#x mux=%#x mi2sdiv=%#x gate=%#x\n",
				readl(aud + 0x01C0), readl(aud + 0x0204),
				readl(aud + 0x040C), readl(aud + 0x082C));
		}
		if (pmu) {
			pr_info("AUDREG: pmu_dispaud cfg=%#x status=%#x\n",
				readl(pmu + 0x4020), readl(pmu + 0x4024));
			pr_info("G3D: pmu_g3d before cfg=%#x status=%#x\n",
				readl(pmu + 0x4000), readl(pmu + 0x4004));
			if ((readl(pmu + 0x4004) & 0xf) != 0xf) {
				int tries = 1000;
				writel(0xf, pmu + 0x4000);
				while ((readl(pmu + 0x4004) & 0xf) != 0xf && --tries > 0)
					cpu_relax();
				pr_info("G3D: pmu_g3d after cfg=%#x status=%#x\n",
					readl(pmu + 0x4000), readl(pmu + 0x4004));
			}
		}
		iounmap(aud);
		iounmap(pmu);
	}
}

CLK_OF_DECLARE(exynos7570_cmu, "samsung,exynos7570-clock", exynos7570_cmu_init);
