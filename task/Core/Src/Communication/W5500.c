/* W5500 驱动（精简版）
 *
 * 三个必须遵守的点，都是踩出来的：
 *   1. 一次事务 = 一次 HAL_SPI_TransmitReceive，帧头和数据在同一个 CS 低电平窗口里连着发完。
 *      分成两次 HAL 调用的话，中间 HAL 会关掉 SPE，SCK 上可能多出边沿，芯片就错位。
 *   2. 控制字节的 OM 用固定长度（0x01 = 1 字节）。变长模式靠数时钟判长度，对毛刺零容忍。
 *   3. 命令码和状态值用不同宏前缀（W5500_CMD_* / SOCK_*）。曾经同名覆盖，
 *      LISTEN 实际下发非法命令 0x14，芯片静默丢弃，查了两小时。
 */
#include "Communication/W5500.h"
#include "spi.h"
#include <stdio.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "Communication/LOG.h"
#include "main.h"
#include "usart.h"

extern SPI_HandleTypeDef hspi2;

#define W5500_OM_VAR 0x00 /* 变长：连续读写用 */
#define W5500_OM_1B 0x01  /* 固定 1 字节：单寄存器用 */

#define W5500_IO_MAX 256               /* 单次收发上限 */
static uint8_t s_tx[3 + W5500_IO_MAX]; /* SPI 帧缓冲（帧头 + 数据） */
static uint8_t s_rx[3 + W5500_IO_MAX]; /* SPI 接收缓冲 */
static uint8_t io_buf[W5500_IO_MAX];   /* 用户数据用途，和 SPI 缓冲分开，免得互相踩 */

#define RX_LINE_MAX 64
static char s_line[RX_LINE_MAX]; // 接收缓存
static uint16_t s_line_len;      // 接收缓存长度
static uint8_t s_line_overflow;  // 接收缓存溢出标志

static uint8_t s_pump_en = 1; /* 日志泵默认开 */

static void rx_feed(const uint8_t *p, uint16_t n, uint8_t sn);
static void rx_on_line(uint8_t sn);

/* ---------------- 片选 ---------------- */
//
// @简介：使能 W5500
//
static void W5500_ENABLE(void) { HAL_GPIO_WritePin(W5500_CS_PORT, W5500_CS_PIN, GPIO_PIN_RESET); }
//
// @简介：禁用 W5500
//
static void W5500_DISABLE(void) { HAL_GPIO_WritePin(W5500_CS_PORT, W5500_CS_PIN, GPIO_PIN_SET); }

/* 把 3 字节帧头写进 s_tx 前三位 */
//
// @简介：写入 3 字节帧头
// @param addr 地址
// @param bsb 是否为大端
// @param rwb 是否为读写 0:读 1:写
// @param om 操作模式
//
static void frame_start(uint16_t addr, uint8_t bsb, uint8_t rwb, uint8_t om)
{
    s_tx[0] = (uint8_t)(addr >> 8);
    s_tx[1] = (uint8_t)(addr & 0xFF);
    s_tx[2] = (uint8_t)((bsb << 3) | (rwb << 2) | om); /* BSB | RWB | OM */
}

/* ---------------- 寄存器读写 ---------------- */
//
// @简介：读取单字节寄存器
// @param addr 寄存器地址
// @param bsb 是否为大端
// @return 寄存器值
//
uint8_t W5500_ReadReg8(uint16_t addr, uint8_t bsb)
{
    frame_start(addr, bsb, 0, W5500_OM_1B);
    s_tx[3] = 0xFF;

    W5500_ENABLE();
    HAL_SPI_TransmitReceive(&hspi2, s_tx, s_rx, 4, 10); // 发送 4 字节，接收 4 字节
    W5500_DISABLE();

    return s_rx[3];
}

//
// @简介：写入单字节寄存器
// @param addr 寄存器地址
// @param bsb 是否为大端
// @param val 要写入的值
//
void W5500_WriteReg8(uint16_t addr, uint8_t bsb, uint8_t val)
{
    frame_start(addr, bsb, 1, W5500_OM_1B);
    s_tx[3] = val;

    W5500_ENABLE();
    HAL_SPI_TransmitReceive(&hspi2, s_tx, s_rx, 4, 10);
    W5500_DISABLE();
}

