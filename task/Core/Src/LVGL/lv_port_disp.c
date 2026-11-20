#include "lvgl.h"          /* LVGL 类型：lv_display_t / lv_area_t / flush 相关 */
#include "LVGL/LCD.h"      /* LCD 宏与函数：LCD_CS_L / LCD_DC_H / LCD_SetWindow */
#include "spi.h"           /* 声明 hspi1：extern SPI_HandleTypeDef hspi1 */
#include "LVGL/lv_port_disp.h"

/* CCM 起始地址，直接当指针用，不占 SRAM 的 ZI */
#define CCM_BASE ((uint8_t *)0x10000000U)
#define MY_DRAW_BUF_SIZE (320u * 48u * 2u) /* 30720，注意别和 LVGL 内部的 LV_DRAW_BUF_SIZE 重名 */
/* DMA 要长时间访问，绝不能放栈 */
#define LV_TX_BUF_SIZE   (320u * 48u * 3u)      /* 46080 */

static uint8_t       s_tx_buf[LV_TX_BUF_SIZE];
static lv_display_t *s_disp = NULL;            /* 回调里要用它交回执 */

static void disp_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    /* 1.一次要刷新多大一块 */
    uint32_t w = lv_area_get_width(area);  // 获取刷新区域的宽度
    uint32_t h = lv_area_get_height(area); // 获取刷新区域的高度
    uint32_t total = w * h;                // 计算刷新区域的像素数

    uint32_t i;
    const uint16_t *src = (const uint16_t *)px_map;
    uint8_t *d = s_tx_buf;

    /* ★ 把本块像素全部转换进 s_tx_buf */
    for (i = 0; i < total; i++)
    {
        uint16_t c = *src++;
        *d++ = (uint8_t)((c >> 8) & 0xF8);     /* R */
        *d++ = (uint8_t)((c >> 3) & 0xFC);     /* G */
        *d++ = (uint8_t)(c << 3);              /* B */
    }

    /* 2.开窗：告诉屏幕我要写这块矩形 */
    LCD_SetWindow((uint16_t)area->x1, (uint16_t)area->y1,
                  (uint16_t)area->x2, (uint16_t)area->y2);

    /* 3.压住CS、切换到数据模式 */
    LCD_CS_L();
    LCD_DC_H();

    /* 4. 启动 DMA，然后立刻返回 —— 不许在这儿拉 CS、不许调 flush_ready */
    if (HAL_SPI_Transmit_DMA(&hspi1, s_tx_buf, (uint16_t)(total * 3U)) != HAL_OK)
    {
        /* 启动失败（通常是 BUSY）：当场收尾，否则 LVGL 会永远等下去 */
        LCD_CS_H();
        lv_display_flush_ready(disp);
    }
}

void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi == &hspi1)
    {
        LCD_CS_H();
        lv_display_flush_ready(s_disp);    /* 现在才算刷完 */
    }
}


void LVGL_PortDispInit(void)
{
    s_disp = lv_display_create(320, 480);
    lv_display_set_buffers(s_disp, CCM_BASE, NULL, MY_DRAW_BUF_SIZE, LV_DISPLAY_RENDER_MODE_PARTIAL); // 设置缓冲区
    lv_display_set_flush_cb(s_disp, disp_flush);                                                      // 绑定 flush 函数
}