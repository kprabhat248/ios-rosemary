/*
 * rosemary_input.c — MediaTek MT6785 input subsystem (Redmi Note 10S)
 *
 * Hardware (all facts from the live device tree + the vendor kernel):
 *
 *  Buttons
 *    Volume Down : AP keypad (KPD @ 0x10010000), key 0 -> KP_MEM1 bit 0,
 *                  active low.  kpd-hw-init-map[0] = KEY_VOLUMEDOWN.
 *    Power       : MT6359 PMIC PWRKEY, TOPSTATUS (0x2a) bit 1, active low.
 *    Volume Up   : MT6359 PMIC HOMEKEY, TOPSTATUS (0x2a) bit 3, active low.
 *    (MT6359 PMIC registers are reached through PWRAP WACS2 @ 0x1000d000.)
 *
 *  Touch
 *    FocalTech FT5452 on I2C0 (0x11007000) at 7-bit address 0x38.
 *    VTP power is MT6360 LDO2 on I2C5 (0x11016000), 8-bit register space,
 *    CRC8 (poly 0x07, MSB first): voltage reg 0x15 = 0x8a (2.8 V),
 *    enable reg 0x11 = 0x40 (normal mode).  Slave address 0x64.
 *    Reset GPIO 2 (active low), IRQ GPIO 1 on MT6785.
 *
 *  I2C
 *    MTK v1 register layout; byte FIFO at 0x00, 16-bit config registers.
 *    I2C0 is open-drain, I2C5 is push-pull (live DT).  The I2C gate bits are
 *    INFRA0 set 0x80 bit 11 (I2C0) and INFRA2 set 0xa4 bits 18/19/20 (I2C5).
 *
 * This blob is injected over _sweet_keys_init in read-only __TEXT_EXEC, so it
 * keeps no writable static state: everything lives in input_thread's frame.
 */

typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;

#define INFRACFG_AO_PHYS_BASE     0x10001000UL
#define GPIO_PHYS_BASE            0x10005000UL
#define KPD_PHYS_BASE             0x10010000UL
#define PWRAP_PHYS_BASE           0x1000d000UL
#define I2C0_PHYS_BASE            0x11007000UL
#define I2C5_PHYS_BASE            0x11016000UL
#define IOCFG_RT_PHYS_BASE        0x11ea0000UL   /* pins 45..52 etc. */
#define IOCFG_LT_PHYS_BASE        0x11f20000UL   /* pins 0..9, 28..29 etc. */

#define FTS_SLAVE_ADDR            0x38
#define MT6360_LDO_SLAVE_ADDR     0x64

#define MT6360_LDO2_EN_CTRL2      0x11
#define MT6360_LDO2_CTRL3         0x15
#define MT6360_LDO2_ENABLE        0x40
#define MT6360_LDO2_2800MV        0x8a

/* ------------------------------------------------------------------ */
/* Direct assembly kernel invokers (same addresses as the rest of the  */
/* rosemary patches; they avoid any dependence on compiler ABI state). */
/* ------------------------------------------------------------------ */

static inline void sys_IOSleep(unsigned int ms)
{
    register uint64_t x0 __asm__("x0") = (uint64_t)ms;
    __asm__ volatile (
        "movz x8, #0xaed4\n"
        "movk x8, #0x079a, lsl #16\n"
        "movk x8, #0xfe00, lsl #32\n"
        "movk x8, #0xffff, lsl #48\n"
        "blr x8\n"
        : "+r"(x0)
        :
        : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
          "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory"
    );
}

static inline void sys_sweet_hid_key(int key, int down)
{
    register uint64_t x0 __asm__("x0") = (uint64_t)key;
    register uint64_t x1 __asm__("x1") = (uint64_t)down;
    __asm__ volatile (
        "movz x8, #0xd06c\n"
        "movk x8, #0x07a6, lsl #16\n"
        "movk x8, #0xfe00, lsl #32\n"
        "movk x8, #0xffff, lsl #48\n"
        "blr x8\n"
        : "+r"(x0), "+r"(x1)
        :
        : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
          "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory"
    );
}

