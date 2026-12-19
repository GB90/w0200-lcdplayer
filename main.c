/*
 * 播放 SPI Flash 里的界面动画
 *
 * 开机后从 SPI Flash 的 FAT12 分区读 ADD_ELEM.SH, 按里面的顺序逐个播放
 * ICNxxxx.BIN / ANIxxxx.BIN (RGB565 小端裸数据), 循环往复。只读 Flash。
 *
 * LCD (ST7789):  D0~D7=PA0~PA7  CS=PB3  RST=PB4  DC=PB5  WR=PB8  RD=PB9  背光=PA10
 * SPI Flash:     CS=PA8  SCK=PB13  MISO=PB14  MOSI=PB15  (SPI2)
 */
#include <stdint.h>
#include <string.h>

#define REG(a)          (*(volatile uint32_t *)(a))

#define CRM_CTRL        REG(0x40021000)
#define CRM_CFG         REG(0x40021004)
#define CRM_APB2EN      REG(0x40021018)
#define CRM_APB1EN      REG(0x4002101C)
#define IOMUX_REMAP     REG(0x40010004)

#define GPIOA_CFGLR     REG(0x40010800)
#define GPIOA_CFGHR     REG(0x40010804)
#define GPIOA_IDT       REG(0x40010808)
#define GPIOA_SCR       REG(0x40010810)
#define GPIOA_CLR       REG(0x40010814)

#define GPIOB_CFGLR     REG(0x40010C00)
#define GPIOB_CFGHR     REG(0x40010C04)
#define GPIOB_SCR       REG(0x40010C10)
#define GPIOB_CLR       REG(0x40010C14)

#define SPI2_CTRL1      REG(0x40003800)
#define SPI2_STS        REG(0x40003808)
#define SPI2_DT         REG(0x4000380C)

#define IWDG_KEY        REG(0x40003000)
#define DEMCR           REG(0xE000EDFC)
#define DWT_CTRL        REG(0xE0001000)
#define DWT_CYCCNT      REG(0xE0001004)

#define LCD_CS          (1u << 3)       /* PB */
#define LCD_RST         (1u << 4)
#define LCD_DC          (1u << 5)
#define LCD_WR          (1u << 8)
#define LCD_RD          (1u << 9)
#define LCD_BL          (1u << 10)      /* PA */
#define FLASH_CS        (1u << 8)       /* PA */

#define LCD_W           320
#define LCD_H           240

#define CPU_HZ          96000000u
#define SHOW_MS         3000u           /* 每个界面至少显示这么久 */
#define MAX_ELEMS       48

/* 调试器可读的运行状态 */
volatile struct {
    uint32_t magic;         /* 0x504C4159 = 正在播放; 0xE000000x = 出错 */
    uint32_t jedec;
    uint32_t elements;      /* 脚本里的界面个数 */
    uint32_t current;       /* 当前播放第几个 */
    uint32_t rounds;        /* 完整播放了几轮 */
    uint32_t frames;        /* 累计画出的帧数 */
    uint32_t checked;       /* 回读比对过的像素数 */
    uint32_t mismatch;      /* 比对不一致的像素数 */
    uint32_t max_frame_ms;  /* 画一帧最长耗时 */
    uint32_t skipped;       /* 找不到文件而跳过的次数 */
} g_status;

/* ================= 时钟和延时 ================= */

static void clock_init(void)
{
    /* PLL = HICK(4MHz) x 24 = 96MHz, APB1 = APB2 = 48MHz */
    CRM_CFG = (1u << 31) | (1u << 29) | (7u << 18) | (4u << 11) | (4u << 8);
    CRM_CTRL |= 1u << 24;
    while (!(CRM_CTRL & (1u << 25))) { }
    CRM_CFG |= 2u;
    while (((CRM_CFG >> 2) & 3u) != 2u) { }

    DEMCR |= 1u << 24;
    DWT_CTRL |= 1u;
}

static uint32_t elapsed_ms(uint32_t start)
{
    return (DWT_CYCCNT - start) / (CPU_HZ / 1000);
}

static void delay_ms(uint32_t ms)
{
    while (ms--) {
        uint32_t t = DWT_CYCCNT;
        while (DWT_CYCCNT - t < CPU_HZ / 1000) { }
        IWDG_KEY = 0xAAAA;
    }
}

