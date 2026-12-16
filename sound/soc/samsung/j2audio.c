// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal cod9002x codec + machine driver for the Samsung J2 Core (Exynos 7570).
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

#include "i2s.h"

#define PMIC_ID		1
#define CODEC_ID	3

#define BIT_(n)		(1U << (n))

#define R_DAC_DIG	0x40
#define R_FORMAT	0x41
#define R_MIX_DA2	0x37
#define R_VOL_SPK	0x39
#define R_DAC1		0x50
#define R_DAC_LVOL	0x51
#define R_DAC_RVOL	0x52
#define R_DNC1		0x54
#define R_CHOP_DA	0x76
#define R_PWAUTO_DA	0x17
#define R_CTRL_SPKS1	0xDD

static struct i2c_adapter *cod_adap;

static int cod_write(u8 reg, u8 val)
{
	struct i2c_msg msg = {
		.addr = (CODEC_ID << 8) | reg,
		.flags = 0,
		.len = 1,
		.buf = &val,
	};
	int ret = i2c_transfer(cod_adap, &msg, 1);

	return ret == 1 ? 0 : -EIO;
}

static int cod_read(u8 reg, u8 *val)
{
	struct i2c_msg msg = {
		.addr = (CODEC_ID << 8) | reg,
		.flags = I2C_M_RD,
		.len = 1,
		.buf = val,
	};
	int ret = i2c_transfer(cod_adap, &msg, 1);

	return ret == 1 ? 0 : -EIO;
}

static int cod_update(u8 reg, u8 mask, u8 val)
{
	u8 old;
	int ret = cod_read(reg, &old);

	if (ret < 0)
		return ret;
	old = (old & ~mask) | (val & mask);

	return cod_write(reg, old);
}

static const struct {
	u8 reg, val;
} cod_init_seq[] = {
	{ 0x81, 0x02 }, { 0x81, 0x43 }, { 0x83, 0x00 }, { 0x84, 0x31 },
	{ 0x91, 0xA0 }, { 0x96, 0x47 }, { 0x97, 0x02 }, { 0x42, 0x0C },
	{ 0x75, 0x3D },
	{ 0x43, 0x18 }, { 0x44, 0x18 },
	{ 0x20, 0xA0 }, { 0x21, 0xA0 }, { 0x22, 0xA0 }, { 0x5A, 0x18 },
};

static int cod_init(void)
{
	void __iomem *gpz;
	void __iomem *mix;
	u8 l13 = 0;
	int i, ret;

	/* Enable PMIC LDO13 (cod9002x VDD) via Speedy */
	{
		struct i2c_msg rmsg = {
			.addr = (PMIC_ID << 8) | 0x2C,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = &l13,
		};
		if (i2c_transfer(cod_adap, &rmsg, 1) == 1 && (l13 & 0xc0) == 0) {
			u8 val = l13 | 0xc0;
			struct i2c_msg wmsg = {
				.addr = (PMIC_ID << 8) | 0x2C,
				.flags = 0,
				.len = 1,
				.buf = &val,
			};
			i2c_transfer(cod_adap, &wmsg, 1);
			msleep(30);
		}
	}

	/* Mux gpz1-0,2,3 (i2s-pmic-bus) and gpz1-4 (i2s-codec-clk) at +0x00 */
	gpz = ioremap(0x148C0000, 0x100);
	if (gpz) {
		u32 con = readl(gpz + 0x00);

		con = (con & ~0x000fff0f) | 0x00022202;
		writel(con, gpz + 0x00);
		iounmap(gpz);
	}

	/* Configure s1403x audmixer: AP0 (32fs 16-bit I2S) -> MIX1 -> codec */
	mix = ioremap(0x14880000, 0x200);
	if (mix) {
		writel(0x00, mix + 0x08);
		writel(0x00, mix + 0x64);
		writel(0x09, mix + 0x3c);
		writel(0x08, mix + 0x40);
		writel(0x01, mix + 0x00);
		udelay(10);
		writel(0x03, mix + 0x00);
		iounmap(mix);
	}

	for (i = 0; i < ARRAY_SIZE(cod_init_seq); i++) {
		ret = cod_write(cod_init_seq[i].reg, cod_init_seq[i].val);
		if (ret < 0)
			return ret;
		if (cod_init_seq[i].reg == 0x81 && cod_init_seq[i].val == 0x02)
			msleep(2);
	}

	cod_write(0x10, 0x30);
	cod_update(0x71, 0x3F, (3 << 4) | (3 << 2) | 1);
	cod_update(0xD0, 0x33, 0x22);
	cod_update(0xD1, 0x03, 0x02);
	cod_update(0xD2, 0x33, 0x22);
	cod_update(0xD3, 0x33, 0x22);
	return 0;
}

