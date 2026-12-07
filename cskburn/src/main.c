#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <libgen.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#if defined(_WIN32) || defined(_WIN64)
int _isatty(int);
#define isatty _isatty
#else
#include <unistd.h>
#endif

#include "log.h"
#include "msleep.h"
#include "read_parts.h"
#include "utils.h"
#ifndef WITHOUT_USB
#include "cskburn_usb.h"
#endif
#include "cskburn_serial.h"
#include "fsio.h"
#include "verify.h"

#define MAX_IMAGE_SIZE (32 * 1024 * 1024)
#define MAX_FLASH_PARTS 20
#define MAX_ERASE_PARTS 20
#define MAX_VERIFY_PARTS 20
#define ENTER_TRIES 5

/* One-line error output with machine-parseable code.
 *   E<code>  for known cskburn error codes (4-digit decimal)
 *   D<byte>  for positive device-reported status bytes (2-digit hex)
 */
#define ERR(code) LOGE("ERROR [E%04d]: %s", (code), cskburn_strerror(-(code)))
#define ERR_CTX(code, fmt, ...) \
	LOGE("ERROR [E%04d]: %s: " fmt, (code), cskburn_strerror(-(code)), ##__VA_ARGS__)
#define ERR_RET(ret, fmt, ...)                                                              \
	do {                                                                                    \
		int _r = (ret);                                                                     \
		if (_r > 0) {                                                                       \
			LOGE("ERROR [D%02X]: %s: " fmt, (uint8_t)_r, cskburn_strerror(_r),              \
					##__VA_ARGS__);                                                         \
		} else {                                                                            \
			LOGE("ERROR [E%04d]: %s: " fmt, -_r, cskburn_strerror(_r), ##__VA_ARGS__);      \
		}                                                                                   \
	} while (0)
#define ERR_RET_NO_CTX(ret)                                              \
	do {                                                                 \
		int _r = (ret);                                                  \
		if (_r > 0) {                                                    \
			LOGE("ERROR [D%02X]: %s", (uint8_t)_r, cskburn_strerror(_r));\
		} else {                                                         \
			LOGE("ERROR [E%04d]: %s", -_r, cskburn_strerror(_r));        \
		}                                                                \
	} while (0)

#define DEFAULT_BAUD 3000000

#define DEFAULT_PROBE_TIMEOUT 10 * 1000
#define DEFAULT_RESET_ATTEMPTS 4
#define DEFAULT_RESET_DELAY 500

#define DEFAULT_CHIP CASTOR

static struct option long_options[] = {
		{"help", no_argument, NULL, 'h'},
		{"version", no_argument, NULL, 'V'},
		{"verbose", no_argument, NULL, 'v'},
		{"trace", no_argument, NULL, 0},
		{"no-progress", no_argument, NULL, 0},
		{"wait", no_argument, NULL, 'w'},
		{"chip", required_argument, NULL, 'C'},
#ifndef WITHOUT_USB
		{"usb", required_argument, NULL, 'u'},
#endif
		{"serial", required_argument, NULL, 's'},
		{"baud", required_argument, NULL, 'b'},
#ifndef WITHOUT_USB
		{"repeat", no_argument, NULL, 'R'},
		{"check", no_argument, NULL, 'c'},
#endif
		{"nand", no_argument, NULL, 'n'},
		{"nand-4bit", no_argument, NULL, 0},
		{"nand-cmd", required_argument, NULL, 0},
		{"nand-clk", required_argument, NULL, 0},
		{"nand-dat0", required_argument, NULL, 0},
		{"nand-dat1", required_argument, NULL, 0},
		{"nand-dat2", required_argument, NULL, 0},
		{"nand-dat3", required_argument, NULL, 0},
		{"emmc", no_argument, NULL, 0},
		{"ram", no_argument, NULL, 'r'},
		{"jump", required_argument, NULL, 0},
		{"chip-id", no_argument, NULL, 0},
		{"read", required_argument, NULL, 0},
		{"erase", required_argument, NULL, 0},
		{"erase-all", no_argument, NULL, 0},
		{"lock", no_argument, NULL, 0},
		{"unlock", no_argument, NULL, 0},
		{"flash-protection", no_argument, NULL, 0},
		{"verify", required_argument, NULL, 0},
		{"verify-all", no_argument, NULL, 0},
		{"probe-timeout", required_argument, NULL, 0},
		{"reset-attempts", required_argument, NULL, 0},
		{"reset-delay", required_argument, NULL, 0},
		{"timeout", required_argument, NULL, 0},
		{"pass-delay", required_argument, NULL, 0},
		{"fail-delay", required_argument, NULL, 0},
		{"burner", required_argument, NULL, 0},
		{"update-high", no_argument, NULL, 0},
		{"reset-strategy", required_argument, NULL, 0},
		{"no-reset", no_argument, NULL, 0},
		{"read-logs", required_argument, NULL, 0},
		{"reset-nanokit", no_argument, NULL, 0},  // 不再需要，但是留着以便向后兼容
		{0, 0, NULL, 0},
};

static const char option_string[] = {
		"hVv"
		"w"
		"C:"
		"n"
		"r"
#ifndef WITHOUT_USB
		"u:"
		"R"
		"c"
#endif
		"s:b:",
};

static const char example_serial_dev[] =
#if defined(_WIN32) || defined(_WIN64)
		"COM24";
#elif __APPLE__
		"/dev/cu.usbserial-0001";
#else
		"/dev/ttyUSB0";
#endif

typedef enum {
#ifndef WITHOUT_USB
	PROTO_USB,
#endif
	PROTO_SERIAL,
} cskburn_protocol_t;

typedef enum {
	ACTION_NONE = 0,
	ACTION_CHECK,
} cskburn_action_t;

typedef enum {
	CASTOR,
	VENUS,
	ARCS,
	VENUSA,
	CHIP_COUNT,
} cskburn_chip_t;

typedef struct {
	const char *code;
	const char *name;
	bool usb;
	cskburn_serial_chip_t serial;
	bool nand;
	bool emmc;
	bool flash_lock;
	const cskburn_chip_mem_region_t *mem_regions;
	size_t mem_region_count;
	bool flash_auto_erase;
} chip_features_t;

#define MEM_REGIONS(...)                                                           \
	.mem_regions = (const cskburn_chip_mem_region_t[]){__VA_ARGS__},               \
	.mem_region_count = sizeof((const cskburn_chip_mem_region_t[]){__VA_ARGS__}) / \
						sizeof(cskburn_chip_mem_region_t)

#define MEM_SIZE_K(x) ((x) * 1024U)
#define MEM_SIZE_M(x) (MEM_SIZE_K(x) * 1024U)

static const chip_features_t chip_features[] = {
		[CASTOR] =
				{
						.code = "castor",
						.name = "Castor (CSK3/CSK4)",
						.usb = true,
						.serial = CHIP_CASTOR,
						.nand = false,
						.flash_auto_erase = true,
						MEM_REGIONS({.base = 0x00000000, .size = MEM_SIZE_M(8)},  // raw offset
								{.base = 0x80000000, .size = MEM_SIZE_M(8)},  // Flash XIP
								),
				},
		[VENUS] =
				{
						.code = "venus",
						.name = "Venus (CSK6)",
						.usb = true,
						.serial = CHIP_VENUS,
						.nand = true,
						.flash_auto_erase = true,
						MEM_REGIONS({.base = 0x00000000, .size = MEM_SIZE_M(128)},  // raw offset
								{.base = 0x18000000, .size = MEM_SIZE_M(128)},  // Flash XIP (AP)
								{.base = 0x30000000, .size = MEM_SIZE_M(8)},  // PSRAM (AP)
								{.base = 0x60000000, .size = MEM_SIZE_M(8)},  // PSRAM (CP)
								{.base = 0x68000000, .size = MEM_SIZE_M(128)},  // Flash XIP (CP)
								),
				},
		[ARCS] =
				{
						.code = "arcs",
						.name = "Arcs (LS26, single/dual flash)",
						.usb = false,
						.serial = CHIP_ARCS,
						.nand = false,
						.emmc = true,
						.flash_lock = true,
						.flash_auto_erase = false,
						MEM_REGIONS({.base = 0x00000000, .size = MEM_SIZE_M(32)},  // raw offset
								{.base = 0x28000000, .size = MEM_SIZE_M(16)},  // PSRAM
								{.base = 0x30000000, .size = MEM_SIZE_M(128)},  // Flash XIP
								),
				},
		[VENUSA] =
				{
						.code = "venusa",
						.name = "VenusA (CSK7)",
						.usb = false,
						.serial = CHIP_VENUSA,
						.nand = false,
						.flash_lock = true,
						.flash_auto_erase = false,
						MEM_REGIONS({.base = 0x00000000, .size = MEM_SIZE_M(128)},  // raw offset
								{.base = 0x30000000, .size = MEM_SIZE_M(128)},  // Flash XIP
								{.base = 0x38000000, .size = MEM_SIZE_M(16)},  // PSRAM
								),
				},
};

static struct {
	bool progress;
	bool wait;
	bool repeat;
	cskburn_protocol_t protocol;
	cskburn_action_t action;
	const chip_features_t *chip;
#ifndef WITHOUT_USB
	char *usb;
	int16_t usb_bus;
	int16_t usb_addr;
#endif
	char *serial;
	uint32_t serial_baud;
	cskburn_serial_target_t target;
	bool read_chip_id;
	uint16_t read_count;
	struct {
		uint32_t addr;
		uint32_t size;
		const char *path;
	} read_parts[MAX_FLASH_PARTS];
	uint16_t erase_count;
	struct {
		uint32_t addr;
		uint32_t size;
	} erase_parts[MAX_ERASE_PARTS];
	bool erase_all;
	bool lock;
	bool unlock;
	bool read_flash_protection;
	uint16_t verify_count;
	struct {
		uint32_t addr;
		uint32_t size;
	} verify_parts[MAX_VERIFY_PARTS];
	bool verify_all;
	uint32_t probe_timeout;
	uint32_t reset_attempts;
	uint32_t reset_delay;
	int32_t timeout;
	char *burner;
	uint8_t *burner_buf;
	uint32_t burner_len;
	bool reset_strategy_auto;
	cskburn_reset_strategy_t reset_strategy_fixed;
	bool reset_strategy_user_set;
	uint32_t jump_address;
	bool no_reset;
	uint32_t read_logs_baud;
} options = {
		.progress = true,
		.wait = false,
		.chip = &chip_features[DEFAULT_CHIP],
#ifndef WITHOUT_USB
		.repeat = false,
		.action = ACTION_NONE,
		.usb = NULL,
		.usb_bus = -1,
		.usb_addr = -1,
#endif
		.serial = NULL,
		.serial_baud = DEFAULT_BAUD,
		.target = TARGET_FLASH,
		.read_chip_id = false,
		.read_count = 0,
		.erase_count = 0,
		.erase_all = false,
		.lock = false,
		.unlock = false,
		.read_flash_protection = false,
		.verify_count = 0,
		.verify_all = false,
		.probe_timeout = DEFAULT_PROBE_TIMEOUT,
		.reset_attempts = DEFAULT_RESET_ATTEMPTS,
		.reset_delay = DEFAULT_RESET_DELAY,
		.timeout = 0,
		.burner = NULL,
		.burner_len = 0,
		.reset_strategy_auto = true,
		.reset_strategy_user_set = false,
		.jump_address = 0,
		.no_reset = false,
		.read_logs_baud = 0,
};

static nand_config_t nand_config = {
		.mode_4bit = 0,
		.sd_cmd = {.set = 0},
		.sd_clk = {.set = 0},
		.sd_dat0 = {.set = 0},
		.sd_dat1 = {.set = 0},
		.sd_dat2 = {.set = 0},
		.sd_dat3 = {.set = 0},
};

static void
print_help(const char *progname)
{
	LOGI("Usage: %s [<options>] <addr1> <file1> [<addr2> <file2> ...]", basename((char *)progname));
	LOGI("       %s [<options>] --verify <addr1>:<size1> [--verify <addr2>:<size2> ...]",
			basename((char *)progname));
	LOGI("       %s [<options>] --erase <addr1>:<size1> [--erase <addr2>:<size2> ...]",
			basename((char *)progname));
	LOGI("");

	LOGI("Burning options:");
#ifndef WITHOUT_USB
	LOGI("  -u, --usb (-|<bus>:<device>)");
	LOGI("    burn with specified USB device. Pass \"-\" to select first CSK device automatically");
#endif
	LOGI("  -s, --serial <port>");
	LOGI("    burn with specified serial device (e.g. %s)", example_serial_dev);
	LOGI("");

	LOGI("Common options:");
	LOGI("  -h, --help");
	LOGI("    show help");
	LOGI("  -V, --version");
	LOGI("    show version");
	LOGI("  -v, --verbose");
	LOGI("    print verbose log");
	LOGI("");

#ifndef WITHOUT_USB
	LOGI("USB burning options:");
	LOGI("  -w, --wait");
	LOGI("    wait for device presence and start burning");
	LOGI("  -R, --repeat");
	LOGI("    repeatly wait for device presence and start burning");
	LOGI("  -c, --check");
	LOGI("    check for device presence (without burning)");
	LOGI("");
#endif

	LOGI("Serial burning options:");
	LOGI("  -b, --baud <rate>");
	LOGI("    baud rate used for serial burning (default: %d)", DEFAULT_BAUD);
#ifndef WITHOUT_USB
	LOGI("  -C, --chip <family>");
	LOGI("    chip family (default: %s), acceptable values:", chip_features[DEFAULT_CHIP].code);
	for (int i = 0; i < CHIP_COUNT; i++) {
		LOGI("      %s: %s", chip_features[i].code, chip_features[i].name);
	}
#endif
	LOGI("  --chip-id");
	LOGI("    read unique chip ID");
	LOGI("  --verify-all");
	LOGI("    verify written partitions and read-back files");
	LOGI("  -n, --nand");
	LOGI("    burn to NAND flash (CSK6 only)");
	LOGI("  --emmc");
	LOGI("    burn to eMMC (Arcs only)");
	LOGI("  --probe-timeout <ms>");
	LOGI("    timeout for probing device (default: %d ms)", DEFAULT_PROBE_TIMEOUT);
	LOGI("  --reset-attempts <n>");
	LOGI("    number of attempts to reset device during probing (default: %d)",
			DEFAULT_RESET_ATTEMPTS);
	LOGI("  --reset-delay <ms>");
	LOGI("    delay in milliseconds the reset line is held low (default: %d ms)",
			DEFAULT_RESET_DELAY);
	LOGI("  --timeout <ms>");
	LOGI("    override timeout for each operation (default: 0), acceptable values:");
	LOGI("      -1: no timeout");
	LOGI("       0: use default strategy");
	LOGI("       n: timeout after n milliseconds (n > 0)");
	LOGI("    this option does not affect the timeout of probing device, use "
		 "--probe-timeout if needed");
	LOGI("  --reset-strategy <name>");
	LOGI("    reset strategy for entering burn mode (default: auto), acceptable values:");
	LOGI("      auto:         auto-select by chip; for LS26/VenusA alternates dtr-boot and");
	LOGI("                    dual-npn across retries");
	LOGI("      dtr-boot:     DTR -> BOOT, RTS -> RESET (BOOT active low)");
	LOGI("                    typical: LS26 ARCS-MINI board");
	LOGI("      rts-boot:     RTS -> BOOT, DTR -> RESET (BOOT active low)");
	LOGI("                    typical: CSK4 / CSK6 default");
	LOGI("      rts-boot-inv: same as rts-boot but BOOT is active high");
	LOGI("                    (equivalent to --update-high)");
	LOGI("      dual-npn:     two NPN transistors (S8050) with crossed base/emitter");
	LOGI("                    typical: LS26 ARCS-EVB board");
	LOGI("");

	LOGI("Advanced operations (serial only):");
	LOGI("  --read <addr:size:file>");
	LOGI("    back up a Flash/eMMC region; add --verify-all to compare MD5");
	LOGI("  --burner <file>");
	LOGI("    use an external RAM loader for the selected chip");
	LOGI("  --erase <addr:size>");
	LOGI("    erase specified Flash/eMMC region (Flash requires 4 KiB alignment)");
	LOGI("  --erase-all");
	LOGI("    erase the entire flash");
	LOGI("  --unlock / --lock");
	LOGI("    unlock flash before operations / lock flash after operations");
	LOGI("  --flash-protection");
	LOGI("    show whether flash write protection is active");
	LOGI("  --verify <addr:size>");
	LOGI("    verify specified flash region");
	LOGI("");

	LOGI("Example:");
	LOGI("    cskburn -C venus -s %s -b 1500000 --verify-all 0x0 app.bin 0x100000 res.bin",
			example_serial_dev);
}

static void
print_version(void)
{
	LOGI("%s (%d)", GIT_TAG, GIT_INCREMENT);
}

#ifndef WITHOUT_USB
static int usb_check(void);
static int usb_burn(cskburn_partition_t *parts, int parts_cnt);
#endif

static int
validate_flash_bounds(uint32_t addr, uint32_t size, uint64_t flash_size, const char *op)
{
	if (size == 0) {
		ERR_CTX(CSKBURN_ERR_ARG_INVALID, "%s size must be nonzero", op);
		return -CSKBURN_ERR_ARG_INVALID;
	}
	if ((uint64_t)addr + size > (1ULL << 32)) {
		ERR_CTX(CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS, "%s exceeds 32-bit protocol address range", op);
		return -CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS;
	}
	if (addr >= flash_size) {
		ERR_CTX(CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS,
				"%s start 0x%08X beyond flash capacity %" PRIu64 " MB", op, addr, flash_size >> 20);
		return -CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS;
	} else if ((uint64_t)addr + size > flash_size) {
		ERR_CTX(CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS,
				"%s end 0x%08X beyond flash capacity %" PRIu64 " MB", op, addr + size,
				flash_size >> 20);
		return -CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS;
	}
	return 0;
}

static int
validate_flash_layout_area(
		const cskburn_flash_layout_t *layout, uint32_t addr, uint32_t size, const char *op)
{
	uint64_t start = 0;
	uint64_t end = (uint64_t)addr + size;

	if (layout == NULL || size == 0) {
		return 0;
	}
	for (uint32_t i = 0; i < layout->flash_count; i++) {
		uint64_t limit = start + layout->flash_size[i];
		if (addr >= start && end <= limit) {
			return 0;
		}
		start = limit;
	}

	ERR_CTX(CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS,
			"%s region 0x%08X-0x%08" PRIX64 " crosses a physical flash boundary", op, addr,
			end);
	return -CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS;
}

static void
format_flash_ids(char *buf, size_t size, bool logical_layout,
		const cskburn_flash_layout_t *layout, uint32_t flash_id)
{
	if (logical_layout && layout != NULL && layout->flash_count > 1) {
		size_t pos = 0;
		for (uint32_t i = 0; i < layout->flash_count && pos < size; i++) {
			uint32_t id = layout->flash_id[i];
			int n = snprintf(buf + pos, size - pos, "%sflash%u-id=%02X%02X%02X",
					i == 0 ? "" : ", ", i, id & 0xFF, (id >> 8) & 0xFF, (id >> 16) & 0xFF);
			if (n < 0) {
				break;
			}
			pos += (size_t)n < size - pos ? (size_t)n : size - pos;
		}
		return;
	}
	if (flash_id != 0) {
		snprintf(buf, size, "flash-id=%02X%02X%02X", flash_id & 0xFF,
				(flash_id >> 8) & 0xFF, (flash_id >> 16) & 0xFF);
	} else {
		snprintf(buf, size, "flash-id=unknown");
	}
}

static void
report_flash_protection_error(cskburn_serial_device_t *dev, int ret, const char *action,
		cskburn_serial_target_t target, bool logical_layout,
		const cskburn_flash_layout_t *layout, uint32_t flash_id)
{
	char ids[128] = {0};
	format_flash_ids(ids, sizeof(ids), logical_layout, layout, flash_id);

	if (ret == 0xCE) {
		ERR_RET(ret, "%s (%s)", action, ids);
		return;
	}
	if (ret == 0xC4 && target == TARGET_FLASH) {
		cskburn_flash_protection_t prot = CSKBURN_FLASH_PROTECTION_UNKNOWN;
		if (cskburn_serial_get_flash_protection(dev, target, &prot) == 0 &&
				prot == CSKBURN_FLASH_PROTECTION_UNKNOWN) {
			ERR_RET(ret, "%s (%s; flash model not supported for lock/unlock by current loader)",
					action, ids);
			return;
		}
		ERR_RET(ret, "%s (%s; status register write failed or protected by /WP or SRP)",
				action, ids);
		return;
	}
	ERR_RET(ret, "%s (%s)", action, ids);
}

static int serial_burn(cskburn_partition_t *parts, int parts_cnt);

int
main(int argc, char **argv)
{
	set_log_level(LOGLEVEL_INFO);

	int long_index = -1;
	while (1) {
		int c = getopt_long(argc, argv, option_string, long_options, &long_index);
		if (c == EOF) break;
		switch (c) {
			case 'v':
				set_log_level(LOGLEVEL_DEBUG);
				break;
			case 'w':
				options.wait = true;
				break;
			case 'R':
				options.repeat = true;
				break;
#ifndef WITHOUT_USB
			case 'u':
				options.usb = optarg;
				break;
#endif
			case 's':
				options.serial = optarg;
				break;
			case 'b':
				if (sscanf(optarg, "%d", &options.serial_baud) != 1) {
					ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--baud: %s", optarg);
					return CSKBURN_ERR_ARG_INVALID;
				}
				break;
			case 'c':
				options.action = ACTION_CHECK;
				break;
			case 'C':
				if (strcasecmp(optarg, "castor") == 0 || strncasecmp(optarg, "csk3", 4) == 0 ||
						strncasecmp(optarg, "csk4", 4) == 0 || strcmp(optarg, "3") == 0 ||
						strcmp(optarg, "4") == 0) {
					options.chip = &chip_features[CASTOR];
				} else if (strcasecmp(optarg, "venus") == 0 ||
						   strncasecmp(optarg, "csk6", 4) == 0 || strcmp(optarg, "6") == 0) {
					options.chip = &chip_features[VENUS];
				} else if (strcasecmp(optarg, "arcs") == 0) {
					options.chip = &chip_features[ARCS];
				} else if (strcasecmp(optarg, "venusa") == 0 ||
						   strncasecmp(optarg, "csk7", 4) == 0) {
					options.chip = &chip_features[VENUSA];
				} else {
					ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--chip: %s", optarg);
					return CSKBURN_ERR_ARG_INVALID;
				}
				break;
			case 'n':
				options.target = TARGET_NAND;
				break;
			case 'r':
				options.target = TARGET_RAM;
				break;
			case 0: { /* long-only options */
				const char *name = long_options[long_index].name;
				if (strcmp(name, "chip-id") == 0) {
					options.read_chip_id = true;
					break;
				} else if (strcmp(name, "read") == 0) {
					if (options.read_count >= MAX_FLASH_PARTS) {
						ERR_CTX(CSKBURN_ERR_ARG_TOO_MANY_PARTS, "--read limit is %d",
								MAX_FLASH_PARTS);
						return CSKBURN_ERR_ARG_TOO_MANY_PARTS;
					}

					uint16_t index = options.read_count;

					if (!scan_addr_size_name(optarg, &options.read_parts[index].addr,
								&options.read_parts[index].size, &options.read_parts[index].path)) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID,
								"--read must be addr:size:path (e.g. 0x0:102400:app.bin)");
						return CSKBURN_ERR_ARG_INVALID;
					}

					options.read_count++;
					break;
				} else if (strcmp(name, "erase") == 0) {
					if (options.erase_count >= MAX_ERASE_PARTS) {
						ERR_CTX(CSKBURN_ERR_ARG_TOO_MANY_PARTS, "--erase limit is %d",
								MAX_ERASE_PARTS);
						return CSKBURN_ERR_ARG_TOO_MANY_PARTS;
					}

					uint16_t index = options.erase_count;

					if (!scan_addr_size(optarg, &options.erase_parts[index].addr,
								&options.erase_parts[index].size)) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID,
								"--erase must be addr:size (e.g. 0x0:102400)");
						return CSKBURN_ERR_ARG_INVALID;
					}

					options.erase_count++;
					break;
				} else if (strcmp(name, "erase-all") == 0) {
					options.erase_all = true;
					break;
				} else if (strcmp(name, "emmc") == 0) {
					options.target = TARGET_EMMC;
					break;
				} else if (strcmp(name, "lock") == 0) {
					options.lock = true;
					break;
				} else if (strcmp(name, "unlock") == 0) {
					options.unlock = true;
					break;
				} else if (strcmp(name, "flash-protection") == 0) {
					options.read_flash_protection = true;
					break;
				} else if (strcmp(name, "verify") == 0) {
					if (options.verify_count >= MAX_VERIFY_PARTS) {
						ERR_CTX(CSKBURN_ERR_ARG_TOO_MANY_PARTS, "--verify limit is %d",
								MAX_VERIFY_PARTS);
						return CSKBURN_ERR_ARG_TOO_MANY_PARTS;
					}

					uint16_t index = options.verify_count;

					if (!scan_addr_size(optarg, &options.verify_parts[index].addr,
								&options.verify_parts[index].size)) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID,
								"--verify must be addr:size (e.g. 0x0:102400)");
						return CSKBURN_ERR_ARG_INVALID;
					}

					options.verify_count++;
					break;
				} else if (strcmp(name, "verify-all") == 0) {
					options.verify_all = true;
					break;
				} else if (strcmp(name, "probe-timeout") == 0) {
					if (sscanf(optarg, "%d", &options.probe_timeout) != 1) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--probe-timeout: %s", optarg);
						return CSKBURN_ERR_ARG_INVALID;
					}
					break;
				} else if (strcmp(name, "reset-attempts") == 0) {
					if (sscanf(optarg, "%d", &options.reset_attempts) != 1) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--reset-attempts: %s", optarg);
						return CSKBURN_ERR_ARG_INVALID;
					}
					break;
				} else if (strcmp(name, "reset-delay") == 0) {
					if (sscanf(optarg, "%d", &options.reset_delay) != 1) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--reset-delay: %s", optarg);
						return CSKBURN_ERR_ARG_INVALID;
					}
					break;
				} else if (strcmp(name, "timeout") == 0) {
					if (sscanf(optarg, "%d", &options.timeout) != 1) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--timeout: %s", optarg);
						return CSKBURN_ERR_ARG_INVALID;
					}
					break;
				} else if (strcmp(name, "burner") == 0) {
					options.burner = optarg;
					break;
				} else if (strcmp(name, "update-high") == 0) {
					if (options.reset_strategy_user_set) {
						LOGE("ERROR: --update-high conflicts with --reset-strategy");
						return EINVAL;
					}
					options.reset_strategy_auto = false;
					options.reset_strategy_fixed = CSKBURN_RESET_RTS_BOOT_INV;
					options.reset_strategy_user_set = true;
					break;
				} else if (strcmp(name, "reset-strategy") == 0) {
					if (options.reset_strategy_user_set) {
						LOGE("ERROR: --reset-strategy conflicts with --update-high "
							 "or a previous --reset-strategy");
						return EINVAL;
					}
					if (strcmp(optarg, "auto") == 0) {
						options.reset_strategy_auto = true;
					} else if (strcmp(optarg, "dtr-boot") == 0) {
						options.reset_strategy_auto = false;
						options.reset_strategy_fixed = CSKBURN_RESET_DTR_BOOT;
					} else if (strcmp(optarg, "rts-boot") == 0) {
						options.reset_strategy_auto = false;
						options.reset_strategy_fixed = CSKBURN_RESET_RTS_BOOT;
					} else if (strcmp(optarg, "rts-boot-inv") == 0) {
						options.reset_strategy_auto = false;
						options.reset_strategy_fixed = CSKBURN_RESET_RTS_BOOT_INV;
					} else if (strcmp(optarg, "dual-npn") == 0) {
						options.reset_strategy_auto = false;
						options.reset_strategy_fixed = CSKBURN_RESET_DUAL_NPN;
					} else {
						LOGE("ERROR: Invalid value for --reset-strategy: %s, "
							 "acceptable values: auto, dtr-boot, rts-boot, rts-boot-inv, "
							 "dual-npn",
								optarg);
						return EINVAL;
					}
					options.reset_strategy_user_set = true;
					break;
				} else if (strcmp(name, "reset-nanokit") == 0) {
					LOGI("WARNING: --reset-nanokit is no longer needed");
					break;
				} else if (strcmp(name, "trace") == 0) {
					set_log_level(LOGLEVEL_TRACE);
					break;
				} else if (strcmp(name, "no-progress") == 0) {
					options.progress = false;
					break;
				} else if (strcmp(name, "nand-4bit") == 0) {
					nand_config.mode_4bit = 1;
					break;
				} else if (strcmp(name, "nand-cmd") == 0) {
					int pad, pin;
					if (sscanf(optarg, "%d:%d", &pad, &pin) != 2) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--nand-cmd expects pad:pin");
						return CSKBURN_ERR_ARG_INVALID;
					}
					nand_config.sd_cmd.set = 1;
					nand_config.sd_cmd.pad = pad;
					nand_config.sd_cmd.pin = pin;
					break;
				} else if (strcmp(name, "nand-clk") == 0) {
					int pad, pin;
					if (sscanf(optarg, "%d:%d", &pad, &pin) != 2) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--nand-clk expects pad:pin");
						return CSKBURN_ERR_ARG_INVALID;
					}
					nand_config.sd_clk.set = 1;
					nand_config.sd_clk.pad = pad;
					nand_config.sd_clk.pin = pin;
					break;
				} else if (strcmp(name, "nand-dat0") == 0) {
					int pad, pin;
					if (sscanf(optarg, "%d:%d", &pad, &pin) != 2) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--nand-dat0 expects pad:pin");
						return CSKBURN_ERR_ARG_INVALID;
					}
					nand_config.sd_dat0.set = 1;
					nand_config.sd_dat0.pad = pad;
					nand_config.sd_dat0.pin = pin;
					break;
				} else if (strcmp(name, "nand-dat1") == 0) {
					int pad, pin;
					if (sscanf(optarg, "%d:%d", &pad, &pin) != 2) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--nand-dat1 expects pad:pin");
						return CSKBURN_ERR_ARG_INVALID;
					}
					nand_config.sd_dat1.set = 1;
					nand_config.sd_dat1.pad = pad;
					nand_config.sd_dat1.pin = pin;
					break;
				} else if (strcmp(name, "nand-dat2") == 0) {
					int pad, pin;
					if (sscanf(optarg, "%d:%d", &pad, &pin) != 2) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--nand-dat2 expects pad:pin");
						return CSKBURN_ERR_ARG_INVALID;
					}
					nand_config.sd_dat2.set = 1;
					nand_config.sd_dat2.pad = pad;
					nand_config.sd_dat2.pin = pin;
					break;
				} else if (strcmp(name, "nand-dat3") == 0) {
					int pad, pin;
					if (sscanf(optarg, "%d:%d", &pad, &pin) != 2) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--nand-dat3 expects pad:pin");
						return CSKBURN_ERR_ARG_INVALID;
					}
					nand_config.sd_dat3.set = 1;
					nand_config.sd_dat3.pad = pad;
					nand_config.sd_dat3.pin = pin;
					break;
				} else if (strcmp(name, "jump") == 0) {
					if (!scan_int(optarg, &options.jump_address)) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--jump: %s", optarg);
						return CSKBURN_ERR_ARG_INVALID;
					}
					break;
				} else if (strcmp(name, "no-reset") == 0) {
					options.no_reset = true;
					break;
				} else if (strcmp(name, "read-logs") == 0) {
					if (sscanf(optarg, "%d", &options.read_logs_baud) != 1) {
						ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--read-logs: %s", optarg);
						return CSKBURN_ERR_ARG_INVALID;
					}
					break;
				} else {
					print_help(argv[0]);
					return 0;
				}
			}
			case 'V':
				print_version();
				return 0;
			case 'h':
			case '?':
				print_help(argv[0]);
				return 0;
		}
	}

	if (options.burner != NULL) {
		options.burner_buf = (uint8_t *)malloc(MAX_IMAGE_SIZE);
		options.burner_len = read_file(options.burner, options.burner_buf, MAX_IMAGE_SIZE);
		if (options.burner_len == 0) {
			ERR_CTX(CSKBURN_ERR_FILE_READ_FAILED, "%s", options.burner);
			return CSKBURN_ERR_FILE_READ_FAILED;
		}
	}

	if (options.serial != NULL && strlen(options.serial) > 0) {
		options.protocol = PROTO_SERIAL;
#ifndef WITHOUT_USB
	} else if (options.usb != NULL) {
		if (!options.chip->usb) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "USB is not supported by %s",
					options.chip->name);
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
		if (strcmp(options.usb, "-") != 0) {
			if (sscanf(options.usb, "%hu:%hu\n", &options.usb_bus, &options.usb_addr) != 2) {
				ERR_CTX(CSKBURN_ERR_ARG_INVALID, "--usb must be <bus>:<device> (e.g. 020:004)");
				return CSKBURN_ERR_ARG_INVALID;
			}
		}
		options.protocol = PROTO_USB;