/* ================= LCD ================= */

static void data_pins_output(void) { GPIOA_CFGLR = 0x33333333; }
static void data_pins_input(void)  { GPIOA_CFGLR = 0x44444444; }

static void bus_write(uint8_t v)
{
    GPIOA_SCR = ((uint32_t)(uint8_t)~v << 16) | v;
    GPIOB_CLR = LCD_WR;
    GPIOB_SCR = LCD_WR;
}

static uint8_t bus_read(void)
{
    uint8_t v;
    volatile uint32_t n = 20;

    GPIOB_CLR = LCD_RD;
    while (n--) { }
    v = (uint8_t)GPIOA_IDT;
    GPIOB_SCR = LCD_RD;
    n = 5;
    while (n--) { }
    return v;
}

static void lcd_cmd(uint8_t c)
{
    GPIOB_CLR = LCD_CS | LCD_DC;
    bus_write(c);
    GPIOB_SCR = LCD_CS | LCD_DC;
}

static void lcd_data(uint8_t d)
{
    GPIOB_SCR = LCD_DC;
    GPIOB_CLR = LCD_CS;
    bus_write(d);
    GPIOB_SCR = LCD_CS;
}

static void lcd_window(int x, int y, int w, int h)
{
    int x1 = x + w - 1, y1 = y + h - 1;

    lcd_cmd(0x2A);
    lcd_data(x >> 8);  lcd_data(x);
    lcd_data(x1 >> 8); lcd_data(x1);
    lcd_cmd(0x2B);
    lcd_data(y >> 8);  lcd_data(y);
    lcd_data(y1 >> 8); lcd_data(y1);
}

static void lcd_fill(int x, int y, int w, int h, uint16_t color)
{
    uint32_t n = (uint32_t)w * h;

    lcd_window(x, y, w, h);
    lcd_cmd(0x2C);
    GPIOB_SCR = LCD_DC;
    GPIOB_CLR = LCD_CS;
    while (n--) {
        bus_write(color >> 8);
        bus_write((uint8_t)color);
    }
    GPIOB_SCR = LCD_CS;
}

static uint16_t lcd_read_pixel(int x, int y)
{
    uint8_t b[4];
    int i;

    lcd_window(x, y, 1, 1);
    GPIOB_CLR = LCD_CS | LCD_DC;
    bus_write(0x2E);
    GPIOB_SCR = LCD_DC;
    data_pins_input();
    for (i = 0; i < 4; i++)             /* 空读, R, G, B */
        b[i] = bus_read();
    GPIOB_SCR = LCD_CS;
    data_pins_output();
    return (uint16_t)(((b[1] >> 3) << 11) | ((b[2] >> 2) << 5) | (b[3] >> 3));
}

static const uint8_t init_table[] = {
    0x36, 1, 0x00,
    0x3A, 1, 0x55,
    0xB2, 5, 0x0C, 0x0C, 0x00, 0x33, 0x33,
    0xB7, 1, 0x71,
    0xBB, 1, 0x25,
    0xC0, 1, 0x2C,
    0xC2, 1, 0x01,
    0xC3, 1, 0x14,
    0xC4, 1, 0x20,
    0xC6, 1, 0x0F,
    0xD0, 2, 0xA4, 0xA1,
    0xE0, 14, 0xD0, 0x08, 0x0E, 0x0A, 0x0A, 0x06, 0x38,
              0x44, 0x50, 0x29, 0x15, 0x16, 0x33, 0x36,
    0xE1, 14, 0xD0, 0x07, 0x0D, 0x09, 0x08, 0x06, 0x33,
              0x33, 0x4D, 0x28, 0x16, 0x15, 0x33, 0x35,
    0x21, 0,
    0xB0, 2, 0x00, 0xD0,
    0x26, 1, 0x00,
    0x36, 1, 0xA0,                      /* 横屏 320x240 */
};

static void lcd_init(void)
{
    uint32_t i = 0;

    GPIOB_SCR = LCD_RST;  delay_ms(50);
    GPIOB_CLR = LCD_RST;  delay_ms(50);
    GPIOB_SCR = LCD_RST;  delay_ms(150);
    lcd_cmd(0x11);
    delay_ms(200);
    while (i < sizeof(init_table)) {
        uint8_t cmd = init_table[i++];
        uint8_t n = init_table[i++];
        lcd_cmd(cmd);
        while (n--)
            lcd_data(init_table[i++]);
    }
    lcd_cmd(0x29);
}

