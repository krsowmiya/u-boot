// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include <blk.h>
#include <bootstage.h>
#include <clk.h>
#include <cpu_func.h>
#include <asm/io.h>
#include <asm/sections.h>
#include <asm/global_data.h>
#include <asm/system.h>
#include <asm/armv8/mmu.h>
#include <dm/uclass.h>
#include <init.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <malloc.h>
#include <memalign.h>
#include <mach/qclib.h>
#include <mach/spl.h>
#include <mmc.h>
#include <part.h>
#include <part_efi.h>
#include <spl.h>
#include <atf_common.h>
#include <time.h>

DECLARE_GLOBAL_DATA_PTR;

#if defined(CONFIG_SPL_BUILD)
struct shikra_spl_mmc_timing {
	unsigned long device_probe_us;
	unsigned long mmc_init_us;
	unsigned int mode;
	unsigned int bus_width;
	unsigned int clock;
	bool valid;
};

static struct shikra_spl_mmc_timing shikra_mmc_timing;
#endif

/*
 * Cache enough 512-byte blocks to hold the full GPT entry array.
 * This avoids repeated GPT entry-table reads while scanning partitions.
 */
#define SHIKRA_SPL_GPT_PTE_SECTOR_SIZE	512
#define SHIKRA_SPL_GPT_PTE_BLOCKS \
	DIV_ROUND_UP(CONFIG_EFI_PARTITION_ENTRIES_NUMBERS * GPT_ENTRY_SIZE, \
		     SHIKRA_SPL_GPT_PTE_SECTOR_SIZE)

/*
 * RPM code and data RAM. Defined outside CONFIG_SPL_BUILD since
 * qcom_spl_soc_rpm_reset() below needs them unconditionally.
 */
#define SHIKRA_SPL_RPM_CODE_BASE		0x04600000UL
#define SHIKRA_SPL_RPM_CODE_SIZE		0x00030000UL
#define SHIKRA_SPL_RPM_DATA_RAM_BASE		0x04690000UL
#define SHIKRA_SPL_RPM_DATA_RAM_SIZE		0x00014000UL

#if defined(CONFIG_SPL_BUILD)
/*
 * The SPL device tree does not describe the complete early physical layout,
 * so use Shikra's fixed map when enabling the MMU.
 */
#define SHIKRA_SPL_DEVICE_REG_LOW_BASE	0x00200000UL
#define SHIKRA_SPL_SYSTEM_IMEM_BASE		0x0c100000UL
#define SHIKRA_SPL_SYSTEM_IMEM_SIZE		0x00020000UL
#define SHIKRA_SPL_BOOTIMEM_BASE		0x0c200000UL
#define SHIKRA_SPL_BOOTIMEM_SIZE		0x00180000UL
#define SHIKRA_SPL_DEVICE_REG_HIGH_BASE	(SHIKRA_SPL_BOOTIMEM_BASE + \
						 SHIKRA_SPL_BOOTIMEM_SIZE)
#define SHIKRA_SPL_DDR_BASE			0x80000000UL
#define SHIKRA_SPL_DDR_SIZE			0x80000000UL
#define SHIKRA_SPL_DDR2_BASE			0x880000000ULL
#define SHIKRA_SPL_DDR2_SIZE			(SZ_32G - SZ_2G)
#define SHIKRA_SPL_DEVICE_REG_LOW_SIZE		(SHIKRA_SPL_SYSTEM_IMEM_BASE - \
						 SHIKRA_SPL_DEVICE_REG_LOW_BASE)
#define SHIKRA_SPL_DEVICE_REG_HIGH_SIZE	(SHIKRA_SPL_DDR_BASE - \
						 SHIKRA_SPL_DEVICE_REG_HIGH_BASE)