#endif
	} else {
#ifndef WITHOUT_USB
		ERR_CTX(CSKBURN_ERR_ARG_NO_PORT, "use -s <port> (e.g. -s %s) or -u <bus>:<dev>",
				example_serial_dev);
#else
		ERR_CTX(CSKBURN_ERR_ARG_NO_PORT, "use -s (e.g. -s %s)", example_serial_dev);
#endif
		return CSKBURN_ERR_ARG_NO_PORT;
	}

	if (options.target == TARGET_NAND) {
#ifndef WITHOUT_USB
		if (options.protocol != PROTO_SERIAL) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "NAND requires serial burning (-s)");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
#endif
		if (!options.chip->nand) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "NAND is not supported by %s",
					options.chip->name);
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
		if (options.read_count > 0) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "reading NAND is not implemented");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
		if (options.erase_all || options.erase_count > 0) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "erasing NAND is not implemented");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
	} else if (options.target == TARGET_EMMC) {
#ifndef WITHOUT_USB
		if (options.protocol != PROTO_SERIAL) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "eMMC requires serial burning (-s)");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
#endif
		if (!options.chip->emmc) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "eMMC is not supported by %s",
					options.chip->name);
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
		if (options.erase_all) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "--erase-all is not supported on eMMC");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
	} else if (options.target == TARGET_RAM) {
#ifndef WITHOUT_USB
		if (options.protocol != PROTO_SERIAL) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "RAM requires serial burning (-s)");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
