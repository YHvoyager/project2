# CRC32 与固件头技术文档（OTA 第 2 步）

> 适用工程：`task/`（STM32F407VET6 + FreeRTOS + LVGL 9.2.2 + W5500 + ESP-12S）
> 上游文档：[ESP12S-WiFi-OTA实现路线](ESP12S-WiFi-OTA实现路线.md) 第 6 节「第 2 步」
> 前置条件：[W25Q16 驱动与 SPI1 互斥](W25Q16-驱动与SPI1互斥技术文档.md) 已验证（ID / 擦 / 写 / 断电保持四项全过）
> 性质：**施工图**。只给结构、字节布局、接口签名、坑和验收判据；函数实现按约定自己敲。
> 最后更新：2026-11-24
>
> ✅ **本步已实现并验收**（22 项上板 PASS）。实现细节、踩坑记录与实测数据见
> [CRC32与固件头-实现与验收记录](CRC32与固件头-实现与验收记录.md)。
> 本文保留为"设计依据"，两者是"图纸 vs 竣工报告"的关系。

---

## 0. 这一步的边界

| 交付物 | 路径 |
|---|---|
| CRC32 实现 | `task/Core/Src/Utils/CRC32.c` |
| CRC32 接口 | `task/Core/Inc/Utils/CRC32.h` |
| 固件头（Bootloader 与 App 共用的唯一定义） | `task/Core/Inc/Boot/fw_header.h` |
| 分区表更新 | 改 `task/Core/Inc/board_flash_map.h`（见第 7 节） |
| 上位机打包脚本 | `task/tools/make_fw.py`（建议位置，仓库里暂无 tools 目录） |
| 自测向量 | `CRC32_SELFTEST` 宏控，跑完就关 |

**本步不做**：Bootloader 工程、分区迁移（`.sct` / IROM1 / `VECT_TAB_OFFSET`）、ESP 连网、分块协议、搬移。这些是第 3 步以后的事。第 2 步全程在现有 App 里跑，**零烧砖风险**。

**验收判据**

- [ ] PC `zlib.crc32(fw.bin)` 与 STM32 对同一份数据算出的值一致（逐位相等，不是"看起来差不多"）
- [ ] 分段算（每次 1 KB）与一次算完结果相同
- [ ] `sizeof(fw_header_t) == 32` 编译期成立
- [ ] 头写入 `0x000000` 后断电重启，读回字段完整、`state` 仍正确
- [ ] 4 条标准向量全过（见 3.2）

---

## 1. 为什么不用 STM32 的硬件 CRC 外设

F407 有 CRC 外设，但**和 zlib 不是同一个算法**：

| 项 | STM32F4 CRC 外设 | CRC-32/ISO-HDLC（zlib） |
|---|---|---|
| 多项式 | 固定 `0x04C11DB7`，写死不可改 | `0x04C11DB7` |
| 输入反射（refin） | 无 | **有**（等效多项式 `0xEDB88320`） |
| 输出反射（refout） | 无 | **有** |
| 初值 | 可写 `CRC->INIT` | `0xFFFFFFFF` |
| 末尾异或 | 无 | **`0xFFFFFFFF`** |

要在硬件上凑出 zlib 结果，得对每个字节做 8 次位反转再喂进去，再把结果反转一次。**反比查表慢**，而且 CRC 外设是单实例：Bootloader 和 App 各用一份、中断里插一脚就会把中间值搅乱。查表法一行内层循环解决，还不用关中断。

**结论：软件查表法。** 代价是 1 KB 常量表进 Flash（261 KB → 262 KB，可忽略）和计算时间（324 KB @168 MHz 约 **10–15 ms**，比一次扇区擦除还短）。

---

## 2. 算法参数（写死，不许改）

| 参数 | 值 |
|---|---|
| 名称 | CRC-32/ISO-HDLC（= zlib / PNG / Ethernet 用的那个） |
| poly（反射） | `0xEDB88320` |
| init | `0xFFFFFFFF` |
| refin / refout | true / true |
| xorout | `0xFFFFFFFF` |
| check（`"123456789"`） | **`0xCBF43926`** |

