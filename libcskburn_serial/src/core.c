#include "core.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmd.h"
#include "cskburn_serial.h"
#include "log.h"
#include "mbedtls/md5.h"
#include "msleep.h"
#include "serial.h"
#include "slip.h"
#include "time_monotonic.h"

#define BAUD_RATE_INIT 115200
#define ROM_BAUD_RATE_MAX 3000000

#define FLASH_BLOCK_TRIES 3
#define LOADER_BLOCK_TRIES 3

extern const uint8_t burner_serial_castor[];
extern const uint32_t burner_serial_castor_len;

extern const uint8_t burner_serial_venus[];
extern const uint32_t burner_serial_venus_len;

extern const uint8_t burner_serial_arcs[];
extern const uint32_t burner_serial_arcs_len;

extern const uint8_t burner_serial_venusa[];
extern const uint32_t burner_serial_venusa_len;

static const struct {
	const uint8_t *burner;
	const uint32_t *len_ptr;
	struct cskburn_serial_burner_info info;
} burners[] = {
		[CHIP_CASTOR] =
				{
						.burner = burner_serial_castor,
						.len_ptr = &burner_serial_castor_len,
						.info = {.load_addr = 0x0},
				},
		[CHIP_VENUS] =
				{
						.burner = burner_serial_venus,
						.len_ptr = &burner_serial_venus_len,
						.info = {.load_addr = 0x0},
				},
		[CHIP_ARCS] =
				{
						.burner = burner_serial_arcs,
						.len_ptr = &burner_serial_arcs_len,
						.info =
								{
										.load_addr = 0x20040000,
										.supports_emmc = true,
										.supports_flash_lock = true,
										.supports_flash_index = true,
										.supports_flash_layout = true,
								},
				},
		[CHIP_VENUSA] =
				{
						.burner = burner_serial_venusa,
						.len_ptr = &burner_serial_venusa_len,
						.info =
								{
										.load_addr = 0x20050000,
										.supports_read_flash_stream = true,
										.supports_flash_lock = true,
										.requires_sys_clk = true,
										.retry_loader_blocks = true,
								},
				},
};

#define BURNERS_COUNT (sizeof(burners) / sizeof(burners[0]))

static void
print_time_spent(const char *usage, uint64_t t1, uint64_t t2)
{
	float spent = (float)(t2 - t1) / 1000.0f;
	LOGD("%s took %.2fs", usage, spent);
}

static void
print_time_spent_with_speed(const char *usage, uint64_t t1, uint64_t t2, uint32_t size)
{
	float spent = (float)(t2 - t1) / 1000.0f;
	float speed = (float)size / 1024.0f / spent;
	LOGD("%s took %.2fs, speed %.2f KB/s", usage, spent, speed);
}

static int
do_reset(cskburn_serial_device_t *dev, cskburn_reset_strategy_t strategy, bool enter_bootloader,
		uint32_t reset_delay)
{
	switch (strategy) {
		case CSKBURN_RESET_DTR_BOOT:
			// DTR -> BOOT (active low), RTS -> RESET (active low)
			// Hold RESET first, so toggling BOOT won't harm the chip
			if (serial_set_rts(dev->serial, SERIAL_LOW) != 0) {  // RESET=LOW
				return -CSKBURN_ERR_RESET_PIN_FAILED;
			}
			serial_set_dtr(dev->serial, SERIAL_HIGH);  // BOOT released
			if (enter_bootloader) {
				msleep(50);
				serial_set_rts(dev->serial, SERIAL_LOW);  // RESET still low
				serial_set_dtr(dev->serial, SERIAL_LOW);  // BOOT asserted
			}
			msleep(reset_delay);
			serial_set_rts(dev->serial, SERIAL_HIGH);  // RESET released
			if (enter_bootloader) {
				serial_set_dtr(dev->serial, SERIAL_LOW);  // BOOT still asserted, push RTS out
				msleep(50);
			}
			serial_set_rts(dev->serial, SERIAL_HIGH);
			serial_set_dtr(dev->serial, SERIAL_HIGH);  // BOOT released
			break;

		case CSKBURN_RESET_RTS_BOOT:
		case CSKBURN_RESET_RTS_BOOT_INV: {
			// DTR -> RESET (active low), RTS -> BOOT
			bool boot_active = (strategy == CSKBURN_RESET_RTS_BOOT_INV) ? SERIAL_HIGH : SERIAL_LOW;
			if (serial_set_rts(dev->serial, !boot_active) != 0) {  // BOOT released
				return -CSKBURN_ERR_RESET_PIN_FAILED;
			}
			if (enter_bootloader) {
				serial_set_dtr(dev->serial, SERIAL_HIGH);  // RESET released
				msleep(10);
				serial_set_rts(dev->serial, boot_active);  // BOOT asserted
			}
			serial_set_dtr(dev->serial, SERIAL_LOW);  // RESET asserted
			msleep(reset_delay);
			serial_set_dtr(dev->serial, SERIAL_HIGH);  // RESET released
			break;
		}

		case CSKBURN_RESET_DUAL_NPN:
			// Cross-wired NPN pair (Q1/Q2 S8050)
			// DTR>RTS -> Q1 on -> PRST=LOW; RTS>DTR -> Q2 on -> RXD=LOW
			// ① Assert PRST: DTR=HIGH, RTS=LOW
			if (serial_set_dtr(dev->serial, SERIAL_HIGH) != 0) {
				return -CSKBURN_ERR_RESET_PIN_FAILED;
			}
			serial_set_rts(dev->serial, SERIAL_LOW);
			msleep(reset_delay);
			if (enter_bootloader) {
				// ② Release PRST + pull RXD low: DTR=LOW, RTS=HIGH
				serial_set_dtr(dev->serial, SERIAL_LOW);
				serial_set_rts(dev->serial, SERIAL_HIGH);
				msleep(50);
			}
			// ③ Release both: DTR=LOW, RTS=LOW
			serial_set_dtr(dev->serial, SERIAL_LOW);
			serial_set_rts(dev->serial, SERIAL_LOW);
			break;

		default:
			return -EINVAL;
	}

	return 0;
}