#endif
		if (options.erase_all || options.erase_count > 0) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "erasing is not supported on RAM");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
		if (options.verify_all || options.verify_count > 0) {
			ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "verifying is not supported on RAM");
			return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
		}
	}

	if ((options.lock || options.unlock || options.read_flash_protection) &&
			(options.target != TARGET_FLASH || !options.chip->flash_lock)) {
		ERR_CTX(CSKBURN_ERR_ARG_UNSUPPORTED_OP, "flash protection is not supported by %s",
				options.chip->name);
		return CSKBURN_ERR_ARG_UNSUPPORTED_OP;
	}

	if (options.action == ACTION_CHECK) {
#ifndef WITHOUT_USB
		if (options.protocol == PROTO_USB) {
			return -usb_check();
		}
#endif
	}

	int ret = 0;

	cskburn_partition_t parts[MAX_FLASH_PARTS];
	int parts_cnt = 0;
	memset(parts, 0, sizeof(parts));

	char **parts_argv = argv + optind;
	int parts_argc = argc - optind;
	if ((ret = read_parts_bin(parts_argv, parts_argc, parts + parts_cnt, &parts_cnt,
				 MAX_FLASH_PARTS - parts_cnt)) != 0) {
		goto exit;
	}
	if ((ret = read_parts_hex(parts_argv, parts_argc, parts + parts_cnt, &parts_cnt, MAX_IMAGE_SIZE,
				 MAX_FLASH_PARTS - parts_cnt, options.chip->mem_regions,
				 options.chip->mem_region_count)) != 0) {
		goto exit;
	}

	for (int i = 0; i < parts_cnt; i++) {
		if (parts[i].path == NULL) {
			LOGI("Partition %d: 0x%08X (%.2f KB)", i + 1, parts[i].addr,
					(float)parts[i].reader->size / 1024.0f);
		} else {
			LOGI("Partition %d: 0x%08X (%.2f KB) - %s", i + 1, parts[i].addr,
					(float)parts[i].reader->size / 1024.0f, parts[i].path);
		}
	}

	if (options.protocol == PROTO_SERIAL) {
		if ((ret = serial_burn(parts, parts_cnt)) != 0) {
			goto exit;
		}
#ifndef WITHOUT_USB
	} else if (options.protocol == PROTO_USB) {
		if (options.repeat) {
			while (1) {
				usb_burn(parts, parts_cnt);
				LOGI("----------");
				msleep(2000);
			}
		} else {
			if ((ret = usb_burn(parts, parts_cnt)) != 0) {
				goto exit;
			}
		}
#endif
	}

