/* 使用模拟串口 I/O 测试 libslip 的粘包、分片、转义、错误恢复、丢弃缓存与总超时行为。 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "msleep.h"
#include "slip.h"

#define SLIP_END 0xC0
#define SLIP_ESC 0xDB
#define SLIP_ESC_END 0xDC
#define SLIP_ESC_ESC 0xDD

#define MAX_CHUNKS 16
#define MAX_CHUNK_LEN 256

typedef struct {
	uint8_t data[MAX_CHUNK_LEN];
	size_t len;
	ssize_t ret;
	uint32_t delay_ms;
} mock_chunk_t;

static mock_chunk_t rx_chunks[MAX_CHUNKS];
static size_t rx_count;
static size_t rx_index;
static size_t rx_calls;
static uint64_t rx_timeouts[MAX_CHUNKS];
static size_t rx_timeout_count;
static uint64_t mock_discard_seq;

static uint8_t tx_buf[MAX_CHUNK_LEN];
static size_t tx_len;

static void
reset_mock(void)
{
	memset(rx_chunks, 0, sizeof(rx_chunks));
	rx_count = 0;
	rx_index = 0;
	rx_calls = 0;
	memset(rx_timeouts, 0, sizeof(rx_timeouts));
	rx_timeout_count = 0;
	mock_discard_seq = 0;
	memset(tx_buf, 0, sizeof(tx_buf));
	tx_len = 0;
}

static void
push_rx(const uint8_t *data, size_t len)
{
	assert(rx_count < MAX_CHUNKS && len <= MAX_CHUNK_LEN);
	if (len > 0) {
		memcpy(rx_chunks[rx_count].data, data, len);
	}
	rx_chunks[rx_count].len = len;
	rx_chunks[rx_count].ret = (ssize_t)len;
	rx_chunks[rx_count].delay_ms = 0;
	rx_count++;
}

static void
push_rx_delayed(const uint8_t *data, size_t len, uint32_t delay_ms)
{
	push_rx(data, len);
	rx_chunks[rx_count - 1].delay_ms = delay_ms;
}

static void
push_rx_ret(ssize_t ret, uint32_t delay_ms)
{
	assert(rx_count < MAX_CHUNKS);
	rx_chunks[rx_count].len = 0;
	rx_chunks[rx_count].ret = ret;
	rx_chunks[rx_count].delay_ms = delay_ms;
	rx_count++;
}

ssize_t
serial_read(serial_dev_t *dev, void *buf, size_t count, uint64_t timeout)
{
	(void)dev;
	rx_calls++;
	if (rx_timeout_count < MAX_CHUNKS) {
		rx_timeouts[rx_timeout_count++] = timeout;
	}
	if (rx_index >= rx_count) {
		return -ETIMEDOUT;
	}
	mock_chunk_t *chunk = &rx_chunks[rx_index++];
	if (chunk->delay_ms > 0) {
		msleep(chunk->delay_ms);
	}
	if (chunk->ret < 0 || chunk->ret == 0) {
		return chunk->ret;
	}
	size_t n = chunk->len;
	assert(n <= count);
	memcpy(buf, chunk->data, n);
	return (ssize_t)n;
}

ssize_t
serial_write(serial_dev_t *dev, const void *buf, size_t count, uint64_t timeout)
{
	(void)dev;
	(void)timeout;
	assert(tx_len + count <= sizeof(tx_buf));
	memcpy(tx_buf + tx_len, buf, count);
	tx_len += count;
	return (ssize_t)count;
}

void
serial_discard_input(serial_dev_t *dev)
{
	(void)dev;
	mock_discard_seq++;
}

uint64_t
serial_rx_discard_seq(const serial_dev_t *dev)
{
	(void)dev;
	return mock_discard_seq;
}

static void
test_multi_frame_coalesced(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	/* 模拟单次串口读取同时包含 D2 ACK、数据帧与 MD5 帧。 */
	const uint8_t stream[] = {
			SLIP_END, 0x01, 0xD2, 0x00, 0x00, SLIP_END,
			SLIP_END, 0xAA, 0xBB, 0xCC, SLIP_END,
			SLIP_END, 0x10, 0x20, 0x30, 0x40, SLIP_END,
	};
	const uint8_t exp1[] = {0x01, 0xD2, 0x00, 0x00};
	const uint8_t exp2[] = {0xAA, 0xBB, 0xCC};
	const uint8_t exp3[] = {0x10, 0x20, 0x30, 0x40};

	reset_mock();
	push_rx(stream, sizeof(stream));

	uint8_t out[64];
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp1));
	assert(memcmp(out, exp1, sizeof(exp1)) == 0);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp2));
	assert(memcmp(out, exp2, sizeof(exp2)) == 0);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp3));
	assert(memcmp(out, exp3, sizeof(exp3)) == 0);
	assert(rx_calls == 1);

	slip_deinit(&dev);
	assert(dev == NULL);
}

