/*
 * rosemary_input.c — MediaTek MT6785 Pure Input Subsystem (v8)
 *
 * Implements:
 * 1. Volume Down, Volume Up, and Power Buttons (KPD @ 0x10010000):
 *    - Volume Down: KP_MEM1 bit 0 -> sweet_hid_key(2, down) [VERIFIED WORKING!]
 *    - Power:       KP_MEM1 bit 8 -> sweet_hid_key(0, down) [kpd-hw-pwrkey = 0x08]
 *    - Volume Up:   KP_MEM2 bit 1 -> sweet_hid_key(1, down) [kpd-hw-rstkey = 0x11 = 17]
 *    - Uses baseline differential XOR change detection so resting state is ignored.
 *    - Pure button events: NO unlock gestures tied to any key!
 *
 * 2. Touch Screen Hardware Initialization (MT6785 / Redmi Note 10S):
 *    - INFRACFG_AO (@ 0x10001000): un-gates I2C0 & I2C5 clocks.
 *    - GPIO (@ 0x10005000):
 *      - Configures GPIO 2 (Touch Reset) as OUTPUT.
 *      - Toggles hardware reset (LOW 20ms -> HIGH 100ms) like focaltech_core.c.
 *    - MT6360 SubPMIC (@ I2C5 0x11016000, addr 0x34):
 *      - Powers ON LDO2 (VTP touch power, 2.8V) at reg 0x0211 bit 0x40.
 *    - I2C0 (@ 0x11007000):
 *      - Sets timing and clock divider (clock-div = 5, timing = 0x0114 for 400kHz).
 *      - Polls FocalTech FT5452 (@ 0x38) via Repeated Start + Standard fallback.
 *      - Fallback: Goodix GT9885 (@ 0x5d).
 *
 * 3. One-Shot Lock Screen Unlock:
 *    - Fires once at 8s post-boot to transition CoverSheet to Home Screen.
 */

typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;

typedef void *(*ml_io_map_fn)(uint64_t phys_addr, uint64_t size);
typedef void (*sweet_hid_key_fn)(int key, int down);
typedef void (*sweet_hid_touch_fn)(int finger, int down, int x, int y);
typedef void (*IOSleep_fn)(unsigned int ms);
typedef int (*kernel_thread_start_fn)(void (*func)(void *, int), void *arg, void **thread);
typedef void (*thread_deallocate_fn)(void *thread);

#define ML_IO_MAP_ADDR            0xfffffe0007490300UL
#define SWEET_HID_KEY_ADDR        0xfffffe0007a6d06cUL
#define SWEET_HID_TOUCH_ADDR      0xfffffe0007a6d158UL
#define IOSLEEP_ADDR              0xfffffe00079aaed4UL
#define KERNEL_THREAD_START_ADDR  0xfffffe00073794d0UL
#define THREAD_DEALLOCATE_ADDR    0xfffffe0007377824UL

#define INFRACFG_AO_PHYS_BASE     0x10001000UL
#define GPIO_PHYS_BASE            0x10005000UL
#define KPD_PHYS_BASE             0x10010000UL
#define PWRAP_PHYS_BASE           0x1000d000UL
#define I2C0_PHYS_BASE            0x11007000UL
#define I2C5_PHYS_BASE            0x11016000UL

#define FTS_SLAVE_ADDR            0x38
#define GOODIX_SLAVE_ADDR         0x5d
#define MT6360_SLAVE_ADDR         0x34