static struct mm_region shikra_spl_mem_map[] = {
	{
		.virt = SHIKRA_SPL_DEVICE_REG_LOW_BASE,
		.phys = SHIKRA_SPL_DEVICE_REG_LOW_BASE,
		.size = SHIKRA_SPL_DEVICE_REG_LOW_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_DEVICE_NGNRNE) |
			 PTE_BLOCK_NON_SHARE,
	}, {
		/*
		 * RPM code RAM. Overlaps the device region above; map_range()
		 * splits the existing block descriptor and this entry's
		 * narrower, cacheable attrs win for its sub-range.
		 */
		.virt = SHIKRA_SPL_RPM_CODE_BASE,
		.phys = SHIKRA_SPL_RPM_CODE_BASE,
		.size = SHIKRA_SPL_RPM_CODE_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
			 PTE_BLOCK_NON_SHARE,
	}, {
		/* RPM data RAM, same reasoning as above. */
		.virt = SHIKRA_SPL_RPM_DATA_RAM_BASE,
		.phys = SHIKRA_SPL_RPM_DATA_RAM_BASE,
		.size = SHIKRA_SPL_RPM_DATA_RAM_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
			 PTE_BLOCK_NON_SHARE,
	}, {
		.virt = SHIKRA_SPL_SYSTEM_IMEM_BASE,
		.phys = SHIKRA_SPL_SYSTEM_IMEM_BASE,
		.size = SHIKRA_SPL_SYSTEM_IMEM_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
			 PTE_BLOCK_INNER_SHARE,
	}, {
		/* SPL and QCLIB execute directly from BOOT_IMEM. */
		.virt = SHIKRA_SPL_BOOTIMEM_BASE,
		.phys = SHIKRA_SPL_BOOTIMEM_BASE,
		.size = SHIKRA_SPL_BOOTIMEM_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
			 PTE_BLOCK_INNER_SHARE,
	}, {
		.virt = SHIKRA_SPL_DEVICE_REG_HIGH_BASE,
		.phys = SHIKRA_SPL_DEVICE_REG_HIGH_BASE,
		.size = SHIKRA_SPL_DEVICE_REG_HIGH_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_DEVICE_NGNRNE) |
			 PTE_BLOCK_NON_SHARE,
	}, {
		.virt = SHIKRA_SPL_DDR_BASE,
		.phys = SHIKRA_SPL_DDR_BASE,
		.size = SHIKRA_SPL_DDR_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL_NC) |
			 PTE_BLOCK_INNER_SHARE,
	}, {
		.virt = SHIKRA_SPL_DDR2_BASE,
		.phys = SHIKRA_SPL_DDR2_BASE,
		.size = SHIKRA_SPL_DDR2_SIZE,
		.attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL_NC) |
			 PTE_BLOCK_INNER_SHARE,
	}, {
		0,
	}
};

struct mm_region *qcom_spl_mem_map(void)
{
	return shikra_spl_mem_map;
}

u64 get_page_table_size(void)
{
	return SZ_64K;
}

int arm_reserve_mmu(void)
{
#if !(CONFIG_IS_ENABLED(SYS_ICACHE_OFF) && CONFIG_IS_ENABLED(SYS_DCACHE_OFF))
	mem_map = qcom_spl_mem_map();
	gd->arch.tlb_size = PGTABLE_SIZE;
	gd->arch.tlb_addr = (unsigned long)memalign(SZ_64K, gd->arch.tlb_size);
	if (!gd->arch.tlb_addr)
		return -ENOMEM;
#endif

	return 0;
}
#endif

#define IPQ_SPL_BOOTCFG_REG_ADDR	0x1B46070
#define IPQ_SPL_BOOTCFG_DEV_MASK	GENMASK(5, 1)
#define IPQ_SPL_BOOTCFG_DEV_SHFT	0x1

#define SHIKRA_DDR_INFORMATION		"ddr_information"
#define SHIKRA_DDR_TRAINING_DATA	"ddr_training_data"
#define SHIKRA_DDR_SR_EXIT		"ddr_sr_exit"
#define SHIKRA_PMIC_COCOS		"pmic_cocos"
#define SHIKRA_PMIC_WAILUA		"pmic_wailua"
#define SHIKRA_DCB_LP4			"dcb_lp4"
#define SHIKRA_DCB_LP5			"dcb_lp5"
#define SHIKRA_ECC			"ecc"

#define SHIKRA_PMIC_COCOS_SIZE		0xbc00
#define SHIKRA_PMIC_WAILUA_SIZE	0x6000
#define SHIKRA_DCB_LP4_SIZE		0x5800
#define SHIKRA_DCB_LP5_SIZE		0x5800
#define SHIKRA_ECC_SIZE			0x400

