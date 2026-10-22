/*
 * rosemary_input.c — MediaTek MT6785 Pure Input Subsystem (v9)
 *
 * Implements:
 * 1. Buttons: Volume Down, Volume Up, and Power:
 *    - Volume Down: AP KPD (@ 0x10010000) KP_MEM1 bit 0 -> sweet_hid_key(2, down) [VERIFIED WORKING!]
 *    - Power:       PMIC MT6359 TOPSTATUS (0x2a) bit 1 (active low) + KPD KP_MEM1 bit 8 -> sweet_hid_key(0, down)
 *    - Volume Up:   PMIC MT6359 TOPSTATUS (0x2a) bit 2 (active low) + KPD KP_MEM2 bits -> sweet_hid_key(1, down)
 *    - MT6359 PMIC accessed via PWRAP (@ 0x1000d000) WACS2 channel (0x04/0x9C/0xA0/0xC20/0xC24/0xC28).
 *    - State-transition tracking: reports both down and up events immediately.
 *
 * 2. Touch Screen Hardware Initialization (MT6785 / Redmi Note 10S):
 *    - INFRACFG_AO (@ 0x10001000): un-gates all I2C clocks (0x88 = 0x0001ffff).
 *    - GPIO (@ 0x10005000):
 *      - Configures GPIO 2 (Touch Reset) as OUTPUT.
 *      - Configures GPIO 1 (Touch IRQ) as INPUT.
 *      - Toggles hardware reset (LOW 25ms -> HIGH 100ms) like focaltech_core.c.
 *    - MT6360 SubPMIC (@ I2C5 0x11016000):
 *      - Powers ON LDO2 (VTP touch power, 2.8V) at slave 0x64 (MT6360_LDO_SLAVEID) & 0x34.
 *      - Writes 0x0211 = 0x40 (enable), 0x0215 = 0x90 (2.8V), 0x0211 = 0x44 (forced ON).
 *    - I2C0 (@ 0x11007000):
 *      - Sets timing and clock divider (clock-div = 5, timing = 0x0114 for 400kHz).
 *      - Polls FocalTech FT5452 (@ 0x38) via Repeated Start + 2-step write/read.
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
#define MT6360_LDO_SLAVE_ADDR     0x64
#define MT6360_PMU_SLAVE_ADDR     0x34

/* Helper: Read MT6359 PMIC register via PWRAP WACS2 */
static int pwrap_read_reg(volatile uint32_t *pwrap, uint32_t adr, uint32_t *out_val)
{
    if (!pwrap) return 0;

    /* 1. Clear valid bit if FSM is sitting in WFVLDCLR (state 6) */
    uint32_t rdata = pwrap[0xC24 / 4];
    if (((rdata >> 16) & 7) == 6) {
        pwrap[0xC28 / 4] = 1;
    }

    /* 2. Wait for FSM to be IDLE (state 0) */
    int idle = 0;
    for (int i = 0; i < 400; i++) {
        rdata = pwrap[0xC24 / 4];
        if (((rdata >> 16) & 7) == 0) {
            idle = 1;
            break;
        }
    }
    if (!idle) {
        pwrap[0xC28 / 4] = 1;
        return 0;
    }

    /* 3. Send read command for register adr (16-bit word address: (adr >> 1) << 16) */
    pwrap[0xC20 / 4] = ((adr >> 1) << 16);

    /* 4. Wait for FSM to reach WFVLDCLR (state 6) */
    int valid = 0;
    for (int i = 0; i < 400; i++) {
        rdata = pwrap[0xC24 / 4];
        if (((rdata >> 16) & 7) == 6) {
            valid = 1;
            break;
        }
    }

    if (valid) {
        *out_val = rdata & 0xffff;
        pwrap[0xC28 / 4] = 1; /* acknowledge and clear valid */
        return 1;
    }

    /* Fallback: try byte-aligned address (adr << 16) */
    pwrap[0xC28 / 4] = 1;
    for (int i = 0; i < 200; i++) {
        if (((pwrap[0xC24 / 4] >> 16) & 7) == 0) break;
    }
    pwrap[0xC20 / 4] = (adr << 16);
    for (int i = 0; i < 400; i++) {
        rdata = pwrap[0xC24 / 4];
        if (((rdata >> 16) & 7) == 6) {
            *out_val = rdata & 0xffff;
            pwrap[0xC28 / 4] = 1;
            return 1;
        }
    }
    pwrap[0xC28 / 4] = 1;
    return 0;
}

