#include "LVGL/xpt2046.h"

/* ---- 校准常数：先用这组，烧录后按实测微调 ---- */
#define X_RAW_MIN 2000  /* 屏幕最右边读到的值 */
#define X_RAW_MAX 30300 /* 屏幕最左边读到的值 */
#define Y_RAW_MIN 800   /* 屏幕最上边读到的值 */
#define Y_RAW_MAX 31500 /* 屏幕最下边读到的值 */

static uint16_t map_x(uint16_t raw); /* ★ 前向声明 */
static uint16_t map_y(uint16_t raw);

static void XPT_WriteByte(uint8_t dat)
{
    uint8_t i;
    for (i = 0; i < 8; i++)
    {
        XPT_CLK_L();

        if (dat & 0x80)
            XPT_DIN_H();
        else
            XPT_DIN_L(); /* ① 取出"最高位"，决定 DIN 高低 */
        XPT_CLK_H();     /* ② 打一拍时钟，从机采样 */
        dat <<= 1;       /* ③ 左移，让下一位顶到最高位 */
    }
}

/* 收 16 位 */
static uint16_t XPT_ReadWord(void)
{
    uint16_t v = 0;
    uint8_t i;
    for (i = 0; i < 16; i++)
    {
        XPT_CLK_L(); /* ↓ 从机换下一位 */
        XPT_CLK_H(); /* ↑ 数据已稳定，现在读 */
        v <<= 1;
        if (XPT_DO_READ() == GPIO_PIN_SET)
            v |= 1;
    }
    return v;
}

static uint16_t XPT_ReadX(void)
{
    uint16_t v;
    XPT_CLK_L();
    XPT_CS_L();
    XPT_WriteByte(0xD0);
    v = XPT_ReadWord();
    XPT_CS_H();
    return v;
}

static uint16_t XPT_ReadY(void)
{
    uint16_t v;
    XPT_CLK_L();
    XPT_CS_L();
    XPT_WriteByte(0x90);
    v = XPT_ReadWord();
    XPT_CS_H();
    return v;
}

/* 强制 XPT2046 的 SPI 状态机回到空闲态。
 * 原理：CS 拉高再拉低 = 一个新事务的开始，然后空打 16 个时钟（相当于发 0x00 命令），
 * 芯片会完成一次无效转换并回到等待命令的状态。用于开机同步和异常自愈。 */
void XPT2046_Sync(void)
{
    uint8_t i;

    XPT_CS_H();
    XPT_CLK_L();
    XPT_CS_L();
    for (i = 0; i < 16; i++)
    {
        XPT_CLK_H();
        XPT_CLK_L();
    }
    XPT_CS_H();
}

uint8_t XPT2046_GetXY(uint16_t *x, uint16_t *y)
{
    uint16_t rx, ry;

    /* ★ 不再依赖 PENIRQ：那根线一旦卡住，整个触摸就死。
     * 直接读坐标，靠数值范围判断"有没有人摸" —— 牺牲一点 CPU，换掉一个脆弱依赖。 */
    rx = XPT_ReadX();
    ry = XPT_ReadY();

    /* 无触摸时读数会饱和到两极（贴近 0 或 32767），
     * 用实测有效范围（x:2000~30300, y:800~31500）略放宽后过滤 */
    if ((rx < 1500U) || (rx > 31500U) || (ry < 500U) || (ry > 32000U))
        return 0;

    *x = map_x(rx);
    *y = map_y(ry);
    return 1;
}

static uint16_t map_x(uint16_t raw) // 映射 X 坐标
{
    int32_t v;

    if (raw < X_RAW_MIN)
        raw = X_RAW_MIN;
    if (raw > X_RAW_MAX)
        raw = X_RAW_MAX;

    v = (uint32_t)(X_RAW_MAX - raw) * (LCD_W - 1) / (X_RAW_MAX - X_RAW_MIN);
    return (uint16_t)v;
}

static uint16_t map_y(uint16_t raw)
{
    int32_t v;

    if (raw < Y_RAW_MIN)
        raw = Y_RAW_MIN;
    if (raw > Y_RAW_MAX)
        raw = Y_RAW_MAX;

    v = (int32_t)(raw - Y_RAW_MIN) * (LCD_H - 1) / (Y_RAW_MAX - Y_RAW_MIN);
    return (uint16_t)v;
}