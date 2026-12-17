/*
 * Copyright (c) 2018 naehrwert
 *
 * Copyright (c) 2018-2026 CTCaer
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <string.h>
#include <stdlib.h>

#include <bdk.h>

#include "config.h"
#include "hos/hos.h"
#include <ianos/ianos.h>
#include <mem/mariko_mtc.h>
#include <libs/compr/blz.h>
#include <libs/fatfs/ff.h>

#include "frontend/fe_emmc_tools.h"
#include "frontend/gui.h"
#include "../ccplex/cpu0_host.h"

//====================================================
//  ASAP: custom image, icons includes declarations.
//====================================================
#ifdef NYX_CPU0_IMAGE
#include "frontend/fe_emummc_tools.h"
#include "gfx/asap_custom.h"
#endif
//====================================================

nyx_config n_cfg;
hekate_config h_cfg;

const volatile ipl_ver_meta_t __attribute__((section ("._ipl_version"))) ipl_ver = {
	.magic = NYX_MAGIC,
	.version = (NYX_VER_MJ + '0') | ((NYX_VER_MN + '0') << 8) | ((NYX_VER_HF + '0') << 16) | ((NYX_VER_RL) << 24),
};

volatile nyx_storage_t *nyx_str = (nyx_storage_t *)NYX_STORAGE_ADDR;
volatile boot_cfg_t *b_cfg;

// Convert DRAM density to 0.5GB units.
static u32 density_to_halfgb(u8 density)
{
	switch (density) {
	case 2: return 1; // 512MB
	case 4: return 2; // 1GB
	case 6: return 4; // 2GB
	default: return 0;
	}
}
// Calculate RAM size per side.
static u32 side_ram_halfgb(bool chip1)
{
	emc_mr_data_t ram_vendor  = sdram_read_mrx(MR5_MAN_ID);
	emc_mr_data_t ram_rev0    = sdram_read_mrx(MR6_REV_ID1);
	emc_mr_data_t ram_rev1    = sdram_read_mrx(MR7_REV_ID2);
	emc_mr_data_t ram_density = sdram_read_mrx(MR8_DENSITY);

	u32 channels = (EMC(EMC_FBIO_CFG7) >> 1) & 3;
	channels = (channels & 1) + ((channels & 2) >> 1);

	u32 actual_ranks =
		(chip1
		 ? (ram_vendor.chip1.rank0_ch0 == ram_vendor.chip1.rank1_ch0 &&
			ram_vendor.chip1.rank0_ch1 == ram_vendor.chip1.rank1_ch1 &&
			ram_rev0.chip1.rank0_ch0 == ram_rev0.chip1.rank1_ch0 &&
			ram_rev0.chip1.rank0_ch1 == ram_rev0.chip1.rank1_ch1 &&
			ram_rev1.chip1.rank0_ch0 == ram_rev1.chip1.rank1_ch0 &&
			ram_rev1.chip1.rank0_ch1 == ram_rev1.chip1.rank1_ch1 &&
			ram_density.chip1.rank0_ch0 == ram_density.chip1.rank1_ch0 &&
			ram_density.chip1.rank0_ch1 == ram_density.chip1.rank1_ch1)
		 : (ram_vendor.chip0.rank0_ch0 == ram_vendor.chip0.rank1_ch0 &&
			ram_vendor.chip0.rank0_ch1 == ram_vendor.chip0.rank1_ch1 &&
			ram_rev0.chip0.rank0_ch0 == ram_rev0.chip0.rank1_ch0 &&
			ram_rev0.chip0.rank0_ch1 == ram_rev0.chip0.rank1_ch1 &&
			ram_rev1.chip0.rank0_ch0 == ram_rev1.chip0.rank1_ch0 &&
			ram_rev1.chip0.rank0_ch1 == ram_rev1.chip0.rank1_ch1 &&
			ram_density.chip0.rank0_ch0 == ram_density.chip0.rank1_ch0 &&
			ram_density.chip0.rank0_ch1 == ram_density.chip0.rank1_ch1))
		? 2 : 1;

	u8 density = chip1
		? (ram_density.chip1.rank0_ch0 & 0x3C) >> 2
		: (ram_density.chip0.rank0_ch0 & 0x3C) >> 2;

	return actual_ranks * channels * density_to_halfgb(density);
}
// Check for a valid 8GB configuration.
bool is_8gb_case(void)
{
	u32 left  = side_ram_halfgb(false);
	u32 right = side_ram_halfgb(true);

	return (left == right) && (left == 8);
}

#ifdef NYX_CPU0_IMAGE
char *emmcsn_path_impl(char *path, char *sub_dir, char *filename, sdmmc_storage_t *storage)
{
	static char emmc_sn[9] = {0};

	// Check if eMMC S/N storage has valid data and skip parsing in that case.
	if (emmc_sn[0] && strcmp(emmc_sn, "00000000"))
		goto create_dir;

	// Get actual eMMC S/N.
	if (!storage)
	{
		if (emmc_initialize(false))
			strcpy(emmc_sn, "00000000");
		else
		{
			itoa(emmc_storage.cid.serial, emmc_sn, 16);
			emmc_end();
		}
	}
	else
		itoa(storage->cid.serial, emmc_sn, 16);

create_dir:
	// Check if only eMMC S/N was requested.
	if (!path)
		return emmc_sn;

	// Create main folder.
	strcpy(path, "backup");
	f_mkdir(path);

	// Create eMMC S/N folder.
	strcat(path, "/");
	strcat(path, emmc_sn);
	f_mkdir(path);

	// Create sub folder if defined. Dir slash must be included.
	strcat(path, sub_dir);  // Can be a null-terminator.
	if (strlen(sub_dir))
		f_mkdir(path);

	// Add filename.
	strcat(path, "/");
	strcat(path, filename); // Can be a null-terminator.

	return emmc_sn;
}

// This is a safe and unused DRAM region for our payloads.
#define RELOC_META_OFF      0x7C
#define PATCHED_RELOC_SZ    0x94
#define PATCHED_RELOC_STACK 0x40007000
#define PATCHED_RELOC_ENTRY 0x40010000
#define EXT_PAYLOAD_ADDR    0xC0000000
#define RCM_PAYLOAD_ADDR    (EXT_PAYLOAD_ADDR + ALIGN(PATCHED_RELOC_SZ, 0x10))

static void _reloc_append(u32 payload_dst, u32 payload_src, u32 payload_size)
{
	memcpy((u8 *)payload_src, (u8 *)nyx_str->hekate, PATCHED_RELOC_SZ);

	volatile reloc_meta_t *relocator = (reloc_meta_t *)(payload_src + RELOC_META_OFF);

	relocator->start = payload_dst - ALIGN(PATCHED_RELOC_SZ, 0x10);
	relocator->stack = PATCHED_RELOC_STACK;
	relocator->end   = payload_dst + payload_size;
	relocator->ep    = payload_dst;
}

//==========================
//  ASAP: Launch Payloads.
//==========================
// buffer
static lv_res_t boot_payload_buffer(const void *src, u32 size)
{
	if (!src || !size)
		return LV_RES_OK;

	if (size > 0x30000)
	{
		EPRINTF("Payload is too big!");
		return LV_RES_OK;
	}

	memcpy((void *)RCM_PAYLOAD_ADDR, src, size);

	_reloc_append(
		PATCHED_RELOC_ENTRY,
		EXT_PAYLOAD_ADDR,
		ALIGN(size, 0x10)
	);

	nyx_chainload(EXT_PAYLOAD_ADDR);

	return LV_RES_OK;
}

// Payloads
static lv_res_t file_boot_payload(const char *path)
{
	if (!path || !path[0])
		goto out;

	if (sd_mount())
		goto out;

	u32 size = 0;
	void *buf = sd_file_read(path, &size);
	if (!buf)
	{
		EPRINTFARGS("Payload file is missing!\n(%s)", path);
		goto out;
	}

	sd_end();

	boot_payload_buffer(buf, size);

out:
	sd_unmount();
	return LV_RES_OK;
}

// Boot list payload
lv_res_t launch_payload(lv_obj_t *list)
{
	const char *filename = lv_list_get_btn_text(list);
	if (!filename || !filename[0])
		return LV_RES_OK;

	char path[128];
	strcpy(path, "bootloader/payloads/");
	strcat(path, filename);

	return file_boot_payload(path);
}

// Boot target payload
lv_res_t generic_boot_payload(const char *base_path, const char *filename)
{
	if (!base_path || !filename || !filename[0])
		return LV_RES_OK;

	char path[128];
	strcpy(path, base_path);
	strcat(path, filename);

	return file_boot_payload(path);
}

/* ASAP - Filebrowser payload launcher */
lv_res_t launch_payload_path(const char *path)
{
	if (!path || !path[0])
		return LV_RES_OK;

	return file_boot_payload(path);
}