static int
map_serial_open_error(int ret)
{
	switch (-ret) {
		case ENOENT:
		case ENODEV:
			return -CSKBURN_ERR_SERIAL_NOT_FOUND;
		case EACCES:
			return -CSKBURN_ERR_SERIAL_ACCESS_DENIED;
		case EBUSY:
			return -CSKBURN_ERR_SERIAL_BUSY;
		case EIO:
			return -CSKBURN_ERR_SERIAL_CONFIG_FAILED;
		default:
			return -CSKBURN_ERR_SERIAL_OPEN_FAILED;
	}
}

int
cskburn_serial_open(cskburn_serial_device_t **dev, const char *path, cskburn_serial_chip_t chip,
		int32_t timeout)
{
	int ret;
	if (dev == NULL || (int)chip < 0 || chip >= BURNERS_COUNT || burners[chip].burner == NULL) {
		return -EINVAL;
	}

	serial_dev_t *serial = NULL;
	ret = serial_open(path, &serial);
	if (ret != 0) {
		ret = map_serial_open_error(ret);
		goto err_serial;
	}

	slip_dev_t *slip = slip_init(serial, MAX_REQ_SLIP_LEN, MAX_RES_SLIP_LEN);
	if (slip == NULL) {
		ret = -ENOMEM;
		goto err_slip;
	}

	(*dev) = (cskburn_serial_device_t *)calloc(1, sizeof(cskburn_serial_device_t));
	if (*dev == NULL) {
		ret = -ENOMEM;
		goto err_dev;
	}

	(*dev)->serial = serial;
	(*dev)->slip = slip;
	(*dev)->req_buf = (uint8_t *)calloc(1, MAX_REQ_RAW_LEN);
	(*dev)->res_buf = (uint8_t *)calloc(1, MAX_RES_RAW_LEN);
	if ((*dev)->req_buf == NULL || (*dev)->res_buf == NULL) {
		ret = -ENOMEM;
		goto err_buf;
	}

	(*dev)->req_hdr = (*dev)->req_buf;
	(*dev)->req_cmd = (*dev)->req_buf + sizeof(csk_command_t);
	(*dev)->chip = chip;

	(*dev)->burner_img = burners[chip].burner;
	(*dev)->burner_len = *burners[chip].len_ptr;
	(*dev)->burner_info = &burners[chip].info;

	(*dev)->timeout = timeout;

	return 0;

err_buf:
	free((*dev)->req_buf);
	free((*dev)->res_buf);
	free(*dev);
	*dev = NULL;
err_dev:
	slip_deinit(&slip);
err_slip:
	serial_close(&serial);
err_serial:
	return ret;
}

void
cskburn_serial_close(cskburn_serial_device_t **dev)
{
	if (dev != NULL) {
		if ((*dev)->slip != NULL) {
			slip_deinit(&(*dev)->slip);
		}
		if ((*dev)->serial != NULL) {
			serial_close(&(*dev)->serial);
		}
		if ((*dev)->req_buf != NULL) {
			free((*dev)->req_buf);
		}
		if ((*dev)->res_buf != NULL) {
			free((*dev)->res_buf);
		}
		free(*dev);
		*dev = NULL;
	}
}

static int
try_sync(cskburn_serial_device_t *dev, int timeout)
{
	int ret;
	uint64_t start = time_monotonic();
	do {
		ret = cmd_sync(dev, 100);
		if (ret == 0) {
			return 0;
		} else if (ret != -ETIMEDOUT) {
			return ret;
		}
	} while (TIME_SINCE_MS(start) < (uint32_t)timeout);
	return -ETIMEDOUT;
}

static int
try_loader_block(cskburn_serial_device_t *dev, uint8_t *data, uint32_t data_len, uint32_t seq)
{
	int ret = -ETIMEDOUT;
	uint32_t attempts = dev->burner_info->retry_loader_blocks ? LOADER_BLOCK_TRIES : 1;

	for (uint32_t i = 0; i < attempts; i++) {
		ret = cmd_mem_block(dev, data, data_len, seq);
		if (ret == 0) {
			return ret;
		} else if (ret < 0 && ret != -ETIMEDOUT) {
			return ret;
		}
	}
	return ret;
}

int
cskburn_serial_connect(cskburn_serial_device_t *dev, uint32_t reset_delay, uint32_t probe_timeout,
		cskburn_reset_strategy_t strategy)
{
	int ret;

	if (reset_delay != 0) {
		if ((ret = do_reset(dev, strategy, true, reset_delay)) != 0) {
			return ret;
		}
	}

	serial_set_speed(dev->serial, BAUD_RATE_INIT);

	ret = try_sync(dev, probe_timeout);
	if (ret == -ETIMEDOUT) {
		return -CSKBURN_ERR_PROBE_NO_SYNC;
	}
	return ret;
}

