#include "lvgl.h"
#include "LVGL/LCD.h"
#include "LVGL/lcd_cfg.h"
#include "spi.h"
#include "LVGL/lv_port_disp.h"
#include "task.h"
#include <stdio.h>

/* 每次刷 48 行，320x480 分 10 块。
 * 改这个只减少开窗次数，不改变总字节数 —— 提速靠的是位深和 SPI 时钟。 */
#define MY_DRAW_BUF_ROWS 48u
#define MY_DRAW_BUF_SIZE (LCD_W * MY_DRAW_BUF_ROWS * 2u) /* 30720 */

#if LCD_PIXEL_RGB565
/* 零拷贝：DMA 直接读这块缓冲，必须在普通 SRAM。
 * CCM(0x10000000) 只有 CPU 能访问，放那儿 DMA 读不到，现象是静默黑屏。 */
__attribute__((aligned(4)))
static uint8_t s_draw_buf[MY_DRAW_BUF_SIZE];
#else
/* 18bit：绘制缓冲放 CCM（DMA 不碰它），另开一块 SRAM 中转给 DMA */
#define CCM_BASE ((uint8_t *)0x10000000U)
#define s_draw_buf CCM_BASE
#define LV_TX_BUF_SIZE   (LCD_W * MY_DRAW_BUF_ROWS * 3u) /* 46080 */
static uint8_t s_tx_buf[LV_TX_BUF_SIZE];

/* ★ 编译期守住 CCM 的分界线：LVGL 对象池从 0x10008000 开始（见 lv_conf.h 的 LV_MEM_ADR）。
 * 绘制缓冲一旦涨过 0x8000（32KB），就会和对象池重叠 —— 现象是屏幕随机花屏、
 * LVGL 申请内存莫名失败，而且极难查。所以在这里直接让它编译不过。
 * 现在 320×48×2 = 30,720B，离红线还有 2KB。 */
#if (LCD_W * MY_DRAW_BUF_ROWS * 2u) > 0x8000u
#error "s_draw_buf 越过 0x10008000，会和 LVGL 对象池重叠：改小 MY_DRAW_BUF_ROWS 或改大 LV_MEM_ADR"
#endif
#endif

static lv_display_t *s_disp = NULL;
static volatile uint8_t s_spi1_dma_done;

#if LCD_PIXEL_RGB565
/* 原地交换 RGB565 高低字节。LVGL 是小端，ILI9488 16bit 模式要求高字节先出。
 * 按 32 位批量做，一次两个像素。 */
static void rgb565_swap(uint16_t *buf, uint32_t n)
{
    uint32_t *p = (uint32_t *)buf;
    uint32_t  pairs = n >> 1;
    uint32_t  i;

    for (i = 0; i < pairs; i++)
    {
        uint32_t v = p[i];
        p[i] = ((v & 0x00FF00FFu) << 8) | ((v & 0xFF00FF00u) >> 8);
    }

    if (n & 1u)
    {
        uint16_t v = buf[n - 1u];
        buf[n - 1u] = (uint16_t)((v << 8) | (v >> 8));
    }
}
#endif

static void disp_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    uint32_t total = lv_area_get_width(area) * lv_area_get_height(area);
    HAL_StatusTypeDef st;

    if (SPI1_MutexTake(portMAX_DELAY) != pdTRUE)
    {
        lv_display_flush_ready(disp);
        return;
    }

    s_spi1_dma_done = 0u;

#if LCD_PIXEL_RGB565
    {   /* 首次 flush 打一次地址：0x2000xxxx 正常，0x1000xxxx 是 CCM，DMA 读不到 */
        static uint8_t s_dbg_done = 0;
        if (!s_dbg_done)
        {
            s_dbg_done = 1;
            printf("[DISP] px_map=%p draw_buf=%p total=%lu\r\n",
                   (void *)px_map, (void *)s_draw_buf, (unsigned long)total);
        }
    }

    rgb565_swap((uint16_t *)px_map, total);

    LCD_SetWindow((uint16_t)area->x1, (uint16_t)area->y1,
                  (uint16_t)area->x2, (uint16_t)area->y2);
    LCD_CS_L();
    LCD_DC_H();

    st = HAL_SPI_Transmit_DMA(&hspi1, px_map, (uint16_t)(total * 2U));
#else
    /* 18bit：逐像素展开成 RGB666 三字节，再发中转缓冲 */
    {
        uint32_t i;
        const uint16_t *src = (const uint16_t *)px_map;
        uint8_t *d = s_tx_buf;

        for (i = 0; i < total; i++)
        {
            uint16_t c = *src++;
            *d++ = (uint8_t)((c >> 8) & 0xF8); /* R */
            *d++ = (uint8_t)((c >> 3) & 0xFC); /* G */
            *d++ = (uint8_t)(c << 3);          /* B */
        }

        LCD_SetWindow((uint16_t)area->x1, (uint16_t)area->y1,
                      (uint16_t)area->x2, (uint16_t)area->y2);
        LCD_CS_L();
        LCD_DC_H();

        st = HAL_SPI_Transmit_DMA(&hspi1, s_tx_buf, (uint16_t)(total * 3U));
    }
#endif

    if (st == HAL_OK)
    {
        uint32_t start_tick = HAL_GetTick();

        while (s_spi1_dma_done == 0u)
        {
            if ((HAL_GetTick() - start_tick) >= 1000u)
            {
                st = HAL_TIMEOUT;
                break;
            }

            vTaskDelay(1u);
        }
    }

    if (st != HAL_OK)
    {
        HAL_SPI_Abort(&hspi1);
    }

    LCD_CS_H();
    SPI1_MutexGive();
    lv_display_flush_ready(disp);
}

void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi == &hspi1)
    {
        s_spi1_dma_done = 1u;
    }
}

void LVGL_PortDispInit(void)
{
    s_disp = lv_display_create(LCD_W, LCD_H);
    /* 单缓冲 PARTIAL。双缓冲要再开 30720 字节，当前余量不够，暂不做。 */
    lv_display_set_buffers(s_disp, s_draw_buf, NULL, MY_DRAW_BUF_SIZE,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, disp_flush);
}