// Lockpick
lv_res_t launch_quicklp(lv_obj_t *list)
{
	(void)list;

	return boot_payload_buffer(
		(const void *)FICHIERCLE_ADDR,
		(u32)FICHIERCLE_SIZE
	);
}

// fusee
lv_res_t launch_fusee(lv_obj_t *list)
{
	return generic_boot_payload("bootloader/payloads/", "fusee.bin");
}

// module
lv_res_t launch_atlas(lv_obj_t *list)
{
	return generic_boot_payload("bootloader/payloads/", "ATLAS.bin");
}
//==========================

#endif

static void _load_saved_configuration()
{
	LIST_INIT(ini_sections);
	LIST_INIT(ini_nyx_sections);

	if (ini_parse(&ini_sections, "bootloader/hekate_ipl.ini", false))
	{
		create_config_entry();
		goto skip_main_cfg_parse;
	}

	// Load hekate configuration.
	LIST_FOREACH_ENTRY(ini_sec_t, ini_sec, &ini_sections, link)
	{
		// Only parse config section.
		if (ini_sec->type == INI_CHOICE && !strcmp(ini_sec->name, "config"))
		{
			LIST_FOREACH_ENTRY(ini_kv_t, kv, &ini_sec->kvs, link)
			{
				if      (!strcmp("autoboot",      kv->key))
					h_cfg.autoboot      = atoi(kv->val);
				else if (!strcmp("autoboot_list", kv->key))
					h_cfg.autoboot_list = atoi(kv->val);
				else if (!strcmp("bootwait",      kv->key))
					h_cfg.bootwait      = atoi(kv->val);
				else if (!strcmp("backlight",     kv->key))
				{
					h_cfg.backlight = atoi(kv->val);
					if (h_cfg.backlight <= 20)
						h_cfg.backlight = 30;
				}
				/* else if (!strcmp("noticker",    kv->key))
					h_cfg.noticker    = atoi(kv->val); */
				else if (!strcmp("autohosoff",  kv->key))
					h_cfg.autohosoff  = atoi(kv->val);
				else if (!strcmp("autonogc",    kv->key))
					h_cfg.autonogc    = atoi(kv->val);
				/* else if (!strcmp("updater2p",   kv->key))
					h_cfg.updater2p   = atoi(kv->val); */
				else if (!strcmp("display_rate", kv->key))
					h_cfg.display_rate = atoi(kv->val);
				else if (!strcmp("sdoverclock", kv->key))
					h_cfg.sd_overclock = atoi(kv->val);
				else if (!strcmp("bootprotect", kv->key))
					h_cfg.bootprotect = atoi(kv->val);
			}

			break;
		}
	}

	ini_free(&ini_sections);

	display_set_refresh_rate(h_cfg.display_rate);

skip_main_cfg_parse:
	if (ini_parse(&ini_nyx_sections, "bootloader/nyx.ini", false))
		return;

	// Load Nyx configuration.
	LIST_FOREACH_ENTRY(ini_sec_t, ini_sec, &ini_nyx_sections, link)
	{
		// Only parse config section.
		if (ini_sec->type == INI_CHOICE && !strcmp(ini_sec->name, "config"))
		{
			bool time_old_raw = false;
			LIST_FOREACH_ENTRY(ini_kv_t, kv, &ini_sec->kvs, link)
			{
				if      (!strcmp("themebg",      kv->key))
					n_cfg.theme_bg       = strtol(kv->val, NULL, 16);
				else if (!strcmp("themecolor",   kv->key))
					n_cfg.theme_color    = atoi(kv->val);
				/* else if (!strcmp("entries5col",  kv->key))
					n_cfg.entries_5_col  = atoi(kv->val) == 1; */
				else if (!strcmp("timeoffset",   kv->key))
				{
					n_cfg.timeoffset = strtol(kv->val, NULL, 16);
					if (n_cfg.timeoffset != 1)
						max77620_rtc_set_epoch_offset((int)n_cfg.timeoffset);
				}
				else if (!strcmp("timeoff",      kv->key))
				{
					if (strtol(kv->val, NULL, 16) == 1)
						time_old_raw = true;
				}
				else if (!strcmp("timedst",      kv->key))
					n_cfg.timedst        = atoi(kv->val);
				/* else if (!strcmp("homescreen",   kv->key))
					n_cfg.home_screen    = atoi(kv->val); */
				else if (!strcmp("verification", kv->key))
					n_cfg.verification   = atoi(kv->val);
				//==========================================
				//  ASAP: PIN password config for nyx.ini.
				//==========================================
				else if (!strcmp("pinlock", kv->key)) {
					strncpy(n_cfg.pinlock, kv->val, sizeof(n_cfg.pinlock));
					n_cfg.pinlock[sizeof(n_cfg.pinlock)-1] = '\0';
				}
				//==========================================
				else if (!strcmp("umsemmcrw",    kv->key))
					n_cfg.ums_emmc_rw    = atoi(kv->val) == 1;
				else if (!strcmp("jcdisable",    kv->key))
					n_cfg.jc_disable     = atoi(kv->val) == 1;
				else if (!strcmp("jcforceright", kv->key))
					n_cfg.jc_force_right = atoi(kv->val) == 1;
				else if (!strcmp("rcmbutton", kv->key))
					n_cfg.rcm_button     = atoi(kv->val);
				else if (!strcmp("showfps", kv->key))
					n_cfg.show_fps       = atoi(kv->val);
				else if (!strcmp("cpuclock",     kv->key))
					n_cfg.cpu_clock      = nyx_cpu_clock_validate(atoi(kv->val));
				else if (!strcmp("trainmode", kv->key))
					n_cfg.train_mode     = atoi(kv->val);
				else if (!strcmp("bgmvolume",    kv->key))
				{
					int volume = atoi(kv->val);
					n_cfg.bgm_volume = volume < 0 ? 0 : MIN(volume, 100);
				}
				else if (!strcmp("bgm",          kv->key) && strlen(kv->val) < sizeof(n_cfg.bgm_path))
					strcpy(n_cfg.bgm_path, kv->val);
			}

			// Check if user canceled time setting before.
			if (time_old_raw && !n_cfg.timeoffset)
				n_cfg.timeoffset = 1;
			// Remove Erista train mode.
			if (!h_cfg.t210b01) {
				n_cfg.train_mode = TRAIN_MODE_DISABLE;
				create_nyx_config_entry(false);
			}
			break;
		}
	}

	// Set auto DST here in case it's missing.
	max77620_rtc_set_auto_dst(n_cfg.timedst);

	ini_free(&ini_nyx_sections);
}