static void
test_full_plus_half_frame(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	const uint8_t chunk1[] = {SLIP_END, 0x11, 0x22, SLIP_END, SLIP_END, 0x33, SLIP_ESC};
	const uint8_t chunk2[] = {SLIP_ESC_END, 0x44, SLIP_END};
	const uint8_t exp1[] = {0x11, 0x22};
	const uint8_t exp2[] = {0x33, SLIP_END, 0x44};

	reset_mock();
	push_rx(chunk1, sizeof(chunk1));
	push_rx(chunk2, sizeof(chunk2));

	uint8_t out[64];
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp1));
	assert(memcmp(out, exp1, sizeof(exp1)) == 0);
	assert(rx_calls == 1);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp2));
	assert(memcmp(out, exp2, sizeof(exp2)) == 0);
	assert(rx_calls == 2);

	slip_deinit(&dev);
}

static void
test_split_escape_across_reads(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	const uint8_t chunk1[] = {SLIP_END, 0x01, SLIP_ESC};
	const uint8_t chunk2[] = {SLIP_ESC_END, SLIP_ESC};
	const uint8_t chunk3[] = {SLIP_ESC_ESC, 0x02, SLIP_END};
	const uint8_t exp[] = {0x01, SLIP_END, SLIP_ESC, 0x02};

	reset_mock();
	push_rx(chunk1, sizeof(chunk1));
	push_rx(chunk2, sizeof(chunk2));
	push_rx(chunk3, sizeof(chunk3));

	uint8_t out[64];
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp));
	assert(memcmp(out, exp, sizeof(exp)) == 0);
	assert(rx_calls == 3);

	slip_deinit(&dev);
}

static void
test_leading_noise_and_consecutive_end(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	const uint8_t stream[] = {0x55, 0x66, SLIP_END, SLIP_END, SLIP_END, 0x77, 0x88, SLIP_END};
	const uint8_t exp[] = {0x77, 0x88};

	reset_mock();
	push_rx(stream, sizeof(stream));

	uint8_t out[64];
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp));
	assert(memcmp(out, exp, sizeof(exp)) == 0);

	slip_deinit(&dev);
}