int
cskburn_serial_enter(
		cskburn_serial_device_t *dev, uint32_t baud_rate, uint8_t *burner, uint32_t len)
{
	int ret;
	bool custom_burner = burner != NULL && len > 0;
	dev->loader_running = false;
	dev->flash_layout_queried = false;
	dev->has_flash_layout = false;
	memset(&dev->flash_layout, 0, sizeof(dev->flash_layout));
	dev->read_stream = !custom_burner && dev->burner_info->supports_read_flash_stream;

	if ((burner == NULL || len == 0) && dev->burner_img != NULL && dev->burner_len > 0) {
		burner = (uint8_t *)dev->burner_img;
		len = dev->burner_len;
	}

	if (burner != NULL && len > 0) {
		uint64_t t1 = time_monotonic();

		// For CSK6 and ARCS CMD_CHANGE_BAUD is supported by the ROM, so take advantage
		// of it to speed up the process.
		bool load_speedup = (dev->chip == CHIP_VENUS || dev->chip == CHIP_ARCS ||
								 dev->chip == CHIP_VENUSA) &&
				baud_rate != BAUD_RATE_INIT;
		uint32_t loader_baud = baud_rate > ROM_BAUD_RATE_MAX ? ROM_BAUD_RATE_MAX : baud_rate;

		if (load_speedup) {
			if ((ret = cmd_change_baud(dev, loader_baud, BAUD_RATE_INIT)) != 0) {
				LOGD_RET(ret, "DEBUG: ROM baud change failed");
				if (ret < 0) {
					return -CSKBURN_ERR_SERIAL_BAUD_UNSUPPORTED;
				}
				return -CSKBURN_ERR_ROM_BAUD_REJECTED;
			}

			if ((ret = try_sync(dev, 2000)) != 0) {
				LOGD_RET(ret, "DEBUG: ROM sync lost after baud change");
				return -CSKBURN_ERR_ROM_SYNC_LOST;
			}
		}

		uint32_t offset, length;
		uint32_t blocks = BLOCKS(len, RAM_BLOCK_SIZE);

		if ((ret = cmd_mem_begin(dev, len, blocks, RAM_BLOCK_SIZE, dev->burner_info->load_addr)) !=
				0) {
			LOGD_RET(ret, "DEBUG: mem_begin failed while loading burner");
			return -CSKBURN_ERR_BURNER_LOAD_FAILED;
		}
		if (dev->burner_info->retry_loader_blocks) {
			msleep(50);
		}

		for (uint32_t i = 0; i < blocks; i++) {
			offset = RAM_BLOCK_SIZE * i;
			length = RAM_BLOCK_SIZE;

			if (offset + length > len) {
				length = len - offset;
			}

			if ((ret = try_loader_block(dev, burner + offset, length, i)) != 0) {
				LOGD_RET(ret, "DEBUG: mem_block %u failed while loading burner", i);
				return -CSKBURN_ERR_BURNER_LOAD_FAILED;
			}
			if (dev->burner_info->retry_loader_blocks) {
				msleep(5);
			}
		}

		if ((ret = cmd_mem_finish(dev, OPTION_REBOOT, dev->burner_info->load_addr)) != 0) {
			LOGD_RET(ret, "DEBUG: mem_finish failed while loading burner");
			return -CSKBURN_ERR_BURNER_LOAD_FAILED;
		}

		// RAM proxy is up with default baud rate
		if (load_speedup) {
			serial_set_speed(dev->serial, BAUD_RATE_INIT);
		}

		msleep(500);

		uint64_t t2 = time_monotonic();
		print_time_spent("Writing RAM loader", t1, t2);
	}

	dev->loader_running = true;
	if ((ret = try_sync(dev, 2000)) != 0) {
		LOGD_RET(ret, "DEBUG: Burner did not respond");
		return -CSKBURN_ERR_BURNER_NO_RESPONSE;
	}

	if (!custom_burner && dev->burner_info->requires_sys_clk) {
		venusa_clk_config_t config;
		memset(&config, 0xFF, sizeof(config));
		if ((ret = cmd_set_sys_clk(dev, &config)) != 0) {
			LOGD_RET(ret, "DEBUG: setting VenusA system clock failed");
			return ret > 0 ? ret : -CSKBURN_ERR_BURNER_NO_RESPONSE;
		}
	}

	if ((ret = cmd_change_baud(dev, baud_rate, BAUD_RATE_INIT)) != 0) {
		LOGD_RET(ret, "DEBUG: Burner baud change failed");
		if (ret < 0) {
			return -CSKBURN_ERR_SERIAL_BAUD_UNSUPPORTED;
		}
		return -CSKBURN_ERR_BAUD_REJECTED;
	}

	msleep(200);

	if ((ret = try_sync(dev, 2000)) != 0) {
		LOGD_RET(ret, "DEBUG: Burner sync lost after baud change");
		return -CSKBURN_ERR_BAUD_SYNC_LOST;
	}

	return 0;
}

static int
try_flash_block(cskburn_serial_device_t *dev, uint8_t *data, uint32_t data_len, uint32_t seq)
{
	int ret;
	for (int i = 0; i < FLASH_BLOCK_TRIES; i++) {
		if (i > 0) {
			LOGD("DEBUG: Attempts %d writing block %d", i, seq);
		}
		ret = cmd_flash_block(dev, data, data_len, seq);
		if (ret == 0) {
			return 0;
		} else if (ret == -ETIMEDOUT) {
			continue;
		} else if (ret < 0) {  // In case of hardware error
			return ret;
		}
	}
	return ret;
}

static int
try_nand_block(cskburn_serial_device_t *dev, uint8_t *data, uint32_t data_len, uint32_t seq)
{
	int ret;
	for (int i = 0; i < FLASH_BLOCK_TRIES; i++) {
		if (i > 0) {
			LOGD("DEBUG: Attempts %d writing block %d", i, seq);
		}
		ret = cmd_nand_block(dev, data, data_len, seq);
		if (ret == 0) {
			return 0;
		} else if (ret < 0) {  // In case of hardware error
			return ret;
		}
	}
	return ret;
}