#ifdef NYX_CPU0_IMAGE
static int nyx_load_resources()
{
	FIL fp;
	int res;

	res = f_open(&fp, "bootloader/sys/res.pak", FA_READ);
	if (res)
		return res;

	res = f_read(&fp, (void *)NYX_RES_ADDR, f_size(&fp), NULL);
	f_close(&fp);

	return res;
}

static void nyx_load_bg_icons()
{
	if (!f_stat("bootloader/res/event_bg.bmp", NULL)) {
		hekate_bg = bmp_to_lvimg_obj("bootloader/res/event_bg.bmp");
	} else if (!f_stat("bootloader/res/background.bmp", NULL)) {
		hekate_bg = bmp_to_lvimg_obj("bootloader/res/background.bmp");
	} else {
		hekate_bg = &background;
	}
}

#define EXCP_EN_ADDR   0x4003FF1C
#define  EXCP_MAGIC 0x30505645      // EVP0
#define EXCP_TYPE_ADDR 0x4003FF18
#define  EXCP_TYPE_RESET 0x545352   // RST
#define  EXCP_TYPE_UNDEF 0x464455   // UDF
#define  EXCP_TYPE_PABRT 0x54424150 // PABT
#define  EXCP_TYPE_DABRT 0x54424144 // DABT
#define EXCP_LR_ADDR   0x4003FF14

