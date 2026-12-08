/*
 * Unit tests for eMMC CMD5 (SLEEP/AWAKE) state-machine transitions
 * and SD-card isolation in hw/sd/sd.c.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/qdev-core.h"
#include "hw/sd/sd.h"
#include "qemu/module.h"
#include "hw/sd/sdmmc-internal.h"

/* Access internal SDState fields for state-machine verification */
#define SD_CARD_STATE_IDLE     0
#define SD_CARD_STATE_READY    1
#define SD_CARD_STATE_IDENT    2
#define SD_CARD_STATE_STBY     3
#define SD_CARD_STATE_TRAN     4
#define SD_CARD_STATE_SLEEP    10

static int send_cmd(SDState *sd, uint8_t cmd, uint32_t arg, uint8_t *resp)
{
    SDRequest req = {
        .cmd = cmd,
        .arg = arg,
        .crc = 0,
    };
    memset(resp, 0, 16);
    return sd_do_command(sd, &req, resp);
}

static void bring_emmc_to_standby(SDState *sd)
{
    uint8_t resp[16];
    int rlen;

    /* CMD0: GO_IDLE_STATE */
    rlen = send_cmd(sd, 0, 0, resp);
    g_assert_cmpint(rlen, ==, 0);

    /* CMD1: SEND_OP_COND (host capacity + voltage) */
    rlen = send_cmd(sd, 1, 0x40ff8000, resp);
    g_assert_cmpint(rlen, ==, 4);
    g_assert_true((resp[0] & 0x80) != 0); /* OCR busy=1 (ready) */

    /* CMD2: ALL_SEND_CID */
    rlen = send_cmd(sd, 2, 0, resp);
    g_assert_cmpint(rlen, ==, 16);

    /* CMD3: SET_RELATIVE_ADDR (RCA=1) */
    rlen = send_cmd(sd, 3, 1 << 16, resp);
    g_assert_cmpint(rlen, ==, 4);
}

static void test_emmc_cmd5_sleep_awake(void)
{
    DeviceState *dev = qdev_new(TYPE_EMMC);
    SDState *sd = SD_CARD(dev);
    uint8_t resp[16];
    int rlen;

    qdev_realize(dev, NULL, &error_abort);
    bring_emmc_to_standby(sd);

    /* CMD5 SLEEP (bit 15 = 1, RCA = 1): standby -> sleep, R1b (4 bytes) */
    rlen = send_cmd(sd, 5, (1u << 16) | (1u << 15), resp);
    g_assert_cmpint(rlen, ==, 4);

    /* Other commands (e.g. CMD13 SEND_STATUS) must be rejected in sleep */
    rlen = send_cmd(sd, 13, 1u << 16, resp);
    g_assert_cmpint(rlen, ==, 0);

    /* CMD5 AWAKE (bit 15 = 0, RCA = 1): sleep -> standby, R1b (4 bytes) */
    rlen = send_cmd(sd, 5, (1u << 16), resp);
    g_assert_cmpint(rlen, ==, 4);

    /* CMD13 SEND_STATUS must now succeed again in standby */
    rlen = send_cmd(sd, 13, 1u << 16, resp);
    g_assert_cmpint(rlen, ==, 4);

    /* Re-enter sleep, then verify CMD0 is still accepted */
    rlen = send_cmd(sd, 5, (1u << 16) | (1u << 15), resp);
    g_assert_cmpint(rlen, ==, 4);
    rlen = send_cmd(sd, 0, 0, resp);
    g_assert_cmpint(rlen, ==, 0);

    /* Invalid-state CMD5 in idle state: R1b with ILLEGAL_COMMAND (bit 22) */
    rlen = send_cmd(sd, 5, (1u << 16) | (1u << 15), resp);
    g_assert_cmpint(rlen, ==, 4);
    /* R1 is big-endian in resp[0..3]; bit 22 = 0x00400000 -> resp[1] & 0x40 */
    g_assert_true((resp[1] & 0x40) != 0);

    object_unparent(OBJECT(dev));
}

static void test_sd_card_isolation(void)
{
    DeviceState *dev = qdev_new(TYPE_SD_CARD);
    SDState *sd = SD_CARD(dev);
    uint8_t resp[16];
    int rlen;

    qdev_realize(dev, NULL, &error_abort);

    /* CMD0 -> idle, CMD5 is not an SD card sleep/awake command */
    rlen = send_cmd(sd, 0, 0, resp);
    g_assert_cmpint(rlen, ==, 0);
    rlen = send_cmd(sd, 5, 0, resp);
    g_assert_cmpint(rlen, ==, 0);

    object_unparent(OBJECT(dev));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    module_call_init(MODULE_INIT_QOM);

    g_test_add_func("/sd/emmc/cmd5_sleep_awake", test_emmc_cmd5_sleep_awake);
    g_test_add_func("/sd/sd_card/isolation", test_sd_card_isolation);

    return g_test_run();
}