#define SHIKRA_SHRM2_SPROC_CTRL_ADDR			0x0c36000
#define SHIKRA_SHRM2_SPROC_CTRL_CORE_SW_RESET_BMSK	BIT(1)
#define SHIKRA_SHRM2_SPROC_CTRL_DEBUG_SW_RESET_BMSK	BIT(3)

/* GCC_APCS_MISC contains the RPM reset control bit. */
#define SHIKRA_GCC_APCS_MISC_ADDR			0x01491000
#define SHIKRA_GCC_APCS_MISC_RPM_RESET_BMSK		BIT(0)

#define SHIKRA_RPM_STAGING_ADDR			0x04690000
#define SHIKRA_RPM_STAGING_SIZE			0x1363c

#define SHIKRA_TCSR_BOOT_MISC_DETECT_ADDR	0x003d3000
#define SHIKRA_TCSR_BOOT_MISC_DETECT_MASK	(BIT(4) | BIT(5))

#define QCOM_SPL_FIT_IMG_PARTITION	"uefi_a"

enum {
	IPQ_SPL_BOOTCFG_DEV_MMC = 0x0,
	IPQ_SPL_BOOTCFG_DEV_SD_EMMC	= 0x1,
};

#if defined(CONFIG_SPL_BUILD)
/**
 * shikra_prepare_qup_clocks() - Enable QUP wrapper clocks.
 *
 * Enable wrapper clocks before detecting the QUP firmware state.
 *
 * Return: 0 on success, or a negative error code.
 */
static int shikra_prepare_qup_clocks(void)
{
	struct clk_bulk clks;
	struct uclass *uc;
	struct udevice *dev;
	int ret;

	ret = uclass_get(UCLASS_MISC, &uc);
	if (ret)
		return ret;

	uclass_foreach_dev(dev, uc) {
		if (!device_is_compatible(dev, "qcom,geni-se-qup"))
			continue;

		ret = clk_get_bulk(dev, &clks);
		if (ret)
			return ret;

		ret = clk_enable_bulk(&clks);
		if (ret)
			clk_release_bulk(&clks);

		return ret;
	}

	return -ENODEV;
}

/**
 * shikra_prepare_mmc() - Initialize the selected MMC boot device.
 *
 * Make the boot MMC device available before loading QUP firmware.
 *
 * Return: 0 on success, or a negative error code.
 */
static int shikra_prepare_mmc(u32 boot_device)
{
	struct udevice *dev;
	struct mmc *mmc;
	unsigned long start;
	int seq, ret;

	switch (boot_device) {
	case BOOT_DEVICE_MMC1:
		seq = 0;
		break;
	case BOOT_DEVICE_MMC2:
		seq = 1;
		break;
	default:
		return -ENODEV;
	}


	start = timer_get_us();
	ret = uclass_get_device_by_seq(UCLASS_MMC, seq, &dev);
	shikra_mmc_timing.device_probe_us = timer_get_us() - start;


	if (ret)
		return ret;

	mmc = mmc_get_mmc_dev(dev);
	if (!mmc)
		return -ENODEV;


	start = timer_get_us();
	ret = mmc_init(mmc);
	shikra_mmc_timing.mmc_init_us = timer_get_us() - start;
	if (!ret) {
		shikra_mmc_timing.mode = mmc->selected_mode;
		shikra_mmc_timing.bus_width = mmc->bus_width;
		shikra_mmc_timing.clock = mmc->clock;
		shikra_mmc_timing.valid = true;
	}

	return ret;
}

/**
 * qcom_spl_prepare_qupfw_media() - Prepare media for QUPFW loading.
 * @boot_device: U-Boot boot-device identifier.
 *
 * Prepare media that must be initialized before QUP firmware loading.
 * Media without an early-preparation requirement are intentionally left as
 * placeholders and are handled by their SPL image loader later in the flow.
 *
 * Return: 0 on success, or a negative error code.
 */
static int qcom_spl_prepare_qupfw_media(u32 boot_device)
{
	switch (boot_device) {
	case BOOT_DEVICE_MMC1:
	case BOOT_DEVICE_MMC2:
		return shikra_prepare_mmc(boot_device);

	default:
		return -EOPNOTSUPP;
	}
}

/**
 * shikra_release_qupfw() - Free the QUP firmware buffer.
 *
 * Free the dynamic QUPFW buffer before allocating the MMU table.
 */