static void gpio_init(void)
{
    CRM_APB2EN |= (1u << 0) | (1u << 2) | (1u << 3);    /* IOMUX, GPIOA, GPIOB */
    CRM_APB1EN |= (1u << 14);                           /* SPI2 */
    IOMUX_REMAP = (IOMUX_REMAP & ~(7u << 24)) | (2u << 24);     /* 只保留 SWD */

    GPIOB_SCR = LCD_CS | LCD_RST | LCD_DC | LCD_WR | LCD_RD;
    GPIOB_CFGLR = (GPIOB_CFGLR & ~0x00FFF000u) | 0x00333000u;
    GPIOB_CFGHR = (GPIOB_CFGHR & ~0x000000FFu) | 0x00000033u;
    data_pins_output();

    GPIOA_CLR = LCD_BL;
    GPIOA_SCR = FLASH_CS;
    GPIOA_CFGHR = (GPIOA_CFGHR & ~0x00000F0Fu) | 0x00000303u;   /* PA8, PA10 */

    /* PB13/PB15 复用推挽, PB14 浮空输入; SPI2 时钟 = 48MHz / 2 = 24MHz */
    GPIOB_CFGHR = (GPIOB_CFGHR & 0x000FFFFFu) | 0xB4B00000u;
    SPI2_CTRL1 = (1u << 9) | (1u << 8) | (1u << 2);
    SPI2_CTRL1 |= (1u << 6);
}

/* ================= SPI Flash ================= */

static uint8_t spi_xfer(uint8_t v)
{
    while (!(SPI2_STS & 2)) { }
    SPI2_DT = v;
    while (!(SPI2_STS & 1)) { }
    return (uint8_t)SPI2_DT;
}

static void flash_select(void) { GPIOA_CLR = FLASH_CS; }

static void flash_release(void)
{
    while (SPI2_STS & 0x80) { }
    GPIOA_SCR = FLASH_CS;
}

static void flash_start_read(uint32_t addr)
{
    flash_select();
    spi_xfer(0x03);
    spi_xfer(addr >> 16);
    spi_xfer(addr >> 8);
    spi_xfer(addr);
}

static void flash_read(uint32_t addr, void *buf, uint32_t len)
{
    uint8_t *p = buf;

    flash_start_read(addr);
    while (len--)
        *p++ = spi_xfer(0xFF);
    flash_release();
}

/* ================= FAT12 (只读, 只找根目录) ================= */

static struct {
    uint32_t root_off, data_off, clus_bytes, root_entries;
    uint8_t fat[8192];
} fs;

typedef struct {
    uint16_t cluster;
    uint32_t size;
} file_t;

static uint16_t le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return le16(p) | ((uint32_t)le16(p + 2) << 16); }

static int fs_mount(void)
{
    uint8_t s[512];
    uint32_t base = 0, bps, fat_off, fat_len;

    flash_read(0, s, 512);
    if (s[510] != 0x55 || s[511] != 0xAA)
        return 0;
    if (memcmp(s + 0x36, "FAT", 3) != 0) {      /* 第 0 扇区是 MBR */
        base = le32(s + 454) * 512;
        flash_read(base, s, 512);
    }
    bps = le16(s + 11);
    if (bps != 512 || s[13] == 0 || memcmp(s + 0x36, "FAT12", 5) != 0)
        return 0;
    fs.clus_bytes = bps * s[13];
    fs.root_entries = le16(s + 17);
    fat_off = base + le16(s + 14) * bps;
    fat_len = le16(s + 22) * bps;
    fs.root_off = fat_off + s[16] * fat_len;
    fs.data_off = fs.root_off + (fs.root_entries * 32 + bps - 1) / bps * bps;
    if (fat_len > sizeof(fs.fat))
        fat_len = sizeof(fs.fat);
    flash_read(fat_off, fs.fat, fat_len);
    return 1;
}

