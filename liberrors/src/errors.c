#include "cskburn_errors.h"

#include <errno.h>
#include <stdint.h>

const char *
cskburn_strerror(int err)
{
	if (err > 0) {
		switch ((uint8_t)err) {
			case 0x0A:
				return "Device busy or write queue full";
			case 0xC0:
				return "Device rejected command: bad data length";
			case 0xC1:
				return "Device rejected command: bad data checksum";
			case 0xC2:
				return "Device rejected command: bad block size";
			case 0xC3:
				return "Device rejected command: invalid command or parameter";
			case 0xC4:
				return "Device SPI flash operation failed";
			case 0xC5:
				return "Device SPI flash unlock failed";
			case 0xC6:
				return "Device not in flash mode";
			case 0xC8:
				return "Device received insufficient data";
			case 0xC9:
				return "Device received too much data";
			case 0xCA:
				return "Device received out-of-sequence data";
			case 0xCB:
				return "Device flash readback verification failed";
			case 0xCC:
			case 0xCD:
				return "Device operation timed out";
			case 0xCE:
				return "Flash model does not support lock/unlock in current loader";
			case 0xFF:
				return "Command not implemented by loader";
			default:
				return "Device reported an error";
		}
	}

	int code = -err;
	switch (code) {
		/* 1xxx — argument */
		case CSKBURN_ERR_ARG_INVALID:
			return "Invalid argument";
		case CSKBURN_ERR_ARG_NO_PORT:
			return "No serial port or USB device specified";
		case CSKBURN_ERR_ARG_UNSUPPORTED_OP:
			return "Operation not supported in this mode";
		case CSKBURN_ERR_ARG_TOO_MANY_PARTS:
			return "Too many partitions";
		case CSKBURN_ERR_ARG_ADDR_UNALIGNED:
			return "Address or size is not aligned";
		case CSKBURN_ERR_ARG_ADDR_OUT_OF_BOUNDS:
			return "Address or size exceeds target capacity";

		/* 2xxx — file I/O */
		case CSKBURN_ERR_FILE_READ_FAILED:
			return "Failed to read input file";
		case CSKBURN_ERR_FILE_WRITE_FAILED:
			return "Failed to write output file";
		case CSKBURN_ERR_HEX_PARSE_FAILED:
			return "Failed to parse HEX file";
		case CSKBURN_ERR_HEX_ADDR_UNMAPPED:
			return "HEX address does not fall in any known memory region";

		/* 3xxx — serial port */
		case CSKBURN_ERR_SERIAL_NOT_FOUND:
			return "Serial port not found";
		case CSKBURN_ERR_SERIAL_ACCESS_DENIED:
			return "Permission denied to access serial port";
		case CSKBURN_ERR_SERIAL_BUSY:
			return "Serial port is already in use";
		case CSKBURN_ERR_SERIAL_OPEN_FAILED:
			return "Failed to open serial port";
		case CSKBURN_ERR_SERIAL_CONFIG_FAILED:
			return "Failed to configure serial port";
		case CSKBURN_ERR_SERIAL_BAUD_UNSUPPORTED:
			return "Serial driver does not support the requested baud rate";

		/* 4xxx — probe / reset */
		case CSKBURN_ERR_PROBE_NO_SYNC:
			return "Device did not respond after reset (check wiring and BOOT pin)";
		case CSKBURN_ERR_RESET_PIN_FAILED:
			return "Failed to toggle RTS/DTR lines for reset";

		/* 5xxx — entering update mode */
		case CSKBURN_ERR_ROM_BAUD_REJECTED:
			return "ROM rejected baud rate change";
		case CSKBURN_ERR_ROM_SYNC_LOST:
			return "Lost sync with ROM after baud rate change";
		case CSKBURN_ERR_BURNER_LOAD_FAILED:
			return "Failed to load RAM burner";
		case CSKBURN_ERR_BURNER_NO_RESPONSE:
			return "Burner did not start after being loaded";
		case CSKBURN_ERR_BAUD_REJECTED:
			return "Burner rejected baud rate change";
		case CSKBURN_ERR_BAUD_SYNC_LOST:
			return "Lost sync with burner after baud rate change";

		/* 6xxx — device info */
		case CSKBURN_ERR_CHIP_ID_READ_FAILED:
			return "Failed to read chip ID";
		case CSKBURN_ERR_FLASH_ID_READ_FAILED:
			return "Failed to read flash ID";
		case CSKBURN_ERR_FLASH_NOT_DETECTED:
			return "No flash detected (ID reads as all zeros or all ones)";
		case CSKBURN_ERR_NAND_INIT_FAILED:
			return "Failed to initialize NAND (check --nand-* pin configuration)";
		case CSKBURN_ERR_EMMC_INIT_FAILED:
			return "Failed to initialize eMMC";

		/* 7xxx — flash / NAND / RAM ops */
		case CSKBURN_ERR_FLASH_READ_FAILED:
			return "Failed to read flash";
		case CSKBURN_ERR_FLASH_ERASE_FAILED:
			return "Failed to erase flash";
		case CSKBURN_ERR_FLASH_WRITE_FAILED:
			return "Failed to write flash";
		case CSKBURN_ERR_NAND_WRITE_FAILED:
			return "Failed to write NAND";
		case CSKBURN_ERR_RAM_WRITE_FAILED:
			return "Failed to write RAM";
		case CSKBURN_ERR_EMMC_READ_FAILED:
			return "Failed to read eMMC";
		case CSKBURN_ERR_EMMC_ERASE_FAILED:
			return "Failed to erase eMMC";
		case CSKBURN_ERR_EMMC_WRITE_FAILED:
			return "Failed to write eMMC";
		case CSKBURN_ERR_FLASH_LOCK_FAILED:
			return "Failed to lock flash";
		case CSKBURN_ERR_FLASH_UNLOCK_FAILED:
			return "Failed to unlock flash";

		/* 8xxx — verification */
		case CSKBURN_ERR_VERIFY_READ_FAILED:
			return "Failed to compute MD5 on device";
		case CSKBURN_ERR_VERIFY_LOCAL_MD5_FAILED:
			return "Failed to compute MD5 on local file";
		case CSKBURN_ERR_VERIFY_MISMATCH:
			return "Verification failed: MD5 does not match";

		/* 9xxx — USB backend */
		case CSKBURN_ERR_USB_INIT_FAILED:
			return "Failed to initialize USB backend";
		case CSKBURN_ERR_USB_DEVICE_NOT_FOUND:
			return "USB device not found";
		case CSKBURN_ERR_USB_ENTER_FAILED:
			return "Failed to enter USB update mode";
		case CSKBURN_ERR_USB_WRITE_FAILED:
			return "Failed to write data over USB";

		/* Passthrough errno values — rare, usually out-of-memory */
		case ENOMEM:
			return "Out of memory";
		case EINVAL:
			return "Invalid argument";
		case ENOTSUP:
			return "Operation not supported";

		default:
			return "Unknown error";
	}
}
