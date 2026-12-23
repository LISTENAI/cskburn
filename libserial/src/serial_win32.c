#include <errno.h>
#include <serial.h>
#include <stdlib.h>
#include <windows.h>

struct _serial_dev_t {
	HANDLE handle;
	OVERLAPPED overlapped_read;
	OVERLAPPED overlapped_write;
	bool rts;
	bool dtr;
	uint64_t rx_discard_seq;
};

static int
configure_port(HANDLE handle, DWORD baud_rate, bool rts, bool dtr)
{
	DCB dcb;

	SecureZeroMemory(&dcb, sizeof(DCB));
	dcb.DCBlength = sizeof(DCB);

	if (GetCommState(handle, &dcb) == 0) {
		return -EIO;
	}

	dcb.BaudRate = baud_rate;
	dcb.ByteSize = 8;
	dcb.Parity = NOPARITY;
	dcb.StopBits = ONESTOPBIT;
	dcb.fRtsControl = rts ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
	dcb.fDtrControl = dtr ? DTR_CONTROL_ENABLE : DTR_CONTROL_DISABLE;

	if (SetCommState(handle, &dcb) == 0) {
		return -EIO;
	}

	return 0;
}

static int
map_create_file_error(DWORD err)
{
	switch (err) {
		case ERROR_FILE_NOT_FOUND:
		case ERROR_PATH_NOT_FOUND:
			return -ENOENT;
		// COM 口被占用时 Windows 返回 ACCESS_DENIED 而非 EACCES，统一归到 EBUSY。
		case ERROR_ACCESS_DENIED:
		case ERROR_SHARING_VIOLATION:
			return -EBUSY;
		default:
			return -ENXIO;
	}
}

int
serial_open(const char *path, serial_dev_t **dev)
{
	char full_path[MAX_PATH];
	int ret;

	if (strncmp(path, "\\\\.\\", 4) == 0) {
		snprintf(full_path, MAX_PATH, "%s", path);
	} else {
		snprintf(full_path, MAX_PATH, "\\\\.\\%s", path);
	}

	HANDLE handle = CreateFileA(full_path,
			GENERIC_READ | GENERIC_WRITE,  // Read/Write
			0,  // No Sharing
			NULL,  // No Security
			OPEN_EXISTING,  // Open existing port only
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,  // Overlapped I/O
			NULL);  // Null for Comm Devices

	if (handle == INVALID_HANDLE_VALUE) {
		return map_create_file_error(GetLastError());
	}

	ret = configure_port(handle, CBR_115200, false, false);
	if (ret != 0) {
		CloseHandle(handle);
		return ret;
	}

	COMMTIMEOUTS timeouts;
	SecureZeroMemory(&timeouts, sizeof(COMMTIMEOUTS));

	if (GetCommTimeouts(handle, &timeouts) == 0) {
		CloseHandle(handle);
		return -EIO;
	}

	timeouts.ReadIntervalTimeout = 1;

	if (SetCommTimeouts(handle, &timeouts) == 0) {
		CloseHandle(handle);
		return -EIO;
	}

	HANDLE read_event = CreateEventA(NULL, TRUE, FALSE, NULL);
	if (read_event == NULL) {
		CloseHandle(handle);
		return -EIO;
	}

	HANDLE write_event = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (write_event == NULL) {
		CloseHandle(read_event);
		CloseHandle(handle);
		return -EIO;
	}

	(*dev) = (serial_dev_t *)calloc(1, sizeof(serial_dev_t));
	(*dev)->handle = handle;
	(*dev)->overlapped_read.hEvent = read_event;
	(*dev)->overlapped_write.hEvent = write_event;

	return 0;
}

void
serial_close(serial_dev_t **dev)
{
	CloseHandle((*dev)->overlapped_read.hEvent);
	CloseHandle((*dev)->overlapped_write.hEvent);
	CloseHandle((*dev)->handle);
	free(*dev);
	*dev = NULL;
}

int
serial_set_speed(serial_dev_t *dev, uint32_t speed)
{
	int ret;

	if ((ret = configure_port(dev->handle, speed, dev->rts, dev->dtr)) != 0) {
		return ret;
	}

	return 0;
}

static bool
handle_overlapped_result(HANDLE handle, LPOVERLAPPED overlapped, LPDWORD count, uint64_t timeout)
{
	if (GetLastError() != ERROR_IO_PENDING) {
		return false;
	}

	if (WaitForSingleObject(overlapped->hEvent, timeout) == WAIT_OBJECT_0) {
		return GetOverlappedResult(handle, overlapped, count, FALSE);
	}

	return false;
}

static ssize_t
serial_do_read(serial_dev_t *dev, void *buf, size_t count, uint64_t timeout)
{
	DWORD read = 0;

	ResetEvent(dev->overlapped_read.hEvent);

	if (ReadFile(dev->handle, buf, count, &read, &dev->overlapped_read) == FALSE) {
		if (!handle_overlapped_result(dev->handle, &dev->overlapped_read, &read, timeout)) {
			return -ETIMEDOUT;
		}
	}

	return (ssize_t)read;
}

ssize_t
serial_read(serial_dev_t *dev, void *buf, size_t count, uint64_t timeout)
{
	ssize_t read = 0;
	ssize_t ret;

	// Wait for the first byte to be available and read it

	ret = serial_do_read(dev, buf, 1, timeout);
	if (ret < 0) {
		return ret;
	}

	read += ret;
	if (read == 0) {
		return read;
	}

	// Get number of remaining bytes

	DWORD errors;
	COMSTAT stat;
	if (ClearCommError(dev->handle, &errors, &stat) == 0) {
		return -EIO;
	}

	if (stat.cbInQue == 0) {
		return read;
	}

	buf = (uint8_t *)buf + 1;
	count = count - 1;
	count = count < stat.cbInQue ? count : stat.cbInQue;

	// Read the remaining bytes

	ret = serial_do_read(dev, buf, count, timeout);
	if (ret < 0) {
		return ret;
	}

	read += ret;

	return read;
}

ssize_t
serial_write(serial_dev_t *dev, const void *buf, size_t count, uint64_t timeout)
{
	DWORD wrote = 0;

	ResetEvent(dev->overlapped_write.hEvent);

	if (WriteFile(dev->handle, buf, count, &wrote, &dev->overlapped_write) == FALSE) {
		if (!handle_overlapped_result(dev->handle, &dev->overlapped_write, &wrote, timeout)) {
			return -ETIMEDOUT;
		}
	}

	return (ssize_t)wrote;
}

void
serial_discard_input(serial_dev_t *dev)
{
	dev->rx_discard_seq++;
	PurgeComm(dev->handle, PURGE_RXCLEAR | PURGE_RXABORT);
}

uint64_t
serial_rx_discard_seq(const serial_dev_t *dev)
{
	return dev != NULL ? dev->rx_discard_seq : 0;
}

void
serial_discard_output(serial_dev_t *dev)
{
	PurgeComm(dev->handle, PURGE_TXCLEAR | PURGE_TXABORT);
}

int
serial_set_rts(serial_dev_t *dev, bool val)
{
	dev->rts = val;

	if (EscapeCommFunction(dev->handle, val ? SETRTS : CLRRTS) == 0) {
		return -EIO;
	}

	return 0;
}

int
serial_set_dtr(serial_dev_t *dev, bool val)
{
	dev->dtr = val;

	if (EscapeCommFunction(dev->handle, val ? SETDTR : CLRDTR) == 0) {
		return -EIO;
	}

	return 0;
}