//
// @简介：读取变长寄存器
// @param addr 寄存器地址
// @param bsb 是否为大端
// @param buf 接收缓冲区
// @param len 读取长度
//
void W5500_ReadBurst(uint16_t addr, uint8_t bsb, uint8_t *buf, uint16_t len)
{
    if (len == 0 || len > W5500_IO_MAX)
        return;

    frame_start(addr, bsb, 0, W5500_OM_VAR);
    memset(&s_tx[3], 0xFF, len);

    W5500_ENABLE();
    HAL_SPI_TransmitReceive(&hspi2, s_tx, s_rx, (uint16_t)(3 + len), 100);
    W5500_DISABLE();

    memcpy(buf, &s_rx[3], len);
}

//
// @简介：写入变长寄存器
// @param addr 寄存器地址
// @param bsb  Block Select Bits （块选择位）
// @param buf 要写入的缓冲区
// @param len 写入长度
//
void W5500_WriteBurst(uint16_t addr, uint8_t bsb, const uint8_t *buf, uint16_t len)
{
    if (len == 0 || len > W5500_IO_MAX)
        return;

    frame_start(addr, bsb, 1, W5500_OM_VAR);
    memcpy(&s_tx[3], buf, len);

    W5500_ENABLE();
    HAL_SPI_TransmitReceive(&hspi2, s_tx, s_rx, (uint16_t)(3 + len), 100);
    W5500_DISABLE();
}

/* 16 位寄存器（大端） */
//
// @简介：读取 16 位寄存器
// @param addr 寄存器地址
// @param bsb 是否为大端
// @return 寄存器值
//
static uint16_t read16(uint16_t addr, uint8_t bsb)
{
    uint8_t hi = W5500_ReadReg8(addr, bsb);                 // 高字节
    uint8_t lo = W5500_ReadReg8((uint16_t)(addr + 1), bsb); // 低字节
    return (uint16_t)((hi << 8) | lo);
}

//
// @简介：写入 16 位寄存器
//
static void write16(uint16_t addr, uint8_t bsb, uint16_t val)
{
    W5500_WriteReg8(addr, bsb, (uint8_t)(val >> 8));
    W5500_WriteReg8((uint16_t)(addr + 1), bsb, (uint8_t)(val & 0xFF));
}

/* ---------------- 命令 ---------------- */

/* 等 socket 状态变成期望值，超时返回 1 */
//
// @简介：等待 socket 状态变成期望值，超时返回 1
// @param sn socket 号
// @param want 期望状态
// @param ms 超时时间（毫秒）
// @return 0 成功，1 超时
//
static uint8_t wait_sr(uint8_t sn, uint8_t want, uint16_t ms)
{
    uint8_t bsb = W5500_BSB_SREG(sn);
    while (ms--)
    {
        if (W5500_ReadReg8(Sn_SR, bsb) == want)
            return 0;
        vTaskDelay(pdMS_TO_TICKS(1));
        // 1ms 延时，别把任务挂死
    }
    return 1;
}

/* 发命令 + 等目标状态。
   ★ 不能只等 Sn_CR 清零：命令码非法时芯片同样会把 CR 清零，看着"成功"其实啥也没干。
     必须校验 Sn_SR 真的迁到了目标状态。 */
static uint8_t sock_cmd(uint8_t sn, uint8_t cmd, uint8_t want_sr, uint16_t ms)
{
    W5500_WriteReg8(Sn_CR, W5500_BSB_SREG(sn), cmd);
    return wait_sr(sn, want_sr, ms);
}

/* 发不改变 Sn_SR 的命令（SEND / RECV），只需等 CR 被清掉 */
static void cmd_only(uint8_t sn, uint8_t cmd)
{
    uint8_t bsb = W5500_BSB_SREG(sn);
    uint32_t t0;

    W5500_WriteReg8(Sn_CR, bsb, cmd);
    t0 = HAL_GetTick();
    while (W5500_ReadReg8(Sn_CR, bsb) != 0)
    {
        if ((HAL_GetTick() - t0) > 50)
            break;
        vTaskDelay(1); /* ← 加这一行 */
    }
}