enum {
	SD_NO_ERROR    = 0,
	SD_MOUNT_ERROR = 1,
	SD_FILE_ERROR  = 2
};

static void _show_errors(int sd_error)
{
	u32 *excp_enabled = (u32 *)EXCP_EN_ADDR;
	u32 *excp_type = (u32 *)EXCP_TYPE_ADDR;
	u32 *excp_lr = (u32 *)EXCP_LR_ADDR;

	if (*excp_enabled == EXCP_MAGIC || sd_error)
	{
		gfx_clear_grey(0);
		gfx_con_setpos(0, 0, 0);
		display_backlight_brightness(150, 1000);
		display_init_window_d_console();
		display_window_d_console_enable();
	}

	switch (sd_error)
	{
	case SD_MOUNT_ERROR:
		WPRINTF("Failed to init or mount SD!\n");
		goto error_occured;
	case SD_FILE_ERROR:
		WPRINTF("Failed to load GUI resources!\nres.pak not found or corrupted.\n");
		goto error_occured;
	case SD_NO_ERROR:
	default:
		break;
	}

	if (*excp_enabled == EXCP_MAGIC)
	{
		WPRINTFARGS("Nyx exception occurred (LR %08X):\n", *excp_lr);
		switch (*excp_type)
		{
		case EXCP_TYPE_RESET:
			WPRINTF("RESET");
			break;
		case EXCP_TYPE_UNDEF:
			WPRINTF("UNDEF");
			break;
		case EXCP_TYPE_PABRT:
			WPRINTF("PABRT");
			break;
		case EXCP_TYPE_DABRT:
			WPRINTF("DABRT");
			break;
		}
		gfx_puts("\n");

		// Clear the exception.
		*excp_lr = 0;
		*excp_type = 0;
		*excp_enabled = 0;

error_occured:
		WPRINTF("Press any key to reload Nyx...");

		msleep(1000);
		btn_wait();

		reload_nyx(NULL, true);
	}
}

