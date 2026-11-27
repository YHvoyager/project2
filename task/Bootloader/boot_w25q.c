#include "stm32f4xx.h"

#define W25_CS_PORT GPIOB
#define W25_CS_PIN GPIO_PIN_0

#define W25_PAGE_SIZE 256u      /* 页编程一次最多 256 字节，不能跨页 */

static SPI_HandleTypeDef hspi1;
volatile uint32_t g_w25q_id; /* ★ 调试就看这一个变量 */

/* 写能力（下面实现），OTA 搬完固件清标志时也会用到 */
void w25_read(uint32_t addr, uint8_t *buf, uint16_t len);
void w25_erase_sector(uint32_t addr);
void w25_write(uint32_t addr, const uint8_t *buf, uint32_t len);
uint32_t w25_write_selftest(void);

static void boot_spi1_init(void)
{
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_SPI1_CLK_ENABLE();

    GPIO_InitTypeDef gi = {0};

    /* CS：先置高，再切输出 */
    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_SET);
    gi.Pin   = W25_CS_PIN;
    gi.Mode  = GPIO_MODE_OUTPUT_PP;
    gi.Pull  = GPIO_NOPULL;
    gi.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(W25_CS_PORT, &gi);

    /* SCK=PB3  MISO=PB4  MOSI=PB5 */
    gi.Pin       = GPIO_PIN_3 | GPIO_PIN_4 | GPIO_PIN_5;
    gi.Mode      = GPIO_MODE_AF_PP;
    gi.Alternate = GPIO_AF5_SPI1;
    HAL_GPIO_Init(GPIOB, &gi);

    hspi1.Instance            = SPI1;
    hspi1.Init.Mode           = SPI_MODE_MASTER;
    hspi1.Init.Direction      = SPI_DIRECTION_2LINES;
    hspi1.Init.DataSize       = SPI_DATASIZE_8BIT;
    hspi1.Init.CLKPolarity    = SPI_POLARITY_LOW;
    hspi1.Init.CLKPhase       = SPI_PHASE_1EDGE;
    hspi1.Init.NSS            = SPI_NSS_SOFT;
    hspi1.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_8;   /* 10.5 MHz，先求通 */
    hspi1.Init.FirstBit       = SPI_FIRSTBIT_MSB;
    hspi1.Init.TIMode         = SPI_TIMODE_DISABLE;
    hspi1.Init.CRCCalculation = SPI_CRCCALCULATION_DISABLE;
    hspi1.Init.CRCPolynomial  = 10;

    if (HAL_SPI_Init(&hspi1) != HAL_OK)
    {
        while (1) { }     /* 调试期停住，方便发现 */
    }
}

volatile uint32_t g_w25_st_tx;
volatile uint32_t g_w25_st_rx;

uint32_t w25_read_id(void)
{
    uint8_t cmd = 0x9F;
    uint8_t id[3] = {0, 0, 0};

    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_RESET);

    g_w25_st_tx = (uint32_t)HAL_SPI_Transmit(&hspi1, &cmd, 1, 100);
    g_w25_st_rx = (uint32_t)HAL_SPI_Receive (&hspi1, id, 3, 100);

    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_SET);

    return ((uint32_t)id[0] << 16) | ((uint32_t)id[1] << 8) | (uint32_t)id[2];
}

void boot_w25q_init(void)
{
    boot_spi1_init();          /* ★ 必须先初始化 SPI，否则 HAL_SPI_* 一律返回 HAL_BUSY */
    g_w25q_id = w25_read_id();
}

/* 读 W25Q16 任意地址的连续数据（OTA 搬固件就靠它）
 *
 * 时序：CS↓ → 命令 0x03 → 24 位地址（高位先发） → 连续时钟读出 len 字节 → CS↑
 *   - 地址是 24 位，所以 W25Q16 的 2MB 空间够用（0x000000 ~ 0x1FFFFF）
 *   - CS 必须从头发到尾，中途抬高整个命令立即作废
 *   - 读的时候 MOSI 上发什么芯片都不看，HAL_SPI_Receive 内部会发哑字节来产生时钟
 */
void w25_read(uint32_t addr, uint8_t *buf, uint16_t len)
{
    uint8_t cmd[4];

    cmd[0] = 0x03u;                    /* READ DATA */
    cmd[1] = (uint8_t)(addr >> 16);    /* 地址高字节 */
    cmd[2] = (uint8_t)(addr >> 8);
    cmd[3] = (uint8_t)(addr);          /* 地址低字节 */

    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_RESET);

    HAL_SPI_Transmit(&hspi1, cmd, 4u, 100u);   /* 命令 + 3 字节地址 */
    HAL_SPI_Receive(&hspi1, buf, len, 100u);   /* 连续读出 */

    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_SET);
}