内层一行（`crc` 始终保存**未做末尾异或**的中间值）：

```c
crc = crc32_table[(crc ^ (uint32_t)*p++) & 0xFFu] ^ (crc >> 8);
```

### 2.1 标准向量（已用 Python `zlib` 逐个核对，可直接抄进自测）

| 输入 | 期望值 |
|---|---|
| `""`（长度 0） | `0x00000000` |
| `"a"` | `0xE8B7BE43` |
| `"123456789"` | `0xCBF43926` |
| `"The quick brown fox jumps over the lazy dog"` | `0x414FA339` |

第一条尤其重要：**空输入的 CRT 是 0 而不是 0xFFFFFFFF**，`Final` 忘了异或就会得到 `0xFFFFFFFF`，一眼可辨。

---

## 3. 接口设计

必须支持**分段累加**——镜像是一块一块进来的，不可能等收完再算；Bootloader 校验 W25 里的镜像也只能分块读。

```c
#ifndef __CRC32_H
#define __CRC32_H

#include <stdint.h>

typedef struct
{
    uint32_t crc;      /* 中间值，初值 0xFFFFFFFF，保存的是"未异或"的形态 */
    uint32_t total;    /* 累计字节数，用于和 fw_header.size 对账 */
} crc32_ctx_t;

void     CRC32_Init(crc32_ctx_t *ctx);
void     CRC32_Update(crc32_ctx_t *ctx, const void *data, uint32_t len);
uint32_t CRC32_Final(const crc32_ctx_t *ctx);   /* 内部做 ^0xFFFFFFFF，不改 ctx */
uint32_t CRC32_Calc(const void *data, uint32_t len);  /* 一次性：Init+Update+Final */

#endif
```

实现要点：

1. `CRC32_Init` 置 `crc = 0xFFFFFFFFu; total = 0u;`。**可复用**：同一个 ctx 想再算一份，重新 Init 即可。
2. `CRC32_Update` 里先判 `data == NULL || len == 0u` 直接返回，避免 0 长度块把调用方坑死（分块协议最后一帧可能就是 0 长度）。
3. `CRC32_Final` 接 `const` 指针，返回 `ctx->crc ^ 0xFFFFFFFFu`。**不要在 Final 里改 ctx**，否则同一份数据算两次结果不同。
4. `total` 用 `uint32_t` 累加，324 KB 远不到 4 GB，够用；但别把它当长度校验的唯一手段。
5. **表必须 `static const` 放在 `CRC32.c` 里**，别放头文件——放头文件会被每个 include 的编译单元各复制一份，AC5 不会帮你合并。

### 3.1 表怎么生成

三种做法，选第三种：

| 做法 | 评价 |
|---|---|
| 上电时用多项式循环生成 | 省 1 KB Flash，启动多约 1 ms，但每次复位都算一遍，没必要 |
| 头文件里宏展开 | 编译变慢、可读性差 |
| **常量表直接抄进 `.c`** | **推荐**，1 KB 换零启动开销 |

生成脚本（跑一次，把输出粘进 `CRC32.c`）：

```python
tab = []
for i in range(256):
    c = i
    for _ in range(8):
        c = (c >> 1) ^ 0xEDB88320 if c & 1 else c >> 1
    tab.append(c)
for r in range(0, 256, 4):
    print("    " + ", ".join("0x%08Xu" % v for v in tab[r:r+4]) + ",")
```

AC5 是 C89 默认，注意：**变量声明写在块首**、数组最后一项别留逗号（C89 允许，但保持干净）。

### 3.2 自测开关

```c
#define CRC32_SELFTEST  0   /* 平时 0；改 1 后调 CRC32_SelfTest()，过了就改回来 */
```

把第 2.1 节 4 条向量逐条比对，打印 `PASS/FAIL`。这条与业务无关的代码**不要留在产品路径里**——参考 `main.c` 里 `LCD_BOOT_SELFTEST` 的处理方式（宏控 + 保留代码）。

