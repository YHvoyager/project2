#include "Communication/LOG.h"

/* 环形缓冲区大小。2026-11-29：2048 → 1024（省 1KB RAM）。
 * 消费者是 W5500 的日志泵，每轮都会把数据取走，1KB 足够缓冲一次 printf 高峰；
 * 满了是"丢新 + 置溢出标志"，泵会补一行提示，不会破坏已有日志。
 * ★ 必须是 2 的幂 —— s_head/s_tail 用掩码取模。 */
#define LOG_BUF_SIZE 1024u           // 环形缓冲区大小，1k
#define LOG_MASK (LOG_BUF_SIZE - 1u) // 环形缓冲区掩码，用于快速取模

static uint8_t s_buf[LOG_BUF_SIZE];
static volatile uint16_t s_head; /* 生产者：下一个要写的位置 */
static volatile uint16_t s_tail; /* 消费者：下一个要读的位置 */
static volatile uint8_t s_of;    /* 溢出标志 */

//
// @brief 进入日志缓冲区临界区
//
static uint32_t log_enter(void)
{
    uint32_t p = __get_PRIMASK(); // 保存当前中断屏蔽位
    __disable_irq();              // 禁用中断
    return p;
}

//
// @brief 退出日志缓冲区临界区
// @param p 保存的中断屏蔽位值
//
static void log_leave(uint32_t p)
{
    __set_PRIMASK(p);
}

//
// @brief 向日志缓冲区写入数据
// @param p 数据指针
// @param len 数据长度
//
void LOG_Put(const uint8_t *p, uint16_t len)
{
    uint32_t primask;
    uint16_t used, free;
    uint16_t i;

    if (p == NULL || len <= 0u)
        return;                         /* 校验不占临界区 */
    primask = log_enter();              // 进入临界区
    used = (uint16_t)(s_head - s_tail); /* 模 2^16 减法，回绕自动处理 */
    free = LOG_BUF_SIZE - used;         /* 两个都在 0..2048，绝不会溢出 */
    if (len > free)
    {
        s_of = 1u;
        len = free;
    }
    if (len)
    {
        for (i = 0u; i < len; i++)
        {
            s_buf[(s_head + i) & LOG_MASK] = p[i];
        }
    }
    s_head += len;
    log_leave(primask); // 退出临界区
}

//
// @brief 从日志缓冲区读取数据
// @param dst 目标缓冲区指针
// @param max 最大读取字节数
// @return 实际读取的字节数
//
uint16_t LOG_Get(uint8_t *dst, uint16_t max)
{
    uint32_t primask;
    uint16_t avail, n;
    uint16_t i;

    if (dst == NULL || max == 0u)
        return 0u;

    primask = log_enter(); // 进入临界区
    avail = (uint16_t)(s_head - s_tail);
    if (avail == 0u)
    {
        log_leave(primask); // 退出临界区
        return 0u;
    }
    n = (avail < max) ? avail : max;

    for (i = 0u; i < n; i++)
    {
        dst[i] = s_buf[(s_tail + i) & LOG_MASK];
        if (dst[i] == '\n')
        {
            i++; /* 加上这个换行，tail 才能对齐到下一行开头 */
            break;
        }
    }
    s_tail += i;
    log_leave(primask); // 退出临界区
    return i;
}

//
// @brief 清空日志缓冲区
//
void LOG_Flush(void)
{
    uint32_t primask = log_enter();
    s_tail = s_head;      /* 最省事：tail 追上 head，等于“全部丢弃” */
    s_of   = 0u;
    log_leave(primask);
}

uint8_t LOG_TakeOverflow(void)
{
    uint8_t of;
    uint32_t primask = log_enter();
    of   = s_of;
    s_of = 0u;
    log_leave(primask);
    return of;
}