/* ---------------- 初始化 ---------------- */
//
// @简介：初始化 W5500 芯片
// @param hspi2 SPI2 句柄
//
void W5500_Init(void)
{
    HAL_SPI_Init(&hspi2);

    /* 2) CS 空闲高 */
    W5500_DISABLE();
    vTaskDelay(pdMS_TO_TICKS(20));

    /* 3) 软件复位：W5500 的 socket 状态不随 MCU 复位清除，必须让它自己复位一次。
          复位会清掉 IP/MAC，所以 SetNetInfo 必须放在这之后。 */
    W5500_WriteReg8(W5500_REG_MR, W5500_BSB_COMMON, 0x80); // 软件复位
    vTaskDelay(pdMS_TO_TICKS(50));
}

//
// @简介：设置网络信息
// @param mac MAC 地址
// @param ip IP 地址
// @param sn 子网掩码
// @param gw 网关
//
void W5500_SetNetInfo(void)
{
    static const uint8_t mac[6] = {0x00, 0x08, 0xDC, 0x11, 0x22, 0x33};
    static const uint8_t ip[4] = {192, 168, 1, 200};
    static const uint8_t sn[4] = {255, 255, 255, 0};
    static const uint8_t gw[4] = {192, 168, 1, 1};

    W5500_WriteBurst(W5500_REG_SHAR, W5500_BSB_COMMON, mac, 6);
    W5500_WriteBurst(W5500_REG_SIPR, W5500_BSB_COMMON, ip, 4);
    W5500_WriteBurst(W5500_REG_SUBR, W5500_BSB_COMMON, sn, 4);
    W5500_WriteBurst(W5500_REG_GAR, W5500_BSB_COMMON, gw, 4);
}

/* ---------------- TCP 服务端 ---------------- */

/* 返回 0 = 已在监听 */
//
// @简介：打开 TCP 服务端
// @param sn socket 号
// @param sn socket 号
// @param port 端口号
// @return 0 成功，1 失败
//
uint8_t W5500_TcpOpen(uint8_t sn, uint16_t port)
{
    uint8_t bsb = W5500_BSB_SREG(sn);

    sock_cmd(sn, W5500_CMD_CLOSE, SOCK_CLOSED, 100); /* 先确保关干净 */

    write16(Sn_PORT, bsb, port);
    write16(Sn_MSSR, bsb, 1460);       /* TCP 必需，别省 */
    W5500_WriteReg8(Sn_MR, bsb, 0x01); /* TCP */

    if (sock_cmd(sn, W5500_CMD_OPEN, SOCK_INIT, 100))
        return 1;
    if (sock_cmd(sn, W5500_CMD_LISTEN, SOCK_LISTEN, 100))
        return 2;
    return 0;
}

/* ---------------- 任务 ---------------- */

/* 启动W5500任务的配置 */
#define W5500_TASK_STACK 512
#define W5500_TASK_PRIORITY 3
TaskHandle_t W5500_Task_handle;
StackType_t W5500_Task_task_stack[W5500_TASK_STACK]; // 静态任务的任务栈以数组存储
StaticTask_t W5500_Task_tcb;                         // 静态任务的TCB结构体类型
void W5500_Task(void *pvParameters);

static uint8_t s_pump[128]; // 日志泵缓冲区

static void W5500_Task(void *pv);

BaseType_t W5500_TaskCreate(void)
{
    W5500_Task_handle = xTaskCreateStatic(
        (TaskFunction_t)W5500_Task,
        (char *)"W5500_Task",
        (configSTACK_DEPTH_TYPE)W5500_TASK_STACK,
        (void *)NULL,
        (UBaseType_t)W5500_TASK_PRIORITY,     // 任务优先级
        (StackType_t *)W5500_Task_task_stack, // 任务栈的地址  我们创建的任务栈(数组存储)的地址
        (StaticTask_t *)&W5500_Task_tcb);     // 我们创建的tcb的地址

    return (W5500_Task_handle != NULL) ? pdPASS : pdFAIL;
}