static void shikra_release_qupfw(void)
{
#if !IS_ENABLED(CONFIG_QCOM_GENI_MINICORE)
	struct uclass *uc;
	struct udevice *dev;
	void *fw;

	if (uclass_get(UCLASS_MISC, &uc))
		return;

	uclass_foreach_dev(dev, uc) {
		if (!device_is_compatible(dev, "qcom,geni-se-qup"))
			continue;

		fw = dev_get_priv(dev);
		if (fw)
			free(fw);
		return;
	}
#endif
}

void board_init_f(ulong dummy)
{
	int boot_device;
	int ret = 0;
#if CONFIG_IS_ENABLED(BLOCK_CACHE)
	struct block_cache_stats pre_ddr_cache_stats;
#endif

	memset(__bss_start, 0, __bss_end - __bss_start);

	gd->baudrate = CONFIG_BAUDRATE;

	qcom_spl_malloc_init_f();

	ret = spl_early_init();
	if (ret) {
		pr_debug("spl_early_init() failed (%d)\n", ret);
		goto fail;
	}

	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "spl_start");

	/*
	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "qup_clk_prep_start");
	*/

	ret = shikra_prepare_qup_clocks();
	if (ret) {
		pr_debug("failed to prepare QUP clocks (%d)\n", ret);
		goto fail;
	}

	/*
	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "qup_clk_prep_done");
	*/

	boot_device = (int)spl_boot_device();
	if (boot_device < 0) {
		ret = boot_device;
		goto fail;
	}

	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "emmc_init_start");

	ret = qcom_spl_prepare_qupfw_media(boot_device);
	if (ret) {
		pr_debug("failed to prepare QUPFW media (%d)\n", ret);
		goto fail;
	}

	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "emmc_init_done");

	if (IS_ENABLED(CONFIG_SPL_BLOCK_CACHE))
		blkcache_configure(SHIKRA_SPL_GPT_PTE_BLOCKS, 32);

	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "qupfw_start");

	event_notify_null(EVT_LAST_STAGE_INIT);

	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "qupfw_done");

	shikra_release_qupfw();

	preloader_console_init();
	if (shikra_mmc_timing.valid)
		printf("SPL MMC init: probe=%lu us init=%lu us mode=%u width=%u clock=%u Hz\n",
		       shikra_mmc_timing.device_probe_us,
		       shikra_mmc_timing.mmc_init_us,
		       shikra_mmc_timing.mode,
		       shikra_mmc_timing.bus_width,
		       shikra_mmc_timing.clock);

#if !(CONFIG_IS_ENABLED(SYS_ICACHE_OFF) && CONFIG_IS_ENABLED(SYS_DCACHE_OFF))
	ret = arm_reserve_mmu();
	if (ret) {
		pr_debug("arm_reserve_mmu() failed (%d)\n", ret);
		goto fail;
	}

	enable_caches();
#endif

#if CONFIG_IS_ENABLED(BLOCK_CACHE)
	blkcache_stats(&pre_ddr_cache_stats);
#endif
	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "pre_ddr_loader_start");

	ret = qcom_spl_loader_pre_ddr(boot_device);
	if (ret) {
		pr_debug("qcom_spl_loader_pre_ddr() failed (%d)\n", ret);
		goto fail;
	}
#if CONFIG_IS_ENABLED(BLOCK_CACHE)
	blkcache_stats(&pre_ddr_cache_stats);
#endif

	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "qclib_invoke_start");

	ret = qcom_spl_invoke_qclib();
	if (ret) {
		pr_debug("qcom_spl_invoke_qclib() failed (%d)\n", ret);
		goto fail;
	}

	if (IS_ENABLED(CONFIG_SPL_BOOTSTAGE))
		bootstage_mark_name(BOOTSTAGE_ID_ALLOC, "qclib_invoke_done");
#if CONFIG_IS_ENABLED(BLOCK_CACHE)
	printf("SPL pre-DDR loader block cache: hits=%u misses=%u\n",
	       pre_ddr_cache_stats.hits, pre_ddr_cache_stats.misses);
#endif

	board_init_r(NULL, 0);

fail:
	if (ret)
		reset_cpu();
}
#endif


/**
 * qcom_spl_soc_qclib_override() - Populate Shikra-specific interface table.
 *
 * Adds Shikra-specific blobs/entries to the QCLIB interface table.
 */