static int cod_spk_on(void)
{
	cod_update(R_CHOP_DA, BIT_(2), BIT_(2));
	cod_update(R_DAC1, BIT_(1), BIT_(1));
	cod_write(R_CTRL_SPKS1, 0x82);

	cod_write(0xD4, 0x00);
	cod_write(0xD5, 0x00);
	cod_update(R_DNC1, BIT_(7), 0);

	cod_update(R_MIX_DA2, BIT_(3) | BIT_(2), 0);
	cod_update(R_VOL_SPK, 0x1f, 0x00);
	cod_update(R_PWAUTO_DA, BIT_(4) | BIT_(2), BIT_(4) | BIT_(2));
	/*
	 * Only the left channel into the speaker: summing L+R (bit 2) clipped
	 * and hissed at these gains. Trade-off: stereo music plays its left
	 * channel only.
	 */
	cod_update(R_MIX_DA2, BIT_(3) | BIT_(2), BIT_(3));
	cod_write(R_DNC1, 0x00);
	msleep(135);
	cod_update(R_VOL_SPK, 0x1f, 0x0c);
	cod_write(R_DAC_LVOL, 0x2c);
	cod_write(R_DAC_RVOL, 0x2c);

	/* 24-bit, 64fs, I2S (mixer<->codec fixed at 24-bit 64fs) */
	cod_write(R_FORMAT, 0xA8);

	cod_update(R_DAC_DIG, BIT_(5), BIT_(5));
	cod_update(R_DAC_DIG, BIT_(4), 0);
	cod_update(R_DAC_DIG, BIT_(4), BIT_(4));
	cod_update(R_DAC1, BIT_(1), 0);
	return 0;
}

static int cod_dai_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	u8 val = 0;

	if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) == SND_SOC_DAIFMT_I2S)
		val |= BIT_(3);
	else if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) == SND_SOC_DAIFMT_LEFT_J)
		val |= BIT_(2);
	else
		return -EINVAL;

	if ((fmt & SND_SOC_DAIFMT_INV_MASK) == SND_SOC_DAIFMT_IB_IF)
		val |= BIT_(1) | BIT_(0);

	return cod_update(R_FORMAT, 0x0f, val);
}

static int cod_dai_mute(struct snd_soc_dai *dai, int mute, int dir)
{
	if (dir != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;

	return cod_update(R_DAC1, BIT_(1), mute ? BIT_(1) : 0);
}

static const struct snd_soc_dai_ops cod_dai_ops = {
	.set_fmt = cod_dai_set_fmt,
	.mute_stream = cod_dai_mute,
};

static struct snd_soc_dai_driver cod_dai = {
	.name = "cod9002x-hifi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &cod_dai_ops,
	.symmetric_rate = 1,
};

static const struct snd_soc_component_driver cod_component = {
	.name = "cod9002x-codec",
};

static int j2_hw_params(struct snd_pcm_substream *substream,
			struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	ret = snd_soc_dai_set_sysclk(cpu_dai, SAMSUNG_I2S_CDCLK,
				     96, SND_SOC_CLOCK_OUT);
	if (ret < 0)
		return ret;

	return snd_soc_dai_set_clkdiv(cpu_dai, SAMSUNG_I2S_DIV_BCLK, 32);
}

static const struct snd_soc_ops j2_ops = {
	.hw_params = j2_hw_params,
};

SND_SOC_DAILINK_DEFS(j2spk,
	DAILINK_COMP_ARRAY(COMP_CPU("samsung-i2s")),
	DAILINK_COMP_ARRAY(COMP_CODEC("cod9002x-codec", "cod9002x-hifi")),
	DAILINK_COMP_ARRAY(COMP_PLATFORM("148a0000.i2s")));

static struct snd_soc_dai_link j2_link = {
	.name = "cod9002x",
	.stream_name = "Speaker",
	.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
		   SND_SOC_DAIFMT_CBC_CFC,
	.ops = &j2_ops,
	SND_SOC_DAILINK_REG(j2spk),
};

static struct snd_soc_card j2_card = {
	.name = "j2core",
	.owner = THIS_MODULE,
	.dai_link = &j2_link,
	.num_links = 1,
};

static int j2_probe(struct platform_device *pdev)
{
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "samsung,exynos-speedy");
	if (!np)
		return -ENODEV;
	cod_adap = of_get_i2c_adapter_by_node(np);
	of_node_put(np);
	if (!cod_adap)
		return -EPROBE_DEFER;

	ret = cod_init();
	if (ret < 0)
		goto err;
	ret = cod_spk_on();
	if (ret < 0)
		goto err;

	ret = snd_soc_register_component(&pdev->dev, &cod_component, &cod_dai, 1);
	if (ret < 0)
		goto err;

	j2_card.dev = &pdev->dev;
	ret = snd_soc_register_card(&j2_card);
	if (ret < 0) {
		snd_soc_unregister_component(&pdev->dev);
		goto err;
	}
	dev_info(&pdev->dev, "j2 speaker card registered\n");
	return 0;

err:
	dev_err(&pdev->dev, "failed: %d\n", ret);
	i2c_put_adapter(cod_adap);
	cod_adap = NULL;
	return ret;
}

static void j2_remove(struct platform_device *pdev)
{
	snd_soc_unregister_card(&j2_card);
	snd_soc_unregister_component(&pdev->dev);
	if (cod_adap)
		i2c_put_adapter(cod_adap);
}

static struct platform_driver j2_drv = {
	.probe = j2_probe,
	.remove = j2_remove,
	.driver = { .name = "cod9002x-codec" },
};

static struct platform_device *j2_pdev;

static int __init j2_init(void)
{
	int ret = platform_driver_register(&j2_drv);

	if (ret < 0)
		return ret;
	j2_pdev = platform_device_register_simple("cod9002x-codec", -1, NULL, 0);
	if (IS_ERR(j2_pdev)) {
		platform_driver_unregister(&j2_drv);
		return PTR_ERR(j2_pdev);
	}
	return 0;
}

static void __exit j2_exit(void)
{
	platform_device_unregister(j2_pdev);
	platform_driver_unregister(&j2_drv);
}

module_init(j2_init);
module_exit(j2_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Minimal cod9002x speaker driver for J2 Core");
