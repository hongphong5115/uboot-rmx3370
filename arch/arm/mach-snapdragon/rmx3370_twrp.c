// SPDX-License-Identifier: GPL-2.0+
/*
 * realme GT Neo2 (RMX3370 / bitra) All-in-One U-Boot + TWRP chainloader.
 *
 * Reads the embedded TWRP ARM64 Linux kernel from fixed offset 48 MiB
 * (0x03000000, sector 12288) inside the 128 MiB UFS LUN 4 'recovery'
 * partition, verifies its RMXTWRP0 header and IEEE CRC32, updates Android
 * BCB in 'misc' (LUN 0) according to requested mode (normal TWRP vs
 * TWRP fastbootd), and invokes booti using ABL's authentic pre-patched
 * prevbl_fdt_addr (which already carries TWRP's 34.6 MiB ramdisk and
 * merged DTBO + androidboot.* bootargs).
 */

#include <bcb.h>
#include <blk.h>
#include <command.h>
#include <env.h>
#include <fdt_support.h>
#include <linux/libfdt.h>
#include <part.h>
#include <scsi.h>
#include <u-boot/crc.h>
#include <vsprintf.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linux/string.h>

#define RMX_TWRP_MAGIC		"RMXTWRP0"
#define RMX_TWRP_CONTAINER_OFF	(48UL * 1024 * 1024)	/* 0x03000000 */
#define RMX_TWRP_KERNEL_MAX	(76UL * 1024 * 1024)
#define RMX_TWRP_LOAD_ADDR	0xc0080000UL
#define RMX_TWRP_FDT_ADDR	0xc5000000UL

struct rmx_twrp_hdr {
	char magic[8];
	u32 kernel_size;
	u32 kernel_crc32;
	u32 flags;
} __packed;

static int rmx_ensure_scsi(void)
{
	if (!blk_get_dev("scsi", 0))
		scsi_scan(false);
	return blk_get_dev("scsi", 0) ? 0 : -ENODEV;
}

static struct blk_desc *rmx_find_lun(unsigned int lun)
{
	int dev;

	if (rmx_ensure_scsi())
		return NULL;

	for (dev = 0; dev < 8; dev++) {
		struct blk_desc *desc = blk_get_dev("scsi", dev);

		if (desc && desc->lun == lun)
			return desc;
	}
	return NULL;
}

static int rmx_misc_set(const char *command, bool clear_recovery)
{
	struct blk_desc *lun0 = rmx_find_lun(0);
	int ret;

	if (!lun0)
		return -ENODEV;

	ret = bcb_find_partition_and_load("scsi", lun0->devnum, "misc");
	if (ret) {
		bcb_reset();
		return ret;
	}

	ret = bcb_set(BCB_FIELD_COMMAND, command ? command : "");
	if (!ret && clear_recovery)
		ret = bcb_set(BCB_FIELD_RECOVERY, "");
	if (!ret)
		ret = bcb_store();

	bcb_reset();
	return ret;
}

/*
 * Check whether misc BCB requests direct Fastboot entry:
 *  - misc.command == "boot-fastboot" (from U-Boot fastboot reboot bootloader / EDL)
 *  - OR misc.recovery contains "--fastboot" (from Android OS 'adb reboot fastboot'
 *    or TWRP 'Reboot -> Fastboot' on dynamic-partition devices!)
 * Clears both command and recovery once consumed so a power loss / hard reboot
 * never causes a Fastboot bootloop.
 */
static int rmx_check_fastboot_bcb(void)
{
	struct blk_desc *lun0 = rmx_find_lun(0);
	char cmd_val[32] = { 0 };
	char rec_val[128] = { 0 };
	int ret;
	bool is_fastboot = false;

	if (!lun0)
		return CMD_RET_FAILURE;

	ret = bcb_find_partition_and_load("scsi", lun0->devnum, "misc");
	if (ret) {
		bcb_reset();
		return CMD_RET_FAILURE;
	}

	bcb_get(BCB_FIELD_COMMAND, cmd_val, sizeof(cmd_val));
	bcb_get(BCB_FIELD_RECOVERY, rec_val, sizeof(rec_val));

	if (!strncmp(cmd_val, "boot-fastboot", 13) ||
	    strstr(rec_val, "--fastboot")) {
		is_fastboot = true;
		bcb_set(BCB_FIELD_COMMAND, "");
		bcb_set(BCB_FIELD_RECOVERY, "");
		bcb_store();
	}

	bcb_reset();
	return is_fastboot ? CMD_RET_SUCCESS : CMD_RET_FAILURE;
}

