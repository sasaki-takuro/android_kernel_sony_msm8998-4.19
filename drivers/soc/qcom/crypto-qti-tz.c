// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/module.h>
#include <linux/string.h>
#include <asm/cacheflush.h>
#include <soc/qcom/scm.h>
#include <soc/qcom/qtee_shmbridge.h>
#include <linux/crypto-qti-common.h>
#include "crypto-qti-platform.h"
#include "crypto-qti-tz.h"

#ifdef CONFIG_ARCH_SONY_YOSHINO
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include "crypto-qti-ice-regs.h"

/*
 * MSM8998 Android 9 Pie TZ (QSEE v0x1001000) implements legacy 4.4 PFK ICE SMCs
 * (TZ_ES_SET_ICE_KEY = 0x2, TZ_ES_INVALIDATE_ICE_KEY = 0x3) with slots 0..1
 * reserved for FDE and valid FBE slots in 2..31.
 */
#define TZ_ES_SET_ICE_KEY		0x2
#define TZ_ES_INVALIDATE_ICE_KEY	0x3
#define MIN_ICE_KEY_INDEX		2
#define MAX_ICE_KEY_INDEX		31
#define LEGACY_ICE_KEY_SIZE		32
#define LEGACY_ICE_SALT_SIZE		32
#define LEGACY_ICE_SALT_OFFSET		64
#define LEGACY_ICE_SHM_SIZE		128

#define TZ_ES_SET_ICE_KEY_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, TZ_ES_SET_ICE_KEY)

#define TZ_ES_INVALIDATE_ICE_KEY_ID \
	TZ_SYSCALL_CREATE_SMC_ID(TZ_OWNER_SIP, TZ_SVC_ES, \
				 TZ_ES_INVALIDATE_ICE_KEY)

#define TZ_ES_SET_ICE_KEY_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_5( \
		TZ_SYSCALL_PARAM_TYPE_VAL, \
		TZ_SYSCALL_PARAM_TYPE_BUF_RW, TZ_SYSCALL_PARAM_TYPE_VAL, \
		TZ_SYSCALL_PARAM_TYPE_BUF_RW, TZ_SYSCALL_PARAM_TYPE_VAL)

#define TZ_ES_INVALIDATE_ICE_KEY_PARAM_ID \
	TZ_SYSCALL_CREATE_PARAM_ID_1(TZ_SYSCALL_PARAM_TYPE_VAL)

#define SOMC_GCC_UFS_AXI_CBCR_PHYS		0x00175008UL
#define SOMC_GCC_UFS_ICE_CORE_CBCR_PHYS		0x0017600cUL
#define SOMC_CBCR_CLK_ENABLE			BIT(0)
#define SOMC_CBCR_HW_CTL			BIT(1)
#define SOMC_CBCR_CLK_OFF			BIT(31)

static DEFINE_MUTEX(somc_ice_cbcr_lock);
static void __iomem *somc_ice_cbcr_base;
static void __iomem *somc_axi_cbcr_base;

static int somc_ensure_ufs_ice_clks_ungated(
		struct crypto_vops_qti_entry *ice_entry)
{
	int wait;
	u32 val, ice_after = 0xffffffffU, axi_after = 0xffffffffU;

	mutex_lock(&somc_ice_cbcr_lock);
	if (!somc_ice_cbcr_base)
		somc_ice_cbcr_base = ioremap(SOMC_GCC_UFS_ICE_CORE_CBCR_PHYS, 4);
	if (!somc_axi_cbcr_base)
		somc_axi_cbcr_base = ioremap(SOMC_GCC_UFS_AXI_CBCR_PHYS, 4);

	if (somc_axi_cbcr_base) {
		val = readl_relaxed(somc_axi_cbcr_base);
		if ((val & SOMC_CBCR_HW_CTL) || !(val & SOMC_CBCR_CLK_ENABLE)) {
			val = (val & ~SOMC_CBCR_HW_CTL) | SOMC_CBCR_CLK_ENABLE;
			writel_relaxed(val, somc_axi_cbcr_base);
			mb();
		}
		for (wait = 0; wait < 200; wait++) {
			val = readl_relaxed(somc_axi_cbcr_base);
			if (!(val & SOMC_CBCR_CLK_OFF))
				break;
			udelay(1);
		}
		axi_after = val;
	}