static void
test_half_frame_timeout_recovery(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	uint8_t out[64];

	/* 1) 在 STATE_BYTE 中超时后，下一帧直接到来。 */
	const uint8_t half_byte[] = {SLIP_END, 0x01, 0x02};
	const uint8_t next_frame[] = {SLIP_END, 0xAA, 0xBB, SLIP_END};
	const uint8_t exp1[] = {0xAA, 0xBB};

	reset_mock();
	push_rx(half_byte, sizeof(half_byte));
	push_rx_ret(-ETIMEDOUT, 0);
	push_rx(next_frame, sizeof(next_frame));

	assert(slip_read(dev, out, sizeof(out), 100) == -ETIMEDOUT);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp1));
	assert(memcmp(out, exp1, sizeof(exp1)) == 0);

	/* 2) 在 STATE_BYTE 中超时后，旧帧尾巴先到来再接新帧。 */
	const uint8_t tail_and_next[] = {0x03, SLIP_END, SLIP_END, 0xAA, 0xBB, SLIP_END};

	reset_mock();
	push_rx(half_byte, sizeof(half_byte));
	push_rx_ret(-ETIMEDOUT, 0);
	push_rx(tail_and_next, sizeof(tail_and_next));

	assert(slip_read(dev, out, sizeof(out), 100) == -ETIMEDOUT);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp1));
	assert(memcmp(out, exp1, sizeof(exp1)) == 0);

	/* 3) 在 STATE_ESC 中超时后，下一帧不应误报 -EINVAL。 */
	const uint8_t half_esc[] = {SLIP_END, 0x01, SLIP_ESC};
	const uint8_t next_frame2[] = {SLIP_END, 0xCC, 0xDD, SLIP_END};
	const uint8_t exp2[] = {0xCC, 0xDD};

	reset_mock();
	push_rx(half_esc, sizeof(half_esc));
	push_rx_ret(-ETIMEDOUT, 0);
	push_rx(next_frame2, sizeof(next_frame2));

	assert(slip_read(dev, out, sizeof(out), 100) == -ETIMEDOUT);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp2));
	assert(memcmp(out, exp2, sizeof(exp2)) == 0);

	slip_deinit(&dev);
}

static void
test_invalid_escape_recovery(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	const uint8_t stream[] = {
			SLIP_END, 0x01, SLIP_ESC, 0x05, 0x06, SLIP_END,
			SLIP_END, 0x07, 0x08, SLIP_END,
	};
	const uint8_t exp[] = {0x07, 0x08};

	reset_mock();
	push_rx(stream, sizeof(stream));

	uint8_t out[64];
	assert(slip_read(dev, out, sizeof(out), 100) == -EINVAL);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp));
	assert(memcmp(out, exp, sizeof(exp)) == 0);
	assert(rx_calls == 1);

	slip_deinit(&dev);
}

static void
test_enomem_recovery(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	/* 1) 普通字节触发目标缓冲溢出。 */
	const uint8_t stream1[] = {
			SLIP_END, 0x01, 0x02, 0x03, 0x04, SLIP_END,
			SLIP_END, 0x09, 0x0A, SLIP_END,
	};
	const uint8_t exp1[] = {0x09, 0x0A};

	reset_mock();
	push_rx(stream1, sizeof(stream1));

	uint8_t out[2];
	assert(slip_read(dev, out, sizeof(out), 100) == -ENOMEM);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp1));
	assert(memcmp(out, exp1, sizeof(exp1)) == 0);

	/* 2) ESC_END 触发目标缓冲溢出。 */
	const uint8_t stream2[] = {
			SLIP_END, 0x01, 0x02, SLIP_ESC, SLIP_ESC_END, 0x04, SLIP_END,
			SLIP_END, 0x0B, 0x0C, SLIP_END,
	};
	const uint8_t exp2[] = {0x0B, 0x0C};

	reset_mock();
	push_rx(stream2, sizeof(stream2));

	assert(slip_read(dev, out, sizeof(out), 100) == -ENOMEM);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp2));
	assert(memcmp(out, exp2, sizeof(exp2)) == 0);

	/* 3) ESC_ESC 触发目标缓冲溢出。 */
	const uint8_t stream3[] = {
			SLIP_END, 0x01, 0x02, SLIP_ESC, SLIP_ESC_ESC, 0x04, SLIP_END,
			SLIP_END, 0x0D, 0x0E, SLIP_END,
	};
	const uint8_t exp3[] = {0x0D, 0x0E};

	reset_mock();
	push_rx(stream3, sizeof(stream3));

	assert(slip_read(dev, out, sizeof(out), 100) == -ENOMEM);
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp3));
	assert(memcmp(out, exp3, sizeof(exp3)) == 0);

	slip_deinit(&dev);
}