/* name 是 11 字节的 8.3 名, 例如 "ANI0000 BIN" */
static int fs_find(const char *name, file_t *f)
{
    uint8_t e[32];
    uint32_t i;

    for (i = 0; i < fs.root_entries; i++) {
        flash_read(fs.root_off + i * 32, e, 32);
        if (e[0] == 0)
            break;
        if (e[0] == 0xE5 || (e[11] & 0x18))
            continue;
        if (memcmp(e, name, 11) == 0) {
            f->cluster = le16(e + 26);
            f->size = le32(e + 28);
            return 1;
        }
    }
    return 0;
}

static uint16_t fat_next(uint16_t c)
{
    uint32_t o = c + c / 2;
    uint16_t v;

    if (o + 1 >= sizeof(fs.fat))
        return 0xFFF;
    v = le16(fs.fat + o);
    return (c & 1) ? (v >> 4) : (v & 0xFFF);
}

/* 文件内偏移 -> Flash 地址; 超出簇链返回 0 */
static uint32_t file_addr(const file_t *f, uint32_t off)
{
    uint16_t c = f->cluster;

    while (off >= fs.clus_bytes && c >= 2 && c < 0xFF8) {
        c = fat_next(c);
        off -= fs.clus_bytes;
    }
    if (c < 2 || c >= 0xFF8)
        return 0;
    return fs.data_off + (uint32_t)(c - 2) * fs.clus_bytes + off;
}

/* 把文件中 [off, off+len) 的像素直接送进 LCD 当前窗口 (off、len 为偶数) */
static void file_to_lcd(const file_t *f, uint32_t off, uint32_t len)
{
    uint16_t c = f->cluster;
    uint32_t skip = off / fs.clus_bytes;
    uint32_t in = off % fs.clus_bytes;

    while (skip--)
        c = fat_next(c);

    lcd_cmd(0x2C);
    GPIOB_SCR = LCD_DC;
    GPIOB_CLR = LCD_CS;
    while (len && c >= 2 && c < 0xFF8) {
        uint32_t n = fs.clus_bytes - in;
        uint32_t i;

        if (n > len)
            n = len;
        flash_start_read(fs.data_off + (uint32_t)(c - 2) * fs.clus_bytes + in);
        for (i = 0; i < n; i += 2) {
            uint8_t lo = spi_xfer(0xFF);
            uint8_t hi = spi_xfer(0xFF);
            bus_write(hi);
            bus_write(lo);
        }
        flash_release();
        len -= n;
        in = 0;
        c = fat_next(c);
        IWDG_KEY = 0xAAAA;
    }
    GPIOB_SCR = LCD_CS;
}

/* ================= 界面脚本 ================= */

typedef struct {
    uint16_t x, y, w, h;
    uint16_t file, frames, ms;
    uint8_t animated;
} elem_t;

static elem_t elems[MAX_ELEMS];
static char script[4096];

/* 取下一个十进制数, 不越过行尾 */
static int next_num(const char **p, uint32_t *v)
{
    const char *s = *p;

    while (*s == ' ')
        s++;
    if (*s < '0' || *s > '9')
        return 0;
    *v = 0;
    while (*s >= '0' && *s <= '9')
        *v = *v * 10 + (*s++ - '0');
    *p = s;
    return 1;
}

/*
 * 静态图: add 2 编号 0 x y 宽 高 文件号 名称
 * 动画:   add 3 编号 0 x y 宽 高 1 文件号 帧数 每帧毫秒 名称
 */
static int parse_line(const char *s, elem_t *e)
{
    uint32_t v[9];
    int i, type, count;

    if (memcmp(s, "add ", 4) != 0 || (s[4] != '2' && s[4] != '3') || s[5] != ' ')
        return 0;
    type = s[4];
    s += 6;
    while (*s && *s != ' ' && *s != '\n')       /* 编号是十六进制, 用不到 */
        s++;
    count = (type == '2') ? 6 : 9;
    for (i = 0; i < count; i++)
        if (!next_num(&s, &v[i]))
            return 0;

    e->x = v[1]; e->y = v[2]; e->w = v[3]; e->h = v[4];
    if (type == '2') {
        e->animated = 0;
        e->file = v[5]; e->frames = 1; e->ms = 0;
    } else {
        e->animated = 1;
        e->file = v[6]; e->frames = v[7]; e->ms = v[8];
    }
    return e->w && e->h && e->x + e->w <= LCD_W && e->y + e->h <= LCD_H;
}