---

## 4. 固件头 `fw_header.h`

### 4.1 字节布局（写在 W25 的 `0x000000`）

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0–3 | 4 | `magic` | `0x50555746`，小端存储即 `46 55 57 50` = ASCII `"FWUP"` |
| 4–7 | 4 | `version` | `0xMMmmpp`，当前 `v0.1.0` → `0x000100` |
| 8–11 | 4 | `size` | 镜像字节数（**不含头**），当前固件 324,224 |
| 12–15 | 4 | `crc32` | 镜像 CRC32（PC 端预先算好） |
| 16 | 1 | `state` | 见 4.2 |
| 17–19 | 3 | `rsv[3]` | 保持擦除态 `0xFF`，见 4.3 |
| 20–23 | 4 | `timestamp` | Unix 秒，仅记录，不参与判断 |
| 24–31 | 8 | `rsv2[8]` | 保持擦除态 `0xFF` |

总长 **32 B，恰好 4 字节对齐，无填充**，可以直接 `memcpy` 到 W25 页首（`0x000000` 是页 0 的首地址，32 ≤ 256，单页内写完，不会跨页）。

### 4.2 结构体与编译期断言

```c
#include <stdint.h>

#define FW_HDR_MAGIC   0x50555746u   /* "FWUP" */

typedef enum
{
    FW_STATE_EMPTY   = 0xFFu,  /* 擦除后 / 无效 */
    FW_STATE_RECV    = 0x00u,  /* 接收中，镜像不完整 */
    FW_STATE_PENDING = 0x01u,  /* 完整 + 校验通过，等 Bootloader 搬 */
    FW_STATE_DONE    = 0x02u   /* 已搬完 + 二次校验通过 */
} fw_state_t;

typedef struct
{
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t crc32;
    uint8_t  state;
    uint8_t  rsv[3];
    uint32_t timestamp;
    uint8_t  rsv2[8];
} fw_header_t;

/* AC5 没有 _Static_assert，用负长度数组在编译期炸 */
typedef char fw_header_size_must_be_32[(sizeof(fw_header_t) == 32u) ? 1 : -1];
```

`sizeof` 复核：`0+4+4+4+4+1+3=20`，`timestamp` 对齐到 20（20 % 4 == 0，不产生填充），`20+4+8=32`，对齐 4 → **32**。

### 4.3 为什么 rsv 区要留 `0xFF` 而不是写 0

W25 编程只能把位从 **1 改成 0**，写 `0x00` 之后这块位就永久死了（要恢复只能整扇区擦）。未来要加字段（比如签名、分段数、镜像类型）时，`0xFF` 还能program 出新值，`0x00` 就彻底没得用。

所以写头时**先把 32 B 缓冲整个 memset 成 `0xFF`，再填字段**，不要 `memset(..., 0, ...)`。这不是洁癖——头是整个升级流程里唯一"以后一定会改结构"的东西。

### 4.4 state 的迁移与"必须擦扇区"

| 迁移 | 位运算可行性 | 动作 |
|---|---|---|
| `0xFF` → `0x00` | `0b11111111` → `0b00000000`，全是 1→0 | 直接编程，不用擦 |
| `0x00` → `0x01` | bit0 需要 **0→1** | **不能编程**，必须擦整扇区后重写 |
| `0x01` → `0x02` | bit1 需要 **0→1** | 同上，擦后重写 |

这就是路线文档里"元数据独占一个 4 KB 扇区"的**真正原因**：状态改一次要擦一次，状态和数据同扇区就会把镜像擦掉。

代价：每次改状态 = 读 32 B → 改 state → 擦 4 KB（约 45 ms）→ 写 32 B。整个 OTA 只改两次，完全可接受。