exit:
	for (int i = 0; i < parts_cnt; i++) {
		if (parts[i].reader != NULL) {
			parts[i].reader->close(&parts[i].reader);
		}
	}
	free(options.burner_buf);
	return -ret;
}

static void
print_progress(int32_t wrote_bytes, uint32_t total_bytes)
{
	bool tty = isatty(fileno(stdout));

	if (wrote_bytes < 0) {
		printf("Erasing");
		for (int i = 0; i <= -wrote_bytes; i++) {
			printf(".");
		}
		printf(tty ? "  \r" : "\n");
		fflush(stdout);
	} else if (total_bytes > 0 &&
			   (wrote_bytes % (4 * 1024) == 0 || (uint32_t)wrote_bytes == total_bytes)) {
		printf("%.2f KB / %.2f KB (%.2f%%)", (float)wrote_bytes / 1024.0f,
				(float)total_bytes / 1024.0f, (float)wrote_bytes / (float)total_bytes * 100.0f);
		if (tty) {
			printf((uint32_t)wrote_bytes == total_bytes ? "\n" : "  \r");
		} else {
			printf("\n");
		}
		fflush(stdout);
	}
}

#ifndef WITHOUT_USB
static int
usb_check(void)
{
	int ret;

	if (!cskburn_usb_init()) {
		ERR(CSKBURN_ERR_USB_INIT_FAILED);
		return -CSKBURN_ERR_USB_INIT_FAILED;
	}

	ret = -CSKBURN_ERR_USB_DEVICE_NOT_FOUND;
	do {
		if (cskburn_usb_wait(options.usb_bus, options.usb_addr, 10)) {
			ret = 0;
			break;
		}
	} while (options.wait);

	cskburn_usb_exit();
	return ret;
}