int qcom_spl_soc_qclib_override(struct interface_table *table,
				const void *fit, int images_node)
{
	static const struct {
		const char *name;
		u32 size;
	} fit_blobs[] = {
		{ SHIKRA_PMIC_COCOS, SHIKRA_PMIC_COCOS_SIZE },
		{ SHIKRA_PMIC_WAILUA, SHIKRA_PMIC_WAILUA_SIZE },
		{ SHIKRA_DCB_LP4, SHIKRA_DCB_LP4_SIZE },
		{ SHIKRA_DCB_LP5, SHIKRA_DCB_LP5_SIZE },
		{ SHIKRA_ECC, SHIKRA_ECC_SIZE },
	};
	uint i;
	int ret;

	table->global_attributes |= QCLIB_GA_ENABLE_UART_LOGGING;
	for (i = 0; i < ARRAY_SIZE(fit_blobs); i++) {
		ret = qclib_add_iftbl_fit_blob(table, fit, images_node,
					       fit_blobs[i].name, fit_blobs[i].size);
		if (ret)
			return ret;
	}

#if IS_ENABLED(CONFIG_QCOM_DDR_TRAINING_SUPPORTED)
		ret = qclib_add_iftbl_entry(table, SHIKRA_DDR_TRAINING_DATA,
					    CONFIG_QCOM_SPL_BOOTIMEM_DDR_TRAINING_BASE,
					    CONFIG_QCOM_SPL_BOOTIMEM_DDR_TRAINING_SIZE);
		if (ret)
			return ret;
#endif

	ret = qclib_add_iftbl_entry(table, SHIKRA_DDR_INFORMATION, 0, 0);
	if (ret)
		return ret;

	return qclib_add_iftbl_entry(table, SHIKRA_DDR_SR_EXIT, 0, 0);
}

void qcom_spl_soc_shrm_reset(void)
{
	writel(SHIKRA_SHRM2_SPROC_CTRL_DEBUG_SW_RESET_BMSK |
	       SHIKRA_SHRM2_SPROC_CTRL_CORE_SW_RESET_BMSK,
	       (void *)SHIKRA_SHRM2_SPROC_CTRL_ADDR);
	writel(SHIKRA_SHRM2_SPROC_CTRL_CORE_SW_RESET_BMSK,
	       (void *)SHIKRA_SHRM2_SPROC_CTRL_ADDR);
	writel(0, (void *)SHIKRA_SHRM2_SPROC_CTRL_ADDR);
}

int qcom_spl_soc_pre_qclib_routine(void)
{
	int ret;

	qcom_spl_soc_shrm_reset();

	if (IS_ENABLED(CONFIG_QCOM_SPL_CDT_SUPPORTED)) {
		ret = qcom_spl_cdt_load();
		if (ret)
			return ret;
	}

	if (IS_ENABLED(CONFIG_QCOM_DDR_TRAINING_SUPPORTED))
		return qcom_spl_ddr_training_restore();

	return 0;
}

void qcom_spl_soc_rpm_reset(void)
{
	/*
	 * RPM code and data RAM are mapped cacheable. RPM is a separate,
	 * non-coherent bus master that fetches directly from physical
	 * memory, so flush pending writes out of the cache before releasing
	 * it from reset.
	 */
	flush_dcache_range(SHIKRA_SPL_RPM_CODE_BASE,
			    SHIKRA_SPL_RPM_CODE_BASE + SHIKRA_SPL_RPM_CODE_SIZE);
	flush_dcache_range(SHIKRA_SPL_RPM_DATA_RAM_BASE,
			    SHIKRA_SPL_RPM_DATA_RAM_BASE +
			    SHIKRA_SPL_RPM_DATA_RAM_SIZE);

	clrbits_le32((void *)SHIKRA_GCC_APCS_MISC_ADDR,
		     SHIKRA_GCC_APCS_MISC_RPM_RESET_BMSK);
}

int spl_check_board_image(struct spl_image_info *spl_image,
			  const struct spl_boot_device *bootdev)
{
	int ret;
	bool ramdump_cookie_set = false;

	(void)spl_image;

	if (!bootdev)
		return -EINVAL;

	if (IS_ENABLED(CONFIG_QCOM_SPL_RAMDUMP_ENABLE))
		ramdump_cookie_set = qcom_spl_soc_is_ramdump_cookie_set();

	if (ramdump_cookie_set) {
		ret = qclib_rerun();
		if (ret) {
			pr_err("qclib_rerun() failed (%d)\n", ret);
			return ret;
		}

		return 0;
	}

	qcom_spl_soc_rpm_reset();

	return 0;
}

