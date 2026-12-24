/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos SMC call helper.
 *
 * The stock Samsung 3.18 kernel implemented this with a custom
 * __exynos_smc assembly stub.  On mainline we can use the generic
 * arm_smccc_smc() wrapper from the SMCCC infrastructure.
 */

#ifndef __LINUX_SMC_H__
#define __LINUX_SMC_H__

#include <linux/arm-smccc.h>

static inline int exynos_smc(unsigned long cmd, unsigned long arg1,
			     unsigned long arg2, unsigned long arg3)
{
	struct arm_smccc_res res;

	arm_smccc_smc(cmd, arg1, arg2, arg3, 0, 0, 0, 0, &res);

	return (int)res.a0;
}

#endif /* __LINUX_SMC_H__ */