static inline void sys_sweet_hid_touch(int finger, int down, int x, int y)
{
    register uint64_t x0 __asm__("x0") = (uint64_t)finger;
    register uint64_t x1 __asm__("x1") = (uint64_t)down;
    register uint64_t x2 __asm__("x2") = (uint64_t)x;
    register uint64_t x3 __asm__("x3") = (uint64_t)y;
    __asm__ volatile (
        "movz x8, #0xd158\n"
        "movk x8, #0x07a6, lsl #16\n"
        "movk x8, #0xfe00, lsl #32\n"
        "movk x8, #0xffff, lsl #48\n"
        "blr x8\n"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "x4", "x5", "x6", "x7", "x8", "x9", "x10",
          "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory"
    );
}

static inline void *sys_ml_io_map(uint64_t phys_addr, uint64_t size)
{
    register uint64_t x0 __asm__("x0") = phys_addr;
    register uint64_t x1 __asm__("x1") = size;
    __asm__ volatile (
        "movz x8, #0x0300\n"
        "movk x8, #0x0749, lsl #16\n"
        "movk x8, #0xfe00, lsl #32\n"
        "movk x8, #0xffff, lsl #48\n"
        "blr x8\n"
        : "+r"(x0), "+r"(x1)
        :
        : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
          "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory"
    );
    return (void *)x0;
}

/* ------------------------------------------------------------------ */
/* MMIO accessors                                                     */
/* ------------------------------------------------------------------ */

static inline uint8_t mmio_rd8(volatile char *base, uint32_t off)
{
    return *(volatile uint8_t *)(base + off);
}

static inline void mmio_wr8(volatile char *base, uint32_t off, uint8_t val)
{
    *(volatile uint8_t *)(base + off) = val;
}

static inline uint16_t mmio_rd16(volatile char *base, uint32_t off)
{
    return *(volatile uint16_t *)(base + off);
}

static inline void mmio_wr16(volatile char *base, uint32_t off, uint16_t val)
{
    *(volatile uint16_t *)(base + off) = val;
}

static inline uint32_t mmio_rd32(volatile char *base, uint32_t off)
{
    return *(volatile uint32_t *)(base + off);
}

static inline void mmio_wr32(volatile char *base, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(base + off) = val;
}

/* Short busy wait; MTK's controller needs a few cycles after soft reset. */
static void i2c_wait_cycles(void)
{
    volatile int i;
    for (i = 0; i < 1000; i++)
        __asm__ volatile ("nop");
}

/* ------------------------------------------------------------------ */
/* MT6360 LDO CRC8 (MSB-first, polynomial 0x07, init 0)               */
/* ------------------------------------------------------------------ */

static uint8_t mt6360_crc8(const uint8_t *p, int n)
{
    uint8_t crc = 0;
    int i, b;

    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8; b++)
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07)
                               : (uint8_t)(crc << 1);
    }
    return crc;
}

/* ------------------------------------------------------------------ */
/* MTK I2C (v1 registers, FIFO mode)                                  */
/* ------------------------------------------------------------------ */

#define I2C_REG_DATA          0x00
#define I2C_REG_SLAVE_ADDR    0x04
#define I2C_REG_INTR_MASK     0x08
#define I2C_REG_INTR_STAT     0x0c
#define I2C_REG_CONTROL       0x10
#define I2C_REG_TRANSFER_LEN  0x14
#define I2C_REG_TRANSAC_LEN   0x18
#define I2C_REG_DELAY_LEN     0x1c
#define I2C_REG_TIMING        0x20
#define I2C_REG_START         0x24
#define I2C_REG_EXT_CONF      0x28
#define I2C_REG_FIFO_ADDR_CLR 0x38
#define I2C_REG_IO_CONFIG     0x40
#define I2C_REG_HS            0x48
#define I2C_REG_SOFTRESET     0x50
#define I2C_REG_DCM_EN        0x54
#define I2C_REG_AUX_LEN       0x6c
#define I2C_REG_CLOCK_DIV     0x70

#define I2C_CONTROL_RS        0x0002
#define I2C_CONTROL_CLK_EXT   0x0008
#define I2C_CONTROL_DIR_CHG   0x0010
#define I2C_CONTROL_ACKERR    0x0020

#define I2C_INTR_COMPLETE     0x0001
#define I2C_INTR_ERRORS       0x0126  /* ACKERR | NACK | TIMEOUT | BUS_ERR */
#define I2C_INTR_ALL          0xffff