int qcom_spl_soc_post_qclib_routine(struct interface_table *table)
{
	struct interface_table_entry entry;
	int ret;

	/*
	 * Clear the full memory region reserved for the RPM image before loading
	 * the post-DDR FIT, including its zero-initialized data.
	 */
	memset((void *)SHIKRA_RPM_STAGING_ADDR, 0, SHIKRA_RPM_STAGING_SIZE);

	ret = qcom_spl_get_iftbl_entry_by_name(table, SHIKRA_DDR_SR_EXIT,
					       &entry);
	if (ret)
		return ret;

	qclib_set_ddr_sr_exit_address(entry.address);

	if (IS_ENABLED(CONFIG_QCOM_DDR_TRAINING_SUPPORTED)) {
		ret = qcom_spl_get_iftbl_entry_by_name(table, SHIKRA_DDR_TRAINING_DATA,
						       &entry);
		if (ret)
			return ret;

		if (entry.attributes & QCLIB_ATTR_SAVE_TO_STORAGE) {
			ret = qcom_spl_ddr_training_save(entry.address, entry.size);
			if (ret) {
				pr_err("DDR training: save failed (%d)\n", ret);
				return ret;
			}
		}
	}

	return 0;
}

/*
 * Decode a GPT entry's UTF-16LE partition name into a plain ASCII string,
 * for comparison against a known, pure-ASCII partition name. Mirrors the
 * lossy low-byte-only decoding part_efi.c's print_efiname() uses, which is
 * sufficient since QCOM_SPL_FIT_IMG_PARTITION only ever needs to match an
 * ASCII name.
 */
static void gpt_entry_name_to_ascii(const gpt_entry *pte, char *out, size_t out_sz)
{
	size_t i;

	for (i = 0; i < PARTNAME_SZ && i < out_sz - 1; i++) {
		u16 c = le16_to_cpu(pte->partition_name[i]);

		out[i] = (char)(c & 0xff);
		if (!out[i])
			break;
	}
	out[i] = '\0';
}

/*
 * Find a GPT partition by name on @desc, reading and validating the GPT
 * header and partition-entry array exactly once, then scanning the
 * in-memory entries for a name match.
 *
 * This replaces calling part_get_info_by_name() -> part_driver_get_info()
 * -> part_get_info_efi() -> part_get_gpt_pte() in a loop over partition
 * numbers, which re-reads and re-validates the *entire* GPT (MBR + header +
 * full partition-entry array, with two CRC32 checks) from the media on
 * every single call. If QCOM_SPL_FIT_IMG_PARTITION is e.g. the Nth entry,
 * that approach issues N redundant full-GPT reads; this does exactly one.
 *
 * Returns the 1-based partition number on success (matching
 * part_get_info_by_name()'s convention), or a negative error code if no
 * valid GPT is found or no matching partition exists.
 */
static int find_part_by_name_on_desc(struct blk_desc *desc, const char *name,
				     struct disk_partition *part_info)
{
	ALLOC_CACHE_ALIGN_BUFFER_PAD(gpt_header, gpt_head, 1, desc->blksz);
	gpt_entry *gpt_pte = NULL;
#if defined(CONFIG_SPL_BUILD) && defined(CONFIG_SPL_FIT_BOOTSTAGE_DETAIL)
	ulong start_us = timer_get_us();
#endif
	u32 num_entries;
	u32 i;
	char entry_name[PARTNAME_SZ + 1];

	/* Reads and validates the GPT header + full PTE array exactly once. */
	if (get_gpt_table(desc, gpt_head, &gpt_pte) != 1) {
#if defined(CONFIG_SPL_BUILD) && defined(CONFIG_SPL_FIT_BOOTSTAGE_DETAIL)
			printf("SPL UEFI_A GPT lookup: time=%lu us result=invalid\n",
			       timer_get_us() - start_us);
#endif
		return -ENOENT;
	}

	num_entries = le32_to_cpu(gpt_head->num_partition_entries);