static int
try_emmc_block(cskburn_serial_device_t *dev, uint8_t *data, uint32_t data_len, uint32_t seq)
{
	int ret = -ETIMEDOUT;
	for (int i = 0; i < FLASH_BLOCK_TRIES; i++) {
		ret = cmd_emmc_block(dev, data, data_len, seq);
		if (ret == 0) {
			return 0;
		} else if (ret != -ETIMEDOUT && ret != 0x0A) {
			return ret;
		}
	}
	return ret;
}

typedef struct {
	uint32_t addr;
	uint32_t size;
} flash_segment_t;

static int
split_flash_segments(cskburn_serial_device_t *dev, cskburn_serial_target_t target, uint32_t addr,
		uint32_t size, flash_segment_t *segs, uint32_t max_segs, uint32_t *seg_count)
{
	if (size == 0 || segs == NULL || max_segs == 0 || seg_count == NULL ||
			(uint64_t)addr + size > (1ULL << 32)) {
		return -EINVAL;
	}
	if (target != TARGET_FLASH || !dev->has_flash_layout || dev->flash_layout.flash_count <= 1) {
		segs[0].addr = addr;
		segs[0].size = size;
		*seg_count = 1;
		return 0;
	}

	uint64_t end = (uint64_t)addr + size;
	if (end > dev->flash_layout.total_size) {
		return -EINVAL;
	}

	uint64_t base = 0;
	uint32_t count = 0;
	for (uint32_t i = 0; i < dev->flash_layout.flash_count; i++) {
		uint64_t limit = base + dev->flash_layout.flash_size[i];
		uint64_t seg_start = addr > base ? addr : base;
		uint64_t seg_end = end < limit ? end : limit;
		if (seg_start < seg_end) {
			if (count >= max_segs) {
				return -EINVAL;
			}
			segs[count].addr = (uint32_t)seg_start;
			segs[count].size = (uint32_t)(seg_end - seg_start);
			count++;
		}
		base = limit;
	}
	if (count == 0) {
		return -EINVAL;
	}
	*seg_count = count;
	return 0;
}

typedef struct {
	writer_t *inner;
	bool verify;
	mbedtls_md5_context seg_md5;
	mbedtls_md5_context all_md5;
	uint32_t total_received;
	uint32_t total_size;
	void (*on_progress)(int32_t read_bytes, uint32_t total_bytes);
} tee_writer_ctx_t;

static uint32_t
tee_writer_write(writer_t *writer, const uint8_t *buf, uint32_t size)
{
	tee_writer_ctx_t *ctx = (tee_writer_ctx_t *)writer->ctx;
	uint32_t wrote = ctx->inner->write(ctx->inner, buf, size);
	if (wrote > 0) {
		if (ctx->verify) {
			mbedtls_md5_update(&ctx->seg_md5, buf, wrote);
			mbedtls_md5_update(&ctx->all_md5, buf, wrote);
		}
		ctx->total_received += wrote;
		if (ctx->on_progress != NULL) {
			ctx->on_progress((int32_t)ctx->total_received, ctx->total_size);
		}
	}
	return wrote;
}

static uint32_t
discard_writer_write(writer_t *writer, const uint8_t *buf, uint32_t size)
{
	(void)writer;
	(void)buf;
	return size;
}