/*
 * One master transfer.  wbuf/wlen is the write phase, rbuf/rlen the read
 * phase; combined != 0 makes it a repeated-start write-then-read, exactly
 * like the vendor driver's I2C_MASTER_WRRD (needed for the MT6360's SMBus
 * register reads).
 *
 * Transfer lengths, not including the address byte:
 *   write only : wlen
 *   read only  : rlen (slave address gets the read bit)
 *   combined   : wlen + repeated start + rlen
 */
static int i2c_transfer(volatile char *b, uint8_t addr,
                        const uint8_t *wbuf, int wlen,
                        uint8_t *rbuf, int rlen, int combined,
                        int push_pull)
{
    uint16_t ctrl, saddr, st;
    int i, ok = 0;

    if (!b || wlen < 0 || rlen < 0)
        return 0;

    mmio_wr16(b, I2C_REG_INTR_STAT, I2C_INTR_ALL);
    mmio_wr16(b, I2C_REG_FIFO_ADDR_CLR, 1);
    mmio_wr16(b, I2C_REG_DELAY_LEN, 0x000a);
    mmio_wr16(b, I2C_REG_EXT_CONF, 0x1800);   /* FS start condition */
    mmio_wr16(b, I2C_REG_IO_CONFIG, push_pull ? 0x0000 : 0x0003);

    ctrl = I2C_CONTROL_ACKERR | I2C_CONTROL_CLK_EXT;
    if (combined)
        ctrl |= I2C_CONTROL_RS | I2C_CONTROL_DIR_CHG;
    mmio_wr16(b, I2C_REG_CONTROL, ctrl);

    saddr = (uint16_t)(addr << 1);
    if (rbuf && !wbuf)
        saddr |= 1;
    mmio_wr16(b, I2C_REG_SLAVE_ADDR, saddr);

    if (combined) {
        mmio_wr16(b, I2C_REG_TRANSFER_LEN, (uint16_t)wlen);
        mmio_wr16(b, I2C_REG_AUX_LEN, (uint16_t)rlen);
        mmio_wr16(b, I2C_REG_TRANSAC_LEN, 2);
    } else if (rbuf) {
        mmio_wr16(b, I2C_REG_TRANSFER_LEN, (uint16_t)rlen);
        mmio_wr16(b, I2C_REG_TRANSAC_LEN, 1);
    } else {
        mmio_wr16(b, I2C_REG_TRANSFER_LEN, (uint16_t)wlen);
        mmio_wr16(b, I2C_REG_TRANSAC_LEN, 1);
    }

    mmio_wr16(b, I2C_REG_INTR_MASK, 0x012f);

    if (wbuf) {
        for (i = 0; i < wlen; i++)
            mmio_wr8(b, I2C_REG_DATA, wbuf[i]);
    }

    mmio_wr16(b, I2C_REG_START, 1);

    for (i = 0; i < 200000; i++) {
        st = mmio_rd16(b, I2C_REG_INTR_STAT);
        if (st & I2C_INTR_ERRORS)
            break;
        if (st & I2C_INTR_COMPLETE) {
            ok = 1;
            break;
        }
    }

    mmio_wr16(b, I2C_REG_INTR_STAT, I2C_INTR_ALL);

    if (ok && rbuf) {
        for (i = 0; i < rlen; i++)
            rbuf[i] = mmio_rd8(b, I2C_REG_DATA);
    }

    mmio_wr16(b, I2C_REG_FIFO_ADDR_CLR, 1);
    return ok;
}

/*
 * Bring the controller to a known 400 kHz-ish fast-mode state.  The
 * i2c_sel parents on MT6785 are 26 MHz, ~68.25 MHz or ~62.4 MHz; after the
 * DT clock divider of 5 that gives 5.2/13.65/12.48 MHz.  timing 0x0205
 * (sample 3, step 6) yields 144/379/346 kHz for those three, all legal.
 * The bootloader already leaves the parent PLL/mux running, and we only
 * touch the I2C gate bits, so this is enough.
 */
static void i2c_hw_init(volatile char *b, int push_pull)
{
    if (!b)
        return;

    mmio_wr16(b, I2C_REG_INTR_MASK, 0);
    mmio_wr16(b, I2C_REG_INTR_STAT, I2C_INTR_ALL);
    mmio_wr16(b, I2C_REG_SOFTRESET, 1);
    i2c_wait_cycles();

    mmio_wr16(b, I2C_REG_DCM_EN, 0x0000);
    mmio_wr16(b, I2C_REG_IO_CONFIG, push_pull ? 0x0000 : 0x0003);
    mmio_wr16(b, I2C_REG_DELAY_LEN, 0x000a);
    mmio_wr16(b, I2C_REG_TIMING, 0x0205);
    mmio_wr16(b, I2C_REG_CLOCK_DIV, 0x0404);
    mmio_wr16(b, I2C_REG_HS, 0x0000);
    mmio_wr16(b, I2C_REG_EXT_CONF, 0x1800);
    mmio_wr16(b, I2C_REG_FIFO_ADDR_CLR, 1);
}