	for (i = 0; i < num_entries; i++) {
		gpt_entry_name_to_ascii(&gpt_pte[i], entry_name, sizeof(entry_name));

		if (!strcmp(entry_name, name)) {
			part_info->start =
				(lbaint_t)le64_to_cpu(gpt_pte[i].starting_lba);
			part_info->size =
				(lbaint_t)le64_to_cpu(gpt_pte[i].ending_lba) + 1 -
				part_info->start;
			part_info->blksz = desc->blksz;
			free(gpt_pte);
#if defined(CONFIG_SPL_BUILD) && defined(CONFIG_SPL_FIT_BOOTSTAGE_DETAIL)
				printf("SPL UEFI_A GPT lookup: entries=%u partition=%u "
				       "time=%lu us result=found\n",
				       num_entries, i + 1, timer_get_us() - start_us);
#endif

			return (int)(i + 1);
		}
	}

	free(gpt_pte);
#if defined(CONFIG_SPL_BUILD) && defined(CONFIG_SPL_FIT_BOOTSTAGE_DETAIL)
		printf("SPL UEFI_A GPT lookup: entries=%u time=%lu us "
		       "result=not-found\n",
		       num_entries, timer_get_us() - start_us);
#endif
	return -ENOENT;
}

int spl_mmc_boot_partition(struct mmc *mmc, const u32 boot_device)
{
	struct blk_desc *desc;
	struct disk_partition info;
	int partition, ret;

	if (!IS_ENABLED(CONFIG_MMC))
		return -ENOSYS;

	if (boot_device != BOOT_DEVICE_MMC1 &&
	    boot_device != BOOT_DEVICE_MMC2)
		return -ENODEV;

	ret = qcom_spl_get_boot_blk_desc(&desc);
	if (ret)
		return ret;

	partition = find_part_by_name_on_desc(desc, QCOM_SPL_FIT_IMG_PARTITION,
					      &info);
	if (partition < 0)
		return -ENOENT;

	return partition;
}

/**
 * spl_boot_device() - Get the boot device.
 *
 * Return: U-Boot SPL boot device identifier, or -EINVAL if the device is invalid.
 */
u32 spl_boot_device(void)
{
	int boot_device;

	boot_device =
		(readl(IPQ_SPL_BOOTCFG_REG_ADDR) & IPQ_SPL_BOOTCFG_DEV_MASK) >>
		IPQ_SPL_BOOTCFG_DEV_SHFT;

	switch (boot_device) {
	case IPQ_SPL_BOOTCFG_DEV_MMC:
		boot_device = BOOT_DEVICE_MMC1;
		printf("Selected boot device: MMC\n");
		break;
	case IPQ_SPL_BOOTCFG_DEV_SD_EMMC:
		boot_device = BOOT_DEVICE_MMC2;
		printf("Selected boot device: SD MMC\n");
		break;
	default:
		pr_err("Invalid boot device configured\n");
		return -EINVAL;
	}

	return boot_device;
}

/**
 * qcom_spl_board_fixup_bl31_params_v2() - Apply Shikra's BL31 parameter fixups.
 * @bl_params: BL31 parameters populated by the Snapdragon implementation.
 *
 * The Snapdragon implementation handles the QCSDI-to-BL31 handoff. Shikra
 * additionally passes the optional TOS FDT address to BL32.
 */
void qcom_spl_board_fixup_bl31_params_v2(struct bl_params *bl_params)
{
	struct bl_params_node *node;
	u64 tos_fdt_address;

	tos_fdt_address = qcom_spl_get_tos_fdt_address();

	for_each_bl_params_node(bl_params, node) {
		if (node->image_id == ATF_BL32_IMAGE_ID) {
			if (tos_fdt_address == 0)
				pr_debug("TOS FDT address not set, BL32 will get arg0=0\n");

			node->ep_info->args.arg0 = tos_fdt_address;
			printf("TOS FDT address passed to BL32 (arg0): 0x%lx\n",
			       (unsigned long)node->ep_info->args.arg0);
		}
	}
}

bool qcom_spl_soc_is_ramdump_cookie_set(void)
{
	return (readl(SHIKRA_TCSR_BOOT_MISC_DETECT_ADDR) &
		SHIKRA_TCSR_BOOT_MISC_DETECT_MASK) != 0;
}



