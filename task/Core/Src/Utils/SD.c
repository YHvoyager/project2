#include "SD.h"
#include "rtc.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include <stdio.h>
#include <string.h> /* memcmp / strlen / memchr */

#define SD_FILE     "0:/record.txt"
#define SD_FILE_OLD "0:/record_old.txt"

/* 表头结尾必须带 CRLF，比对时是逐字节比 —— 少一个 \r 就算格式不符。
 * 表头 = 格式版本：改列名或列顺序，这里跟着改，旧文件会被自动归档。 */
static const char k_sd_header[] = SD_RECORD_COLS "\r\n";
#define SD_HEADER_LEN ((UINT)(sizeof(k_sd_header) - 1u))

static FIL file;

/* ---------------- SD 访问互斥 ----------------
 * ffconf.h 的 _FS_REENTRANT = 0，FatFs 不是线程安全的。
 * 三个任务会碰它：task1（挂载/初始化）、TH 任务（每分钟写 record.txt）、
 * ESP 任务（记住 WiFi 时写 wifi.txt）。不互斥就会把 FAT 写坏。
 *
 * ★ 用【静态】信号量：configTOTAL_HEAP_SIZE 只有 2KB，
 *   动态创建的 mutex 要从里面抠 80 字节，不划算。
 */
static StaticSemaphore_t s_sd_mtx_buf;
static SemaphoreHandle_t s_sd_mtx;