> 备选方案：把 state 做成**位递减编码**（`0xFF`→`0xFE`→`0xFC`→`0xF8`），每步只清一位，全程不用擦。但合法值变成"区间判断"而不是精确比较，且路线文档已把 `0x00/0x01/0x02` 定死。**本步按 `0x00/0x01/0x02` 做，不要自作主张改。**

### 4.5 读头校验（Bootloader 与 App 共用同一份规则）

```c
/* 返回 1 = 头有效；0 = 无效（按"没有待升级镜像"处理） */
uint8_t OTA_ReadHeader(fw_header_t *hdr)
{
    if (W25_Read(W25_META_ADDR, (uint8_t *)hdr, FW_HDR_SIZE) != HAL_OK) return 0;
    if (hdr->magic != FW_HDR_MAGIC)                                   return 0;
    if (hdr->size == 0u)                                              return 0;
    if (hdr->size > W25_OTA_SIZE)                                     return 0;  /* 装不下 */
    if (hdr->size > MCU_APP_SIZE)                                     return 0;  /* App 区装不下 */
    return 1;
}
```

四条范围检查一条都不能省：`size` 是外部输入，`size = 0xFFFFFFFF` 时会让搬移循环写到 Flash 之外（`0x08008000 + 4 GB`）——那是硬件异常，不是"升级失败"。

### 4.6 写头流程（全流程只有两次）

```c
/* 唯一入口。调用者负责把 hdr 里除 state 外的字段填好 */
static HAL_StatusTypeDef OTA_WriteHeader(const fw_header_t *hdr)
{
    uint8_t raw[FW_HDR_SIZE];
    HAL_StatusTypeDef st;

    memset(raw, 0xFF, sizeof(raw));          /* 关键：先铺擦除态，见 4.3 */
    memcpy(raw, hdr, sizeof(raw));

    st = W25_SectorErase(W25_META_ADDR);     /* 必须整扇区擦，见 4.4 */
    if (st != HAL_OK) return st;

    return W25_PageWrite(W25_META_ADDR, raw, FW_HDR_SIZE);
}
```

调用时机（按路线文档第 5.1 / 4.3 节）：

| 时机 | 写什么 | 断电后果 |
|---|---|---|
| 开始接收前 | `state = 0x00`（镜像还没进来） | 头无效（擦除态），Bootloader 跳旧 App |
| 收完 + 整体 CRC32 核对通过 | `state = 0x01` → `NVIC_SystemReset()` | 头无效，仍需重传，但**旧 App 完好** |
| 搬移完 + 二次校验通过（Bootloader 里） | `state = 0x02` | 头无效，新 App 已完整，下电重来只是丢标记 |

注意最后一行：**擦除和写入之间那个窗口里，头是 `0xFF`**。这不是坑，是安全设计——任何时刻断电，最坏结果都是"当作没升级过"，绝不会"以为该搬但镜像不完整"。

---

## 5. 与 W25Q16 驱动的接线

第 1 步已经提供了需要的全部接口，**本步不要动 `W25Q16.c`**：

| 用途 | 用哪个 |
|---|---|
| 读 32 B 头 | `W25_Read(W25_META_ADDR, ...)` |
| 擦元数据扇区 | `W25_SectorErase(W25_META_ADDR)`（地址必须 4 KB 对齐） |
| 写 32 B 头 | `W25_PageWrite(W25_META_ADDR, raw, 32)` |

三条注意：

1. **`W25_PageWrite` 的第二个参数是 `const uint8_t *`**，传 `fw_header_t *` 必须显式转 `(const uint8_t *)`，AC5 会报 `#167-D` 之类的实参类型警告。
2. 不要用 `W25_Write()` 写头——它按页拆分，逻辑上没问题，但写头是"擦完立刻写、必须一次成功"的操作，用 `PageWrite` 语义更清楚（32 B 本来就在一页内）。
3. 每收一块**绝对不要**回去改 state / timestamp。W25 扇区寿命约 10 万次，316 块每块重写一次头，等于把寿命按块数消耗。

---

## 6. ⚠ 必须先清掉的旧测试代码