static int
usb_burn(cskburn_partition_t *parts, int parts_cnt)
{
	int ret;

	if (!cskburn_usb_init()) {
		ERR(CSKBURN_ERR_USB_INIT_FAILED);
		ret = -CSKBURN_ERR_USB_INIT_FAILED;
		goto err_init;
	}

	if (options.wait) {
		int w = 0;
		while (!cskburn_usb_wait(options.usb_bus, options.usb_addr, 10)) {
			if (w == 0) {
				w = 1;
			} else if (w == 1) {
				LOGI("Waiting for device...");
				w = 2;
			}
		}
	}

	LOGI("Entering update mode...");
	cskburn_usb_device_t *dev = NULL;
	for (int i = 0; i < ENTER_TRIES; i++) {
		if ((dev = cskburn_usb_open(options.usb_bus, options.usb_addr)) == NULL) {
			if (i == ENTER_TRIES - 1) {
				ERR(CSKBURN_ERR_USB_DEVICE_NOT_FOUND);
				ret = -CSKBURN_ERR_USB_DEVICE_NOT_FOUND;
				goto err_open;
			} else {
				msleep(2000);
				continue;
			}
		}
		msleep(500);
		if (!cskburn_usb_enter(dev, options.burner_buf, options.burner_len)) {
			if (i == ENTER_TRIES - 1) {
				ERR(CSKBURN_ERR_USB_ENTER_FAILED);
				ret = -CSKBURN_ERR_USB_ENTER_FAILED;
				goto err_enter;
			} else {
				cskburn_usb_close(&dev);
				msleep(2000);
				continue;
			}
		}
		break;
	}

	for (int i = 0; i < parts_cnt; i++) {
		LOGI("Burning partition %d/%d... (0x%08X, %.2f KB)", i + 1, parts_cnt, parts[i].addr,
				(float)parts[i].reader->size / 1024.0f);
		if (!cskburn_usb_write(dev, parts[i].addr, parts[i].reader,
					options.progress ? print_progress : NULL)) {
			ERR_CTX(CSKBURN_ERR_USB_WRITE_FAILED, "partition %d", i + 1);
			ret = -CSKBURN_ERR_USB_WRITE_FAILED;
			goto err_write;
		}
	}

	cskburn_usb_show_done(dev);

	LOGI("Finished");
	ret = 0;

err_write:
err_enter:
	cskburn_usb_close(&dev);
err_open:
	cskburn_usb_exit();
err_init:
	return ret;
}
#endif