uint8_t SD_Take(uint32_t timeout_ms)
{
    if (s_sd_mtx == NULL)
    {
        return 1u; /* 还没创建（task1 挂载之前），放行 */
    }
    return (xSemaphoreTake(s_sd_mtx, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) ? 1u : 0u;
}

void SD_Give(void)
{
    if (s_sd_mtx != NULL)
    {
        (void)xSemaphoreGive(s_sd_mtx);
    }
}

uint8_t BSP_SD_ReadBlocks(uint32_t *pData, uint32_t ReadAddr,
                          uint32_t NumOfBlocks, uint32_t Timeout)
{
    uint32_t tickstart = HAL_GetTick();

    if (HAL_SD_ReadBlocks_DMA(&hsd, (uint8_t *)pData, ReadAddr, NumOfBlocks) != HAL_OK)
    {
        return MSD_ERROR;
    }
    while (HAL_SD_GetState(&hsd) != HAL_SD_STATE_READY)
    {
        if (HAL_GetTick() - tickstart > Timeout)
        {
            (void)HAL_SD_Abort(&hsd); // 超时，取消读取
            return MSD_ERROR;
        }
    }
    if ((HAL_SD_GetState(&hsd) != HAL_SD_STATE_READY) ||
        (HAL_SD_GetError(&hsd) != HAL_SD_ERROR_NONE))
    {
        return MSD_ERROR;
    }
    return MSD_OK;
}

uint8_t BSP_SD_WriteBlocks(uint32_t *pData, uint32_t WriteAddr,
                           uint32_t NumOfBlocks, uint32_t Timeout)
{
    uint32_t tickstart = HAL_GetTick();

    if (HAL_SD_WriteBlocks_DMA(&hsd, (uint8_t *)pData, WriteAddr, NumOfBlocks) != HAL_OK)
    {
        return MSD_ERROR;
    }

    while (HAL_SD_GetState(&hsd) == HAL_SD_STATE_BUSY)
    {
        if ((HAL_GetTick() - tickstart) > Timeout)
        {
            (void)HAL_SD_Abort(&hsd);
            return MSD_ERROR;
        }
    }

    if ((HAL_SD_GetState(&hsd) != HAL_SD_STATE_READY) ||
        (HAL_SD_GetError(&hsd) != HAL_SD_ERROR_NONE))
    {
        return MSD_ERROR;
    }

    return MSD_OK;
}

/**
  * @brief  检查 record.txt 的表头，必要时归档旧文件并重建
  * @retval HAL_OK / HAL_ERROR
  * @note   ★ 必须在 f_mount 成功之后调用。之前放在 TH 任务开头（t=0），
  *         那时卡还没挂载，f_stat 返回 FR_NOT_READY，表头一次都没写成过 ——
  *         这正是"文件里第一行是旧格式数据、没有列名"的原因。
  */
static HAL_StatusTypeDef sd_init_raw(void)
{
    FILINFO fno;
    UINT    br = 0, bw = 0;
    char    line[SD_HEADER_LEN + 4u];
    FRESULT r;

    r = f_stat(SD_FILE, &fno);
    if (r == FR_OK)
    {
        /* 文件已存在：只读开头那几个字节，和当前表头比 */
        if (f_open(&file, SD_FILE, FA_READ) != FR_OK)
        {
            return HAL_ERROR;
        }
        r = f_read(&file, line, SD_HEADER_LEN, &br);
        (void)f_close(&file);

        if ((r == FR_OK) && (br == SD_HEADER_LEN) &&
            (memcmp(line, k_sd_header, SD_HEADER_LEN) == 0))
        {
            return HAL_OK; /* 格式一致，继续往里追加 */
        }

        /* 格式不一致（旧版 CSV / 空文件 / 被别的工具改过）：
         * 不删数据，改名归档。只保留上一代，免得把卡塞满。 */
        (void)f_unlink(SD_FILE_OLD);
        if (f_rename(SD_FILE, SD_FILE_OLD) != FR_OK)
        {
            return HAL_ERROR;
        }
    }
    else if (r != FR_NO_FILE)
    {
        return HAL_ERROR; /* 没挂载 / 文件系统异常，别在这儿瞎建文件 */
    }

    /* 走到这里：要么本来没文件，要么旧文件已归档 → 新建 + 写表头 */
    if (f_open(&file, SD_FILE, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
    {
        return HAL_ERROR;
    }
    if ((f_write(&file, k_sd_header, SD_HEADER_LEN, &bw) != FR_OK) ||
        (bw != SD_HEADER_LEN))
    {
        (void)f_close(&file);
        return HAL_ERROR;
    }

    return (f_close(&file) == FR_OK) ? HAL_OK : HAL_ERROR;
}

/* 对外入口：建锁（只建一次）+ 加锁执行。
 * 锁必须在这里创建 —— SD_Init 是第一个确定在调度器跑起来之后才碰文件系统的地方，
 * task1 也是它的唯一调用者，建锁不会有竞争。 */
HAL_StatusTypeDef SD_Init(void)
{
    HAL_StatusTypeDef r;

    if (s_sd_mtx == NULL)
    {
        s_sd_mtx = xSemaphoreCreateMutexStatic(&s_sd_mtx_buf);
    }

    if (!SD_Take(3000u))
    {
        printf("[SD] init lock timeout\r\n");
        return HAL_ERROR;
    }

    r = sd_init_raw();
    SD_Give();
    return r;
}

/**
  * @brief  往 record.txt 追加一条：date,time,temp,humi
  * @param  Temp_x10 / Humi_x10  ×10 定点整数（-101 表示 -10.1℃，501 表示 50.1%）
  * @note   每次 open→write→close：close 会顺手把 FAT 表和目录项刷盘，
  *         掉电最多丢当前这一条，不会把文件系统搞坏。
  *         一分钟一条，这个开销可以接受。
  *
  * ★ 为什么收定点整数、不再用 float + "%.1f"：
  *   本工程 Keil 勾了 MicroLIB（useUlib=1），microlib 的 printf 家族
  *   **不支持浮点转换** —— "%.1f" 不会编译报错，运行时输出空字符串，
  *   于是卡里每行的温度、湿度两列都是空的，而 f_write 依然返回 OK，
  *   整套流程看起来"记录成功"。整数拆位拼接既绕开这个坑，
  *   也顺手省掉浮点格式化要的那 200~300 字节栈（本任务栈只有 384 字）。
  */
static uint8_t sd_record_raw(const char *date_str, const char *time_str,
                             int16_t Temp_x10, int16_t Humi_x10)
{
    UINT bw;
    FRESULT res;
    int n;
    char line[48];
    int32_t t_abs, h_abs;
    int t_i, t_f, h_i, h_f;

    if (date_str == NULL)
    {
        date_str = "--";
    }
    if (time_str == NULL)
    {
        time_str = "--";
    }

    /* 拆整数位/小数位。符号单独处理，别指望 "/" 和 "%"：
     * C 的除法向零截断，-101/10 = -10 但 -5/10 = 0，
     * 于是 -0.5℃ 会被拼成 "0.5"（正负号丢了，还看不出来）。
     * 所以先取绝对值再拆，负号在下面 snprintf 的格式串里单独带。 */
    t_abs = (Temp_x10 < 0) ? -(int32_t)Temp_x10 : (int32_t)Temp_x10;
    h_abs = (Humi_x10 < 0) ? -(int32_t)Humi_x10 : (int32_t)Humi_x10;
    t_i = (int)(t_abs / 10);
    t_f = (int)(t_abs % 10);
    h_i = (int)(h_abs / 10);
    h_f = (int)(h_abs % 10);

    /* 用 snprintf 而不是 sprintf：格式改长（比如以后加一列）也不会越界 */
    n = snprintf(line, sizeof(line), "%s,%s,%s%d.%d,%d.%d\r\n",
                 date_str, time_str,
                 (Temp_x10 < 0) ? "-" : "",
                 t_i, t_f, h_i, h_f);
    if ((n <= 0) || (n >= (int)sizeof(line)))
    {
        return MSD_ERROR;
    }

    /* FA_OPEN_APPEND 内部已定位到末尾，省掉 f_lseek */
    res = f_open(&file, SD_FILE, FA_OPEN_APPEND | FA_WRITE | FA_READ);
    if (res != FR_OK)
    {
        return MSD_ERROR;
    }

    res = f_write(&file, line, (UINT)n, &bw); /* ← 必须接返回值 */
    if (res != FR_OK || bw != (UINT)n)        /* 两个都要查 */
    {
        (void)f_close(&file);
        return MSD_ERROR;
    }

    return (f_close(&file) == FR_OK) ? MSD_OK : MSD_ERROR;
}

/* 对外入口：整段 open→write→close 期间持有 SD 锁。
 * 不锁的话，ESP 任务正好在写 wifi.txt，两边的 f_open 会共用
 * 同一个 static FIL 句柄和 FatFs 的全局窗口缓冲，FAT 表直接写花。 */
uint8_t SD_Record(const char *date_str, const char *time_str,
                  int16_t Temp_x10, int16_t Humi_x10)
{
    uint8_t r;

    if (!SD_Take(2000u))
    {
        printf("[SD] record lock timeout\r\n");
        return MSD_ERROR;
    }

    r = sd_record_raw(date_str, time_str, Temp_x10, Humi_x10);
    SD_Give();
    return r;
}

uint8_t DataRecord(TH_Value_t *value)
{
    uint16_t year = 0;
    uint8_t  mon = 0, day = 0, hh = 0, mi = 0, ss = 0;
    char     dstr[12]; /* "2026-11-29" + NUL */
    char     tstr[10]; /* "15:31:07"  + NUL */

    if (value == NULL)
    {
        return MSD_ERROR;
    }

    /* 时间取 RTC，日期/时间分两列。读不到就两列都写 "--"。 */
    if (RTC_GetDateTime(&year, &mon, &day, &hh, &mi, &ss, NULL) == HAL_OK)
    {
        (void)snprintf(dstr, sizeof(dstr), "%04u-%02u-%02u",
                       (unsigned)year, (unsigned)mon, (unsigned)day);
        (void)snprintf(tstr, sizeof(tstr), "%02u:%02u:%02u",
                       (unsigned)hh, (unsigned)mi, (unsigned)ss);
    }
    else
    {
        (void)snprintf(dstr, sizeof(dstr), "--");
        (void)snprintf(tstr, sizeof(tstr), "--");
    }

    return SD_Record(dstr, tstr, value->Temp_x10, value->Humi_x10);
}

/* ==================================================================
 * 最近记录内存环（给 UI 折线图用）
 *
 * 为什么不让 LVGL 任务直接读 record.txt：
 *   ① FatFs 默认不是线程安全的，TH 任务每分钟会 f_open/f_write/f_close，
 *      UI 同时读文件可能撞坏 FAT 表；
 *   ② 重新烧录后要“立刻看到历史”，必须在上电挂载后把最近 N 条读进 RAM。
 *      用内存环 + 版本号交接，UI 任务什么时候启动都能拿到完整快照。
 *
 * 时间只存 HH:MM（1 分钟一条，tooltip 够用）；跨天也只是时间回绕，
 * 30 分钟窗口内不会混淆。RTC 没对时 time_valid=0，曲线照画。
 * ================================================================== */
static SD_HistoryItem_t s_hist[SD_HISTORY_CAP];
static uint32_t s_hist_head;    /* 下一条写入位置 */
static uint32_t s_hist_count;   /* 当前有效条数，0..SD_HISTORY_CAP */
static uint32_t s_hist_version; /* 每次变化 +1，UI 轮询用 */

/* 只在 task 上下文调用（本工程没有在中断里记录温湿度的路径） */
void SD_HistoryPush(int16_t Temp_x10, int16_t Humi_x10)
{
    SD_HistoryItem_t it;
    uint16_t year = 0u;
    uint8_t mon = 0u, day = 0u, hh = 0u, mi = 0u, ss = 0u;

    it.Temp_x10 = Temp_x10;
    it.Humi_x10 = Humi_x10;
    it.hh = 0u;
    it.mm = 0u;
    it.time_valid = 0u;
    it.rsv = 0u;

    /* 时间只影响 tooltip；RTC 不可用时数值照样入环，不影响曲线 */
    if (RTC_GetDateTime(&year, &mon, &day, &hh, &mi, &ss, NULL) == HAL_OK)
    {
        it.hh = hh;
        it.mm = mi;
        it.time_valid = 1u;
    }

    taskENTER_CRITICAL();
    s_hist[s_hist_head] = it;
    s_hist_head++;
    if (s_hist_head >= SD_HISTORY_CAP)
    {
        s_hist_head = 0u;
    }
    if (s_hist_count < SD_HISTORY_CAP)
    {
        s_hist_count++;
    }
    s_hist_version++;
    taskEXIT_CRITICAL();
}

uint32_t SD_HistoryVersion(void)
{
    uint32_t v;

    taskENTER_CRITICAL();
    v = s_hist_version;
    taskEXIT_CRITICAL();

    return v;
}

uint32_t SD_HistorySnapshot(SD_HistoryItem_t *out, uint32_t max_points)
{
    uint32_t n, skip, first, i;

    if (out == NULL || max_points == 0u)
    {
        return 0u;
    }
    if (max_points > SD_HISTORY_CAP)
    {
        max_points = SD_HISTORY_CAP;
    }

    taskENTER_CRITICAL();
    n = (s_hist_count < max_points) ? s_hist_count : max_points;
    skip = s_hist_count - n; /* 只要最新的 n 条 */
    first = (s_hist_head + SD_HISTORY_CAP - s_hist_count + skip) % SD_HISTORY_CAP;
    for (i = 0u; i < n; i++)
    {
        out[i] = s_hist[(first + i) % SD_HISTORY_CAP];
    }
    taskEXIT_CRITICAL();

    return n;
}

/* ---------------- record.txt 尾部解析 ---------------- */

static uint8_t sd_is_digit(char c)
{
    return (uint8_t)((c >= '0') && (c <= '9'));
}

/* "15:31:07" → hh/mm；"--" 或其他内容返回 0 */
static uint8_t sd_parse_time(const char *p, const char *end,
                             uint8_t *hh, uint8_t *mm)
{
    uint8_t h, m;

    if ((end - p) < 8)
    {
        return 0u;
    }
    if (!sd_is_digit(p[0]) || !sd_is_digit(p[1]) || (p[2] != ':') ||
        !sd_is_digit(p[3]) || !sd_is_digit(p[4]) || (p[5] != ':') ||
        !sd_is_digit(p[6]) || !sd_is_digit(p[7]))
    {
        return 0u;
    }

    h = (uint8_t)((p[0] - '0') * 10 + (p[1] - '0'));
    m = (uint8_t)((p[3] - '0') * 10 + (p[4] - '0'));
    if ((h > 23u) || (m > 59u))
    {
        return 0u;
    }

    *hh = h;
    *mm = m;
    return 1u;
}

/* "26.4" / "-10.1" → ×10 定点；只取一位小数，和 SD_Record 的格式一致 */
static uint8_t sd_parse_fixed1(const char *p, const char *end, int32_t *out)
{
    int32_t sign = 1;
    int32_t ip = 0;
    int32_t fp = 0;
    uint8_t any = 0u;

    if ((p < end) && (*p == '-'))
    {
        sign = -1;
        p++;
    }
    while ((p < end) && sd_is_digit(*p))
    {
        ip = ip * 10 + (int32_t)(*p - '0');
        p++;
        any = 1u;
    }
    if (any == 0u)
    {
        return 0u;
    }
    if ((p < end) && (*p == '.'))
    {
        p++;
        if ((p < end) && sd_is_digit(*p))
        {
            fp = (int32_t)(*p - '0');
        }
    }

    *out = sign * (ip * 10 + fp);
    return 1u;
}

/* 解析一行（不含 \r\n）：date,time,temp_c,humi_rh */
static uint8_t sd_parse_record_line(const char *line, const char *end,
                                    SD_HistoryItem_t *it)
{
    const char *p = line;
    const char *c1, *c2, *c3;
    int32_t temp, humi;

    c1 = (const char *)memchr(p, ',', (size_t)(end - p));
    if (c1 == NULL)
    {
        return 0u;
    }
    p = c1 + 1;

    c2 = (const char *)memchr(p, ',', (size_t)(end - p));
    if (c2 == NULL)
    {
        return 0u;
    }
    it->hh = 0u;
    it->mm = 0u;
    it->time_valid = 0u;
    if (sd_parse_time(p, c2, &it->hh, &it->mm) != 0u)
    {
        it->time_valid = 1u;
    }
    p = c2 + 1;

    c3 = (const char *)memchr(p, ',', (size_t)(end - p));
    if (c3 == NULL)
    {
        return 0u;
    }
    if (sd_parse_fixed1(p, c3, &temp) == 0u)
    {
        return 0u;
    }
    p = c3 + 1;
    if (sd_parse_fixed1(p, end, &humi) == 0u)
    {
        return 0u;
    }

    /* 和采集任务的门限一致：越限行不画，免得一个坏点把量程拉爆 */
    if ((temp < -400) || (temp > 800) || (humi < 0) || (humi > 1000))
    {
        return 0u;
    }

    it->Temp_x10 = (int16_t)temp;
    it->Humi_x10 = (int16_t)humi;
    it->rsv = 0u;
    return 1u;
}

/* 只读文件尾部一小段。30 行 × 最长约 33 字节 ≈ 990 字节，1KB 够用；
 * 不做全文件扫描，卡里存了几年也不会拖慢上电。 */
static char s_hist_tail[1024];
static SD_HistoryItem_t s_hist_load[SD_HISTORY_CAP];

static uint32_t sd_hist_load_raw(uint32_t max_points);

/* 对外入口：读历史也要持锁。
 * 它虽然用的是自己的 FIL 变量（不是全局那个 static file），
 * 但 FatFs 的「窗口缓冲」和 FAT 表缓存是整个盘共享的，仍然会踩。 */
uint32_t SD_HistoryLoad(uint32_t max_points)
{
    uint32_t r;

    if (!SD_Take(3000u))
    {
        printf("[SD] history lock timeout\r\n");
        return 0u;
    }

    r = sd_hist_load_raw(max_points);
    SD_Give();
    return r;
}

static uint32_t sd_hist_load_raw(uint32_t max_points)
{
    FIL f;
    FRESULT fr;
    FSIZE_t fsize, start, remain;
    UINT br = 0u, n;
    uint32_t want, seen = 0u, got, first, i;
    const char *end, *p, *nl, *line_end;

    if (max_points == 0u)
    {
        return 0u;
    }
    want = (max_points > SD_HISTORY_CAP) ? SD_HISTORY_CAP : max_points;

    fr = f_open(&f, SD_FILE, FA_READ);
    if (fr != FR_OK)
    {
        return 0u;
    }

    fsize = f_size(&f);
    if (fsize <= (FSIZE_t)SD_HEADER_LEN)
    {
        (void)f_close(&f);
        return 0u; /* 只有表头，没有历史记录 */
    }

    remain = fsize - (FSIZE_t)SD_HEADER_LEN;
    n = (remain > (FSIZE_t)(sizeof(s_hist_tail) - 1u))
            ? (UINT)(sizeof(s_hist_tail) - 1u)
            : (UINT)remain;
    start = fsize - (FSIZE_t)n;

    if ((f_lseek(&f, start) != FR_OK) ||
        (f_read(&f, s_hist_tail, n, &br) != FR_OK))
    {
        (void)f_close(&f);
        return 0u;
    }
    (void)f_close(&f);

    s_hist_tail[br] = '\0';
    end = s_hist_tail + br;
    p = s_hist_tail;

    /* 从文件中间开始读时，第一行可能是半截，丢掉 */
    if (start > (FSIZE_t)SD_HEADER_LEN)
    {
        nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (nl == NULL)
        {
            return 0u;
        }
        p = nl + 1;
    }

    /* 缓冲区里可能多于 30 行：环形收集，最后只留最新的 want 条。
     * 没有 \n 结尾的最后一行视为掉电写了一半，直接丢弃。 */
    while (p < end)
    {
        nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (nl == NULL)
        {
            break;
        }
        line_end = nl;
        if ((line_end > p) && (line_end[-1] == '\r'))
        {
            line_end--;
        }
        if (sd_parse_record_line(p, line_end, &s_hist_load[seen % want]) != 0u)
        {
            seen++;
        }
        p = nl + 1;
    }

    if (seen == 0u)
    {
        return 0u;
    }

    got = (seen < want) ? seen : want;
    first = (seen > want) ? (seen % want) : 0u; /* seen==want 时环正好从头开始 */

    /* 一次性替换内存环，避免 UI 看到“只装了一半”的中间态 */
    taskENTER_CRITICAL();
    s_hist_head = 0u;
    s_hist_count = 0u;
    for (i = 0u; i < got; i++)
    {
        s_hist[s_hist_head] = s_hist_load[(first + i) % want];
        s_hist_head++;
        if (s_hist_head >= SD_HISTORY_CAP)
        {
            s_hist_head = 0u; /* 装满 30 条后下一次从 0 覆盖 */
        }
    }
    s_hist_count = got;
    s_hist_version++;
    taskEXIT_CRITICAL();

    return got;
}