static void
test_discard_input(void)
{
	const uint8_t coalesced[] = {
			SLIP_END, 0x01, 0x02, SLIP_END,
			SLIP_END, 0xDE, 0xAD, SLIP_END,
	};
	const uint8_t fresh[] = {SLIP_END, 0xBE, 0xEF, SLIP_END};
	const uint8_t exp1[] = {0x01, 0x02};
	const uint8_t exp_fresh[] = {0xBE, 0xEF};

	reset_mock();
	/* 在非零 discard_seq 状态下初始化，验证 slip_init() 同步记录初始序号。 */
	mock_discard_seq = 5;
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	push_rx(coalesced, sizeof(coalesced));
	push_rx(fresh, sizeof(fresh));

	uint8_t out[64];
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp1));
	assert(memcmp(out, exp1, sizeof(exp1)) == 0);

	serial_discard_input(NULL);

	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(exp_fresh));
	assert(memcmp(out, exp_fresh, sizeof(exp_fresh)) == 0);
	assert(rx_calls == 2);

	slip_deinit(&dev);
}

static void
test_total_timeout_noise_and_zero_reads(void)
{
	slip_dev_t *dev = slip_init(NULL, 64, 64);
	assert(dev != NULL);

	uint8_t out[64];

	/* 1) 持续非 END 噪声下必须按总超时退出，且传给 serial_read 的剩余超时递减。 */
	const uint8_t noise[] = {0x01, 0x02, 0x03, 0x04};
	reset_mock();
	for (int i = 0; i < 12; i++) {
		push_rx_delayed(noise, sizeof(noise), 8);
	}
	assert(slip_read(dev, out, sizeof(out), 35) == -ETIMEDOUT);
	assert(rx_timeout_count >= 2);
	assert(rx_timeouts[0] <= 35);
	for (size_t i = 1; i < rx_timeout_count; i++) {
		assert(rx_timeouts[i] < rx_timeouts[i - 1]);
	}

	/* 2) Win32 serial_read() 反复返回 0 时必须按总超时退出。 */
	reset_mock();
	for (int i = 0; i < 12; i++) {
		push_rx_ret(0, 8);
	}
	assert(slip_read(dev, out, sizeof(out), 35) == -ETIMEDOUT);
	assert(rx_timeout_count >= 2);
	for (size_t i = 1; i < rx_timeout_count; i++) {
		assert(rx_timeouts[i] < rx_timeouts[i - 1]);
	}

	slip_deinit(&dev);
}

static void
test_write_read_roundtrip_and_enomem(void)
{
	slip_dev_t *dev = slip_init(NULL, 16, 64);
	assert(dev != NULL);

	const uint8_t payload[] = {0x00, SLIP_END, 0x42, SLIP_ESC, 0xFF};

	reset_mock();
	assert(slip_write(dev, payload, sizeof(payload), 100) == (ssize_t)sizeof(payload));
	assert(tx_len == 9);

	push_rx(tx_buf, tx_len);
	uint8_t out[64];
	assert(slip_read(dev, out, sizeof(out), 100) == (ssize_t)sizeof(payload));
	assert(memcmp(out, payload, sizeof(payload)) == 0);

	/* 编码后长度超过 tx_buf 容量（16）时应返回 -ENOMEM。 */
	uint8_t too_big[10];
	memset(too_big, SLIP_END, sizeof(too_big));
	reset_mock();
	assert(slip_write(dev, too_big, sizeof(too_big), 100) == -ENOMEM);

	slip_deinit(&dev);
}

int
main(void)
{
	test_multi_frame_coalesced();
	test_full_plus_half_frame();
	test_split_escape_across_reads();
	test_leading_noise_and_consecutive_end();
	test_half_frame_timeout_recovery();
	test_invalid_escape_recovery();
	test_enomem_recovery();
	test_discard_input();
	test_total_timeout_noise_and_zero_reads();
	test_write_read_roundtrip_and_enomem();
	puts("PASS: SLIP multi-frame, split escape, recovery, discard, timeout and roundtrip");
	return 0;
}