/*
 * FocalTech register read: one repeated-start write-then-read transaction.
 * The vendor driver builds a two-message i2c_transfer (write the 8-bit
 * register pointer, then I2C_M_RD), which the MTK controller turns into
 * I2C_MASTER_WRRD, not a separate stop/start.
 */
static int fts_read(volatile char *i2c0, uint8_t reg, uint8_t *buf, int len)
{
    uint8_t cmd = reg;

    return i2c_transfer(i2c0, FTS_SLAVE_ADDR, &cmd, 1, buf, len, 1, 0);
}

/*
 * MT6360 LDO register write.  Payload is reg, val, crc, dummy; the CRC is
 * over the write address byte, register and value, and the LDO slave expects
 * the dummy trailing byte (vendor mt6360-regulator.c).
 */
static int mt6360_ldo_write(volatile char *i2c5, uint8_t reg, uint8_t val)
{
    uint8_t crc_src[3];
    uint8_t frame[4];

    crc_src[0] = (uint8_t)(MT6360_LDO_SLAVE_ADDR << 1);
    crc_src[1] = reg;
    crc_src[2] = val;

    frame[0] = reg;
    frame[1] = val;
    frame[2] = mt6360_crc8(crc_src, 3);
    frame[3] = 0x00;

    return i2c_transfer(i2c5, MT6360_LDO_SLAVE_ADDR,
                        frame, 4, 0, 0, 0, 1);
}

/* MT6360 LDO register read (repeated start, val+crc, CRC verified). */
static int mt6360_ldo_read(volatile char *i2c5, uint8_t reg, uint8_t *out)
{
    uint8_t cmd = reg;
    uint8_t r[2];
    uint8_t crc_src[3];

    if (!i2c_transfer(i2c5, MT6360_LDO_SLAVE_ADDR, &cmd, 1, r, 2, 1, 1))
        return 0;

    crc_src[0] = (uint8_t)((MT6360_LDO_SLAVE_ADDR << 1) | 1);
    crc_src[1] = reg;
    crc_src[2] = r[0];
    if (mt6360_crc8(crc_src, 3) != r[1])
        return 0;

    *out = r[0];
    return 1;
}

/* ------------------------------------------------------------------ */
/* MT6359 PMIC keys via PWRAP WACS2                                   */
/* ------------------------------------------------------------------ */

static int pwrap_read_reg(volatile char *pwrap, uint32_t adr, uint32_t *out_val)
{
    uint32_t rdata;
    int i, idle = 0, valid = 0;

    if (!pwrap)
        return 0;

    /* If the FSM is holding a stale valid state, acknowledge it first. */
    rdata = mmio_rd32(pwrap, 0xc24);
    if (((rdata >> 16) & 7) == 6)
        mmio_wr32(pwrap, 0xc28, 1);

    /* Wait for IDLE (state 0). */
    for (i = 0; i < 4000; i++) {
        rdata = mmio_rd32(pwrap, 0xc24);
        if (((rdata >> 16) & 7) == 0) {
            idle = 1;
            break;
        }
    }
    if (!idle) {
        mmio_wr32(pwrap, 0xc28, 1);
        return 0;
    }

    /* 16-bit PMIC register address in the upper half of the command word. */
    mmio_wr32(pwrap, 0xc20, ((adr >> 1) << 16));

    /* Wait for the data-valid state (WFVLDCLR, state 6). */
    for (i = 0; i < 4000; i++) {
        rdata = mmio_rd32(pwrap, 0xc24);
        if (((rdata >> 16) & 7) == 6) {
            valid = 1;
            break;
        }
    }

    if (valid) {
        *out_val = rdata & 0xffff;
        mmio_wr32(pwrap, 0xc28, 1);
        return 1;
    }

    mmio_wr32(pwrap, 0xc28, 1);
    return 0;
}

/* ------------------------------------------------------------------ */
/* User-visible choreography (same as the previous bring-up blob)      */
/* ------------------------------------------------------------------ */