/* Helper: Write 16-bit register to MT6360 on I2C5 */
static void mt6360_write_reg(volatile uint32_t *i2c5, uint8_t slave_addr, uint16_t reg, uint8_t val)
{
    if (!i2c5) return;
    i2c5[0x38 / 4] = 1;    /* FIFO clear */
    i2c5[0x0c / 4] = 0x1f; /* Clear status */
    i2c5[0x10 / 4] = 0;    /* Standard write */
    i2c5[0x04 / 4] = (slave_addr << 1);
    i2c5[0x14 / 4] = 3;    /* 3 bytes: reg_hi, reg_lo, data */
    i2c5[0x18 / 4] = 1;
    i2c5[0x00 / 4] = (reg >> 8) & 0xff;
    i2c5[0x00 / 4] = reg & 0xff;
    i2c5[0x00 / 4] = val;
    i2c5[0x24 / 4] = 1;    /* START */

    for (int w = 0; w < 1000; w++) {
        if (i2c5[0x0c / 4] & 3) break;
    }
    i2c5[0x0c / 4] = 0x1f;
}

/* Helper: FocalTech FT5452 touch read (Repeated Start + Standard fallback) */
static int fts_read_touch(volatile uint32_t *i2c0, uint8_t *out_buf, uint8_t start_reg, int len)
{
    if (!i2c0 || len < 6) return 0;

    /* Method 1: Hardware I2C_MASTER_WRRD (Repeated Start) */
    i2c0[0x38 / 4] = 1;    /* FIFO clear */
    i2c0[0x0c / 4] = 0x1f; /* Clear status */
    i2c0[0x10 / 4] = 0x32; /* CONTROL: DIR_CHANGE (0x10) | RS (0x02) | ACKERR_DET (0x20) */
    i2c0[0x04 / 4] = (FTS_SLAVE_ADDR << 1);
    i2c0[0x14 / 4] = 1u | ((uint32_t)len << 8); /* Write 1 byte (start_reg), read len bytes */
    i2c0[0x18 / 4] = 2;                         /* Transac len = 2 */
    i2c0[0x00 / 4] = start_reg;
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
    i2c0[0x00 / 4] = start_reg;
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

    /* 1. Un-gate all I2C & peripheral clocks in INFRACFG_AO */
    volatile uint32_t *infra = (volatile uint32_t *)p_ml_io_map(INFRACFG_AO_PHYS_BASE, 0x1000);
    if (infra) {
        infra[0x88 / 4] = 0x0001ffff; /* INFRA_PDN_CLR0: enable I2C & APB clocks */
    }

    /* 2. Map Keypad, PWRAP, and I2C controllers */
    volatile uint32_t *kpd   = (volatile uint32_t *)p_ml_io_map(KPD_PHYS_BASE, 0x1000);
    volatile uint32_t *pwrap = (volatile uint32_t *)p_ml_io_map(PWRAP_PHYS_BASE, 0x1000);
    volatile uint32_t *i2c0  = (volatile uint32_t *)p_ml_io_map(I2C0_PHYS_BASE, 0x1000);
    volatile uint32_t *i2c5  = (volatile uint32_t *)p_ml_io_map(I2C5_PHYS_BASE, 0x1000);

    /* Enable AP Keypad controller */
    if (kpd) {
        kpd[0x18 / 4] = 0x400; /* Debounce */
        kpd[0x24 / 4] |= 1;    /* KP_EN */
    }

    /* Enable PWRAP wrapper and WACS2 channel */
    if (pwrap) {
        pwrap[0x04 / 4] = 1; /* PWRAP_WRAP_EN */
        pwrap[0x9C / 4] = 1; /* PWRAP_WACS2_EN */
        pwrap[0xA0 / 4] = 1; /* PWRAP_INIT_DONE2 */
    }

    /* 3. Configure I2C controller clock dividers & timings (400kHz Fast Mode) */
    if (i2c0) {
        i2c0[0x48 / 4] = 4;      /* clock-div = 5 (reg = 4) */
        i2c0[0x20 / 4] = 0x0114; /* timing: sample=1, step=20 */
    }
    if (i2c5) {
        i2c5[0x48 / 4] = 4;
        i2c5[0x20 / 4] = 0x0114;
    }

    /* 4. Touch GPIO Configuration (GPIO @ 0x10005000) */
    volatile uint32_t *gpio = (volatile uint32_t *)p_ml_io_map(GPIO_PHYS_BASE, 0x1000);
    if (gpio) {
        /* Set GPIO 2 (Touch Reset) to GPIO mode (mode 0, bits 8..11 of MODE0 @ 0x300) */
        gpio[0x300 / 4] &= ~(0xFu << 8);
        /* Set GPIO 1 (Touch IRQ) to GPIO mode (mode 0, bits 4..7 of MODE0 @ 0x300) */
        gpio[0x300 / 4] &= ~(0xFu << 4);

        /* Set GPIO 2 direction to OUTPUT (bit 2 of DIR0 @ 0x000 = 1) */
        gpio[0x000 / 4] |= (1u << 2);
        /* Set GPIO 1 direction to INPUT (bit 1 of DIR0 @ 0x000 = 0) */
        gpio[0x000 / 4] &= ~(1u << 1);

        /* Pull Reset LOW */
        gpio[0x100 / 4] &= ~(1u << 2);
        p_IOSleep(25);
        /* Pull Reset HIGH (release reset) */
        gpio[0x100 / 4] |= (1u << 2);
        p_IOSleep(50);
    }

    /* 5. Power ON MT6360 LDO2 (VTP touch power, 2.8V) via I2C5 */
    if (i2c5) {
        /* Send to LDO slave address 0x64 (MT6360_LDO_SLAVEID) */
        mt6360_write_reg(i2c5, MT6360_LDO_SLAVE_ADDR, 0x0211, 0x40); /* Enable LDO2 */
        mt6360_write_reg(i2c5, MT6360_LDO_SLAVE_ADDR, 0x0215, 0x90); /* Voltage 2.8V */
        mt6360_write_reg(i2c5, MT6360_LDO_SLAVE_ADDR, 0x0211, 0x44); /* Force active */

        /* Fallback: also send to PMU slave address 0x34 */
        mt6360_write_reg(i2c5, MT6360_PMU_SLAVE_ADDR, 0x0211, 0x40);
        mt6360_write_reg(i2c5, MT6360_PMU_SLAVE_ADDR, 0x0215, 0x90);

        p_IOSleep(100); /* Allow touch power rail and firmware to boot */
    }

    int last_vdown_down = 0;
    int last_volup_down = 0;
    int last_pwr_down   = 0;

    int last_touch_down = 0;
    int last_touch_x = 540;
    int last_touch_y = 1200;
    int countdown_unlock = 150; /* 5s + 3s = 8s post-boot */

    while (1) {
        /* --- 1. Buttons: MediaTek Keypad (KPD) + PMIC MT6359 (PWRAP) --- */
        int cur_vdown_down = 0;
        int cur_volup_down = 0;
        int cur_power_down = 0;

        /* A) Check KPD controller (@ 0x10010000) */
        if (kpd) {
            uint32_t cur_m1 = kpd[0x04 / 4] & 0xffff; /* KP_MEM1 */
            uint32_t cur_m2 = kpd[0x08 / 4] & 0xffff; /* KP_MEM2 */

            /* Volume Down: bit 0 of KP_MEM1 [CONFIRMED WORKING] */
            if (!(cur_m1 & (1u << 0))) cur_vdown_down = 1;

            /* Power from KPD matrix: bit 8 of KP_MEM1 */
            if (!(cur_m1 & (1u << 8))) cur_power_down = 1;

            /* Volume Up from KPD matrix: bit 1 of KP_MEM2 or bit 0, 2, or MEM1 bit 1 */
            if (!(cur_m2 & (1u << 1)) || !(cur_m2 & (1u << 0)) ||
                !(cur_m2 & (1u << 2)) || !(cur_m1 & (1u << 1))) {
                cur_volup_down = 1;
            }
        }

        /* B) Check MT6359 PMIC via PWRAP (@ 0x1000d000) */
        if (pwrap) {
            uint32_t topstatus = 0;
            if (pwrap_read_reg(pwrap, 0x2a, &topstatus)) {
                /* In MT6359_TOPSTATUS (0x2a):
                 * Bit 1 (0x02) = Power key (active-low: 0 = pressed)
                 * Bit 2 (0x04) = Home / Volume Up key (active-low: 0 = pressed)
                 */
                if (!(topstatus & (1u << 1))) cur_power_down = 1;
                if (!(topstatus & (1u << 2))) cur_volup_down = 1;
            }
        }

        /* Dispatch Volume Down changes (key 2) */
        if (cur_vdown_down != last_vdown_down) {
            p_sweet_hid_key(2, cur_vdown_down);
            last_vdown_down = cur_vdown_down;
        }

        /* Dispatch Volume Up changes (key 1) */
        if (cur_volup_down != last_volup_down) {
            p_sweet_hid_key(1, cur_volup_down);
            last_volup_down = cur_volup_down;
        }

        /* Dispatch Power button changes (key 0) */
        if (cur_power_down != last_pwr_down) {
            p_sweet_hid_key(0, cur_power_down);
            last_pwr_down = cur_power_down;
        }

        /* --- 2. Poll Touch Controllers on I2C0 --- */
        if (i2c0) {
            int touch_handled = 0;
            uint8_t d[8];

            /* A1) Primary: FocalTech FT5452 (@ 0x38), starting from register 0x00 */
            if (fts_read_touch(i2c0, d, 0x00, 8)) {
                int count = d[2] & 0x0f;
                if (count > 0 && count <= 10) {
                    uint16_t tx = ((d[3] & 0x0f) << 8) | d[4];
                    uint16_t ty = ((d[5] & 0x0f) << 8) | d[6];
                    int event = (d[3] >> 6) & 3;
                    int down = (event == 0 || event == 2);
                    if (tx < 1080 && ty < 2400) {
                        p_sweet_hid_touch(0, down, (int)tx, (int)ty);
                        last_touch_down = down;
                        last_touch_x = (int)tx;
                        last_touch_y = (int)ty;
                        touch_handled = 1;
                    }
                } else if (last_touch_down && count == 0) {
                    p_sweet_hid_touch(0, 0, last_touch_x, last_touch_y);
                    last_touch_down = 0;
                    touch_handled = 1;
                }
            }

            /* A2) Fallback: FocalTech FT5452 (@ 0x38), starting from register 0x02 */
            if (!touch_handled && fts_read_touch(i2c0, d, 0x02, 7)) {
                int count = d[0] & 0x0f;
                if (count > 0 && count <= 10) {
                    uint16_t tx = ((d[1] & 0x0f) << 8) | d[2];
                    uint16_t ty = ((d[3] & 0x0f) << 8) | d[4];
                    int event = (d[1] >> 6) & 3;
                    int down = (event == 0 || event == 2);
                    if (tx < 1080 && ty < 2400) {
                        p_sweet_hid_touch(0, down, (int)tx, (int)ty);
                        last_touch_down = down;
                        last_touch_x = (int)tx;
                        last_touch_y = (int)ty;
                        touch_handled = 1;
                    }
                } else if (last_touch_down && count == 0) {
                    p_sweet_hid_touch(0, 0, last_touch_x, last_touch_y);
                    last_touch_down = 0;
                    touch_handled = 1;
                }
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
                        if (gx < 1080 && gy < 2400) {
                            p_sweet_hid_touch(0, 1, (int)gx, (int)gy);
                            last_touch_down = 1;
                            last_touch_x = (int)gx;
                            last_touch_y = (int)gy;
                        }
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