int
cskburn_serial_write(cskburn_serial_device_t *dev, cskburn_serial_target_t target, uint32_t addr,
		reader_t *reader, uint32_t jump,
		void (*on_progress)(int32_t wrote_bytes, uint32_t total_bytes))
{
	int ret;
	uint32_t offset, length;
	uint8_t buffer[FLASH_BLOCK_SIZE];
	uint64_t t1 = time_monotonic();

	if (target == TARGET_FLASH) {
		flash_segment_t segs[CSKBURN_FLASH_LAYOUT_MAX_DEVICES];
		uint32_t seg_count = 0;
		if ((ret = split_flash_segments(dev, target, addr, reader->size, segs,
					 CSKBURN_FLASH_LAYOUT_MAX_DEVICES, &seg_count)) != 0) {
			return ret;
		}

		uint32_t written_base = 0;
		for (uint32_t s = 0; s < seg_count; s++) {
			uint32_t seg_size = segs[s].size;
			uint32_t blocks = BLOCKS(seg_size, FLASH_BLOCK_SIZE);

			if ((ret = cmd_flash_begin(dev, seg_size, blocks, FLASH_BLOCK_SIZE, segs[s].addr)) !=
					0) {
				LOGD_RET(ret, "DEBUG: flash_begin at 0x%08X failed", segs[s].addr);
				return ret > 0 ? ret : -CSKBURN_ERR_FLASH_WRITE_FAILED;
			}

			for (uint32_t i = 0; i < blocks; i++) {
				offset = FLASH_BLOCK_SIZE * i;
				length = FLASH_BLOCK_SIZE;

				if (offset + length > seg_size) {
					length = seg_size - offset;
				}

				if (reader->read(reader, buffer, length) != length) {
					return -CSKBURN_ERR_FILE_READ_FAILED;
				}

				if ((ret = try_flash_block(dev, buffer, length, i)) != 0) {
					LOGD_RET(ret, "DEBUG: flash_block %u at 0x%08X failed", i, segs[s].addr);
					return ret > 0 ? ret : -CSKBURN_ERR_FLASH_WRITE_FAILED;
				}

				if (on_progress != NULL) {
					on_progress((int32_t)(written_base + offset + length), reader->size);
				}
			}

			if ((ret = cmd_flash_finish(dev)) != 0) {
				LOGD_RET(ret, "DEBUG: flash_finish at 0x%08X failed", segs[s].addr);
				return ret > 0 ? ret : -CSKBURN_ERR_FLASH_WRITE_FAILED;
			}

			written_base += seg_size;
		}

		uint64_t t2 = time_monotonic();
		print_time_spent_with_speed("Writing", t1, t2, reader->size);
		return 0;
	}

	uint32_t blocks = BLOCKS(reader->size, FLASH_BLOCK_SIZE);
	int err_code;
	if (target == TARGET_NAND) {
		err_code = CSKBURN_ERR_NAND_WRITE_FAILED;
		if ((ret = cmd_nand_begin(dev, reader->size, blocks, FLASH_BLOCK_SIZE, addr)) != 0) {
			LOGD_RET(ret, "DEBUG: nand_begin failed");
			return ret > 0 ? ret : -err_code;
		}
	} else if (target == TARGET_RAM) {
		err_code = CSKBURN_ERR_RAM_WRITE_FAILED;
		if ((ret = cmd_mem_begin(dev, reader->size, blocks, FLASH_BLOCK_SIZE, addr)) != 0) {
			LOGD_RET(ret, "DEBUG: mem_begin failed");
			return ret > 0 ? ret : -err_code;
		}
	} else if (target == TARGET_EMMC && dev->burner_info->supports_emmc) {
		err_code = CSKBURN_ERR_EMMC_WRITE_FAILED;
		if ((ret = cmd_emmc_begin(dev, reader->size, blocks, FLASH_BLOCK_SIZE, addr)) != 0) {
			LOGD_RET(ret, "DEBUG: emmc_begin failed");
			return ret > 0 ? ret : -err_code;
		}
	} else {
		return -EINVAL;
	}

	uint32_t i = 0;
	while (i < blocks) {
		offset = FLASH_BLOCK_SIZE * i;
		length = FLASH_BLOCK_SIZE;

		if (offset + length > reader->size) {
			length = reader->size - offset;
		}

		if (reader->read(reader, buffer, length) != length) {
			return -CSKBURN_ERR_FILE_READ_FAILED;
		}

		if (target == TARGET_NAND) {
			if ((ret = try_nand_block(dev, buffer, length, i)) != 0) {
				LOGD_RET(ret, "DEBUG: nand_block %u failed", i);
				return ret > 0 ? ret : -err_code;
			}
		} else if (target == TARGET_RAM) {
			if ((ret = cmd_mem_block(dev, buffer, length, i)) != 0) {
				LOGD_RET(ret, "DEBUG: mem_block %u failed", i);
				return ret > 0 ? ret : -err_code;
			}
		} else if (target == TARGET_EMMC) {
			if ((ret = try_emmc_block(dev, buffer, length, i)) != 0) {
				LOGD_RET(ret, "DEBUG: emmc_block %u failed", i);
				return ret > 0 ? ret : -err_code;
			}
		}

		i++;

		if (on_progress != NULL) {
			on_progress(offset + length, reader->size);
		}
	}

	if (target == TARGET_NAND) {
		if ((ret = cmd_nand_finish(dev)) != 0) {
			LOGD_RET(ret, "DEBUG: nand_finish failed");
			return ret > 0 ? ret : -err_code;
		}
	} else if (target == TARGET_RAM) {
		if ((ret = cmd_mem_finish(dev, jump ? OPTION_JUMP : OPTION_RUN, jump)) != 0) {
			LOGD_RET(ret, "DEBUG: mem_finish failed");
			return ret > 0 ? ret : -err_code;
		}
	} else if (target == TARGET_EMMC) {
		if ((ret = cmd_emmc_finish(dev)) != 0) {
			LOGD_RET(ret, "DEBUG: emmc_finish failed");
			return ret > 0 ? ret : -err_code;
		}
	}

	uint64_t t2 = time_monotonic();
	print_time_spent_with_speed("Writing", t1, t2, reader->size);

	return 0;
}

static int
cskburn_serial_read_legacy(cskburn_serial_device_t *dev, cskburn_serial_target_t target,
		uint32_t addr, uint32_t size, writer_t *writer, uint8_t *md5,
		void (*on_progress)(int32_t read_bytes, uint32_t total_bytes))
{
	int ret;

	uint64_t t1 = time_monotonic();

	uint8_t buffer[EMMC_READ_SIZE];
	uint32_t offset = 0, read_size;
	while (offset < size) {
		uint32_t block_size = target == TARGET_EMMC ? EMMC_READ_SIZE : FLASH_READ_SIZE;
		uint32_t want = size - offset;
		if (want > block_size) {
			want = block_size;
		}

		if (target == TARGET_FLASH) {
			ret = cmd_read_flash(dev, addr + offset, want, buffer, &read_size);
		} else if (target == TARGET_EMMC && dev->burner_info->supports_emmc) {
			ret = cmd_read_emmc(dev, addr + offset, want, buffer, &read_size);
		} else {
			return -EINVAL;
		}
		if (ret != 0) {
			LOGD_RET(ret, "DEBUG: read target at 0x%08X failed", addr + offset);
			int err = target == TARGET_EMMC ? CSKBURN_ERR_EMMC_READ_FAILED :
															 CSKBURN_ERR_FLASH_READ_FAILED;
			return ret > 0 ? ret : -err;
		}

		if (read_size == 0) {
			return target == TARGET_EMMC ? -CSKBURN_ERR_EMMC_READ_FAILED :
															 -CSKBURN_ERR_FLASH_READ_FAILED;
		}

		uint32_t to_write = read_size < want ? read_size : want;
		if (writer->write(writer, buffer, to_write) != to_write) {
			return -CSKBURN_ERR_FILE_WRITE_FAILED;
		}

		offset += to_write;

		if (on_progress != NULL) {
			on_progress(offset, size);
		}
	}

	uint64_t t2 = time_monotonic();
	print_time_spent_with_speed("Reading", t1, t2, size);

	if (md5 != NULL) {
		uint64_t t1 = time_monotonic();

		if (target == TARGET_FLASH) {
			ret = cmd_flash_md5sum(dev, addr, size, md5);
		} else {
			ret = cmd_emmc_md5(dev, addr, size, md5);
		}
		if (ret != 0) {
			LOGD_RET(ret, "DEBUG: target MD5 0x%08X+%u failed", addr, size);
			return ret > 0 ? ret : -CSKBURN_ERR_VERIFY_READ_FAILED;
		}

		uint64_t t2 = time_monotonic();
		print_time_spent_with_speed("Verifying", t1, t2, size);
	}

	return 0;
}