	if (somc_ice_cbcr_base) {
		val = readl_relaxed(somc_ice_cbcr_base);
		if ((val & SOMC_CBCR_HW_CTL) || !(val & SOMC_CBCR_CLK_ENABLE)) {
			val = (val & ~SOMC_CBCR_HW_CTL) | SOMC_CBCR_CLK_ENABLE;
			writel_relaxed(val, somc_ice_cbcr_base);
			mb();
		}
		for (wait = 0; wait < 200; wait++) {
			val = readl_relaxed(somc_ice_cbcr_base);
			if (!(val & SOMC_CBCR_CLK_OFF))
				break;
			udelay(1);
		}
		ice_after = val;
	}
	mutex_unlock(&somc_ice_cbcr_lock);

	if ((ice_after & SOMC_CBCR_CLK_OFF) ||
	    (axi_after & SOMC_CBCR_CLK_OFF)) {
		pr_err("%s: UFS ICE clocks gated (ice_cbcr=0x%08x axi_cbcr=0x%08x)\n",
		       __func__, ice_after, axi_after);
		return -ETIMEDOUT;
	}

	if (ice_entry && ice_entry->icemmio_base)
		(void)ice_readl(ice_entry, ICE_REGS_VERSION);

	return 0;
}
#endif

unsigned int storage_type = SDCC_CE;

int crypto_qti_program_key(struct crypto_vops_qti_entry *ice_entry,
			   const struct blk_crypto_key *key,
			   unsigned int slot, unsigned int data_unit_mask,
			   int capid)
{
	int err = 0;
	uint32_t smc_id = 0;
	char *tzbuf = NULL;
	struct qtee_shm shm;
	struct scm_desc desc = {0};
#ifndef CONFIG_ARCH_SONY_YOSHINO
	int i;
	union {
		u8 bytes[BLK_CRYPTO_MAX_WRAPPED_KEY_SIZE];
		u32 words[BLK_CRYPTO_MAX_WRAPPED_KEY_SIZE / sizeof(u32)];
	} key_new;
#endif

#ifdef CONFIG_ARCH_SONY_YOSHINO
	if (slot < MIN_ICE_KEY_INDEX || slot > MAX_ICE_KEY_INDEX) {
		pr_err("%s: Invalid legacy ICE slot %u\n", __func__, slot);
		return -EINVAL;
	}
	if (key->size != (LEGACY_ICE_KEY_SIZE + LEGACY_ICE_SALT_SIZE)) {
		pr_err("%s: Unexpected key size %u for legacy ICE\n",
		       __func__, key->size);
		return -EINVAL;
	}

	err = qtee_shmbridge_allocate_shm(LEGACY_ICE_SHM_SIZE, &shm);
	if (err)
		return -ENOMEM;

	tzbuf = shm.vaddr;
	memset(tzbuf, 0, LEGACY_ICE_SHM_SIZE);
	memcpy(tzbuf, key->raw, LEGACY_ICE_KEY_SIZE);
	memcpy(tzbuf + LEGACY_ICE_SALT_OFFSET,
	       key->raw + LEGACY_ICE_KEY_SIZE, LEGACY_ICE_SALT_SIZE);
	dmac_flush_range(tzbuf, tzbuf + LEGACY_ICE_SHM_SIZE);

	smc_id = TZ_ES_SET_ICE_KEY_ID;
	desc.arginfo = TZ_ES_SET_ICE_KEY_PARAM_ID;
	desc.args[0] = slot;
	desc.args[1] = shm.paddr;
	desc.args[2] = LEGACY_ICE_KEY_SIZE;
	desc.args[3] = shm.paddr + LEGACY_ICE_SALT_OFFSET;
	desc.args[4] = LEGACY_ICE_SALT_SIZE;

	err = somc_ensure_ufs_ice_clks_ungated(ice_entry);
	if (!err) {
		err = scm_call2(smc_id, &desc);
		if (err)
			pr_err("%s: Legacy TZ_ES_SET_ICE_KEY error: %d slot %u\n",
			       __func__, err, slot);
	}

	memzero_explicit(tzbuf, LEGACY_ICE_SHM_SIZE);
	qtee_shmbridge_free_shm(&shm);

	return err;
#else
	err = qtee_shmbridge_allocate_shm(key->size, &shm);
	if (err)
		return -ENOMEM;

	tzbuf = shm.vaddr;

	memcpy(key_new.bytes, key->raw, key->size);
	if (!key->is_hw_wrapped) {
		for (i = 0; i < ARRAY_SIZE(key_new.words); i++)
			__cpu_to_be32s(&key_new.words[i]);
	}

	memcpy(tzbuf, key_new.bytes, key->size);
	dmac_flush_range(tzbuf, tzbuf + key->size);

	smc_id = TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_ID;
	desc.arginfo = TZ_ES_CONFIG_SET_ICE_KEY_CE_TYPE_PARAM_ID;
	desc.args[0] = slot;
	desc.args[1] = shm.paddr;
	desc.args[2] = key->size;
	desc.args[3] = ICE_CIPHER_MODE_XTS_256;
	desc.args[4] = data_unit_mask;
	desc.args[5] = storage_type;


	err = scm_call2_noretry(smc_id, &desc);
	if (err)
		pr_err("%s:SCM call Error: 0x%x slot %d\n",
				__func__, err, slot);

	qtee_shmbridge_free_shm(&shm);

	return err;
#endif
}