static int
serial_connect(cskburn_serial_device_t *dev, cskburn_reset_strategy_t *out_strategy)
{
	int ret = -CSKBURN_ERR_PROBE_NO_SYNC;

	cskburn_reset_strategy_t candidates[2];
	uint32_t n_candidates;
	if (options.reset_strategy_auto) {
		if (options.chip->serial == CHIP_ARCS || options.chip->serial == CHIP_VENUSA) {
			// VenusA 沿用 LS26 的接线（DTR->BOOT, RTS->RESET），因此复用同一组候选
			candidates[0] = CSKBURN_RESET_DTR_BOOT;
			candidates[1] = CSKBURN_RESET_DUAL_NPN;
			n_candidates = 2;
		} else {
			candidates[0] = CSKBURN_RESET_RTS_BOOT;
			n_candidates = 1;
		}
	} else {
		candidates[0] = options.reset_strategy_fixed;
		n_candidates = 1;
	}

	cskburn_reset_strategy_t effective = candidates[0];

	for (uint32_t i = 0; options.wait || i < options.reset_attempts + 1; i++) {
		uint32_t reset_delay = i == 0 ? 0 : options.reset_delay;
		uint32_t probe_timeout;
		if (i == 0) {
			probe_timeout = 100;
		} else if (n_candidates > 1 && i <= n_candidates) {
			// Give each candidate a quick first try so a wrong strategy fails
			// fast; full probe_timeout kicks in only once every candidate has
			// had its short chance.
			probe_timeout = options.probe_timeout < 2000 ? options.probe_timeout : 2000;
		} else {
			probe_timeout = options.probe_timeout;
		}
		effective = candidates[(i == 0 ? 0 : (i - 1)) % n_candidates];
		if ((ret = cskburn_serial_connect(dev, reset_delay, probe_timeout, effective)) != 0) {
			if (i == 0) {
				LOGI("Waiting for device...");
			}
			if (!options.wait && i == options.reset_attempts) {
				ERR_RET_NO_CTX(ret);
				return ret;
			} else {
				continue;
			}
		}
		LOGI("Entering update mode...");
		if ((ret = cskburn_serial_enter(
					 dev, options.serial_baud, options.burner_buf, options.burner_len)) != 0) {
			// host 驱动不支持当前波特率是确定性失败，再怎么复位重试也没
			// 用，直接把错误码冒泡出去。
			if (ret == -CSKBURN_ERR_SERIAL_BAUD_UNSUPPORTED ||
					(!options.wait && i >= options.reset_attempts)) {
				ERR_RET_NO_CTX(ret);
				return ret;
			} else {
				msleep(2000);
				continue;
			}
		}
		break;
	}

	if (out_strategy != NULL) {
		*out_strategy = effective;
	}
	return ret;
}