static int load_script(void)
{
    file_t f;
    uint32_t i, len;
    int n = 0;
    const char *p;

    if (!fs_find("ADD_ELEMSH ", &f))
        return 0;
    len = f.size < sizeof(script) - 1 ? f.size : sizeof(script) - 1;
    for (i = 0; i < len; i += 512) {
        uint32_t a = file_addr(&f, i);
        if (!a)
            break;
        flash_read(a, script + i, len - i < 512 ? len - i : 512);
    }
    script[len] = 0;

    for (p = script; p && *p && n < MAX_ELEMS; ) {
        if (parse_line(p, &elems[n]))
            n++;
        p = strchr(p, '\n');
        if (p)
            p++;
    }
    return n;
}

/* ================= 播放 ================= */

/* 在刚画好的帧上抽 16 个点回读, 和 Flash 里的数据比对 */
static void verify_frame(const file_t *f, const elem_t *e, uint32_t frame_off)
{
    int i;

    for (i = 0; i < 16; i++) {
        int px = (e->w - 1) * i / 15;
        int py = (e->h - 1) * ((i * 7) % 16) / 15;
        uint32_t a = file_addr(f, frame_off + (uint32_t)(py * e->w + px) * 2);
        uint8_t d[2];

        flash_read(a, d, 2);
        g_status.checked++;
        if (lcd_read_pixel(e->x + px, e->y + py) != le16(d))
            g_status.mismatch++;
    }
}

static void play(const elem_t *e)
{
    char name[12] = "ANI0000 BIN";
    file_t f;
    uint32_t size, frames, i, num, shown;
    int first = 1;

    if (!e->animated)
        memcpy(name, "ICN", 3);
    for (num = e->file, i = 6; i >= 3; i--, num /= 10)
        name[i] = '0' + num % 10;

    size = (uint32_t)e->w * e->h * 2;
    if (!fs_find(name, &f) || f.size < size) {
        g_status.skipped++;
        return;
    }
    frames = f.size / size;             /* 文件偏短时只播完整的帧 */
    if (frames > e->frames)
        frames = e->frames;
    if (frames == 0)
        return;

    lcd_fill(0, 0, LCD_W, LCD_H, 0x0000);
    shown = DWT_CYCCNT;

    do {
        for (i = 0; i < frames; i++) {
            uint32_t t = DWT_CYCCNT, used;

            lcd_window(e->x, e->y, e->w, e->h);
            file_to_lcd(&f, i * size, size);
            used = elapsed_ms(t);
            if (used > g_status.max_frame_ms)
                g_status.max_frame_ms = used;
            g_status.frames++;
            GPIOA_SCR = LCD_BL;
            if (first) {
                verify_frame(&f, e, 0);
                first = 0;
            }
            used = elapsed_ms(t);
            if (used < e->ms)
                delay_ms(e->ms - used);
        }
    } while (e->animated && elapsed_ms(shown) < SHOW_MS);

    if (!e->animated)
        delay_ms(SHOW_MS);
}

/* 出错时整屏红色, 错误码记在 g_status.magic */
static void fail(uint32_t code)
{
    g_status.magic = 0xE0000000u | code;
    lcd_fill(0, 0, LCD_W, LCD_H, 0xF800);
    GPIOA_SCR = LCD_BL;
    for (;;)
        delay_ms(100);
}

int main(void)
{
    int n, i;

    clock_init();
    gpio_init();
    lcd_init();

    flash_select();
    spi_xfer(0xAB);                     /* 退出掉电模式 */
    flash_release();
    delay_ms(1);
    flash_select();
    spi_xfer(0x9F);
    g_status.jedec  = (uint32_t)spi_xfer(0xFF) << 16;
    g_status.jedec |= (uint32_t)spi_xfer(0xFF) << 8;
    g_status.jedec |= spi_xfer(0xFF);
    flash_release();

    if (!fs_mount())
        fail(1);                        /* 没有找到文件系统 */
    n = load_script();
    if (n == 0)
        fail(2);                        /* 没有 ADD_ELEM.SH */
    g_status.elements = n;
    g_status.magic = 0x504C4159;

    for (;;) {
        for (i = 0; i < n; i++) {
            g_status.current = i;
            play(&elems[i]);
        }
        g_status.rounds++;
    }
}