/* 把收到的数据原样回发，验证 RX/TX 通路 */
/* static void echo_once(uint8_t sn)
{
    uint8_t  bsb = W5500_BSB_SREG(sn);  //接收发送缓存写指针
    uint16_t len = read16(Sn_RX_RSR, bsb); // 接收缓存剩余空间
    if (len == 0) return;
    if (len > W5500_IO_MAX) len = W5500_IO_MAX;  // 接收缓存剩余空间不能超过最大接收缓存大小

    uint16_t rd = read16(Sn_RX_RD, bsb);  // 接收缓存读地址
    W5500_ReadBurst(rd, W5500_BSB_RXBUF(sn), io_buf, len); // 读取接收缓存数据

    write16(Sn_RX_RD, bsb, (uint16_t)(rd + len)); // 更新接收缓存读指针
    cmd_only(sn, W5500_CMD_RECV);                     // 告诉芯片这段读完了

    W5500_Send(sn, io_buf, len); // 发送数据

    printf("[NET] echo %u bytes\r\n", len);
} */

//
// @简介：发送数据
// @param sn socket 号
// @param buf 数据指针
// @param len 数据长度
// @return 实际发送的字节数
uint16_t W5500_Send(uint8_t sn, const uint8_t *buf, uint16_t len)
{
    uint8_t bsb = W5500_BSB_SREG(sn);
    uint16_t wr, free; // wr 发送缓存写地址 free 发送缓存剩余空间

    /* TODO 1: 状态不是 SOCK_ESTABLISHED 直接 return 0 */
    if (W5500_ReadReg8(Sn_SR, bsb) != SOCK_ESTABLISHED)
        return 0;

    /* TODO 2: free = read16(Sn_TX_FSR, bsb);
               缓冲不够时怎么办？——本课先"能发多少发多少"，
               len > free 就截到 free；free == 0 返回 0 */
    free = read16(Sn_TX_FSR, bsb);
    if (free == 0)
        return 0;
    if (len > free)
        len = free;

    /* TODO 3: wr = read16(Sn_TX_WR, bsb);
               注意写地址 = wr & (2048 - 1)，不是 wr 本身 */
    wr = read16(Sn_TX_WR, bsb); // 接收发送缓存写指针
    wr = wr & (2048 - 1);       // 发送缓存写地址

    /* TODO 4: W5500_WriteBurst(写地址, W5500_BSB_TXBUF(sn), buf, len) */
    W5500_WriteBurst(wr, W5500_BSB_TXBUF(sn), buf, len);

    /* TODO 5: write16(Sn_TX_WR, bsb, wr + len)，再 cmd_only(sn, W5500_CMD_SEND) */
    write16(Sn_TX_WR, bsb, (uint16_t)(wr + len)); // 更新发送缓存写指针
    cmd_only(sn, W5500_CMD_SEND);                 // 发送数据

    return len;
}

//
// @简介：接收数据
// @param sn socket 号
// @param buf 数据指针
// @param len 数据长度
// @return 实际接收的字节数
uint16_t W5500_Recv(uint8_t sn, uint8_t *buf, uint16_t max)
{
    if (max == 0)
        return 0;

    uint8_t bsb = W5500_BSB_SREG(sn); // 接收发送缓存写指针
    uint16_t rr, used;                // rr 接收缓存读地址 used 接收缓存剩余空间

    /* TODO 1: 状态不是 SOCK_ESTABLISHED 直接 return 0 */
    uint8_t sr = W5500_ReadReg8(Sn_SR, bsb);
    if (sr != SOCK_ESTABLISHED && sr != SOCK_CLOSE_WAIT)
        return 0;

    /* TODO 2: used = read16(Sn_RX_RSR, bsb);
               缓冲不够时怎么办？——本课先"能接收多少接收多少"，
               len > used 就截到 used；used == 0 返回 0 */
    used = read16(Sn_RX_RSR, bsb); // 接收缓存剩余空间
    if (used == 0)
        return 0;
    if (max > used)
        max = used;
    if (max > W5500_IO_MAX)
        max = W5500_IO_MAX;

    /* TODO 3: rr = read16(Sn_RX_RD, bsb);
               注意写地址 = rr & (2048 - 1)，不是 rr 本身 */
    rr = read16(Sn_RX_RD, bsb); // 接收发送缓存读指针

    /* TODO 4: W5500_ReadBurst(写地址, W5500_BSB_RXBUF(sn), buf, max) */
    W5500_ReadBurst(rr, W5500_BSB_RXBUF(sn), buf, max);

    /* TODO 5: write16(Sn_RX_RD, bsb, rr + max)，再 cmd_only(sn, W5500_CMD_RECV) */
    write16(Sn_RX_RD, bsb, (uint16_t)(rr + max)); // 更新接收缓存读指针
    cmd_only(sn, W5500_CMD_RECV);                 // 接收数据

    return max;
}