`task/Core/Src/FreeRTOS_main.c:146-195` 的 `task1()` 当前做的事是：

- 第 155-158 行：把 `expected[i]` 填成 `i`（递增字节）
- 第 161 行：从 **`0x000000`** 读 4 KB
- 第 170-187 行：逐字节比对

**这 4 KB 正好压在新分区的元数据扇区上**（`W25_META_ADDR = 0x000000`，大小 4 KB）。后果按顺序发生：

1. 第 2 步把固件头写到 `0x000000` 后，`task1` 的"断电保持校验"立刻开始刷失败日志（读到的是 `46 55 57 50 ...`，不是 `00 01 02 ...`），每 2 s 一条。
2. 更糟的是**有人照着日志去"修"**：重新擦 `0x000000` 写测试数据，就把固件头擦了。

处理方式（二选一）：

| 方案 | 做法 |
|---|---|
| **A（推荐）** | 把 `task1()` 的校验地址从 `0x000000` 改成 `W25_OTA_ADDR`（`0x001000`），并把 `expected[]` 改成对 4 KB 的 CRC32 比对——顺手把本步的 CRC32 也压测了 |
| B | 直接删掉 `task1()` 及其 3 个调试变量（`w25_test_id` / `w25_test_result` / `w25_test_count`），W25 驱动已经验收过，不需要每次上电重验 |

不管选哪个，**`0x000000` 这一扇区从此归 OTA 元数据，任何测试代码不许再碰**。

---

## 7. 分区表同步修改（本步唯一有"连锁反应"的动作）

### 7.1 新宏

`board_flash_map.h` 第 2 节整段替换：

```c
/* --- 2.1 OTA 元数据（固件头 + state，独占一个扇区） ----------------------- */
#define W25_META_ADDR           0x000000u
#define W25_META_SIZE           4096u                   /* 必须 == W25_SECTOR_SIZE */

/* --- 2.2 OTA 主暂存区 -------------------------------------------------------*/
#define W25_OTA_ADDR            0x001000u
/* ★ 用地址相减，不要手写常量：路线文档 §3 表格里写的 1,040,384 B（1016 KB）
 *   和 0x001000..0x100000 实际差 4 KB（真实值 0xFF000 = 1,044,480 B = 1020 KB）。
 *   以地址为准，让编译器算，人算一定会错。 */
#define W25_OTA_SIZE            (W25_BACKUP_ADDR - W25_OTA_ADDR)
#define W25_OTA_MAX_FW          (W25_OTA_SIZE)          /* 头已搬到元数据区，不再占暂存区 */

/* --- 2.3 备份区（回滚，第二阶段启用） ---------------------------------------*/
#define W25_BACKUP_ADDR         0x100000u
#define W25_BACKUP_SIZE         (W25_CHIP_SIZE - W25_BACKUP_ADDR)   /* 1 MB */
```

同时**删除**：`W25_RES_ADDR/SIZE`、`W25_CACHE_*`、`W25_ABN_*` 全部宏（旧的资源区 / 温湿度缓存 / 异常记录三区作废）。

### 7.2 断言替换

删掉 4 条旧断言（`W25_OTA_SIZE→RES`、`RES→CACHE`、`CACHE→ABN`、`ABN>CHIP`），换成：

```c
#if (W25_META_ADDR + W25_META_SIZE) != W25_OTA_ADDR
#error "W25Q16 分区错误：元数据区应紧接暂存区，且各占整扇区"
#endif

#if (W25_META_SIZE % W25_SECTOR_SIZE) != 0
#error "W25Q16 分区错误：元数据区必须独占整数个 4KB 扇区"
#endif

#if (W25_OTA_ADDR + W25_OTA_SIZE) > W25_BACKUP_ADDR
#error "W25Q16 分区重叠：暂存区与备份区"
#endif

#if (W25_BACKUP_ADDR + W25_BACKUP_SIZE) > W25_CHIP_SIZE
#error "W25Q16 分区错误：超出 2MB"
#endif

#if (W25_OTA_SIZE % W25_SECTOR_SIZE) != 0
#error "OTA 暂存区必须是 4KB 扇区的整数倍"
#endif

#if (W25_OTA_SIZE < MCU_APP_SIZE)
#error "OTA 暂存区装不下 App 区（480KB），Bootloader 无法完整搬运"
#endif
```

