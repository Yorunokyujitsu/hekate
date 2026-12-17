/*
 * Copyright (c) 2026 Souldbminer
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

#include <bdk.h>

#include "gui.h"
#include "gui_bgm.h"
#include "../config.h"
#include <libs/fatfs/ff.h>

/* ~15mins of 44.1khz stereo audio */
#define BGM_BUF_SZ (168 * SZ_1M)
#define BGM_CONV_SZ SZ_32K

#define BGM_CHUNK_SZ SZ_512K
#define BGM_CLEAR_SZ SZ_4M
#define BGM_LOAD_PERIOD  5

static s16* bgm_buf = NULL;
static u32 bgm_bytes = 0;
static u32 bgm_rate = 0;
static bool bgm_paused = false;

static lv_task_t *load_task = NULL;
static FIL load_fp;
static bool load_open = false;
static bool load_unmount = false;
static char load_path[sizeof(((nyx_config *)0)->bgm_path)];
static wav_info_t load_wav;
static u32 load_file_size = 0;
static u32 load_frames = 0;
static u32 load_cleared = 0;
static u32 load_done = 0;

static u16 _wav_le16(const u8 *p)
{
	return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 _wav_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static bool _wav_read_exact(FIL *fp, void *buf, UINT size)
{
	UINT got = 0;
	return f_read(fp, buf, size, &got) == FR_OK && got == size;
}

const char *wav_parse(FIL *fp, wav_info_t *info)
{
	u8 header[12];
	u16 format = 0, block_align = 0;
	bool have_fmt = false, have_data = false;
	const char *invalid = "손상된 WAV 파일입니다.";

	memset(info, 0, sizeof(*info));
	if (!_wav_read_exact(fp, header, sizeof(header)) ||
		memcmp(header, "RIFF", 4) || memcmp(header + 8, "WAVE", 4))
		return invalid;

	// RIFF chunk sizes are 32-bit, but their sums can overflow 32 bits.
	u64 riff_end = 8ULL + _wav_le32(header + 4);
	if (riff_end < sizeof(header) || riff_end > (u64)f_size(fp))
		return invalid;

	while ((u64)f_tell(fp) + 8 <= riff_end)
	{
		u8 chunk[8];
		if (!_wav_read_exact(fp, chunk, sizeof(chunk)))
			return invalid;

		u32 size = _wav_le32(chunk + 4);
		u64 offset = f_tell(fp);
		u64 next = offset + (u64)size + (size & 1);
		if (next > riff_end)
			return invalid;

		if (!have_fmt && !memcmp(chunk, "fmt ", 4))
		{
			u8 fmt[16];
			if (size < sizeof(fmt) || !_wav_read_exact(fp, fmt, sizeof(fmt)))
				return invalid;

			format = _wav_le16(fmt);
			info->channels = _wav_le16(fmt + 2);
			info->sample_rate = _wav_le32(fmt + 4);
			block_align = _wav_le16(fmt + 12);
			info->bits = _wav_le16(fmt + 14);
			have_fmt = true;
		}
		else if (!have_data && !memcmp(chunk, "data", 4))
		{
			if (offset > 0xFFFFFFFFULL)
				return invalid;
			info->data_offset = (u32)offset;
			info->data_size = size;
			have_data = true;
		}

		if (have_fmt && have_data)
			break;

		if (f_lseek(fp, (FSIZE_t)next) != FR_OK)
			return invalid;
	}

	if (!have_fmt || !have_data || format != 1 ||
		(info->bits != 8 && info->bits != 16) ||
		(info->channels != 1 && info->channels != 2) ||
		info->sample_rate < 8000 || info->sample_rate > 96000)
		return "지원하지 않는 WAV 형식입니다.\nPCM 8/16-bit, 1/2ch, 8-96 kHz";

	u32 frame_size = info->channels * (info->bits / 8);
	if (block_align != frame_size || !info->data_size || info->data_size % frame_size)
		return invalid;

	if (f_lseek(fp, info->data_offset) != FR_OK)
		return invalid;

	return NULL;
}

static bool _bgm_read(FIL *fp, const wav_info_t *wav, s16 *out, u32 frames)
{
	UINT br;
	u32 frame_size = wav->channels * (wav->bits / 8);

	if (wav->bits == 16 && wav->channels == 2)
		return f_read(fp, out, frames * 4, &br) == FR_OK && br == frames * 4;

	u8 *conv = malloc(BGM_CONV_SZ);
	if (!conv)
		return false;
	bool ok = true;

	while (frames && ok)
	{
		u32 num = MIN(frames, BGM_CONV_SZ / frame_size);
		ok = f_read(fp, conv, num * frame_size, &br) == FR_OK && br == num * frame_size;

		for (u32 i = 0; ok && i < num; i++)
		{
			for (u32 ch = 0; ch < 2; ch++)
			{
				u32 src = i * wav->channels + (wav->channels == 2 ? ch : 0);
				*out++ = wav->bits == 16 ? ((s16 *)conv)[src] : (s16)((conv[src] - 128) * 256);
			}
		}
		frames -= num;
	}

	free(conv);

	return ok;
}

static void _bgm_halt()
{
	audio_bgm_stop();

	audio_set_digital_volume(100);
}

// Called only after audio DMA has been stopped.
static void _bgm_release_buffer()
{
	if (bgm_buf)
		free(bgm_buf);
	bgm_buf = NULL;
	bgm_bytes = 0;
}

static void _bgm_play()
{
	if (!bgm_bytes || bgm_paused)
		return;

	audio_set_digital_volume(n_cfg.bgm_volume);
	audio_bgm_start(bgm_buf, bgm_bytes, bgm_rate);
}

static void _bgm_load_stop()
{
	if (!load_task)
		return;

	lv_task_del(load_task);
	load_task = NULL;

	if (load_open)
		f_close(&load_fp);
	load_open = false;

	if (load_unmount)
		sd_unmount();
}

static void _bgm_load_step(void *params)
{
	if (bgm_paused)
		return;

	u32 total = load_frames * 4;
	if (load_cleared < total)
	{
		u32 size = MIN(total - load_cleared, BGM_CLEAR_SZ);
		memset((u8 *)bgm_buf + load_cleared, 0, size);
		load_cleared += size;

		return;
	}

	u32 pos = load_wav.data_offset + load_done * load_wav.channels * (load_wav.bits / 8);
	u32 frames = MIN(load_frames - load_done, BGM_CHUNK_SZ / 4);

	bool ok = !sd_mount();

	if (ok && (!load_open || f_lseek(&load_fp, pos) != FR_OK))
	{
		load_open = f_open(&load_fp, load_path, FA_READ) == FR_OK;
		ok = load_open && f_size(&load_fp) == load_file_size && f_lseek(&load_fp, pos) == FR_OK;
	}

	ok = ok && _bgm_read(&load_fp, &load_wav, bgm_buf + load_done * 2, frames);

	if (ok)
	{
		bpmp_mmu_maintenance(BPMP_MMU_MAINT_CLEAN_WAY, false);

		bool first = !load_done;
		load_done += frames;

		if (first)
		{
			bgm_bytes = total;
			bgm_rate = load_wav.sample_rate;
			_bgm_play();
		}

		if (load_done < load_frames)
			return;
	}
	else
	{
		_bgm_halt();
		_bgm_release_buffer();
	}

	_bgm_load_stop();
}

static const char *_bgm_load_start(const char *path)
{
	if (strlen(path) >= sizeof(load_path))
		return "배경음악 경로가 너무 깁니다.";

	bool sd_mounted = sd_get_card_mounted();

	if (sd_mount())
		return "SD 카드 초기화 실패!";

	const char *err = NULL;
	wav_info_t wav;
	u32 frames = 0;
	u32 file_size = 0;
	FIL *fp = malloc(sizeof(FIL));

	if (!fp)
		err = "메모리 할당 실패!";
	else if (f_open(fp, path, FA_READ) != FR_OK)
		err = "파일 열기 실패!";
	else
	{
		err = wav_parse(fp, &wav);
		if (!err)
		{
			if ((u64)f_size(fp) > 0xFFFFFFFFULL)
				err = "배경음악 파일이 너무 큽니다.";
			else
			{
				file_size = f_size(fp);
				frames = wav.data_size / (wav.channels * (wav.bits / 8));

				if (!frames)
					err = "빈 WAV 파일입니다.";
				else if (frames > BGM_BUF_SZ / 4)
					err = "배경음악이 너무 깁니다. (PCM 168 MiB 제한)";
			}
		}

		f_close(fp);
	}

	if (fp)
		free(fp);

	if (!sd_mounted)
		sd_unmount();

	if (err)
		return err;

	_bgm_load_stop();
	_bgm_halt();
	_bgm_release_buffer();

	bgm_buf = malloc(frames * 4);
	if (!bgm_buf)
		return "배경음악 메모리 할당 실패!";

	strcpy(load_path, path);
	load_wav = wav;
	load_file_size = file_size;
	load_frames = frames;
	load_done = 0;
	load_cleared = 0;
	load_unmount = !sd_get_card_mounted();
	load_task = lv_task_create(_bgm_load_step, BGM_LOAD_PERIOD, LV_TASK_PRIO_LOW, NULL);
	if (!load_task)
	{
		_bgm_release_buffer();
		return "배경음악 메모리 할당 실패!";
	}

	return NULL;
}

void bgm_pause()
{
	bgm_paused = true;
	_bgm_halt();
}

void bgm_resume()
{
	bgm_paused = false;
	_bgm_play();
}

void bgm_set_volume(u32 volume)
{
	n_cfg.bgm_volume = MIN(volume, 100u);
	if (bgm_bytes && !bgm_paused)
		audio_set_digital_volume(n_cfg.bgm_volume);
}

const char *bgm_set(const char *path)
{
	const char *err = _bgm_load_start(path);
	if (err)
		return err;

	strcpy(n_cfg.bgm_path, path);
	create_nyx_config_entry(false);

	return NULL;
}

bool bgm_is_current(const char *path)
{
	return !strcmp(n_cfg.bgm_path, path);
}

void bgm_remove()
{
	_bgm_load_stop();
	_bgm_halt();
	_bgm_release_buffer();
	n_cfg.bgm_path[0] = 0;
	create_nyx_config_entry(false);
}

void bgm_boot_start()
{
	if (n_cfg.bgm_path[0])
		_bgm_load_start(n_cfg.bgm_path);
}