static void do_initial_unlock(void)
{
    /* Home / wake. */
    sys_sweet_hid_key(3, 1);
    sys_IOSleep(60);
    sys_sweet_hid_key(3, 0);
    sys_IOSleep(60);

    /* Tap the lock screen. */
    sys_sweet_hid_touch(0, 1, 540, 1200);
    sys_IOSleep(40);
    sys_sweet_hid_touch(0, 0, 540, 1200);
    sys_IOSleep(80);

    /* Swipe up from the bottom grabber. */
    sys_sweet_hid_touch(0, 1, 540, 2380);
    sys_IOSleep(40);
    sys_sweet_hid_touch(0, 1, 540, 2150);
    sys_IOSleep(16);
    sys_sweet_hid_touch(0, 1, 540, 1800);
    sys_IOSleep(16);
    sys_sweet_hid_touch(0, 1, 540, 1400);
    sys_IOSleep(16);
    sys_sweet_hid_touch(0, 1, 540, 1000);
    sys_IOSleep(16);
    sys_sweet_hid_touch(0, 1, 540, 600);
    sys_IOSleep(16);
    sys_sweet_hid_touch(0, 1, 540, 250);
    sys_IOSleep(16);
    sys_sweet_hid_touch(0, 0, 540, 250);
}

static void __attribute__((noinline)) input_thread(void *arg, int result)
{
    volatile char *infra, *gpio, *kpd, *pwrap, *i2c0, *i2c5;
    volatile char *iocfg_rt, *iocfg_lt;
    int last_vdown = 0, last_volup = 0, last_power = 0;
    int last_touch_down = 0, last_touch_x = 540, last_touch_y = 1200;
    int countdown_unlock = 3500;

    (void)arg;
    (void)result;

    /* Let the very early kernel settle before touching MMIO. */
    sys_IOSleep(2000);

    infra    = (volatile char *)sys_ml_io_map(INFRACFG_AO_PHYS_BASE, 0x1000);
    gpio     = (volatile char *)sys_ml_io_map(GPIO_PHYS_BASE, 0x1000);
    kpd      = (volatile char *)sys_ml_io_map(KPD_PHYS_BASE, 0x1000);
    pwrap    = (volatile char *)sys_ml_io_map(PWRAP_PHYS_BASE, 0x1000);
    i2c0     = (volatile char *)sys_ml_io_map(I2C0_PHYS_BASE, 0x1000);
    i2c5     = (volatile char *)sys_ml_io_map(I2C5_PHYS_BASE, 0x1000);
    iocfg_rt = (volatile char *)sys_ml_io_map(IOCFG_RT_PHYS_BASE, 0x1000);
    iocfg_lt = (volatile char *)sys_ml_io_map(IOCFG_LT_PHYS_BASE, 0x1000);

    /* 1. Ungate the I2C controllers.  INFRA0 set (0x80) bit 11 = I2C0;
     *    INFRA2 set (0xa4) bits 18/19/20 = I2C5 + arbiter + immediate. */
    if (infra) {
        mmio_wr32(infra, 0x80, (1u << 11));
        mmio_wr32(infra, 0xa4, (1u << 18) | (1u << 19) | (1u << 20));
    }

    /* 2. Pin muxing and pulls.
     *    GPIO 1 = touch IRQ (input, pull-up, input-enable).
     *    GPIO 2 = touch reset (GPIO mode, output, idle high).
     *    GPIO 28/29 = I2C5 SCL/SDA, GPIO 51/52 = I2C0 SCL/SDA.
     *    GPIO 80 = KPD key line (mode 1, input). */
    if (gpio) {
        uint32_t mode0 = mmio_rd32(gpio, 0x300);
        uint32_t mode3 = mmio_rd32(gpio, 0x330);
        uint32_t mode6 = mmio_rd32(gpio, 0x360);
        uint32_t mode10 = mmio_rd32(gpio, 0x3a0);
        uint32_t dir0 = mmio_rd32(gpio, 0x000);
        uint32_t dir2 = mmio_rd32(gpio, 0x020);

        /* GPIO 1/2 -> mode 0 (plain GPIO). */
        mode0 &= ~((0xfu << 4) | (0xfu << 8));
        /* Pins 28/29 and 51/52 -> mode 1 (SCL5/SDA5, SCL0/SDA0). */
        mode3 = (mode3 & ~(0xffu << 16)) | (0x11u << 16);
        mode6 = (mode6 & ~(0xffu << 12)) | (0x11u << 12);
        /* Pin 80 -> mode 1 (BPI_BUS8). */
        mode10 = (mode10 & ~0xfu) | 0x1u;

        mmio_wr32(gpio, 0x300, mode0);
        mmio_wr32(gpio, 0x330, mode3);
        mmio_wr32(gpio, 0x360, mode6);
        mmio_wr32(gpio, 0x3a0, mode10);

        /* GPIO 2 output, GPIO 1 input, GPIO 80 input. */
        dir0 |= (1u << 2);
        dir0 &= ~(1u << 1);
        dir2 &= ~(1u << 16);
        mmio_wr32(gpio, 0x000, dir0);
        mmio_wr32(gpio, 0x020, dir2);

        /* Idle reset high (released). */
        mmio_wr32(gpio, 0x104, (1u << 2));
    }

    /* Pull-ups / input-enable.  These are the MT6785 iocfg bit positions
     * for each pin (PU and IES are one bit per pin). */
    if (iocfg_lt) {
        uint32_t pu = mmio_rd32(iocfg_lt, 0x0080);
        uint32_t ies = mmio_rd32(iocfg_lt, 0x0040);
        /* GPIO 1/2 pull-up + input-enable (bits 4/5). */
        pu |= (1u << 4) | (1u << 5);
        ies |= (1u << 4) | (1u << 5);
        /* I2C5 pins 28/29 pull-up + input-enable (bits 24/25). */
        pu |= (1u << 24) | (1u << 25);
        ies |= (1u << 24) | (1u << 25);
        mmio_wr32(iocfg_lt, 0x0080, pu);
        mmio_wr32(iocfg_lt, 0x0040, ies);
    }
    if (iocfg_rt) {
        uint32_t pu = mmio_rd32(iocfg_rt, 0x00a0);
        uint32_t ies = mmio_rd32(iocfg_rt, 0x0050);
        /* I2C0 pins 51/52: PU bits 15/21, IES bits 19/25. */
        pu |= (1u << 15) | (1u << 21);
        ies |= (1u << 19) | (1u << 25);
        mmio_wr32(iocfg_rt, 0x00a0, pu);
        mmio_wr32(iocfg_rt, 0x0050, ies);
    }

    /* 3. Controller init: I2C0 open-drain, I2C5 push-pull (live DT). */
    i2c_hw_init(i2c0, 0);
    i2c_hw_init(i2c5, 1);

    /* 4. Enable KPD and PWRAP. */
    if (kpd) {
        mmio_wr16(kpd, 0x18, 0x0400);          /* debounce */
        mmio_wr16(kpd, 0x24, mmio_rd16(kpd, 0x24) | 1u); /* KP_EN */
    }
    if (pwrap) {
        mmio_wr32(pwrap, 0x04, 1);  /* WRAP_EN */
        mmio_wr32(pwrap, 0x9c, 1);  /* WACS2_EN */
        mmio_wr32(pwrap, 0xa0, 1);  /* INIT_DONE2 */
    }

    /* 5. Touch power (MT6360 LDO2, 2.8 V) before releasing reset. */
    if (i2c5) {
        int i;
        for (i = 0; i < 3; i++) {
            uint8_t en = 0;

            mt6360_ldo_write(i2c5, MT6360_LDO2_CTRL3, MT6360_LDO2_2800MV);
            mt6360_ldo_write(i2c5, MT6360_LDO2_EN_CTRL2, MT6360_LDO2_ENABLE);
            if (mt6360_ldo_read(i2c5, MT6360_LDO2_EN_CTRL2, &en) &&
                (en & MT6360_LDO2_ENABLE))
                break;
            sys_IOSleep(10);
        }
        sys_IOSleep(50);
    }

    /* 6. Touch reset: low 20 ms, high, then let the firmware boot. */
    if (gpio) {
        mmio_wr32(gpio, 0x108, (1u << 2));  /* DOUT_CLR: reset low */
        sys_IOSleep(20);
        mmio_wr32(gpio, 0x104, (1u << 2));  /* DOUT_SET: reset high */
        sys_IOSleep(200);
    }

    /* Give backboardd/IOHIDEventService time to appear. */
    sys_IOSleep(3000);

    /* Seed the edge detectors so a not-yet-scanning KPD or a failed PMIC
     * read at boot cannot look like a key press. */
    if (kpd) {
        uint16_t mem1 = mmio_rd16(kpd, 0x04);
        if (mem1 != 0 && mem1 != 0xffff)
            last_vdown = !(mem1 & 1u);
    }
    if (pwrap) {
        uint32_t top = 0;
        if (pwrap_read_reg(pwrap, 0x2a, &top) && top != 0 && top != 0xffff) {
            last_power = !(top & (1u << 1));
            last_volup = !(top & (1u << 3));
        }
    }

    for (;;) {
        int cur_vdown = 0, cur_volup = 0, cur_power = 0;

        /* --- Volume Down: KPD key 0, KP_MEM1 bit 0, active low. --- */
        if (kpd) {
            uint16_t mem1 = mmio_rd16(kpd, 0x04);
            if (!(mem1 & (1u << 0)))
                cur_vdown = 1;
        }

        /* --- Power / Volume Up: MT6359 TOPSTATUS 0x2a.
         *     bit 1 = PWRKEY, bit 3 = HOMEKEY, both active low. --- */
        if (pwrap) {
            uint32_t top = 0;
            if (pwrap_read_reg(pwrap, 0x2a, &top) &&
                top != 0 && top != 0xffff) {
                if (!(top & (1u << 1)))
                    cur_power = 1;
                if (!(top & (1u << 3)))
                    cur_volup = 1;
            }
        }

        if (cur_vdown != last_vdown) {
            sys_sweet_hid_key(2, cur_vdown);
            last_vdown = cur_vdown;
        }
        if (cur_volup != last_volup) {
            sys_sweet_hid_key(1, cur_volup);
            last_volup = cur_volup;
        }
        if (cur_power != last_power) {
            sys_sweet_hid_key(0, cur_power);
            last_power = cur_power;
        }

        /* --- Touch: FT5452, first point only.  Vendor reads from 0x01,
         *     so d[0]=0x01, d[1]=TD_STATUS, d[2..5]=X/Y. --- */
        if (i2c0) {
            uint8_t d[8];
            if (fts_read(i2c0, 0x01, d, 8)) {
                int count = d[1] & 0x0f;
                if (count > 0) {
                    int tx = ((d[2] & 0x0f) << 8) | d[3];
                    int ty = ((d[4] & 0x0f) << 8) | d[5];
                    if (tx >= 0 && tx < 1080 && ty >= 0 && ty < 2400) {
                        sys_sweet_hid_touch(0, 1, tx, ty);
                        last_touch_down = 1;
                        last_touch_x = tx;
                        last_touch_y = ty;
                    }
                } else if (last_touch_down) {
                    sys_sweet_hid_touch(0, 0, last_touch_x, last_touch_y);
                    last_touch_down = 0;
                }
            } else if (last_touch_down) {
                /* A failed read must not leave a finger latched down. */
                sys_sweet_hid_touch(0, 0, last_touch_x, last_touch_y);
                last_touch_down = 0;
            }
        }

        /* One-time unlock essay, ~40 s after the thread starts. */
        if (countdown_unlock > 0) {
            countdown_unlock--;
            if (countdown_unlock == 0)
                do_initial_unlock();
        }

        sys_IOSleep(10);   /* 100 Hz */
    }
}

/* Entry point injected over _sweet_keys_init(). */
__attribute__((section(".text.rosemary_input_init"), noinline, used))
void rosemary_input_init(void)
{
    register void *x0 __asm__("x0") = (void *)input_thread;
    register uint64_t x1 __asm__("x1") = 0;
    void *th = 0;
    register void *x2 __asm__("x2") = &th;

    __asm__ volatile (
        "movz x8, #0x94d0\n"
        "movk x8, #0x0737, lsl #16\n"
        "movk x8, #0xfe00, lsl #32\n"
        "movk x8, #0xffff, lsl #48\n"
        "blr x8\n"
        : "+r"(x0), "+r"(x1), "+r"(x2)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
          "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory"
    );

    if ((int)(uint64_t)x0 == 0 && th) {
        register void *th_arg __asm__("x0") = th;
        __asm__ volatile (
            "movz x8, #0x7824\n"
            "movk x8, #0x0737, lsl #16\n"
            "movk x8, #0xfe00, lsl #32\n"
            "movk x8, #0xffff, lsl #48\n"
            "blr x8\n"
            : "+r"(th_arg)
            :
            : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
              "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory"
        );
    }
}