/* ============================================================
 * 写能力：擦 4KB 扇区 / 按页写 / 等忙
 *
 * 三条规则（违反任何一条都会静默失败，读回来是 0xFF 或旧数据）：
 *   1. 每次擦或写之前，必须先发 0x06 (Write Enable)，否则芯片直接忽略；
 *      操作完成后 WEL 位会自动清掉，所以每次都要重新发
 *   2. 一次 page program 最多 256 字节，而且不能跨页边界（地址低 8 位为 0 处是新页）
 *   3. 擦和写都是"异步"的：命令发完芯片内部还在忙，必须轮询状态寄存器 bit0
 *      等到 0 才能发下一个命令（4KB 擦除典型 45ms，最大 400ms）
 * ============================================================ */

static void w25_wait_busy(void)
{
    uint8_t cmd = 0x05u;   /* Read Status Register-1 */
    uint8_t st  = 0x01u;
    uint32_t guard = 0u;

    while ((st & 0x01u) != 0u)
    {
        HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_RESET);
        HAL_SPI_Transmit(&hspi1, &cmd, 1u, 100u);
        HAL_SPI_Receive(&hspi1, &st, 1u, 100u);
        HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_SET);

        if (++guard > 2000000u)   /* 防死等：芯片异常时不要卡死 bootloader */
        {
            break;
        }
    }
}

static void w25_write_enable(void)
{
    uint8_t cmd = 0x06u;

    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_RESET);
    HAL_SPI_Transmit(&hspi1, &cmd, 1u, 100u);
    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_SET);
}

/* 擦除 4KB 扇区（地址所在的扇区） */
void w25_erase_sector(uint32_t addr)
{
    uint8_t cmd[4];

    w25_write_enable();

    cmd[0] = 0x20u;                    /* Sector Erase (4KB) */
    cmd[1] = (uint8_t)(addr >> 16);
    cmd[2] = (uint8_t)(addr >> 8);
    cmd[3] = (uint8_t)(addr);

    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_RESET);
    HAL_SPI_Transmit(&hspi1, cmd, 4u, 100u);
    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_SET);

    w25_wait_busy();
}

/* 写一页（len ≤ 256，且不能跨页） */
static void w25_page_program(uint32_t addr, const uint8_t *buf, uint16_t len)
{
    uint8_t cmd[4];

    w25_write_enable();

    cmd[0] = 0x02u;                    /* Page Program */
    cmd[1] = (uint8_t)(addr >> 16);
    cmd[2] = (uint8_t)(addr >> 8);
    cmd[3] = (uint8_t)(addr);

    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_RESET);
    HAL_SPI_Transmit(&hspi1, cmd, 4u, 100u);
    HAL_SPI_Transmit(&hspi1, (uint8_t *)buf, len, 100u);
    HAL_GPIO_WritePin(W25_CS_PORT, W25_CS_PIN, GPIO_PIN_SET);

    w25_wait_busy();
}

/* 任意长度写：内部按"不跨页"自动切分，调用者不用管页边界 */
void w25_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    while (len > 0u)
    {
        uint16_t page_room = (uint16_t)(W25_PAGE_SIZE - (addr & (W25_PAGE_SIZE - 1u)));
        uint16_t n = (len < page_room) ? (uint16_t)len : page_room;

        w25_page_program(addr, buf, n);

        addr += n;
        buf  += n;
        len  -= n;
    }
}

/* ============================================================
 * 写能力自测：擦 0x1FF000（最后 4KB，将来放升级标志）→ 写 8 字节 → 读回比对
 * 返回 0 = 通过；1 = 读回不符
 * ============================================================ */
volatile uint32_t g_w25w_test_result;
volatile uint8_t  g_w25w_rd[8];

uint32_t w25_write_selftest(void)
{
    static const uint8_t pat[8] = {0x11u, 0x22u, 0x33u, 0x44u,
                                   0x55u, 0x66u, 0x77u, 0x88u};
    const uint32_t base = 0x1FF000u;   /* W25Q16 的最后一个 4KB 扇区 */
    uint32_t i;

    w25_erase_sector(base);
    w25_write(base, pat, 8u);
    w25_read(base, (uint8_t *)g_w25w_rd, 8u);

    for (i = 0u; i < 8u; i++)
    {
        if (g_w25w_rd[i] != pat[i])
        {
            g_w25w_test_result = 1u;
            return 1u;
        }
    }

    g_w25w_test_result = 0u;
    return 0u;
}