static int rmx_chainload_twrp(bool fastbootd_mode)
{
	static u8 hdr_buf[4096] __aligned(ARCH_DMA_MINALIGN);
	struct blk_desc *lun4;
	struct disk_partition part_info;
	struct rmx_twrp_hdr *hdr;
	const char *fdt_str;
	char boot_cmd[96];
	lbaint_t hdr_lba, kernel_lba, kernel_blks;
	u32 calc_crc;
	u8 *kbuf = (u8 *)RMX_TWRP_LOAD_ADDR;
	int ret;

	printf("\033[2J\033[7;4H\033[1;36m============================================\033[0m\n");
	printf("   \033[1;33m%s\033[0m\n",
	       fastbootd_mode ? "  Launching TWRP fastbootd (Userspace)..." :
				"  Launching TWRP Recovery...");
	printf("   \033[1;36m============================================\033[0m\n\n");

	fdt_str = env_get("prevbl_fdt_addr");
	if (!fdt_str || !fdt_str[0]) {
		printf("   ERROR: prevbl_fdt_addr not set!\n");
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	/* Update misc BCB BEFORE launching TWRP */
	if (fastbootd_mode) {
		/*
		 * Set native Android dynamic-partition fastbootd BCB:
		 * command="boot-fastboot", recovery="recovery\n--fastboot\n"
		 * Note: bcb_set converts ':' into '\n'.
		 */
		struct blk_desc *lun0 = rmx_find_lun(0);

		if (lun0 && !bcb_find_partition_and_load("scsi", lun0->devnum, "misc")) {
			bcb_set(BCB_FIELD_COMMAND, "boot-fastboot");
			bcb_set(BCB_FIELD_RECOVERY, "recovery:--fastboot:");
			bcb_store();
			bcb_reset();
		} else {
			printf("   WARN: failed to set fastbootd BCB in misc\n");
		}
	} else {
		ret = rmx_misc_set("", true);
		if (ret)
			printf("   WARN: failed to clear BCB in misc (%d)\n", ret);
	}

	lun4 = rmx_find_lun(4);
	if (!lun4 || lun4->blksz == 0 || lun4->blksz > sizeof(hdr_buf)) {
		printf("   ERROR: UFS LUN 4 unavailable!\n");
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	ret = part_get_info_by_name(lun4, "recovery", &part_info);
	if (ret < 0) {
		printf("   ERROR: 'recovery' partition not found on LUN 4!\n");
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	hdr_lba = part_info.start + (RMX_TWRP_CONTAINER_OFF / lun4->blksz);
	if (blk_dread(lun4, hdr_lba, 1, hdr_buf) != 1) {
		printf("   ERROR: Failed reading TWRP header at LBA %lu!\n",
		       (unsigned long)hdr_lba);
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	hdr = (struct rmx_twrp_hdr *)hdr_buf;
	if (memcmp(hdr->magic, RMX_TWRP_MAGIC, 8) != 0) {
		printf("   ERROR: Embedded TWRP kernel not found (missing RMXTWRP0)!\n");
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	if (hdr->kernel_size == 0 || hdr->kernel_size > RMX_TWRP_KERNEL_MAX) {
		printf("   ERROR: Invalid TWRP kernel size: %u bytes!\n",
		       hdr->kernel_size);
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	kernel_lba = hdr_lba + 1;
	kernel_blks = DIV_ROUND_UP(hdr->kernel_size, lun4->blksz);
	printf("   Loading TWRP kernel (%u.%02u MiB) from UFS LUN 4...\n",
	       hdr->kernel_size >> 20,
	       ((hdr->kernel_size & 0xFFFFF) * 100) >> 20);

	if (blk_dread(lun4, kernel_lba, kernel_blks, kbuf) != kernel_blks) {
		printf("   ERROR: UFS read failed while loading TWRP kernel!\n");
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	if (memcmp(kbuf + 56, "ARMd", 4) != 0) {
		printf("   ERROR: Loaded TWRP kernel missing ARM64 Image magic!\n");
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	calc_crc = crc32(0, kbuf, hdr->kernel_size);
	if (calc_crc != hdr->kernel_crc32) {
		printf("   ERROR: TWRP kernel CRC32 mismatch (got %08x, exp %08x)!\n",
		       calc_crc, hdr->kernel_crc32);
		mdelay(3000);
		return CMD_RET_FAILURE;
	}

	printf("   CRC32 OK (%08x). Preparing FDT & jumping to TWRP...\n", calc_crc);

	{
		ulong prev_fdt = hextoul(fdt_str, NULL);
		u32 fdt_sz;

		if (!prev_fdt || fdt_check_header((void *)prev_fdt)) {
			printf("   ERROR: Invalid prevbl_fdt_addr (%s)!\n", fdt_str);
			mdelay(3000);
			return CMD_RET_FAILURE;
		}
		fdt_sz = fdt_totalsize((void *)prev_fdt);
		if (fdt_open_into((void *)prev_fdt, (void *)RMX_TWRP_FDT_ADDR,
				  fdt_sz + SZ_64K)) {
			printf("   ERROR: fdt_open_into failed (size=%u)!\n", fdt_sz);
			mdelay(3000);
			return CMD_RET_FAILURE;
		}
	}

	/* Ensure U-Boot preserves ABL's /chosen/bootargs and keeps FDT in <4GB RAM */
	env_set("bootargs", NULL);
	env_set("fdt_high", "0xffffffffffffffff");

	snprintf(boot_cmd, sizeof(boot_cmd), "booti 0x%lx - 0x%lx",
		 RMX_TWRP_LOAD_ADDR, RMX_TWRP_FDT_ADDR);
	return run_command(boot_cmd, 0);
}

static void rmx_print_fb_banner(void)
{
	const char *serial = env_get("serial#");
	const char *board = env_get("board");

	printf("\033[2J\033[7;4H");
	printf("\033[1;36m============================================\033[0m\n");
	printf("   \033[1;33m   RMX3370 U-Boot Fastboot (SM8250)      \033[0m\n");
	printf("   \033[1;36m============================================\033[0m\n\n");
	printf("   Device  : realme GT Neo2 (%s, DDR4)\n", board ? board : "bitra");
	printf("   Serial  : %s\n", serial ? serial : "unknown");
	printf("   Status  : \033[1;32mUNLOCKED (Bare-Metal USB Fastboot)\033[0m\n");
	printf("   Storage : UFS LUN 4 / 0 / 5\n");
	printf("   Shield  : \033[1;32mxbl / xbl_config / ocdt / LUN1-3 LOCKED\033[0m\n\n");
	printf("   \033[1;36mPC Fastboot Shortcuts:\033[0m\n");
	printf("     fastboot oem twrp        -> Boot TWRP\n");
	printf("     fastboot oem fastbootd   -> Boot fastbootd\n");
	printf("     fastboot reboot          -> Android OS\n\n");
	printf("   \033[1;33mPress Power / Vol key -> Return to Boot Menu\033[0m\n\n");
}

static int do_rmx_twrp(struct cmd_tbl *cmdtp, int flag, int argc,
		       char *const argv[])
{
	if (argc < 2)
		return CMD_RET_USAGE;

	if (!strcmp(argv[1], "fb_banner")) {
		rmx_print_fb_banner();
		return CMD_RET_SUCCESS;
	}

	if (!strcmp(argv[1], "check_bcb"))
		return rmx_check_fastboot_bcb();

	if (!strcmp(argv[1], "clear_bcb")) {
		rmx_misc_set("", true);
		return CMD_RET_SUCCESS;
	}

	if (!strcmp(argv[1], "boot"))
		return rmx_chainload_twrp(false);

	if (!strcmp(argv[1], "fastbootd"))
		return rmx_chainload_twrp(true);

	return CMD_RET_USAGE;
}

U_BOOT_CMD(
	rmx_twrp, 2, 0, do_rmx_twrp,
	"RMX3370 TWRP/fastbootd chainloader and BCB helper",
	"boot       - clear boot-fastboot and chainload embedded TWRP Recovery\n"
	"rmx_twrp fastbootd  - set boot-fastboot and chainload TWRP fastbootd\n"
	"rmx_twrp check_bcb  - return 0 (and clear) if misc requests boot-fastboot\n"
	"rmx_twrp clear_bcb  - clear misc command and recovery fields"
);