static int
cskburn_serial_read_stream(cskburn_serial_device_t *dev, cskburn_serial_target_t target,
		uint32_t addr, uint32_t size, writer_t *writer, uint8_t *md5,
		void (*on_progress)(int32_t read_bytes, uint32_t total_bytes))
{
	int ret;

	uint64_t t1 = time_monotonic();

	ret = cmd_read_flash_stream(dev, addr, size, writer, md5, on_progress);
	if (ret != 0) {
		LOGD_RET(ret, "DEBUG: read_flash_stream at 0x%08X (%u bytes) failed", addr, size);
		return ret > 0 ? ret : -CSKBURN_ERR_FLASH_READ_FAILED;
	}

	uint64_t t2 = time_monotonic();
	print_time_spent_with_speed("Reading", t1, t2, size);

	return 0;
}

int
cskburn_serial_read(cskburn_serial_device_t *dev, cskburn_serial_target_t target, uint32_t addr,
		uint32_t size, writer_t *writer, uint8_t *md5,
		void (*on_progress)(int32_t read_bytes, uint32_t total_bytes))
{
	if (target == TARGET_FLASH && dev->burner_info->supports_flash_layout &&
			!dev->flash_layout_queried) {
		cskburn_flash_layout_t layout;
		int ret = cskburn_serial_get_flash_layout(dev, &layout);
		/* 旧 Loader 未实现布局命令时继续使用普通读取。 */
		if (ret != 0 && ret != 0xFF && ret != -ENOTSUP && ret != -ETIMEDOUT) {
			return ret;
		}
	}

	if (target == TARGET_FLASH) {
		flash_segment_t segs[CSKBURN_FLASH_LAYOUT_MAX_DEVICES];
		uint32_t seg_count = 0;
		int ret = split_flash_segments(
				dev, target, addr, size, segs, CSKBURN_FLASH_LAYOUT_MAX_DEVICES, &seg_count);
		if (ret != 0) {
			return ret;
		}
		if (seg_count > 1) {
			uint64_t t1 = time_monotonic();
			tee_writer_ctx_t ctx = {
					.inner = writer,
					.verify = md5 != NULL,
					.total_received = 0,
					.total_size = size,
					.on_progress = on_progress,
			};
			writer_t tee_writer = {
					.write = tee_writer_write,
					.ctx = &ctx,
			};
			if (ctx.verify) {
				mbedtls_md5_init(&ctx.seg_md5);
				mbedtls_md5_init(&ctx.all_md5);
				mbedtls_md5_starts(&ctx.all_md5);
			}
			for (uint32_t s = 0; s < seg_count; s++) {
				uint8_t seg_remote_md5[16];
				uint8_t seg_local_md5[16];
				if (ctx.verify) {
					mbedtls_md5_starts(&ctx.seg_md5);
				}
				if (dev->read_stream) {
					ret = cmd_read_flash_stream(dev, segs[s].addr, segs[s].size, &tee_writer,
							ctx.verify ? seg_remote_md5 : NULL, NULL);
					if (ret != 0) {
						LOGD_RET(ret,
								"DEBUG: read_flash_stream at 0x%08X (%u bytes) failed",
								segs[s].addr, segs[s].size);
						ret = ret > 0 ? ret : -CSKBURN_ERR_FLASH_READ_FAILED;
						break;
					}
				} else {
					ret = cskburn_serial_read_legacy(dev, target, segs[s].addr, segs[s].size,
							&tee_writer, ctx.verify ? seg_remote_md5 : NULL, NULL);
					if (ret != 0) {
						break;
					}
				}
				if (ctx.verify) {
					mbedtls_md5_finish(&ctx.seg_md5, seg_local_md5);
					if (memcmp(seg_local_md5, seg_remote_md5, sizeof(seg_local_md5)) != 0) {
						LOGD("DEBUG: segment 0x%08X+%u MD5 mismatch", segs[s].addr, segs[s].size);
						ret = -CSKBURN_ERR_VERIFY_MISMATCH;
						break;
					}
				}
			}
			if (ctx.verify) {
				if (ret == 0) {
					mbedtls_md5_finish(&ctx.all_md5, md5);
				}
				mbedtls_md5_free(&ctx.seg_md5);
				mbedtls_md5_free(&ctx.all_md5);
			}
			if (ret == 0) {
				print_time_spent_with_speed("Reading", t1, time_monotonic(), size);
			}
			return ret;
		}
	}

	if (target == TARGET_FLASH && dev->read_stream) {
		return cskburn_serial_read_stream(dev, target, addr, size, writer, md5, on_progress);
	} else {
		return cskburn_serial_read_legacy(dev, target, addr, size, writer, md5, on_progress);
	}
}

int
cskburn_serial_erase_all(
		cskburn_serial_device_t *dev, cskburn_serial_target_t target, uint64_t flash_size)
{
	int ret;

	if (target == TARGET_FLASH) {
		uint64_t t1 = time_monotonic();

		uint32_t flash_size_mb = (uint32_t)(flash_size >> 20);
		if (flash_size % (1ULL << 20) != 0) {
			flash_size_mb++;
		}
		if ((ret = cmd_flash_erase_chip(dev, flash_size_mb)) != 0) {
			LOGD_RET(ret, "DEBUG: flash_erase_chip failed");
			return ret > 0 ? ret : -CSKBURN_ERR_FLASH_ERASE_FAILED;
		}

		uint64_t t2 = time_monotonic();
		print_time_spent("Erasing", t1, t2);

		return 0;
	} else if (target == TARGET_NAND) {
		return -ENOTSUP;
	} else if (target == TARGET_EMMC) {
		return -ENOTSUP;
	}

	return -EINVAL;
}