int crypto_qti_invalidate_key(
		struct crypto_vops_qti_entry *ice_entry, unsigned int slot)
{
	int err = 0;
	uint32_t smc_id = 0;
	struct scm_desc desc = {0};

#ifdef CONFIG_ARCH_SONY_YOSHINO
	if (slot < MIN_ICE_KEY_INDEX || slot > MAX_ICE_KEY_INDEX) {
		pr_err("%s: Invalid legacy ICE slot %u\n", __func__, slot);
		return -EINVAL;
	}

	smc_id = TZ_ES_INVALIDATE_ICE_KEY_ID;
	desc.arginfo = TZ_ES_INVALIDATE_ICE_KEY_PARAM_ID;
	desc.args[0] = slot;

	err = somc_ensure_ufs_ice_clks_ungated(ice_entry);
	if (err)
		return err;

	err = scm_call2(smc_id, &desc);
	if (err)
		pr_err("%s: Legacy TZ_ES_INVALIDATE_ICE_KEY error: %d slot %u\n",
		       __func__, err, slot);
	return err;
#else
	smc_id = TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_ID;

	desc.arginfo = TZ_ES_INVALIDATE_ICE_KEY_CE_TYPE_PARAM_ID;
	desc.args[0] = slot;
	desc.args[1] = storage_type;

	err = scm_call2_noretry(smc_id, &desc);
	if (err)
		pr_err("%s:SCM call Error: 0x%x\n", __func__, err);
	return err;
#endif
}

int crypto_qti_tz_raw_secret(const u8 *wrapped_key,
			     unsigned int wrapped_key_size, u8 *secret,
			     unsigned int secret_size)
{
	int err = 0;
	struct qtee_shm shm_key, shm_secret;
	uint32_t smc_id = 0;

	struct scm_desc desc = {0};
	char *tzbuf_key;

	err = qtee_shmbridge_allocate_shm(wrapped_key_size, &shm_key);
	if (err)
		return -ENOMEM;

	err = qtee_shmbridge_allocate_shm(secret_size, &shm_secret);
	if (err)
		return -ENOMEM;

	tzbuf_key = shm_key.vaddr;
	memcpy(tzbuf_key, wrapped_key, wrapped_key_size);
	dmac_flush_range(tzbuf_key, tzbuf_key + wrapped_key_size);

	smc_id = TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_ID;
	desc.arginfo = TZ_ES_RETRIEVE_RAW_SECRET_CE_TYPE_PARAM_ID;
	desc.args[0] = shm_key.paddr;
	desc.args[1] = wrapped_key_size;
	desc.args[2] = shm_secret.paddr;
	desc.args[3] = secret_size;

	memset(shm_secret.vaddr, 0, secret_size);
	dmac_flush_range(shm_secret.vaddr, shm_secret.vaddr + secret_size);

	err = scm_call2(smc_id, &desc);
	if (err) {
		pr_err("%s failed to retrieve raw secret\n", __func__, err);
		return err;
	}

	dmac_inv_range(shm_secret.vaddr, shm_secret.vaddr + secret_size);
	memcpy(secret, shm_secret.vaddr, secret_size);

	qtee_shmbridge_free_shm(&shm_key);
	qtee_shmbridge_free_shm(&shm_secret);

	return err;
}

static int crypto_qti_storage_type(unsigned int *s_type)
{
	char boot[20] = {'\0'};
	char *match = (char *)strnstr(saved_command_line,
				"androidboot.bootdevice=",
				strlen(saved_command_line));
	if (match) {
		memcpy(boot, (match + strlen("androidboot.bootdevice=")),
			sizeof(boot) - 1);
		if (strnstr(boot, "ufs", strlen(boot)))
			*s_type = UFS_CE;

		return 0;
	}
	return -EINVAL;
}

static int __init crypto_qti_init(void)
{
	return crypto_qti_storage_type(&storage_type);
}

module_init(crypto_qti_init);