最后一条是新加的：App 区 480 KB > 暂存区 1020 KB 当然满足，但它防的是将来有人把 App 区调大或把暂存区缩小。

### 7.3 连带影响清单

| 位置 | 要改什么 |
|---|---|
| `board_flash_map.h` 第 4 节 | `FW_MAGIC` 改名为 `FW_HDR_MAGIC`，或直接 `#include "Boot/fw_header.h"` 让头文件当唯一来源（**推荐后者**，避免两处定义不一致） |
| `board_flash_map.h` 头注释第 10-11 行 | 引用的 `docs/W5500-OTA远程升级设计方案.md` **不存在**，改指 `ESP12S-WiFi-OTA实现路线.md` 第 3 节 |
| `.workbuddy/memory/MEMORY.md` 第 163-176 行 | 旧分区表（384K/512K/1M/128K）已作废，升级后要改；否则下次会话会照着旧表写代码 |
| `项目文档.md` 3.1 节 W25Q16 那行 | 补一句"整片 2 MB 归 OTA 元数据 + 暂存 + 备份" |
| 任何引用 `W25_OTA_MAX_FW` 的地方 | 语义从"暂存区减 4 KB"变成"整暂存区"，当前工程无引用，改宏即可 |

---

## 8. 内存账（改完实测核对）

| 项 | 变化 |
|---|---|
| Flash | +1 KB（CRC32 表）+ 约 200 B 代码（CRC32 4 个函数） |
| RAM | 0（表在 Flash；ctx 在调用者栈上，16 B） |
| 栈 | `CRC32_Calc` 只用几个寄存器 + 1 个字节指针，无大局部数组 |

⚠ 不要为了"省事"在 `CRC32_Update` 里开 1 KB 的临时缓冲——表本来就是 1 KB，再开一个缓冲纯属自找 L6406E。

---

## 9. 验证步骤（按顺序做，不要跳）

### 9.1 单元向量

`CRC32_SELFTEST=1`，跑第 2.1 节四条。第一条（空输入 = 0）先过，它证明 `Final` 的异或位置对了。

### 9.2 PC 端打包（`task/tools/make_fw.py`）

```python
import struct, sys, zlib

FW_PENDING = 0x01
MAGIC = 0x50555746
VERSION = 0x000100          # v0.1.0，与 board_flash_map.h 的 FW_VERSION_* 对齐

data = open("FreeRTOS_F407VET6.bin", "rb").read()
hdr = struct.pack("<IIIIB3xI8x", MAGIC, VERSION, len(data),
                  zlib.crc32(data) & 0xFFFFFFFF, FW_PENDING, 0)
assert len(hdr) == 32, len(hdr)
open("fw_header.bin", "wb").write(hdr)

print("size = %d (0x%06X)" % (len(data), len(data)))
print("crc32 = 0x%08X" % (zlib.crc32(data) & 0xFFFFFFFF))
```

`"<IIIIB3xI8x"` 的 `3x` / `8x` 是**填充字节**（struct 自动填 0），正好对上 `rsv[3]` / `rsv2[8]`。用 `<` 前缀才没有对齐填充，去掉它 `len(hdr)` 就不是 32。

### 9.3 端到端（还没有传输链路时的做法）

1. PC 生成 4 KB 已知数据文件（比如 `bytes(range(256)) * 16`），算出 `zlib.crc32`。
2. 用第 1 步的驱动：`W25_SectorErase(W25_OTA_ADDR)` → `W25_Write(W25_OTA_ADDR, data, 4096)`。
3. STM32 侧 `CRC32_Update` 分 4 次各传 1 KB，`CRC32_Final` 与 PC 值比。
4. **断电 → 上电 → 从头读 W25 再算一遍**，值必须不变。这一步同时验证了"驱动 + CRC + 分区地址"三件事。