/* Helper: FocalTech FT5452 touch read (Repeated Start + Standard fallback) */
static int fts_read_touch(volatile uint32_t *i2c0, uint8_t *out_buf, int len)
{
    if (!i2c0 || len < 7) return 0;

    /* Method 1: Hardware I2C_MASTER_WRRD (Repeated Start) */
    i2c0[0x38 / 4] = 1;    /* FIFO clear */
    i2c0[0x0c / 4] = 0x1f; /* Clear status */
    i2c0[0x10 / 4] = 0x32; /* CONTROL: DIR_CHANGE (0x10) | RS (0x02) | ACKERR_DET (0x20) */
    i2c0[0x04 / 4] = (FTS_SLAVE_ADDR << 1);
    i2c0[0x14 / 4] = 1u | ((uint32_t)len << 8); /* Write 1 byte (reg 0x02), read len bytes */
    i2c0[0x18 / 4] = 2;                         /* Transac len = 2 */
    i2c0[0x00 / 4] = 0x02;                      /* Register 0x02 (TD_STATUS) */
    i2c0[0x24 / 4] = 1;                         /* START */

    int ok = 0;
    for (int w = 0; w < 2000; w++) {
        uint32_t st = i2c0[0x0c / 4];
        if (st & 1) { ok = 1; break; } /* TRANSAC_COMP */
        if (st & 2) { break; }         /* ACKERR */
    }
    i2c0[0x0c / 4] = 0x1f;

    if (ok) {
        for (int k = 0; k < len; k++) {
            out_buf[k] = (uint8_t)(i2c0[0x00 / 4] & 0xff);
        }
        return 1;
    }

    /* Method 2: Standard 2-Step Write then Read */
    i2c0[0x38 / 4] = 1;
    i2c0[0x0c / 4] = 0x1f;
    i2c0[0x10 / 4] = 0x20; /* ACKERR_DET */
    i2c0[0x04 / 4] = (FTS_SLAVE_ADDR << 1);
    i2c0[0x14 / 4] = 1;
    i2c0[0x18 / 4] = 1;
    i2c0[0x00 / 4] = 0x02;
    i2c0[0x24 / 4] = 1;
    for (int w = 0; w < 1000; w++) {
        if (i2c0[0x0c / 4] & 3) break;
    }
    if (i2c0[0x0c / 4] & 2) {
        i2c0[0x0c / 4] = 0x1f;
        return 0; /* Device NACKed */
    }
    i2c0[0x0c / 4] = 0x1f;

    i2c0[0x38 / 4] = 1;
    i2c0[0x10 / 4] = 0x20;
    i2c0[0x04 / 4] = (FTS_SLAVE_ADDR << 1) | 1;
    i2c0[0x14 / 4] = len;
    i2c0[0x18 / 4] = 1;
    i2c0[0x24 / 4] = 1;
    for (int w = 0; w < 1000; w++) {
        uint32_t st = i2c0[0x0c / 4];
        if (st & 1) { ok = 1; break; }
        if (st & 2) { break; }
    }
    i2c0[0x0c / 4] = 0x1f;

    if (ok) {
        for (int k = 0; k < len; k++) {
            out_buf[k] = (uint8_t)(i2c0[0x00 / 4] & 0xff);
        }
        return 1;
    }

    return 0;
}

static void do_initial_unlock(sweet_hid_touch_fn p_touch, sweet_hid_key_fn p_key, IOSleep_fn p_sleep)
{
    /* Send Home/Menu key event */
    p_key(3, 1);
    p_sleep(60);
    p_key(3, 0);
    p_sleep(60);

    /* Wake tap */
    p_touch(0, 1, 540, 1200);
    p_sleep(40);
    p_touch(0, 0, 540, 1200);
    p_sleep(80);

    /* Smooth swipe up from bottom grabber */
    p_touch(0, 1, 540, 2380);
    p_sleep(40);
    p_touch(0, 1, 540, 2150);
    p_sleep(16);
    p_touch(0, 1, 540, 1800);
    p_sleep(16);
    p_touch(0, 1, 540, 1400);
    p_sleep(16);
    p_touch(0, 1, 540, 1000);
    p_sleep(16);
    p_touch(0, 1, 540, 600);
    p_sleep(16);
    p_touch(0, 1, 540, 250);
    p_sleep(16);
    p_touch(0, 0, 540, 250);
}

