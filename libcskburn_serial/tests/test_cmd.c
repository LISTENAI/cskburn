/* 使用真实命令实现与模拟 SLIP 应答，覆盖设备协议的异常分支。 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "cmd.h"
#include "core.h"
#include "mbedtls/md5.h"

static uint8_t frames[16][8192];
static ssize_t sizes[16];
static unsigned count, next, writes;
static uint8_t sent[8192];
static size_t sent_size;
static uint8_t sent_log[16][128];
static size_t sent_log_len[16];
static unsigned sent_log_count;
static uint8_t output[8192];
static uint32_t output_size;
static int32_t prog_cur[16];
static uint32_t prog_tot[16];
static unsigned prog_count;

void serial_discard_input(serial_dev_t *dev) { (void)dev; }
void serial_discard_output(serial_dev_t *dev) { (void)dev; }
int serial_set_speed(serial_dev_t *dev, uint32_t speed) { (void)dev; (void)speed; return 0; }
ssize_t slip_write(slip_dev_t *dev, const uint8_t *buf, size_t len, uint64_t timeout)
{
    (void)dev; (void)timeout;
    assert(len <= sizeof(sent));
    memcpy(sent, buf, len); sent_size = len; writes++;
    if (sent_log_count < 16) {
        size_t copy = len < sizeof(sent_log[0]) ? len : sizeof(sent_log[0]);
        memcpy(sent_log[sent_log_count], buf, copy);
        sent_log_len[sent_log_count] = len;
        sent_log_count++;
    }
    return len;
}
ssize_t slip_read(slip_dev_t *dev, uint8_t *buf, size_t len, uint64_t timeout)
{
    (void)dev; (void)timeout;
    if (next == count) return -ETIMEDOUT;
    ssize_t n = sizes[next];
    if (n >= 0) {
        if ((size_t)n > len) return -ENOMEM;
        memcpy(buf, frames[next], n);
    }
    next++;
    return n;
}
/* core.c 链接所需接口；本测试只调用已连接设备的 API。 */
int serial_open(const char *path, serial_dev_t **dev) { (void)path; (void)dev; return -EIO; }
void serial_close(serial_dev_t **dev) { (void)dev; }
int serial_set_rts(serial_dev_t *dev, bool active) { (void)dev; (void)active; return 0; }
int serial_set_dtr(serial_dev_t *dev, bool active) { (void)dev; (void)active; return 0; }
ssize_t serial_read(serial_dev_t *dev, void *buf, size_t len, uint64_t timeout)
{ (void)dev; (void)buf; (void)len; (void)timeout; return -EIO; }
ssize_t serial_write(serial_dev_t *dev, const void *buf, size_t len, uint64_t timeout)
{ (void)dev; (void)buf; (void)len; (void)timeout; return -EIO; }
slip_dev_t *slip_init(serial_dev_t *dev, size_t tx, size_t rx)
{ (void)dev; (void)tx; (void)rx; return NULL; }
void slip_deinit(slip_dev_t **dev) { (void)dev; }
static void reset(void) { count = next = writes = output_size = sent_log_count = prog_count = 0; }
static void raw(const void *data, size_t len)
{
    assert(count < 16 && len <= sizeof(frames[0]));
    memcpy(frames[count], data, len); sizes[count++] = len;
}
static void record_progress(int32_t cur, uint32_t total)
{
    if (prog_count < 16) {
        prog_cur[prog_count] = cur;
        prog_tot[prog_count] = total;
        prog_count++;
    }
}
typedef struct {
    const uint8_t *data;
    uint32_t off;
} test_reader_ctx_t;
static uint32_t read_test_data(reader_t *reader, uint8_t *buf, uint32_t len)
{
    test_reader_ctx_t *ctx = (test_reader_ctx_t *)reader->ctx;
    if (ctx->off + len > reader->size) len = reader->size - ctx->off;
    memcpy(buf, ctx->data + ctx->off, len);
    ctx->off += len;
    return len;
}
static void response(uint8_t op, uint8_t first, uint8_t second, const void *payload, size_t len)
{
    uint8_t buf[8192] = {1, op};
    uint16_t n = len + 2;
    memcpy(buf + 2, &n, 2);
    buf[8] = first; buf[9] = second;
    if (len) memcpy(buf + 10, payload, len);
    raw(buf, len + 10);
}
static uint32_t write_output(writer_t *writer, const uint8_t *data, uint32_t len)
{
    (void)writer;
    assert(output_size + len <= sizeof(output));
    memcpy(output + output_size, data, len); output_size += len;
    return len;
}
int main(void)
{
    uint8_t req[MAX_REQ_RAW_LEN] = {0}, res[MAX_RES_RAW_LEN] = {0}, data[4096] = {0}, md5[16];
    cskburn_serial_device_t dev = {.req_buf=req, .res_buf=res, .req_hdr=req,
        .req_cmd=req+sizeof(csk_command_t), .chip=CHIP_ARCS, .loader_running=true};
    writer_t writer = {.write=write_output};
    uint32_t n;
    emmc_info_t info;
    cskburn_flash_layout_t layout;
    /* ARCS 忙错误必须保留 0x0A，不能变成通用状态 0x01。 */
    reset(); response(0x43, 0x0A, 1, NULL, 0);
    assert(cmd_emmc_block(&dev, data, 1, 0) == 0x0A);
    reset(); response(0x41, 0x05, 1, NULL, 0);
    assert(cmd_emmc_get_info(&dev, &info) == 0x05);
    reset(); response(0x45, 0x06, 1, NULL, 0);
    assert(cmd_emmc_md5(&dev, 0, 1, md5) == 0x06);
    reset(); response(0xF6, 0xFF, 1, NULL, 0);
    assert(cmd_get_flash_layout(&dev, &layout) == 0xFF);
    reset(); response(0xD2, 0x05, 1, NULL, 0);
    assert(cmd_read_flash_stream(&dev, 0, 1, &writer, md5, NULL) == 0x05);
    /* VenusA 与 ROM 保持 status/error 顺序。 */
    dev.chip = CHIP_VENUSA;
    reset(); response(0xD5, 1, 0xC4, NULL, 0);
    assert(cmd_flash_unlock(&dev) == 0xC4);
    dev.chip = CHIP_ARCS; dev.loader_running = false;
    reset(); response(0x07, 1, 0x07, NULL, 0);
    assert(cmd_mem_block(&dev, data, 1, 0) == 0x07);
    reset(); response(0x07, 1, 0, NULL, 0);
    assert(cmd_mem_block(&dev, data, 1, 0) == -EIO);
    dev.loader_running = true;
    /* 截断状态、短 MD5、短读、超长读均不能报告成功。 */
    reset(); response(0xD5, 0, 0, NULL, 0); sizes[0]--; frames[0][2] = 1;
    assert(cmd_flash_unlock(&dev) == -EIO);
    reset(); response(0x45, 0, 0, data, 15);
    assert(cmd_emmc_md5(&dev, 0, 1, md5) == -EIO);
    reset(); response(0x46, 0, 0, data, 7);
    assert(cmd_read_emmc(&dev, 0, 8, data, &n) == -EIO);
    reset(); response(0x46, 0, 0, data, 9);
    assert(cmd_read_emmc(&dev, 0, 8, data, &n) == -EIO);
    uint8_t oversized[4097] = {0};
    reset(); response(0x46, 0, 0, oversized, sizeof(oversized));
    assert(cmd_read_emmc(&dev, 0, 4096, data, &n) == -ENOMEM);
    reset(); response(0x0E, 0, 0, oversized, 65);
    assert(cmd_read_flash(&dev, 0, 64, data, &n) == -EIO);
    reset(); response(0x46, 0, 0, data, 8); sizes[0]--;
    assert(cmd_read_emmc(&dev, 0, 8, data, &n) == -EIO);
    reset(); response(0x46, 0, 0, data, 8);
    assert(cmd_read_emmc(&dev, 0, 8, data, &n) == 0 && n == 8);
    reset();
    assert(cmd_read_emmc(&dev, 0, 4097, data, &n) == -EINVAL && writes == 0);
    assert(cmd_read_flash(&dev, 0, 65, data, &n) == -EINVAL && writes == 0);
    /* 分块读取含短末块、累计 ACK、末尾 MD5，即使调用方未请求校验也消费 MD5。 */
    memset(data, 0xC0, sizeof(data)); memset(md5, 0xDB, sizeof(md5));
    reset(); response(0xD2, 0, 0, NULL, 0); raw(data, 4096); raw(data, 3); raw(md5, 16);
    uint8_t got_md5[16];
    assert(cmd_read_flash_stream(&dev, 0, 4099, &writer, got_md5, NULL) == 0);
    assert(output_size == 4099 && writes == 3 && next == count);
    memcpy(&n, sent, 4); assert(sent_size == 4 && n == 4099);
    assert(memcmp(got_md5, md5, 16) == 0 && output[4098] == 0xC0);
    reset(); response(0xD2, 0, 0, NULL, 0); raw(data, 1); raw(md5, 16);
    assert(cmd_read_flash_stream(&dev, 0, 1, &writer, NULL, NULL) == 0 && next == count);
    reset(); response(0xD2, 0, 0, NULL, 0); raw(data, 1);
    assert(cmd_read_flash_stream(&dev, 0, 1, &writer, md5, NULL) == -ETIMEDOUT);
    reset(); response(0xD2, 0, 0, NULL, 0); raw(data, 1); raw(md5, 15);
    assert(cmd_read_flash_stream(&dev, 0, 1, &writer, md5, NULL) == -EIO);
    reset(); response(0xD2, 0, 0, NULL, 0); raw(data, 2);
    assert(cmd_read_flash_stream(&dev, 0, 1, &writer, md5, NULL) == -EIO);
    /* 能力协商只影响当前设备；旧 Loader 保持普通读取。 */
    const struct cskburn_serial_burner_info burner_info = {.supports_flash_layout=true,
        .supports_flash_lock=true};
    dev.burner_info = &burner_info;
    cskburn_serial_device_t other = dev;
    layout = (cskburn_flash_layout_t){.version=1, .capabilities=3, .flash_count=1,
        .total_size=0x1000000, .flash_size={0x1000000,0}};
    reset(); response(0xF6, 0, 0, &layout, sizeof(layout));
    assert(cskburn_serial_get_flash_layout(&dev, &layout) == 0 && dev.read_stream);
    assert(!other.read_stream && !other.flash_layout_queried);
    reset(); response(0xD2, 0, 0, NULL, 0); raw(data, 1); raw(md5, 16);
    assert(cskburn_serial_read(&dev, TARGET_FLASH, 0, 1, &writer, NULL, NULL) == 0);
    assert(writes == 2 && next == count);
    layout.capabilities = 1;
    reset(); response(0xF6, 0, 0, &layout, sizeof(layout));
    assert(cskburn_serial_get_flash_layout(&dev, &layout) == 0 && !dev.read_stream);
    reset(); response(0x0E, 0, 0, data, 1);
    assert(cskburn_serial_read(&dev, TARGET_FLASH, 0, 1, &writer, NULL, NULL) == 0);
    assert(sent[1] == 0x0E);
    dev.flash_layout_queried = false;
    reset(); response(0xF6, 0xFF, 1, NULL, 0); response(0x0E, 0, 0, data, 1);
    assert(cskburn_serial_read(&dev, TARGET_FLASH, 0, 1, &writer, NULL, NULL) == 0);
    layout.total_size++;
    reset(); response(0xF6, 0, 0, &layout, sizeof(layout));
    assert(cskburn_serial_get_flash_layout(&dev, &layout) == -EIO && !dev.read_stream);
    cskburn_flash_protection_t protection;
    reset(); response(0xD6, 0xFF, 1, NULL, 0);
    assert(cskburn_serial_get_flash_protection(&dev, TARGET_FLASH, &protection) == -ENOTSUP);
    reset(); response(0xD6, 0xC4, 1, NULL, 0);
    assert(cskburn_serial_get_flash_protection(&dev, TARGET_FLASH, &protection) == 0xC4);
    reset();
    assert(cskburn_serial_erase(&dev, TARGET_EMMC, 0, 0) == -EINVAL && writes == 0);
    assert(cskburn_serial_erase(&dev, TARGET_EMMC, 0xFFFFFFFE, 3) == -EINVAL && writes == 0);
    reset(); response(0xD5, 0xCE, 1, NULL, 0);
    assert(cmd_flash_unlock(&dev) == 0xCE);
    reset(); response(0xD5, 0xCE, 1, NULL, 0);
    assert(cskburn_serial_unlock(&dev, TARGET_FLASH) == 0xCE);
    reset(); response(0xD4, 0xCE, 1, NULL, 0);
    assert(cskburn_serial_lock(&dev, TARGET_FLASH) == 0xCE);
    assert(strcmp(cskburn_strerror(0x0A), "Device busy or write queue full") == 0);
    assert(strcmp(cskburn_strerror(0xC4), "Device SPI flash operation failed") == 0);
    assert(strcmp(cskburn_strerror(0xCE),
                   "Flash model does not support lock/unlock in current loader") == 0);
    assert(strcmp(cskburn_strerror(0xFF), "Command not implemented by loader") == 0);
    assert(strcmp(cskburn_strerror(0x7F), "Device reported an error") == 0);

    /* 双 Flash（16 MB + 8 MB = 24 MB）跨边界擦除、写入、读取、MD5 回退测试。 */
    cskburn_flash_layout_t dual = {
        .version = 1,
        .capabilities = CSKBURN_FLASH_LAYOUT_CAP_LOGICAL_ADDRESSING |
                        CSKBURN_FLASH_LAYOUT_CAP_READ_STREAM,
        .flash_count = 2,
        .total_size = 24U * 1024U * 1024U,
        .flash_id = {0x204018U, 0x1C7117U},
        .flash_size = {16U * 1024U * 1024U, 8U * 1024U * 1024U},
    };
    reset(); response(0xF6, 0, 0, &dual, sizeof(dual));
    assert(cskburn_serial_get_flash_layout(&dev, &dual) == 0 && dev.has_flash_layout && dev.read_stream);

    /* 跨边界擦除 0x00FFF000:8192 -> 0x00FFF000+4096, 0x01000000+4096 */
    reset(); response(0xD1, 0, 0, NULL, 0); response(0xD1, 0, 0, NULL, 0);
    assert(cskburn_serial_erase(&dev, TARGET_FLASH, 0x00FFF000U, 8192U) == 0);
    assert(sent_log_count == 2);
    uint32_t w0 = 0, w1 = 0;
    memcpy(&w0, sent_log[0] + 8, 4); memcpy(&w1, sent_log[0] + 12, 4);
    assert(sent_log[0][1] == 0xD1 && w0 == 0x00FFF000U && w1 == 4096U);
    memcpy(&w0, sent_log[1] + 8, 4); memcpy(&w1, sent_log[1] + 12, 4);
    assert(sent_log[1][1] == 0xD1 && w0 == 0x01000000U && w1 == 4096U);
    assert(cskburn_serial_erase(&dev, TARGET_FLASH, 0x017FF000U, 8192U) == -EINVAL);

    /* 跨边界写入 0x00FFF000 (5000 字节) -> 4096 + 904，累计进度 4096/5000, 5000/5000 */
    uint8_t wr_buf[5000];
    for (size_t i = 0; i < sizeof(wr_buf); i++) wr_buf[i] = (uint8_t)(i * 13U + 7U);
    test_reader_ctx_t rctx = {.data = wr_buf, .off = 0};
    reader_t reader = {.read = read_test_data, .size = sizeof(wr_buf), .ctx = &rctx};
    reset();
    response(0x02, 0, 0, NULL, 0); response(0x03, 0, 0, NULL, 0); response(0x04, 0, 0, NULL, 0);
    response(0x02, 0, 0, NULL, 0); response(0x03, 0, 0, NULL, 0); response(0x04, 0, 0, NULL, 0);
    assert(cskburn_serial_write(&dev, TARGET_FLASH, 0x00FFF000U, &reader, 0, record_progress) == 0);
    assert(sent_log_count == 6 && rctx.off == 5000U);
    memcpy(&w0, sent_log[0] + 8, 4); memcpy(&w1, sent_log[0] + 20, 4);
    assert(sent_log[0][1] == 0x02 && w0 == 4096U && w1 == 0x00FFF000U);
    memcpy(&w0, sent_log[3] + 8, 4); memcpy(&w1, sent_log[3] + 20, 4);
    assert(sent_log[3][1] == 0x02 && w0 == 904U && w1 == 0x01000000U);
    assert(prog_count == 2 && prog_cur[0] == 4096 && prog_tot[0] == 5000 &&
           prog_cur[1] == 5000 && prog_tot[1] == 5000);

    /* 跨边界流式读取 0x00FFFFFD:7 (3 + 4) 及总 MD5 合并校验 */
    const uint8_t part0[3] = {0x11, 0x22, 0x33};
    const uint8_t part1[4] = {0x44, 0x55, 0x66, 0x77};
    uint8_t all7[7] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    uint8_t md5_p0[16], md5_p1[16], md5_all[16];
    mbedtls_md5(part0, sizeof(part0), md5_p0);
    mbedtls_md5(part1, sizeof(part1), md5_p1);
    mbedtls_md5(all7, sizeof(all7), md5_all);
    reset();
    response(0xD2, 0, 0, NULL, 0); raw(part0, 3); raw(md5_p0, 16);
    response(0xD2, 0, 0, NULL, 0); raw(part1, 4); raw(md5_p1, 16);
    assert(cskburn_serial_read(&dev, TARGET_FLASH, 0x00FFFFFDU, 7, &writer, got_md5, record_progress) == 0);
    assert(output_size == 7 && memcmp(output, all7, 7) == 0 && memcmp(got_md5, md5_all, 16) == 0);
    assert(prog_count == 2 && prog_cur[0] == 3 && prog_cur[1] == 7 && prog_tot[1] == 7);

    /* 分段 MD5 损坏必须返回 -CSKBURN_ERR_VERIFY_MISMATCH */
    uint8_t bad_md5[16]; memcpy(bad_md5, md5_p1, 16); bad_md5[0] ^= 0xFF;
    reset();
    response(0xD2, 0, 0, NULL, 0); raw(part0, 3); raw(md5_p0, 16);
    response(0xD2, 0, 0, NULL, 0); raw(part1, 4); raw(bad_md5, 16);
    assert(cskburn_serial_read(&dev, TARGET_FLASH, 0x00FFFFFDU, 7, &writer, got_md5, NULL) ==
           -CSKBURN_ERR_VERIFY_MISMATCH);

    /* 跨边界 legacy 读取 0x00FFFFFD:7 (3 + 4) */
    dev.read_stream = false;
    reset();
    response(0x0E, 0, 0, part0, 3); response(0x13, 0, 0, md5_p0, 16);
    response(0x0E, 0, 0, part1, 4); response(0x13, 0, 0, md5_p1, 16);
    assert(cskburn_serial_read(&dev, TARGET_FLASH, 0x00FFFFFDU, 7, &writer, got_md5, NULL) == 0);
    assert(output_size == 7 && memcmp(output, all7, 7) == 0 && memcmp(got_md5, md5_all, 16) == 0);
    dev.read_stream = true;

    /* verify: 设备端单命令成功 */
    reset(); response(0x13, 0, 0, md5_all, 16);
    assert(cskburn_serial_verify(&dev, TARGET_FLASH, 0x00FFFFFDU, 7, got_md5) == 0);
    assert(memcmp(got_md5, md5_all, 16) == 0 && writes == 1);

    /* verify: 旧 Loader 返回 0xC3 时自动回退分段读取并计算合并 MD5 */
    reset();
    response(0x13, 0xC3, 1, NULL, 0);
    response(0xD2, 0, 0, NULL, 0); raw(part0, 3); raw(md5_p0, 16);
    response(0xD2, 0, 0, NULL, 0); raw(part1, 4); raw(md5_p1, 16);
    assert(cskburn_serial_verify(&dev, TARGET_FLASH, 0x00FFFFFDU, 7, got_md5) == 0);
    assert(memcmp(got_md5, md5_all, 16) == 0);

    puts("PASS: Loader status order, short/error responses, read lengths, stream ACK, final MD5, and cross-flash ops");
    return 0;
}