// Leave Nyx via the BPMP host. All custom payload launchers share this path.
void nyx_chainload(u32 addr)
{
	sd_end();
	nyx_cpu0_request(CPU0_REQ_CHAINLOAD, addr);
}
#else
static void _nyx_bpmp_init()
{
	bpmp_mmu_enable();
	bpmp_clk_rate_get();
	bpmp_clk_rate_set(BPMP_CLK_NORMAL); // The BPMP host stays at 408 MHz.
	set_default_configuration();
	set_nyx_default_configuration();

	if (nyx_str->info_ex.magic == NYX_NEW_INFO &&
	    (nyx_str->info_ex.rsvd_flags & RSVD_FLAG_DRAM_8GB))
		fuse_force_8gb_dramid();

	bool mounted = !sd_mount();
	if (!mounted)
	{
		sd_end();
		mounted = !sd_mount();
	}
	if (mounted)
		_load_saved_configuration();

	// Disable DRAM training on 4GB Mariko running in 8GB mode.
	bool invalid_8gb_mode = h_cfg.t210b01 && (fuse_read_dramid(true) != fuse_read_dramid(false)) && !is_8gb_case();
	if (invalid_8gb_mode && n_cfg.train_mode != TRAIN_MODE_DISABLE)
	{
		n_cfg.train_mode = TRAIN_MODE_DISABLE;
		if (mounted)
			create_nyx_config_entry(false);
	}

	// Train DRAM and switch to max frequency.
	bool trained = false;
	if (!h_cfg.t210b01 || n_cfg.train_mode != TRAIN_MODE_DISABLE)
		minerva_init((minerva_str_t *)&nyx_str->minerva);

	if (!h_cfg.t210b01) {
		minerva_change_freq(FREQ_1600);
	} else if (n_cfg.train_mode != TRAIN_MODE_DISABLE) {
		MarikoTrainMemory(&trained);

		if (!trained)
			EPRINTF("Failed to train memory!");
	}

	// The host and CPU0 have separate SD driver state.
	sd_end();
}
#endif

#ifdef NYX_CPU0_IMAGE
#include "../ccplex/cpu0_dfll.h"