int
cskburn_serial_erase(
		cskburn_serial_device_t *dev, cskburn_serial_target_t target, uint32_t addr, uint32_t size)
{
	/* eMMC 的 0:0 是整卡擦除指令，范围 API 不允许隐式触发。 */
	if (size == 0 || (uint64_t)addr + size > (1ULL << 32)) {
		return -EINVAL;
	}
	int ret;

	if (target == TARGET_FLASH) {
		flash_segment_t segs[CSKBURN_FLASH_LAYOUT_MAX_DEVICES];
		uint32_t seg_count = 0;
		if ((ret = split_flash_segments(
					 dev, target, addr, size, segs, CSKBURN_FLASH_LAYOUT_MAX_DEVICES, &seg_count)) !=
				0) {
			return ret;
		}

		uint64_t t1 = time_monotonic();
		for (uint32_t s = 0; s < seg_count; s++) {
			if ((ret = cmd_flash_erase_region(dev, segs[s].addr, segs[s].size)) != 0) {
				LOGD_RET(ret, "DEBUG: flash_erase_region 0x%08X+%u failed", segs[s].addr,
						segs[s].size);
				return ret > 0 ? ret : -CSKBURN_ERR_FLASH_ERASE_FAILED;
			}
		}

		uint64_t t2 = time_monotonic();
		print_time_spent_with_speed("Erasing", t1, t2, size);

		return 0;
	} else if (target == TARGET_NAND) {
		return -ENOTSUP;
	} else if (target == TARGET_EMMC && dev->burner_info->supports_emmc) {
		uint64_t t1 = time_monotonic();
		if ((ret = cmd_emmc_erase_region(dev, addr, size)) != 0) {
			LOGD_RET(ret, "DEBUG: emmc_erase_region 0x%08X+%u failed", addr, size);
			return ret > 0 ? ret : -CSKBURN_ERR_EMMC_ERASE_FAILED;
		}
		print_time_spent_with_speed("Erasing", t1, time_monotonic(), size);
		return 0;
	}

	return -EINVAL;
}

int
cskburn_serial_lock(cskburn_serial_device_t *dev, cskburn_serial_target_t target)
{
	if (target != TARGET_FLASH || !dev->burner_info->supports_flash_lock) {
		return -ENOTSUP;
	}
	int ret = cmd_flash_lock(dev);
	return ret > 0 ? ret : ret == 0 ? 0 : -CSKBURN_ERR_FLASH_LOCK_FAILED;
}

int
cskburn_serial_unlock(cskburn_serial_device_t *dev, cskburn_serial_target_t target)
{
	if (target != TARGET_FLASH || !dev->burner_info->supports_flash_lock) {
		return -ENOTSUP;
	}
	int ret = cmd_flash_unlock(dev);
	return ret > 0 ? ret : ret == 0 ? 0 : -CSKBURN_ERR_FLASH_UNLOCK_FAILED;
}

int
cskburn_serial_get_flash_protection(cskburn_serial_device_t *dev,
		cskburn_serial_target_t target, cskburn_flash_protection_t *protection)
{
	if (target != TARGET_FLASH || !dev->burner_info->supports_flash_lock || protection == NULL) {
		return -ENOTSUP;
	}

	uint32_t value = CSKBURN_FLASH_PROTECTION_UNKNOWN;
	int ret = cmd_get_flash_protection(dev, &value);
	/* 外部旧 Loader 未实现状态查询，自动解锁流程应跳过此能力。 */
	if (ret == 0xFF) {
		return -ENOTSUP;
	}
	if (ret != 0) {
		return ret;
	}
	if (value > CSKBURN_FLASH_PROTECTION_UNKNOWN) {
		return -EIO;
	}
	*protection = (cskburn_flash_protection_t)value;
	return 0;
}

int
cskburn_serial_verify(cskburn_serial_device_t *dev, cskburn_serial_target_t target, uint32_t addr,
		uint32_t size, uint8_t *md5)
{
	int ret;

	if (target == TARGET_FLASH) {
		uint64_t t1 = time_monotonic();

		if ((ret = cmd_flash_md5sum(dev, addr, size, md5)) != 0) {
			flash_segment_t segs[CSKBURN_FLASH_LAYOUT_MAX_DEVICES];
			uint32_t seg_count = 0;
			if (ret == 0xC3 &&
					split_flash_segments(dev, target, addr, size, segs,
							CSKBURN_FLASH_LAYOUT_MAX_DEVICES, &seg_count) == 0 &&
					seg_count > 1) {
				writer_t discard = {.write = discard_writer_write};
				LOGD("DEBUG: loader rejected cross-flash MD5; falling back to segmented read");
				return cskburn_serial_read(dev, target, addr, size, &discard, md5, NULL);
			}
			LOGD_RET(ret, "DEBUG: flash_md5sum 0x%08X+%u failed", addr, size);
			return ret > 0 ? ret : -CSKBURN_ERR_VERIFY_READ_FAILED;
		}

		uint64_t t2 = time_monotonic();
		print_time_spent_with_speed("Verifying", t1, t2, size);

		return 0;
	} else if (target == TARGET_NAND) {
		uint64_t t1 = time_monotonic();

		if ((ret = cmd_nand_md5(dev, addr, size, md5)) != 0) {
			LOGD_RET(ret, "DEBUG: nand_md5 0x%08X+%u failed", addr, size);
			return ret > 0 ? ret : -CSKBURN_ERR_VERIFY_READ_FAILED;
		}

		uint64_t t2 = time_monotonic();
		print_time_spent_with_speed("Verifying", t1, t2, size);

		return 0;
	} else if (target == TARGET_EMMC && dev->burner_info->supports_emmc) {
		uint64_t t1 = time_monotonic();
		if ((ret = cmd_emmc_md5(dev, addr, size, md5)) != 0) {
			LOGD_RET(ret, "DEBUG: emmc_md5 0x%08X+%u failed", addr, size);
			return ret > 0 ? ret : -CSKBURN_ERR_VERIFY_READ_FAILED;
		}
		print_time_spent_with_speed("Verifying", t1, time_monotonic(), size);
		return 0;
	}

	return -EINVAL;
}