static void input_thread(void *arg, int result)
{
    (void)arg;
    (void)result;

    ml_io_map_fn        p_ml_io_map       = (ml_io_map_fn)ML_IO_MAP_ADDR;
    sweet_hid_key_fn    p_sweet_hid_key   = (sweet_hid_key_fn)SWEET_HID_KEY_ADDR;
    sweet_hid_touch_fn  p_sweet_hid_touch = (sweet_hid_touch_fn)SWEET_HID_TOUCH_ADDR;
    IOSleep_fn          p_IOSleep         = (IOSleep_fn)IOSLEEP_ADDR;

    /* Wait 5s for backboardd & IOHIDEventServiceUserClient to open services */
    p_IOSleep(5000);

    /* 1. Un-gate I2C0 & I2C5 clocks in INFRACFG_AO */
    volatile uint32_t *infra = (volatile uint32_t *)p_ml_io_map(INFRACFG_AO_PHYS_BASE, 0x1000);
    if (infra) {
        infra[0x88 / 4] = (1u << 11); /* INFRA_PDN_CLR0: enable I2C clocks */
    }

    /* 2. Map Keypad and I2C controllers */
    volatile uint32_t *kpd  = (volatile uint32_t *)p_ml_io_map(KPD_PHYS_BASE, 0x1000);
    volatile uint32_t *i2c0 = (volatile uint32_t *)p_ml_io_map(I2C0_PHYS_BASE, 0x1000);
    volatile uint32_t *i2c5 = (volatile uint32_t *)p_ml_io_map(I2C5_PHYS_BASE, 0x1000);

    if (kpd) {
        kpd[0x18 / 4] = 0x400; /* Debounce */
        kpd[0x24 / 4] |= 1;    /* KP_EN */
    }

    /* 3. Configure I2C controller clock dividers & timings */
    if (i2c0) {
        i2c0[0x48 / 4] = 4;      /* clock-div = 5 (reg = 4) */
        i2c0[0x20 / 4] = 0x0114; /* timing: sample=1, step=20 */
    }
    if (i2c5) {
        i2c5[0x48 / 4] = 4;
        i2c5[0x20 / 4] = 0x0114;
    }

    /* 4. Touch Reset GPIO (GPIO 2 via GPIO controller @ 0x10005000) */
    volatile uint32_t *gpio = (volatile uint32_t *)p_ml_io_map(GPIO_PHYS_BASE, 0x1000);
    if (gpio) {
        /* Set GPIO 2 to GPIO mode (mode 0, bits 8..11 of MODE0 @ 0x300) */
        gpio[0x300 / 4] &= ~(0xFu << 8);
        /* Set GPIO 2 direction to OUTPUT (bit 2 of DIR0 @ 0x000) */
        gpio[0x000 / 4] |= (1u << 2);
        /* Pull Reset LOW */
        gpio[0x100 / 4] &= ~(1u << 2);
        p_IOSleep(20);
        /* Pull Reset HIGH (release reset) */
        gpio[0x100 / 4] |= (1u << 2);
        p_IOSleep(50);
    }

    /* 5. Turn on MT6360 LDO2 (VTP touch power, 2.8V) via I2C5 */
    if (i2c5) {
        /* Enable LDO2: reg 0x0211 bit 0x40 */
        i2c5[0x38 / 4] = 1;    /* FIFO clear */
        i2c5[0x0c / 4] = 0x1f; /* Clear status */
        i2c5[0x10 / 4] = 0;    /* Standard write */
        i2c5[0x04 / 4] = (MT6360_SLAVE_ADDR << 1);
        i2c5[0x14 / 4] = 3;    /* 3 bytes: reg_hi, reg_lo, data */
        i2c5[0x18 / 4] = 1;
        i2c5[0x00 / 4] = 0x02; /* Reg 0x0211 */
        i2c5[0x00 / 4] = 0x11;
        i2c5[0x00 / 4] = 0x40; /* Bit 6 = LDO2 enable */
        i2c5[0x24 / 4] = 1;    /* START */

        for (int w = 0; w < 1000; w++) {
            if (i2c5[0x0c / 4] & 3) break;
        }
        i2c5[0x0c / 4] = 0x1f;

        /* Set voltage to 2.8V: reg 0x0215 = 0x90 */
        i2c5[0x38 / 4] = 1;
        i2c5[0x10 / 4] = 0;
        i2c5[0x04 / 4] = (MT6360_SLAVE_ADDR << 1);
        i2c5[0x14 / 4] = 3;
        i2c5[0x18 / 4] = 1;
        i2c5[0x00 / 4] = 0x02;
        i2c5[0x00 / 4] = 0x15;
        i2c5[0x00 / 4] = 0x90;
        i2c5[0x24 / 4] = 1;

        for (int w = 0; w < 1000; w++) {
            if (i2c5[0x0c / 4] & 3) break;
        }
        i2c5[0x0c / 4] = 0x1f;

        p_IOSleep(100); /* Allow touch power rail and firmware to boot */
    }

    uint32_t last_m1 = 0xffffffff;
    uint32_t last_m2 = 0xffffffff;
    int initial_read_done = 0;

    int last_touch_down = 0;
    int last_touch_x = 540;
    int last_touch_y = 1200;
    int countdown_unlock = 150; /* 5s + 3s = 8s post-boot */

    while (1) {
        /* --- 1. Poll MediaTek Keypad (KPD @ 0x10010000) --- */
        if (kpd) {
            uint32_t cur_m1 = kpd[0x04 / 4] & 0xffff; /* KP_MEM1 */
            uint32_t cur_m2 = kpd[0x08 / 4] & 0xffff; /* KP_MEM2 */

            if (!initial_read_done) {
                last_m1 = cur_m1;
                last_m2 = cur_m2;
                initial_read_done = 1;
            } else {
                uint32_t diff1 = cur_m1 ^ last_m1;
                uint32_t diff2 = cur_m2 ^ last_m2;

                /* Volume Down: bit 0 of KP_MEM1 [VERIFIED WORKING!] */
                if (diff1 & (1u << 0)) {
                    int down = !(cur_m1 & (1u << 0));
                    p_sweet_hid_key(2, down); /* key 2 = Volume Down */
                }

                /* Power: bit 8 of KP_MEM1 [dtbo: kpd-hw-pwrkey = 0x08] */
                if (diff1 & (1u << 8)) {
                    int down = !(cur_m1 & (1u << 8));
                    p_sweet_hid_key(0, down); /* key 0 = Power */
                }

                /* Volume Up: bit 1 of KP_MEM2 [dtbo: kpd-hw-rstkey = 0x11 = 17] */
                if (diff2 & (1u << 1)) {
                    int down = !(cur_m2 & (1u << 1));
                    p_sweet_hid_key(1, down); /* key 1 = Volume Up */
                } else if (diff2 & (1u << 0)) {
                    int down = !(cur_m2 & (1u << 0));
                    p_sweet_hid_key(1, down);
                } else if (diff2 & (1u << 2)) {
                    int down = !(cur_m2 & (1u << 2));
                    p_sweet_hid_key(1, down);
                } else if (diff1 & (1u << 1)) {
                    int down = !(cur_m1 & (1u << 1));
                    p_sweet_hid_key(1, down);
                }

                last_m1 = cur_m1;
                last_m2 = cur_m2;
            }
        }

        /* --- 2. Poll Touch Controllers on I2C0 --- */
        if (i2c0) {
            int touch_handled = 0;

            /* A) Primary: FocalTech FT5452 (@ 0x38) */
            uint8_t d[7];
            if (fts_read_touch(i2c0, d, 7)) {
                int count = d[0] & 0x0f;
                if (count > 0 && count <= 10) {
                    uint16_t tx = ((d[1] & 0x0f) << 8) | d[2];
                    uint16_t ty = ((d[3] & 0x0f) << 8) | d[4];
                    int event = (d[1] >> 6) & 3;
                    int down = (event == 0 || event == 2);
                    p_sweet_hid_touch(0, down, (int)tx, (int)ty);
                    last_touch_down = down;
                    last_touch_x = (int)tx;
                    last_touch_y = (int)ty;
                } else if (last_touch_down) {
                    p_sweet_hid_touch(0, 0, last_touch_x, last_touch_y);
                    last_touch_down = 0;
                }
                touch_handled = 1;
            }

            /* B) Secondary: Goodix GT9885 (@ 0x5d) */
            if (!touch_handled) {
                i2c0[0x38 / 4] = 1;
                i2c0[0x0c / 4] = 0x1f;
                i2c0[0x10 / 4] = 0x32;
                i2c0[0x04 / 4] = (GOODIX_SLAVE_ADDR << 1);
                i2c0[0x14 / 4] = 2u | (8u << 8); /* Write 2 bytes (0x814E), read 8 bytes */
                i2c0[0x18 / 4] = 2;
                i2c0[0x00 / 4] = 0x81;
                i2c0[0x00 / 4] = 0x4e;
                i2c0[0x24 / 4] = 1;

                int gtx_ok = 0;
                for (int w = 0; w < 2000; w++) {
                    uint32_t st = i2c0[0x0c / 4];
                    if (st & 1) { gtx_ok = 1; break; }
                    if (st & 2) { break; }
                }
                i2c0[0x0c / 4] = 0x1f;

                if (gtx_ok) {
                    uint8_t gd[8];
                    for (int k = 0; k < 8; k++) {
                        gd[k] = (uint8_t)(i2c0[0x00 / 4] & 0xff);
                    }
                    int status = gd[0];
                    int count = status & 0x0f;
                    int down = (status & 0x80) && (count > 0);
                    if (down) {
                        uint16_t gx = gd[2] | (gd[3] << 8);
                        uint16_t gy = gd[4] | (gd[5] << 8);
                        p_sweet_hid_touch(0, 1, (int)gx, (int)gy);
                        last_touch_down = 1;
                        last_touch_x = (int)gx;
                        last_touch_y = (int)gy;
                    } else if (last_touch_down) {
                        p_sweet_hid_touch(0, 0, last_touch_x, last_touch_y);
                        last_touch_down = 0;
                    }

                    /* Clear Goodix buffer status by writing 0 to 0x814E */
                    i2c0[0x38 / 4] = 1;
                    i2c0[0x10 / 4] = 0;
                    i2c0[0x04 / 4] = (GOODIX_SLAVE_ADDR << 1);
                    i2c0[0x14 / 4] = 3;
                    i2c0[0x18 / 4] = 1;
                    i2c0[0x00 / 4] = 0x81;
                    i2c0[0x00 / 4] = 0x4e;
                    i2c0[0x00 / 4] = 0x00;
                    i2c0[0x24 / 4] = 1;
                    for (int w = 0; w < 1000; w++) {
                        if (i2c0[0x0c / 4] & 3) break;
                    }
                    i2c0[0x0c / 4] = 0x1f;
                }
            }
        }

        /* --- 3. Automatic Unlock Swipe on Initial Boot (once only!) --- */
        if (countdown_unlock > 0) {
            countdown_unlock--;
            if (countdown_unlock == 0) {
                do_initial_unlock(p_sweet_hid_touch, p_sweet_hid_key, p_IOSleep);
            }
        }

        p_IOSleep(20); /* 50 Hz poll interval */
    }
}

/* Entry point replacing sweet_keys_init() */
void rosemary_input_init(void)
{
    kernel_thread_start_fn p_kernel_thread_start = (kernel_thread_start_fn)KERNEL_THREAD_START_ADDR;
    thread_deallocate_fn   p_thread_deallocate   = (thread_deallocate_fn)THREAD_DEALLOCATE_ADDR;

    void *th = 0;
    int kr = p_kernel_thread_start(input_thread, 0, &th);
    if (kr == 0 && th) {
        p_thread_deallocate(th);
    }
}