void nyx_init_load_res()
{
	// Set bootloader's default configuration.
	set_default_configuration();
	set_nyx_default_configuration();

	// Reset new info if magic not correct.
	if (nyx_str->info.magic != NYX_NEW_INFO)
	{
		nyx_str->info.sd_init = 0;
		for (u32 i = 0; i < 3; i++)
			nyx_str->info.sd_errors[i] = 0;
	}

	// Reset new extended info if magic not correct.
	if (nyx_str->info_ex.magic != NYX_NEW_INFO)
		nyx_str->info_ex.rsvd_flags = 0;

	// Clear info magic.
	nyx_str->info.magic    = 0;
	nyx_str->info_ex.magic = 0;

	// Override DRAM ID if needed.
	if (nyx_str->info_ex.rsvd_flags & RSVD_FLAG_DRAM_8GB)
		fuse_force_8gb_dramid();

	// Set display id from previous initialization.
	display_set_decoded_panel_id(nyx_str->info.panel_id);

	// Initialize gfx console.
	gfx_init_ctxt((u32 *)LOG_FB_ADDRESS, 1280, 656, 656);
	gfx_con_init();

	// Show exception errors if any.
	_show_errors(SD_NO_ERROR);

	// Try 2 times to mount SD card.
	if (sd_mount())
	{
		// Restore speed to SDR104.
		sd_end();

		// Retry.
		if (sd_mount())
			_show_errors(SD_MOUNT_ERROR); // Fatal.
	}

	// Load hekate/Nyx configuration.
	_load_saved_configuration();

	// Apply SD overclock selection if requested.
	{
		u32 _prev_sd_mode = sd_get_mode();
		sd_set_oc_mode(h_cfg.sd_overclock);
		if (sd_get_mode() != _prev_sd_mode)
		{
			sd_unmount();
			sd_end();
			sd_mount();
		}
	}


	// Load Nyx resources.
	if (nyx_load_resources())
	{
		// Try again.
		if (nyx_load_resources())
			_show_errors(SD_FILE_ERROR); // Fatal since resources are mandatory.
	}


	// Load default launch icons and background if it exists.
	nyx_load_bg_icons();

	// Unmount FAT partition.
	sd_unmount();
}

void nyx_cpu0_main()
{
	b_cfg = (boot_cfg_t *)(nyx_str->hekate + 0x94);
	nyx_init_load_res();

	// Apply the saved CPU clock after the configuration is loaded.
	cpu0_dfll_set_mhz(n_cfg.cpu_clock);
	if (!cpu0_dfll_is_active() && n_cfg.cpu_clock != NYX_CPU_CLOCK_DEFAULT)
	{
		// A rejected DFLL profile must not be retried at the next boot.
		n_cfg.cpu_clock = NYX_CPU_CLOCK_DEFAULT;
		cpu0_dfll_set_mhz(n_cfg.cpu_clock);
		create_nyx_config_entry(false);
	}

	nyx_load_and_run();
}
#else
void ipl_main()
{
	// BPMP retains the bootloader heap and owns the host loop.
	heap_init((void *)IPL_HEAP_START);

#ifdef DEBUG_UART_PORT
	// Enable the selected uart debug port.
	#if   (DEBUG_UART_PORT == UART_B)
		gpio_config(GPIO_PORT_G, GPIO_PIN_0, GPIO_MODE_SPIO);
	#elif (DEBUG_UART_PORT == UART_C)
		gpio_config(GPIO_PORT_D, GPIO_PIN_1, GPIO_MODE_SPIO);
	#endif
	pinmux_config_uart(DEBUG_UART_PORT);
	clock_enable_uart(DEBUG_UART_PORT);
	uart_init(DEBUG_UART_PORT, DEBUG_UART_BAUDRATE, UART_AO_TX_AO_RX);
	uart_invert(DEBUG_UART_PORT, DEBUG_UART_INVERT, UART_INVERT_TXD);

	uart_send(DEBUG_UART_PORT, (u8 *)"Hekate-NYX: Hello!\r\n", 20);
	uart_wait_xfer(DEBUG_UART_PORT, UART_TX_IDLE);
#endif

	// Train DRAM on BPMP, then launch Nyx on CPU0.
	_nyx_bpmp_init();
	cpu0_host_run();
}
#endif