//
// @brief 接收数据
// @param p 数据指针
// @param n 数据长度
static void rx_feed(const uint8_t *p, uint16_t n, uint8_t sn) // 接收数据
{
    if (p == NULL || n <= 0u)
        return;

    for (uint16_t i = 0; i < n; i++)
    {
        uint8_t c = p[i];

        if (c == '\r')
            continue;
        if (c == '\n')
        {
            if (!s_line_overflow) /* 溢出过的半条不许执行 */
            {
                s_line[s_line_len] = '\0'; /* 自己补结尾，才能 strcmp */
                rx_on_line(sn);
            }
            s_line_len = 0; /* ③ 唯一的复位点 */
            s_line_overflow = 0;
            continue;
        }

        if (s_line_len < RX_LINE_MAX - 1) /* ④ 留一格给 '\0' */
            s_line[s_line_len++] = c;
        else
            s_line_overflow = 1; /* 满了一直置位，直到 '\n' */
    }
}

static void rx_on_line(uint8_t sn)
{
    if (s_line_len == 0)
        return;

    if (strcmp(s_line, "LOG ON") == 0)
    {
        s_pump_en = 1;
        W5500_Send(sn, (const uint8_t *)"OK\r\n", 4);
        return;
    }
    if (strcmp(s_line, "LOG OFF") == 0)
    {
        s_pump_en = 0;
        W5500_Send(sn, (const uint8_t *)"OK\r\n", 4);
        return;
    }

    if (strcmp(s_line, "AT") == 0)
    {
        HAL_UART_Transmit(&huart3, (uint8_t *)"AT\r\n", 4, 100);
        printf(">> %s\r\n", s_line); /* 只打日志，不回给 PC 的应答通道 */
        return;
    }
    W5500_Send(sn, (const uint8_t *)"ERR\r\n", 5);
}

static uint8_t rxbuf[256]; /* 搬运桶，和 s_pump 分开 */

static void W5500_Task(void *pv)
{
    uint32_t last_try = HAL_GetTick();

    uint8_t sn = 0;
    uint8_t bsb = W5500_BSB_SREG(sn);

    W5500_Init();
    W5500_SetNetInfo();
    W5500_TcpOpen(sn, 5000);

    for (;;)
    {
        switch (W5500_ReadReg8(Sn_SR, bsb))
        {
        case SOCK_ESTABLISHED:
        {
            /* ① 先收：把芯片环形缓存里的命令搬出来 */
            uint16_t n = W5500_Recv(sn, rxbuf, sizeof(rxbuf));
            if (n)
                rx_feed(rxbuf, n, sn); /* ② 解析：攒行 / 执行命令 */

            /* ③ 再发：把 printf 攒下的日志推出去 */
            if (s_pump_en)
            {
                if (LOG_TakeOverflow()) /* 读并清标志 */
                    W5500_Send(sn, (const uint8_t *)"*** LOG OVERFLOW ***\r\n", 23);

                n = LOG_Get(s_pump, sizeof(s_pump));
                if (n)
                    W5500_Send(sn, s_pump, n);
            }
            break;
        }

        case SOCK_CLOSE_WAIT:
        {
            /* 对端发了 FIN，但缓存里可能还有没取完的字节，先排空再拆 */
            uint16_t n;
            uint8_t guard = 0;
            while (guard++ < 8 && (n = W5500_Recv(sn, rxbuf, sizeof(rxbuf))) > 0)
                rx_feed(rxbuf, n, sn);
            sock_cmd(sn, W5500_CMD_DISCON, SOCK_CLOSED, 100);
            LOG_Flush();
            break;
        }

        case SOCK_CLOSED:
            /* 掉线重连：1 秒一次，不要 50ms 硬重试 */
            if ((HAL_GetTick() - last_try) > 1000)
            {
                last_try = HAL_GetTick();
                W5500_TcpOpen(sn, 5000);
            }
            break;

        default:
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