### 9.4 负例（不做会留隐患）

| 用例 | 期望 |
|---|---|
| 数据里改 1 个 bit | CRC 值必须变（雪崩，不可能只差几位） |
| `CRC32_Calc(NULL, 0)` | 返回 `0x00000000`，不崩 |
| `size = 0` 写进头 | `OTA_ReadHeader` 返回 0 |
| `size = 0xFFFFFFFF` 写进头 | 返回 0（不能进搬移循环） |
| `magic` 改一位 | 返回 0 |
| 头写完后手动擦 `0x000000` | 返回 0，按"无待升级镜像"处理 |

---

## 10. 坑表

| # | 坑 | 现象 | 教训 |
|---|---|---|---|
| 1 | 拿硬件 CRC 外设当 zlib 用 | CRC 值稳定、可复现，但和 PC 永远对不上，且"看起来很像" | 反射/异或差异不会报错，只会静默错 |
| 2 | `Final` 忘了 `^0xFFFFFFFF` | 空输入的向量返回 `0xFFFFFFFF` 而不是 0 | 先跑空输入这条 |
| 3 | 表放头文件 | 每个 .c 一份 1 KB，Flash 悄悄涨 | `static const` 放 `.c` |
| 4 | `state` 用 `0x00→0x01` 直接编程 | 写不进去，读回还是 `0x00`，无任何报错 | 位只能 1→0；改状态必须擦扇区 |
| 5 | 每收一块改一次头 | 一开始正常，几百次升级后扇区坏 | 头只在两个时刻写 |
| 6 | `rsv` 区 memset 成 0 | 将来加字段时发现位已被烧死 | memset `0xFF` |
| 7 | 结构体加 `#pragma pack(1)` | 本来就没填充，加了反而可能让 `sizeof` 变 35 | 用编译期断言守住 32，别靠 pack |
| 8 | `size` 不校验上限 | 搬移循环写到 Flash 外，HardFault | 四条范围检查缺一不可 |
| 9 | CRC 覆盖范围搞错 | 把 32 B 头也算进镜像 CRC，PC 和 MCU 永远差 | CRC 只覆盖 `W25_OTA_ADDR` 起 `size` 字节，**不含头** |
| 10 | `task1()` 继续读 `0x000000` | 每 2 s 一条校验失败日志，误导排查 | 见第 6 节，先清掉 |
| 11 | 路线文档里的 `1,040,384` 直接抄 | 暂存区末尾和备份区之间多出/少了 4 KB | 用 `W25_BACKUP_ADDR - W25_OTA_ADDR` 让编译器算 |
| 12 | include 写成 `#include "CRC32.h"` | 报找不到头文件 | Keil IncludePath 只有 `../Core/Inc`，必须 `"Utils/CRC32.h"` |

---

## 11. 下一步

第 3 步（**唯一危险点，动之前先备份 `.uvprojx`**）：分区迁移 + 最小 Bootloader。

三处必须同时改，漏一处就是"烧进去不跑、一个字不打印"：

| 位置 | 改成 |
|---|---|
| Keil → Options → Target → IROM1 | Start `0x08008000`，Size `0x78000` |
| `.sct` 的 `LR_IROM1` / `ER_IROM1` | `0x08008000 0x00078000` |
| `system_stm32f4xx.c` `VECT_TAB_OFFSET` | `0x00008000U` |

跳转序列和扇区表见路线文档第 6 节第 3、4 步。

---

## 12. 相关文档

- [ESP12S WiFi OTA 实现路线](ESP12S-WiFi-OTA实现路线.md) —— 总施工图
- [W25Q16 驱动与 SPI1 互斥技术文档](W25Q16-驱动与SPI1互斥技术文档.md) —— 第 1 步成果
- [W5500 以太网驱动技术文档](W5500-以太网驱动技术文档.md) —— 日志通道（`printf` 走这里）