static int
serial_burn(cskburn_partition_t *parts, int parts_cnt)
{
	int ret = 0;
	bool burner_ready = false;
	bool flash_index_selected = false;
	bool flash_locked = false;
	uint64_t flash_size = 0;
	uint32_t flash_id = 0;
	cskburn_flash_layout_t flash_layout = {0};
	bool logical_flash_layout = false;
	bool use_dual_flash = false;

	cskburn_reset_strategy_t effective_strategy = CSKBURN_RESET_RTS_BOOT;

	if (options.target == TARGET_NAND) {
		LOGD("Using NAND flash");
		LOGD("* 4-bit mode: %d", nand_config.mode_4bit);
		LOGD("* pin sd_cmd : set=%d, pad=%d, pin=%d", nand_config.sd_cmd.set,
				nand_config.sd_cmd.pad, nand_config.sd_cmd.pin);
		LOGD("* pin sd_clk : set=%d, pad=%d, pin=%d", nand_config.sd_clk.set,
				nand_config.sd_clk.pad, nand_config.sd_clk.pin);
		LOGD("* pin sd_dat0: set=%d, pad=%d, pin=%d", nand_config.sd_dat0.set,
				nand_config.sd_dat0.pad, nand_config.sd_dat0.pin);
		LOGD("* pin sd_dat1: set=%d, pad=%d, pin=%d", nand_config.sd_dat1.set,
				nand_config.sd_dat1.pad, nand_config.sd_dat1.pin);
		LOGD("* pin sd_dat2: set=%d, pad=%d, pin=%d", nand_config.sd_dat2.set,
				nand_config.sd_dat2.pad, nand_config.sd_dat2.pin);
		LOGD("* pin sd_dat3: set=%d, pad=%d, pin=%d", nand_config.sd_dat3.set,
				nand_config.sd_dat3.pad, nand_config.sd_dat3.pin);
	}

	cskburn_serial_device_t *dev = NULL;
	if ((ret = cskburn_serial_open(&dev, options.serial, options.chip->serial, options.timeout)) !=
			0) {
		ERR_RET(ret, "%s", options.serial);
		goto err_open;
	}

	if ((ret = serial_connect(dev, &effective_strategy)) != 0) {
		goto err_enter;
	}
	burner_ready = true;

	if (options.read_chip_id) {
		uint8_t id[CHIP_ID_LEN] = {0};
		if ((ret = cskburn_serial_read_chip_id(dev, id)) != 0) {
			ERR_RET(ret, "read chip ID");
			goto err_enter;
		}

		if (options.chip->serial == CHIP_ARCS) {
			LOGI("chip-id: %02x%02x%02x%02x%02x%02x%02x%02x", id[0], id[1], id[2], id[3], id[4],
					id[5], id[6], id[7]);
		} else {
			LOGI("chip-id: %02X%02X%02X%02X%02X%02X%02X%02X", id[0], id[1], id[2], id[3], id[4],
					id[5], id[6], id[7]);
		}
	}

	if (options.target == TARGET_FLASH) {

		int layout_ret = options.chip->serial == CHIP_ARCS ?
				cskburn_serial_get_flash_layout(dev, &flash_layout) : -ENOTSUP;
		if (layout_ret != 0 && layout_ret != 0xFF && layout_ret != -ENOTSUP &&
				layout_ret != -ETIMEDOUT) {
			ret = layout_ret;
			ERR_RET(ret, "query flash layout");
			goto err_enter;
		}
		if (layout_ret == 0) {
			if (flash_layout.version != CSKBURN_FLASH_LAYOUT_VERSION ||
					!(flash_layout.capabilities &
							CSKBURN_FLASH_LAYOUT_CAP_LOGICAL_ADDRESSING) ||
					flash_layout.flash_count == 0 ||
					flash_layout.flash_count > CSKBURN_FLASH_LAYOUT_MAX_DEVICES ||
					flash_layout.total_size == 0) {
				ERR_CTX(CSKBURN_ERR_FLASH_NOT_DETECTED, "invalid flash layout reported by loader");
				ret = -CSKBURN_ERR_FLASH_NOT_DETECTED;
				goto err_enter;
			}

			uint64_t detected_size = 0;
			for (uint32_t i = 0; i < flash_layout.flash_count; i++) {
				if (flash_layout.flash_size[i] == 0) {
					ERR_CTX(CSKBURN_ERR_FLASH_NOT_DETECTED,
							"loader reported zero capacity for flash%u", i);
					ret = -CSKBURN_ERR_FLASH_NOT_DETECTED;
					goto err_enter;
				}
				detected_size += flash_layout.flash_size[i];
				LOGD("flash%u-id: %02X%02X%02X, size: %u MB", i,
						flash_layout.flash_id[i] & 0xFF,
						(flash_layout.flash_id[i] >> 8) & 0xFF,
						(flash_layout.flash_id[i] >> 16) & 0xFF,
						flash_layout.flash_size[i] >> 20);
			}
			if (detected_size != flash_layout.total_size) {
				ERR_CTX(CSKBURN_ERR_FLASH_NOT_DETECTED,
						"inconsistent total flash capacity reported by loader");
				ret = -CSKBURN_ERR_FLASH_NOT_DETECTED;
				goto err_enter;
			}

			flash_id = flash_layout.flash_id[0];
			flash_size = flash_layout.total_size;
			logical_flash_layout = true;
			use_dual_flash = flash_layout.flash_count > 1;
			flash_index_selected = use_dual_flash;
			LOGI("Detected flash layout: %u device%s, %" PRIu64 " MB total",
					flash_layout.flash_count, flash_layout.flash_count > 1 ? "s" : "",
					flash_size >> 20);
		} else {
			if ((ret = cskburn_serial_get_flash_info(dev, &flash_id, &flash_size)) != 0) {
				ERR_RET(ret, "flash-id=0x%06X", flash_id & 0xFFFFFF);
				goto err_enter;
			}

			LOGD("flash-id: %02X%02X%02X", (flash_id) & 0xFF, (flash_id >> 8) & 0xFF,
					(flash_id >> 16) & 0xFF);
			LOGI("Detected flash size: %" PRIu64 " MB", flash_size >> 20);
		}
	} else if (options.target == TARGET_NAND) {
		if ((ret = cskburn_serial_init_nand(dev, &nand_config, &flash_size)) != 0) {
			ERR_RET_NO_CTX(ret);
			goto err_enter;
		}

		LOGI("Detected NAND size: %" PRIu64 " MB", flash_size >> 20);
	} else if (options.target == TARGET_EMMC) {
		emmc_info_t info = {0};
		if ((ret = cskburn_serial_get_emmc_info(dev, &info)) != 0) {
			ERR_RET_NO_CTX(ret);
			goto err_enter;
		}
		flash_size = (uint64_t)info.sector_count * info.sector_size;
		if (flash_size == 0) {
			ret = -CSKBURN_ERR_EMMC_INIT_FAILED;
			ERR_RET_NO_CTX(ret);
			goto err_enter;
		}
		LOGD("eMMC: sectors=%u, sector-size=%u, erase-size=%u, card-type=%u",
				info.sector_count, info.sector_size, info.erase_size, info.card_type);
		LOGI("Detected eMMC size: %" PRIu64 " MB", flash_size >> 20);
	}

	if (options.unlock) {
		if ((ret = cskburn_serial_unlock(dev, options.target)) != 0) {
			report_flash_protection_error(dev, ret, "unlock flash", options.target,
					logical_flash_layout, &flash_layout, flash_id);
			goto err_enter;
		}
	}

	if (options.read_flash_protection) {
		cskburn_flash_protection_t protection = CSKBURN_FLASH_PROTECTION_UNKNOWN;
		if ((ret = cskburn_serial_get_flash_protection(dev, options.target, &protection)) != 0) {
			ERR_RET(ret, "read flash protection state");
			goto err_enter;
		}

		const char *state = protection == CSKBURN_FLASH_PROTECTION_NONE ? "unlocked" :
				protection == CSKBURN_FLASH_PROTECTION_ACTIVE ? "locked" : "unknown";
		LOGI("Flash protection: %s", state);
	}

	for (int i = 0; i < options.read_count; i++) {
		if ((ret = validate_flash_bounds(options.read_parts[i].addr, options.read_parts[i].size,
					 flash_size, "read")) != 0) {
			goto err_enter;
		}
		if (options.target == TARGET_FLASH && logical_flash_layout &&
				(ret = validate_flash_layout_area(&flash_layout, options.read_parts[i].addr,
						 options.read_parts[i].size, "read")) != 0) {
			goto err_enter;
		}
	}

	for (int i = 0; i < options.erase_count; i++) {
		if (options.target != TARGET_EMMC &&
				!is_aligned(options.erase_parts[i].addr, FLASH_ALIGN)) {
			ERR_CTX(CSKBURN_ERR_ARG_ADDR_UNALIGNED, "erase addr 0x%08X is not 4K-aligned",
					options.erase_parts[i].addr);
			ret = -CSKBURN_ERR_ARG_ADDR_UNALIGNED;
			goto err_enter;
		} else if (options.target != TARGET_EMMC &&
				!is_aligned(options.erase_parts[i].size, FLASH_ALIGN)) {
			ERR_CTX(CSKBURN_ERR_ARG_ADDR_UNALIGNED, "erase size 0x%08X is not 4K-aligned",
					options.erase_parts[i].size);
			ret = -CSKBURN_ERR_ARG_ADDR_UNALIGNED;
			goto err_enter;
		} else if ((ret = validate_flash_bounds(options.erase_parts[i].addr,
							options.erase_parts[i].size, flash_size, "erase")) != 0) {
			goto err_enter;
		}
		if (options.target == TARGET_FLASH && logical_flash_layout &&
				(ret = validate_flash_layout_area(&flash_layout, options.erase_parts[i].addr,
						 options.erase_parts[i].size, "erase")) != 0) {
			goto err_enter;
		}
	}

	for (int i = 0; i < options.verify_count; i++) {
		if ((ret = validate_flash_bounds(options.verify_parts[i].addr, options.verify_parts[i].size,
					 flash_size, "verify")) != 0) {
			goto err_enter;
		}
		if (options.target == TARGET_FLASH && logical_flash_layout &&
				(ret = validate_flash_layout_area(&flash_layout, options.verify_parts[i].addr,
						 options.verify_parts[i].size, "verify")) != 0) {
			goto err_enter;
		}
	}

	for (int i = 0; i < parts_cnt; i++) {
		if (options.target == TARGET_NAND) {
			if (!is_aligned(parts[i].addr, NAND_ALIGN)) {
				ERR_CTX(CSKBURN_ERR_ARG_ADDR_UNALIGNED,
						"partition %d addr 0x%08X is not 512B-aligned", i + 1, parts[i].addr);
				ret = -CSKBURN_ERR_ARG_ADDR_UNALIGNED;
				goto err_enter;
			}
		} else if (options.target == TARGET_FLASH) {
			if (!is_aligned(parts[i].addr, FLASH_ALIGN)) {
				ERR_CTX(CSKBURN_ERR_ARG_ADDR_UNALIGNED,
						"partition %d addr 0x%08X is not 4K-aligned", i + 1, parts[i].addr);
				ret = -CSKBURN_ERR_ARG_ADDR_UNALIGNED;
				goto err_enter;
			}
		}

		if (options.target == TARGET_FLASH || options.target == TARGET_NAND ||
				options.target == TARGET_EMMC) {
			if ((ret = validate_flash_bounds(
					 parts[i].addr, parts[i].reader->size, flash_size, "partition")) != 0) {
				goto err_enter;
			}
		}
		if (options.target == TARGET_FLASH && logical_flash_layout &&
				(ret = validate_flash_layout_area(&flash_layout, parts[i].addr,
						 parts[i].reader->size, "partition")) != 0) {
			goto err_enter;
		}

		if (options.verify_all) {
			verify_install_reader(parts[i].reader);
		}
	}

	for (int i = 0; i < options.read_count; i++) {
		uint32_t addr = options.read_parts[i].addr;
		uint32_t size = options.read_parts[i].size;

		writer_t *writer = filewriter_open(options.read_parts[i].path);
		if (writer == NULL) {
			ERR_CTX(CSKBURN_ERR_FILE_WRITE_FAILED, "%s", options.read_parts[i].path);
			ret = -CSKBURN_ERR_FILE_WRITE_FAILED;
			goto err_enter;
		}

		uint8_t flash_md5[MD5_SIZE] = {0};
		if (options.verify_all) {
			verify_install_writer(writer);
		}

		LOGI("Reading region 0x%08X-0x%08X...", addr, addr + size);
		if ((ret = cskburn_serial_read(dev, options.target, addr, size, writer,
					 options.verify_all ? flash_md5 : NULL,
					 options.progress ? print_progress : NULL)) != 0) {
			ERR_RET(ret, "region 0x%08X-0x%08X", addr, addr + size);
			goto err_enter;
		}

		if (options.verify_all) {
			uint8_t local_md5[MD5_SIZE] = {0};
			char md5_str[MD5_SIZE * 2 + 1] = {0};
			if (verify_finish_writer(writer, local_md5) != 0) {
				ERR(CSKBURN_ERR_VERIFY_LOCAL_MD5_FAILED);
				ret = -CSKBURN_ERR_VERIFY_LOCAL_MD5_FAILED;
				goto err_enter;
			}
			md5_to_str(md5_str, flash_md5);
			LOGI("md5 (0x%08X-0x%08X): %s", addr, addr + size, md5_str);
			if (memcmp(local_md5, flash_md5, MD5_SIZE) != 0) {
				ERR_CTX(CSKBURN_ERR_VERIFY_MISMATCH, "region 0x%08X-0x%08X", addr, addr + size);
				ret = -CSKBURN_ERR_VERIFY_MISMATCH;
				goto err_enter;
			}
		}

		writer->close(&writer);
	}

	bool modifies_flash = options.target == TARGET_FLASH &&
			(options.erase_all || options.erase_count > 0 || parts_cnt > 0);
	if (modifies_flash && !options.unlock) {
		cskburn_flash_protection_t protection = CSKBURN_FLASH_PROTECTION_UNKNOWN;
		ret = cskburn_serial_get_flash_protection(dev, options.target, &protection);
		if (ret == -ENOTSUP) {
			// burner 不支持读保护状态（如 CSK4/CSK6），跳过自动解锁
			LOGD("Flash protection state is not supported, skipping auto-unlock");
		} else if (ret != 0) {
			ERR_RET(ret, "read flash protection state");
			goto err_enter;
		} else if (protection == CSKBURN_FLASH_PROTECTION_ACTIVE) {
			LOGI("Flash is locked; unlocking automatically...");
			if ((ret = cskburn_serial_unlock(dev, options.target)) != 0) {
				report_flash_protection_error(dev, ret, "auto-unlock flash", options.target,
						logical_flash_layout, &flash_layout, flash_id);
				goto err_enter;
			}
		}
	}

	if (options.erase_all) {
		LOGI("Erasing entire flash...");
		if (options.target == TARGET_FLASH && logical_flash_layout && use_dual_flash) {
			uint32_t base = 0;
			for (uint32_t i = 0; i < flash_layout.flash_count; i++) {
				uint32_t size = flash_layout.flash_size[i];
				LOGI("Erasing flash%u region 0x%08X-0x%08X...", i, base, base + size);
				if ((ret = cskburn_serial_erase(dev, options.target, base, size)) != 0) {
					ERR_RET(ret, "flash%u", i);
					goto err_enter;
				}
				base += size;
			}
		} else {
			if ((ret = cskburn_serial_erase_all(dev, options.target, flash_size)) != 0) {
				ERR_RET(ret, "erase entire flash");
				goto err_enter;
			}
		}
	} else {
		for (int i = 0; i < options.erase_count; i++) {
			uint32_t addr = options.erase_parts[i].addr;
			uint32_t size = options.erase_parts[i].size;
			LOGI("Erasing region 0x%08X-0x%08X...", addr, addr + size);
			if ((ret = cskburn_serial_erase(dev, options.target, addr, size)) != 0) {
				ERR_RET(ret, "region 0x%08X-0x%08X", addr, addr + size);
				goto err_enter;
			}
		}
	}

	if (options.verify_count > 0) {
		uint8_t md5[MD5_SIZE] = {0};
		char md5_str[MD5_SIZE * 2 + 1] = {0};
		for (int i = 0; i < options.verify_count; i++) {
			uint32_t addr = options.verify_parts[i].addr;
			uint32_t size = options.verify_parts[i].size;
			if ((ret = cskburn_serial_verify(dev, options.target, addr, size, md5)) != 0) {
				ERR_RET(ret, "region 0x%08X-0x%08X", addr, addr + size);
				goto err_enter;
			}
			md5_to_str(md5_str, md5);
			LOGI("md5 (0x%08X-0x%08X): %s", addr, addr + size, md5_str);
		}
	}

	uint32_t jump_addr = 0;

	for (int i = 0; i < parts_cnt; i++) {
		if (options.target == TARGET_FLASH && !options.chip->flash_auto_erase) {
			uint32_t size = align_up(parts[i].reader->size, FLASH_ALIGN);
			LOGI("Erasing region 0x%08X-0x%08X...", parts[i].addr, parts[i].addr + size);
			if ((ret = cskburn_serial_erase(dev, options.target, parts[i].addr, size)) != 0) {
				ERR_RET(ret, "region 0x%08X-0x%08X", parts[i].addr, parts[i].addr + size);
				goto err_write;
			}
		}

		jump_addr = (options.target == TARGET_RAM && i == parts_cnt - 1) ? options.jump_address : 0;

		LOGI("Burning partition %d/%d... (0x%08X, %.2f KB)", i + 1, parts_cnt, parts[i].addr,
				(float)parts[i].reader->size / 1024.0f);
		if ((ret = cskburn_serial_write(dev, options.target, parts[i].addr, parts[i].reader,
					 jump_addr, options.progress ? print_progress : NULL)) != 0) {
			ERR_RET(ret, "partition %d", i + 1);
			goto err_write;
		}

		if (options.verify_all) {
			uint8_t image_md5[MD5_SIZE] = {0};
			uint8_t flash_md5[MD5_SIZE] = {0};
			char md5_str[MD5_SIZE * 2 + 1] = {0};
			if (verify_finish_reader(parts[i].reader, image_md5) != 0) {
				ERR(CSKBURN_ERR_VERIFY_LOCAL_MD5_FAILED);
				ret = -CSKBURN_ERR_VERIFY_LOCAL_MD5_FAILED;
				goto err_write;
			}
			if ((ret = cskburn_serial_verify(dev, options.target, parts[i].addr,
						 parts[i].reader->size, flash_md5)) != 0) {
				ERR_RET(ret, "partition %d", i + 1);
				goto err_write;
			}
			md5_to_str(md5_str, flash_md5);
			LOGI("md5 (0x%08X-0x%08X): %s", parts[i].addr, parts[i].addr + parts[i].reader->size,
					md5_str);
			if (memcmp(image_md5, flash_md5, MD5_SIZE) != 0) {
				ERR_CTX(CSKBURN_ERR_VERIFY_MISMATCH, "partition %d", i + 1);
				ret = -CSKBURN_ERR_VERIFY_MISMATCH;
				goto err_write;
			}
		}
	}

	if (options.lock) {
		if ((ret = cskburn_serial_lock(dev, options.target)) != 0) {
			report_flash_protection_error(dev, ret, "lock flash", options.target,
					logical_flash_layout, &flash_layout, flash_id);
			goto err_write;
		}
		flash_locked = true;
	}

	if (use_dual_flash) {
		if ((ret = cskburn_serial_set_flash_index(dev, 0xFF)) != 0) {
			ERR_RET(ret, "restore automatic flash selection");
			goto err_write;
		}
		flash_index_selected = false;
	}

	if (jump_addr) {
		LOGI("Jumping to 0x%08X...", jump_addr);
	} else if (!options.no_reset) {
		LOGI("Resetting...");
		cskburn_serial_reset(dev, options.reset_delay, effective_strategy);
	}

	if (options.read_logs_baud) {
		LOGI("Reading logs with baud rate %d (Press Ctrl+C to exit)", options.read_logs_baud);
		LOGI("========================================");
		cskburn_serial_read_logs(dev, options.read_logs_baud);
	} else {
		LOGI("Finished");
	}

err_write:
err_enter:
	if (burner_ready && options.lock && !flash_locked) {
		int cleanup_ret = cskburn_serial_lock(dev, options.target);
		if (cleanup_ret != 0) {
			report_flash_protection_error(dev, cleanup_ret, "lock flash during cleanup",
					options.target, logical_flash_layout, &flash_layout, flash_id);
			if (ret == 0) ret = cleanup_ret;
		}
	}
	if (burner_ready && flash_index_selected) {
		int cleanup_ret = cskburn_serial_set_flash_index(dev, 0xFF);
		if (cleanup_ret != 0) {
			ERR_RET(cleanup_ret, "restore automatic flash selection during cleanup");
			if (ret == 0) ret = cleanup_ret;
		}
	}
	if (ret != 0) {
		cskburn_serial_reset(dev, options.reset_delay, effective_strategy);
	}
	cskburn_serial_close(&dev);
err_open:
	return ret;
}
