#include "slip.h"

#include <errno.h>
#include <stdlib.h>

#include "log.h"
#include "serial.h"
#include "time_monotonic.h"

#define END 0300
#define ESC 0333
#define ESC_END 0334
#define ESC_ESC 0335

struct _slip_dev_t {
	serial_dev_t *serial;

	uint8_t *tx_buf;
	size_t tx_len;

	uint8_t *rx_buf;
	size_t rx_len;
	size_t rx_head;
	size_t rx_tail;
	uint64_t last_discard_seq;

	enum {
		STATE_SKIP,
		STATE_BYTE,
		STATE_ESC,
	} state;
};

slip_dev_t *
slip_init(serial_dev_t *serial, size_t tx_buf_len, size_t rx_buf_len)
{
	slip_dev_t *slip = calloc(1, sizeof(slip_dev_t));
	if (slip == NULL) {
		return NULL;
	}

	slip->serial = serial;
	slip->last_discard_seq = serial_rx_discard_seq(serial);

	slip->tx_len = tx_buf_len;
	slip->tx_buf = calloc(1, tx_buf_len);

	slip->rx_len = rx_buf_len;
	slip->rx_buf = calloc(1, rx_buf_len);

	if (slip->tx_buf == NULL || slip->rx_buf == NULL) {
		free(slip->tx_buf);
		free(slip->rx_buf);
		free(slip);
		return NULL;
	}

	return slip;
}

void
slip_deinit(slip_dev_t **dev)
{
	free((*dev)->tx_buf);
	free((*dev)->rx_buf);
	free(*dev);
	*dev = NULL;
}

ssize_t
slip_read(slip_dev_t *dev, uint8_t *buf, size_t count, uint64_t timeout)
{
	uint8_t *buf_head = buf;
	uint8_t *buf_tail = buf + count;
	uint64_t start = time_monotonic();

	/* 若底层串口被调用方清空过，同步丢弃 SLIP 软件缓存中尚未消费的数据。 */
	uint64_t discard_seq = serial_rx_discard_seq(dev->serial);
	if (discard_seq != dev->last_discard_seq) {
		dev->rx_head = 0;
		dev->rx_tail = 0;
		dev->last_discard_seq = discard_seq;
	}

	/* 解析状态仅在单次 slip_read() 内跨多次串口读取保留，
	 * 避免上次超时或错误退出后残留状态污染下一帧。 */
	dev->state = STATE_SKIP;

	for (;;) {
		/* 优先消费缓存中尚未处理的字节；单次串口读取可能包含多个 SLIP 帧，
		 * 返回完整帧或错误时 rx_head 自然指向下一个未消费字节，无需搬移。 */
		while (dev->rx_head < dev->rx_tail) {
			uint8_t b = dev->rx_buf[dev->rx_head++];

			switch (dev->state) {
				case STATE_SKIP:
					if (b == END) {
						dev->state = STATE_BYTE;
					}
					break;
				case STATE_BYTE:
					if (b == ESC) {
						dev->state = STATE_ESC;
					} else if (b == END) {
						/* 连续 END 用于帧同步（RFC 1055），不返回空帧。 */
						if (buf_head == buf) {
							break;
						}
						dev->state = STATE_SKIP;
						LOG_DUMP(buf, buf_head - buf);
						return buf_head - buf;
					} else {
						if (buf_head >= buf_tail) {
							dev->state = STATE_SKIP;
							return -ENOMEM;
						}
						*buf_head++ = b;
					}
					break;
				case STATE_ESC:
					if (b == ESC_END) {
						if (buf_head >= buf_tail) {
							dev->state = STATE_SKIP;
							return -ENOMEM;
						}
						*buf_head++ = END;
						dev->state = STATE_BYTE;
					} else if (b == ESC_ESC) {
						if (buf_head >= buf_tail) {
							dev->state = STATE_SKIP;
							return -ENOMEM;
						}
						*buf_head++ = ESC;
						dev->state = STATE_BYTE;
					} else {
						dev->state = STATE_SKIP;
						return -EINVAL;
					}
					break;
			}
		}

		/* 当前缓存字节均已解码进 buf 或更新了解析状态，重置游标再继续读取。 */
		dev->rx_head = 0;
		dev->rx_tail = 0;

		if (dev->rx_len == 0) {
			dev->state = STATE_SKIP;
			return -ENOMEM;
		}

		uint64_t now = time_monotonic();
		uint64_t elapsed = now >= start ? now - start : 0;
		if (elapsed >= timeout) {
			dev->state = STATE_SKIP;
			return -ETIMEDOUT;
		}

		ssize_t r = serial_read(dev->serial, dev->rx_buf, dev->rx_len, timeout - elapsed);
		if (r < 0) {
			dev->state = STATE_SKIP;
			return r;
		}
		/* Win32 serial_read() 可能返回 0；继续前由上面的总超时检查兜底。 */
		if (r == 0) {
			continue;
		}

		LOG_TRACE("Read %zd bytes in %d ms", r, TIME_SINCE_MS(start));
#if TRACE_SLIP
		LOG_DUMP(dev->rx_buf, r);
#endif
		dev->rx_tail = (size_t)r;
	}
}

ssize_t
slip_write(slip_dev_t *dev, const uint8_t *buf, size_t count, uint64_t timeout)
{
	uint8_t *const tx_buf_head = dev->tx_buf;
	uint8_t *const tx_buf_tail = dev->tx_buf + dev->tx_len;

	uint8_t *tx_head = tx_buf_head;
	uint8_t *tx_tail = tx_buf_head;

	const uint8_t *buf_head = buf;
	const uint8_t *buf_tail = buf + count;

	if (tx_tail + 1 > tx_buf_tail) return -ENOMEM;
	*tx_tail++ = END;

	for (buf_head = buf; buf_head < buf_tail; buf_head++) {
		if (*buf_head == END) {
			if (tx_tail + 2 > tx_buf_tail) return -ENOMEM;
			*tx_tail++ = ESC;
			*tx_tail++ = ESC_END;
		} else if (*buf_head == ESC) {
			if (tx_tail + 2 > tx_buf_tail) return -ENOMEM;
			*tx_tail++ = ESC;
			*tx_tail++ = ESC_ESC;
		} else {
			if (tx_tail + 1 > tx_buf_tail) return -ENOMEM;
			*tx_tail++ = *buf_head;
		}
	}

	if (tx_tail + 1 > tx_buf_tail) return -ENOMEM;
	*tx_tail++ = END;

	uint64_t start = time_monotonic();
	while (tx_head < tx_tail) {
		ssize_t r = serial_write(dev->serial, tx_head, tx_tail - tx_head, timeout);
		if (r < 0) {
			return r;
		}

		LOG_TRACE("Wrote %zd bytes in %d ms", r, TIME_SINCE_MS(start));
#if TRACE_SLIP
		LOG_DUMP(tx_head, r);
#endif

		tx_head += r;
	}

	return buf_head - buf;
}