int
cskburn_serial_read_chip_id(cskburn_serial_device_t *dev, uint8_t *chip_id)
{
	int ret = cmd_read_chip_id(dev, chip_id);
	if (ret != 0) {
		LOGD_RET(ret, "DEBUG: read_chip_id failed");
		return ret > 0 ? ret : -CSKBURN_ERR_CHIP_ID_READ_FAILED;
	}
	return 0;
}

int
cskburn_serial_get_flash_info(
		cskburn_serial_device_t *dev, uint32_t *flash_id, uint64_t *flash_size)
{
	int ret;

	if ((ret = cmd_read_flash_id(dev, flash_id)) != 0) {
		LOGD_RET(ret, "DEBUG: read_flash_id failed");
		return ret > 0 ? ret : -CSKBURN_ERR_FLASH_ID_READ_FAILED;
	}

	if ((*flash_id & 0xFFFFFF) == 0x000000 || (*flash_id & 0xFFFFFF) == 0xFFFFFF) {
		// In case flash is not present
		return -CSKBURN_ERR_FLASH_NOT_DETECTED;
	}

	uint8_t capacity = (*flash_id >> 16) & 0xFF;
	if (capacity == 0 || capacity > 31) {
		return -CSKBURN_ERR_FLASH_NOT_DETECTED;
	}
	*flash_size = 2ULL << (capacity - 1);
	return 0;
}

int
cskburn_serial_get_flash_layout(
		cskburn_serial_device_t *dev, cskburn_flash_layout_t *layout)
{
	if (dev == NULL || layout == NULL) {
		return -EINVAL;
	}
	if (!dev->burner_info->supports_flash_layout) {
		return -ENOTSUP;
	}
	dev->flash_layout_queried = true;
	dev->has_flash_layout = false;
	memset(&dev->flash_layout, 0, sizeof(dev->flash_layout));
	dev->read_stream = false;
	int ret = cmd_get_flash_layout(dev, layout);
	if (ret != 0) {
		return ret;
	}
	uint64_t total = 0;
	if (layout->version != CSKBURN_FLASH_LAYOUT_VERSION ||
			!(layout->capabilities & CSKBURN_FLASH_LAYOUT_CAP_LOGICAL_ADDRESSING) ||
			layout->flash_count == 0 || layout->flash_count > CSKBURN_FLASH_LAYOUT_MAX_DEVICES) {
		return -EIO;
	}
	for (uint32_t i = 0; i < layout->flash_count; i++) {
		if (layout->flash_size[i] == 0) return -EIO;
		total += layout->flash_size[i];
	}
	if (total != layout->total_size) return -EIO;
	dev->flash_layout = *layout;
	dev->has_flash_layout = true;
	dev->read_stream = (layout->capabilities & CSKBURN_FLASH_LAYOUT_CAP_READ_STREAM) != 0;
	LOGD("Flash read mode: %s", dev->read_stream ? "stream" : "legacy");
	return 0;
}

int
cskburn_serial_init_nand(cskburn_serial_device_t *dev, nand_config_t *config, uint64_t *nand_size)
{
	int ret = cmd_nand_init(dev, config, nand_size);
	if (ret != 0) {
		LOGD_RET(ret, "DEBUG: nand_init failed");
		return ret > 0 ? ret : -CSKBURN_ERR_NAND_INIT_FAILED;
	}
	return 0;
}

int
cskburn_serial_get_emmc_info(cskburn_serial_device_t *dev, emmc_info_t *info)
{
	if (!dev->burner_info->supports_emmc) {
		return -ENOTSUP;
	}
	int ret = cmd_emmc_get_info(dev, info);
	if (ret != 0) {
		return ret > 0 ? ret : -CSKBURN_ERR_EMMC_INIT_FAILED;
	}
	return 0;
}

int
cskburn_serial_set_flash_index(cskburn_serial_device_t *dev, uint32_t index)
{
	if (!dev->burner_info->supports_flash_index) {
		return -ENOTSUP;
	}
	return cmd_set_flash_index(dev, index);
}

int
cskburn_serial_reset(
		cskburn_serial_device_t *dev, uint32_t reset_delay, cskburn_reset_strategy_t strategy)
{
	return do_reset(dev, strategy, false, reset_delay);
}

void
cskburn_serial_read_logs(cskburn_serial_device_t *dev, uint32_t baud)
{
	uint8_t buffer[1024];
	int32_t r;

	serial_discard_output(dev->serial);
	serial_set_speed(dev->serial, baud);

	while (true) {
		r = serial_read(dev->serial, buffer, sizeof(buffer), 100);
		if (r < 0) {
			LOGD("DEBUG: Failed reading logs: %d (%s)", r, strerror(-r));
			return;
		} else if (r == 0) {
			msleep(10);
			continue;
		}
		fwrite(buffer, 1, r, stdout);
		fflush(stdout);
	}
}
