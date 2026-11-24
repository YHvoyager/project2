# CRC32 与固件头：实现与验收记录（OTA 第 2 步）

| 项 | 内容 |
|---|---|
| 适用工程 | `FreeRTOS_F407VET6`（STM32F407VET6 + HAL + FreeRTOS 10.x） |
| 涉及代码 | `Core/Src/Utils/CRC32.c`、`Core/Src/Utils/FwHeader.c`、`Core/Inc/Utils/*.h`、`Core/Inc/Boot/fw_header.h`、`Core/Inc/board_flash_map.h`、`task/tools/make_fw.py` |
| 目标器件 | W25Q16（SPI1 共用总线，`/CS = PB0`） |
| 文档状态 | **已实现并上板验收**：CRC32 + `FwHeader_Write/Read/SetState` 三个函数，22 项检查全 PASS |
| 版本 | v1.0（2026-11-24） |
| 对应提交 | 待提交（建议 `feat(ota): CRC32 + 固件头 + 打包脚本`） |

> 配套文档：
> - `docs/CRC32与固件头技术文档.md` —— **设计依据**（算法参数、32 字节布局、state 迁移铁律、坑表）。
> - `docs/ESP12S-WiFi-OTA实现路线.md` —— 整条 OTA 路线与分区定案。
>
> 本文只讲：**代码是怎么写的、上板怎么验的、踩了什么坑、实测数据是多少。**

---

## 1. 交付物

| 文件 | 行数 | 职责 | 依赖 |
|---|---|---|---|
| `Core/Inc/Utils/CRC32.h` | 17 | 上下文类型 + 4 个接口 | `<stdint.h>` |
| `Core/Src/Utils/CRC32.c` | 112 | 256 项查表 + Init/Update/Final/Calc | `Utils/CRC32.h` |
| `Core/Inc/Boot/fw_header.h` | 33 | 32 字节头**布局**、魔数、state 枚举、两条编译期断言 | `<stdint.h>` `<stddef.h>` |
| `Core/Inc/Utils/FwHeader.h` | 16 | 三个 API 的原型 | `main.h`、`Boot/fw_header.h` |
| `Core/Src/Utils/FwHeader.c` | 97 | Write / Read / SetState 实现 | `Utils/FwHeader.h`、`board_flash_map.h`、`Communication/W25Q16.h` |
| `task/tools/gen_crc32_table.py` | — | 生成 256 项 CRC 表（只替换两标记之间的内容） | — |
| `task/tools/make_fw.py` | — | PC 端把 `.bin` 打成"32B 头 + 镜像" | — |

```
              ┌──────────────────────────┐
              │ Boot/fw_header.h         │  类型层：只有 stdint/stddef
              │ （Bootloader 与 App 共用）│  谁都能 include，不带任何硬件依赖
              └────────────┬─────────────┘
                           │
        ┌──────────────────┴───────────────────┐
        │                                      │
┌───────▼────────┐                    ┌────────▼─────────┐
│ Utils/FwHeader.h│                   │ board_flash_map.h│
│ （要 HAL 类型） │                   │ （地址宏 + 断言） │
└───────┬────────┘                    └────────┬─────────┘
        │                                      │
        └──────────────┬───────────────────────┘
                       │
              ┌────────▼─────────┐        ┌──────────────────┐
              │ Utils/FwHeader.c │───────▶│ Communication/   │
              │  Write/Read/Set  │        │ W25Q16.h（驱动）  │
              └──────────────────┘        └──────────────────┘

   Utils/CRC32.c  ← 独立，谁都不依赖（连 HAL 都不 include）
```

### 1.1 为什么分 `Utils/` 和 `Boot/` 两个目录

- **`Utils/`** = 与硬件无关的纯工具。判据：**把这个 `.c` 拷到 PC 上、不 include 任何 HAL 头，能不能编译过？** `CRC32.c` 能，所以它是 Utils。反例：`Utils/FwHeader.c` 其实是个"半硬件"文件（要调 W25 驱动），放 Utils 是妥协——它不属于任何一颗芯片，也不该进 `Communication/`。
- **`Boot/`** = Bootloader 与 App 两个**独立镜像之间的契约层**。两个工程各自编译、没有运行时通信，唯一能保证"两边对 32 字节的理解完全一致"的手段，就是**共享同一个头文件**。第 3 步写最小 Bootloader 后，这里会扩成 `flash_if.h`（扇区擦写）、`boot_jump.h`（设 MSP / 改 VTOR）。
- 规则：**只有 App 用的东西不许进 `Boot/`**。Bootloader 只有 32KB，拖进 HAL/FreeRTOS 会直接撑爆。

---

## 2. CRC32

### 2.1 算法参数（写死，不许改）

CRC-32/ISO-HDLC（与 zlib / PNG / zip 完全一致）：

| 参数 | 值 |
|---|---|
| 多项式（反射） | `0xEDB88320` |
| 初值 | `0xFFFFFFFF` |
| 输入/输出反射 | 是 / 是 |
| 末异或 | `0xFFFFFFFF` |
| 校验值 check | `0xCBF43926`（对 `"123456789"`） |

### 2.2 表与生成脚本

`CRC32.c` 里的 `s_table[256]` 由 `task/tools/gen_crc32_table.py` 生成，**只替换 `S_TABLE_BEGIN` / `S_TABLE_END` 两个标记之间的内容**，表以外的函数一行不动。这样"表算错了"和"函数写错了"这两类问题永远不会混在一起。

表的代价：`256 × 4 B = 1024 B` 常量，落在 Flash 的 `.rodata`，不占 RAM。

### 2.3 四个函数

```c
typedef struct
{
    uint32_t crc;      /* 当前（未做末异或的）中间值 */
    uint32_t total;    /* 累计喂进去的字节数，用来和 hdr.size 对账 */
} crc32_ctx_t;

void CRC32_Init(crc32_ctx_t *ctx)
{
    ctx->crc   = 0xFFFFFFFFu;     /* 初值全 1，不是 0 */
    ctx->total = 0u;
}

void CRC32_Update(crc32_ctx_t *ctx, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c;
    uint32_t i;

    if (len == 0u) { return; }        /* 0 长度块：不改状态，也不加 total */

    c = ctx->crc;                     /* ★ 先取到局部变量 */

    for (i = 0u; i < len; i++)
    {
        c = s_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);   /* ★ 唯一的一行算法 */
    }

    ctx->crc    = c;                  /* ★ 算完再写回 */
    ctx->total += len;
}

uint32_t CRC32_Final(const crc32_ctx_t *ctx)
{
    return ctx->crc ^ 0xFFFFFFFFu;    /* 末异或只在这里做一次 */
}

uint32_t CRC32_Calc(const void *data, uint32_t len)
{
    crc32_ctx_t ctx;                  /* 8 字节，直接放栈，Bootloader 无 malloc 也能用 */

    CRC32_Init(&ctx);
    CRC32_Update(&ctx, data, len);
    return CRC32_Final(&ctx);
}
```

四个"看起来可以省、其实不能省"的点：

| 写法 | 如果省掉会怎样 |
|---|---|
| `c = ctx->crc` 先取局部 | `-O0` 下循环里每次从内存读 `ctx->crc`；更糟的是 `data` 有可能指向 `ctx` 自己（别名），中途改内存会把结果算坏 |
| `& 0xFFu` | `c ^ p[i]` 是 `uint32_t`，不截断就当数组下标用 → 越界读到表外的 Flash |
| `for (i = 0; i < len; i++)` | 若写 `while (len--)`，循环结束时 `len` 变成 `0xFFFFFFFF`，紧接着 `total += len` 直接加 4GB 垃圾 |
| 末异或放 `Final` | 放 `Update` 里会让分段累加每次都被破坏；`Final` 用 `const` 参数是为了**连调两次必须同值** |

### 2.4 自测向量（上板逐项比对过）

| 输入 | `ctx.crc`（Update 后，未异或） | `CRC32_Final` |
|---|---|---|
| `""`（len 0） | `0xFFFFFFFF`，`total=0` | `0x00000000` |
| `"a"` | `0x174841BC`，`total=1` | `0xE8B7BE43` |
| `"123456789"` | `0x340BC6D9`，`total=9` | `0xCBF43926` |
| `"1"` + `"234"` + `"56789"` 三次 Update | `0x340BC6D9`，`total=9` | `0xCBF43926` |
| `"The quick brown fox jumps over the lazy dog"` | — | `0x414FA339` |

**注意中间值和最终值得区分开**：如果 Update 之后直接拿 `ctx.crc` 去和别人比 `0xCBF43926`，会差一次异或，很容易误判"算法写错了"。

### 2.5 为什么不用 STM32F4 的硬件 CRC 外设

一句话：**参数对不上**。F4 的 CRC 单元多项式固定 `0x04C11DB7`、不反射、无末异或，跟 zlib 不兼容；硬凑要自己每字节做 8 次位反转，比查表还慢。另外它是**单实例**，Bootloader 和 App 若都调它，中间状态会互相串。详见设计文档 §1。

---

## 3. 固件头

### 3.1 布局与两条编译期断言

```c
#define FW_HDR_MAGIC   0x50555746u   /* "FWUP"；小端存盘 → Flash 里是 46 57 55 50（正读即 FWUP） */
#define FW_HDR_SIZE    32u

typedef struct
{
    uint32_t magic;      /* +0  */
    uint32_t version;    /* +4  0xMMmmpp */
    uint32_t size;       /* +8  镜像字节数 */
    uint32_t crc32;      /* +12 镜像的 CRC32（不含头） */
    uint8_t  state;      /* +16 */
    uint8_t  rsv[3];     /* +17 显式填充，把 timestamp 顶到 +20 */
    uint32_t timestamp;  /* +20 */
    uint8_t  rsv2[8];    /* +24 */
} fw_header_t;

/* AC5 没有 _Static_assert，用"负长度数组"在编译期炸掉 */
typedef char fw_header_size_must_be_32[(sizeof(fw_header_t) == FW_HDR_SIZE) ? 1 : -1];
typedef char fw_header_timestamp_at_20[(offsetof(fw_header_t, timestamp) == 20u) ? 1 : -1];
```

**两条断言缺一不可**：第一条只锁总长，中间字段互相换位它看不出来；第二条钉死 `timestamp` 的偏移，等于给中间布局上了锚。

### 3.2 `FwHeader_Write`：盖章，不带判断

```c
HAL_StatusTypeDef FwHeader_Write(const fw_header_t *hdr)
{
    fw_header_t h;
    uint8_t raw[FW_HDR_SIZE];
    HAL_StatusTypeDef st;

    if (hdr == 0) { return HAL_ERROR; }

    h = *hdr;                              /* 值拷贝，绝不动调用方的结构体 */
    memset(h.rsv,  0xFF, sizeof(h.rsv));   /* 保留区由本函数统一管理 */
    memset(h.rsv2, 0xFF, sizeof(h.rsv2));

    memcpy(raw, &h, sizeof(raw));          /* 32 字节无填充，可整块拷 */

    st = W25_SectorErase(W25_META_ADDR);   /* ★ 擦除焊死在这里 */
    if (st != HAL_OK) { return st; }

    return W25_PageWrite(W25_META_ADDR, raw, sizeof(raw));
}
```

三个设计决定：

1. **擦除必须焊在 Write 里**。W25 的位只能 `1→0`，`state` 从 `0x00` 改到 `0x01` 是"0 变 1"，**必须整扇区擦掉再写**。如果擦除交给调用方，总有一次会忘；忘了的后果很隐蔽：新值 `AND` 旧值得到 `0x00`，头看起来"写了但没变"，而且**只在第二次升级时才暴露**（第一次扇区是空的，不擦也能写对）。
2. **保留区由 Write 统一管**。`rsv`/`rsv2` 全部强制写 `0xFF`，而不是写 0——写 0 会把那几位永久烧死，将来想加字段就没得用了。（这里踩过坑，见 §5.1。）
3. **不做回读校验**。Write 只负责"把 32 字节落到 Flash"，判断是 Read 的事。回读校验反而会掩盖"擦除失败"这类真问题。

代价：稳定在 **约 33–45 ms**（擦 4KB 是主要开销），**不要在中断里调**。

### 3.3 `FwHeader_Read`：四道闸

```c
uint8_t FwHeader_Read(fw_header_t *hdr)     /* 1 = 可信，0 = 不可信 */
```

返回 `1/0` 而不是 `HAL_StatusTypeDef` 是刻意的：HAL 回答"SPI 总线通不通"，而调用方（Bootloader）只关心"这 32 字节能不能当升级依据"——SPI 坏和空扇区的后果一样，都是"当作没固件，跳旧 App"，没必要把总线细节漏出去。

| # | 检查 | 挡住什么 |
|---|---|---|
| ① | `magic != FW_HDR_MAGIC` | 空扇区（全 `0xFF`）。**99% 的上电走这条**，是正常路径不是异常 |
| ② | `size == 0` | 空镜像。最阴的一条：`CRC32_Calc("", 0)` 的合法结果就是 0，如果头里 `crc32` 也恰好是 0，空镜像会"CRC 校验通过"→ 搬 0 字节 → 砖 |
| ③ | `size > W25_OTA_SIZE` | 越界读出暂存区，地址回绕后甚至会读到元数据自己 |
| ④ | `size > MCU_APP_SIZE` | 搬移时写穿 480KB 的 App 分区 → HardFault / 半砖 |

**③④ 都要留**，因为 `0xFF000`（1,044,480）> `0x78000`（491,520）：W25 装得下 ≠ 芯片装得下。真正只能被 ④ 拦住的是 576KB 这种"W25 放得下、App 分区放不下"的值。

故意**不查**的三样：`state`（App 需要读到 `0x00` 才知道"上次传输中断了"）、`crc32`（头本身没有自校验，验镜像要搬 316KB）、`version`（这是固件版本号，不是头格式版本）。

> 头布局一旦发布就改不动了。要改，必须同时改 `FW_HDR_MAGIC`，让新 Bootloader 能把旧头判成"无效"而不是"读出乱码"。

### 3.4 `FwHeader_SetState`：读 → 改 → 擦 → 写回

```c
HAL_StatusTypeDef FwHeader_SetState(uint8_t state)
{
    fw_header_t hdr;
    HAL_StatusTypeDef st;

    if (FwHeader_Read(&hdr) == 0u) { return HAL_ERROR; }  /* 头不可信，拒绝动手 */
    if (hdr.state == state)        { return HAL_OK;   }  /* 等值短路 */

    hdr.state = state;                                    /* 其余字段原样带上 */
    return FwHeader_Write(&hdr);
}
```

- **必须读-改-写全量重写**：Write 内部会擦整个 4KB 扇区，擦除是"全毁"。如果只传一个"只填了 state"的结构体，擦完之后 `magic`/`size`/`crc32` 全变 `0xFF`，**刚收完的 316KB 白收**。这个头**没有"局部更新"这回事**。
- **等值短路**：省一次 33ms，也省寿命（W25 擦除寿命 10 万次；要是状态机每 100ms 调一次，11 天就写坏）。
- ⚠️ **第一次写头不能用 SetState**，必须用 `Write` 全量写——因为扇区是空的（或者新固件的 size/crc/version 都变了），Read 根本读不出可信的头。

### 3.5 全流程只写三次头

| 时机 | 谁写 | 怎么写 | state |
|---|---|---|---|
| 开始接收前 | App | `FwHeader_Write`（全量，扇区从空开始） | `0x00` RECV |
| 整镜像 CRC 通过 | App | `FwHeader_SetState` → 然后复位 | `0x01` PENDING |
| 搬完 + 二次校验通过 | Bootloader | `FwHeader_SetState` | `0x02` DONE |

**绝不每收一块写一次头**：1KB 一块、316KB 就是 316 次擦写，几十秒全耗在等擦除上，而且擦 316 次寿命掉得毫无意义（块的完整性由协议的 CRC16 管，不由头管）。

断电窗口逐个看：读头时断电 → 还是 `0x00`，安全；擦除中断电 → 头全 `FF`，被视为"没升级"，安全但固件要重传；写 32B 途中断电 → `state` 在 +16，多半还没写到，仍是 `0x00`，安全。所以 Bootloader 用**白名单**判据：

```c
if (hdr.state != FW_STATE_PENDING) { jump_to_app(); }   /* 只认 0x01，其余一律不搬 */
```

垃圾值全部落到"不搬"，这正是白名单比黑名单强的地方。

---

## 4. 上板验收

### 4.1 测试脚手架

临时写在 `task1` 里，表驱动：

| 元素 | 作用 |
|---|---|
| `static void fw_mk(fw_header_t *h, ...)` | 快速造一个头（可指定字段） |
| `static void fw_dump(const char *tag, const uint8_t *p, uint32_t n)` | 自建 hex 字符串**一次 printf 打完**（`HAL_UART_Transmit` 非原子，逐字节打印会被其它任务插花） |
| `static uint8_t fw_all_ff(const uint8_t *p, uint32_t n)` | 判"全 FF" |
| `static void fw_case_rd(const char *name, ...)` | 一条检查：打印 PASS/FAIL，`++fail` |
| `volatile uint32_t fw_test_fail` | 最后统一打印总失败数 |

`cbuf[256]` 用 `static`——`TASK1_STACK` 只有 256 words（1KB），256 字节数组放栈上会把任务顶爆。

### 4.2 结果：22 项全 PASS（`fail=0`）

| 组 | 项数 | 内容 | 结果 |
|---|---|---|---|
| C1 往返 | 4 | 写→读→六个字段逐项比对；`rsv`/`rsv2` 全 `FF`；Flash 原始 hexdump；二次读回一致 | PASS |
| C2 范围闸 | 8 | normal 放行、坏 magic 拒绝、`size=0` 拒绝、480KB 放行、480KB+1 拒绝、576KB 拒绝、2MB 拒绝；真擦除后读 | PASS |
| C3 状态机 | 4 | `RECV→PENDING` 计时、其余字段不丢、同值再设一次应 0ms、空扇区拒绝 | PASS |
| C4 CRC32 | 6 | 空串、`"a"`、`"123456789"`、fox(43B)、拆 1+3+5、256B 按 37B 分块 vs 一次算完 | PASS |

### 4.3 最关键的一条：CRC 与 PC 端 zlib 逐位一致

单片机算 `bytes(0..255)`（256 字节非对称数据）：

```
[C4] chunked =29058C73  one-shot=29058C73  total=256  PASS
```

PC 端 Python：

```python
>>> import zlib
>>> '0x%08X' % (zlib.crc32(bytes(range(256))) & 0xFFFFFFFF)
'0x29058C73'
```

**逐位相同。** 这比"对上标准向量"有力得多：0..255 这种数据，只要表里错一项、移位错一位、末异或多做或少做一次，都不可能撞上同一个值。可以认为 CRC32 是**实现级正确**，而不只是"能跑"。

分块那条也证明了 `Update` 是可累加的——OTA 边收边算的方案成立。

### 4.4 时间数据（实测）

| 操作 | 实测 |
|---|---|
| `FwHeader_Write`（擦 4KB + 写 32B） | **33 ms**（datasheet 上限 45ms，属典型值） |
| `FwHeader_SetState` 同值短路 | **0 ms** |
| `FwHeader_SetState` 空扇区 | 返回 `HAL_ERROR`（`st=1`） |
| `FwHeader_Read` | 未单独计时，1 次 32 字节 SPI 读，微秒级 |
| CRC32 吞吐 | 只验了正确性、未单独计时；按查表 1 字节约 5–10 个周期估算，316KB 约 10 ms 量级 |

> 33ms 这个数要记住：将来"收完 316KB → 校验 → 写 `0x01` → 复位"，这段里阻塞时间主要就是它。

---

## 5. 踩坑记录

### 5.1 ★ `memset(raw, 0xFF, 32)` + `memcpy(raw, hdr, 32)` 是无效组合

- **现象**：首次上板，头里 `rsv` 和 `rsv2` 变成了 `0xAA`（测试时用 `memset(&hdr, 0xAA, ...)` 填的垃圾）。
- **根因**：`fw_header_t` 正好 32 字节、**没有隐式填充**（`rsv[3]` 本身就是显式填充），`memcpy` 覆盖了全部 32 字节，前面那次 `memset` 一个字节都没留住。
- **修法**：先值拷贝，再单独把保留区刷成 `FF`，最后才 `memcpy`：

```c
h = *hdr;
memset(h.rsv,  0xFF, sizeof(h.rsv));
memset(h.rsv2, 0xFF, sizeof(h.rsv2));
memcpy(raw, &h, sizeof(raw));
```

- **教训**：只要结构体里没有填充字节，"先 memset 缓冲再 memcpy 结构体"就永远是空操作。真正要保护保留区，得在**字段级**动手。

### 5.2 magic 的字节序注释写反了

`0x50555746` 按高位到低位是 `50 55 57 46` = `"PWUF"`，小端存盘才反成 `46 57 55 50` = `"FWUP"`。原注释写成"小端存储即 46 55 57 50"（那是 `"FUWP"`），已改正。**hexdump 对照时以 Flash 里的字节为准**，别以宏的字面值为准。

### 5.3 `#include "Utils/FwHeader.c"` → 链接错误 L6200E

- **现象**：`L6200E: Symbol FwHeader_Write multiply defined (by fwheader.o and freertos_main.o)`。
- **根因**：`FreeRTOS_main.c` 第 15 行 include 了 `.c` 文件。`#include` 是文本拼接，等于把 `FwHeader_Write` 的定义塞进第二个编译单元，于是两个 `.o` 都带一份符号。
- **修法**：删掉那行，新建 `Utils/FwHeader.h` 放原型，`.c` 里也先 include 自己的头（让编译器替你比对声明与定义——C 没有名字修饰，签名不一致链接器是不会报的）。
- **教训**：`.c` 只参与编译，永远不 include。诊断口诀：**看哪个 `.o` 不该拥有这个定义**。

### 5.4 `未定义标识符 "W25_META_ADDR"`

- **根因**：`FreeRTOS_main.c` 用了地址宏，但没 include `board_flash_map.h`（地址全在分区表里，`W25Q16.h` 只有驱动 API）。
- **修法**：`#include "board_flash_map.h"`——**不带子目录前缀**，因为它就在 `Core/Inc` 根下。Keil 的 IncludePath 只有 `../Core/Inc`，写裸文件名或写 `Inc/xxx.h` 都找不到。
- **通用诊断顺序**：报错行 → 该 `.c` 有没有 include 定义它的头 → 宏是不是被 `#if` 包住了 → 头文件名/路径对不对。

### 5.5 `FwHeader_SetState` 只有声明、没有定义

用户说"三个函数都写好了"，实际 `FwHeader.c` 到 71 行（Read 结束）就没了，链接会报 `L6218E: Undefined symbol FwHeader_SetState`。补上实现（`FwHeader.c:78-97`）。

**教训**：头文件里有原型 ≠ 有实现。核对时以"`.c` 里有没有函数体"为准。

### 5.6 重复的编译期断言 → AC5 `#101`

`fw_header.h` 里 `fw_header_size_must_be_32` 写了两遍（第 30、32 行）。AC5 默认 C90，重复的 typedef 会报 `#101: "..." has already been declared in the current scope`。删掉一份即可。

### 5.7 讲解纠错：`size = 1MB` 到底是哪道闸拦的

我一度说"1MB 只有第④条能拦"。其实 `0x100000` = 1,048,576 > `W25_OTA_SIZE` = 1,044,480，**第③条就先拦了**。真正只能被第④条拦住的是 576KB（`0x90000`）这种"W25 装得下、App 分区装不下"的值。测试用例已经按这个结论设计。

---

## 6. PC 端打包脚本 `task/tools/make_fw.py`

把 Keil 的 `.bin` 打包成"32 字节头 + 镜像"——这就是将来要通过 ESP-12S 发下去的那一整包。

```bash
python make_fw.py Objects\app.bin -v 0.1.0      # 生成 app.fw
python make_fw.py --dump app.fw                  # 解析并校验一个包
python make_fw.py app.bin --check                # 只校验，不写文件
```

实际输出（4096 字节测试镜像）：

```
文件 : C:\...\_test\app.bin
镜像 : 4096 字节 (4.0 KB)
版本 : 0.1.0  -> 0x000100
CRC32: 0xA2912082
时间戳: 1795526073

固件包 : _test\app.fw   共 4128 字节 = 32(头) + 4096(镜像)
分块   : 5 块 × 1024 字节，最后一块 32 字节

头: 46 57 55 50 | 00 01 00 00 | 00 10 00 00 | 82 20 91 A2 | 00 | FF FF FF | 00 00 00 00 | FF FF FF FF FF FF FF FF
```

三条设计点：

1. **保留区显式写 `b"\xff"*3` / `b"\xff"*8`**，不能用 `struct.pack("<IIIIB3xI8x")`——`x` 填充是 `0x00`，写 0 会把位永久烧死。
2. **PC 侧先做与固件端一致的四道检查**，不合格的包在 PC 上就炸掉，不要等设备传了 316KB 才说 size 不对。
3. **写完立刻读回重算 CRC**，不信内存，信磁盘。

四个场景已自测：

| 输入 | 结果 |
|---|---|
| 4096 字节正常镜像 | 打包成功，回读校验通过 |
| 481KB 镜像 | 拒绝：`size > App 分区 491520，搬过去会写穿 Flash` |
| 0 字节镜像 | 拒绝：`size = 0` |
| 改坏 1 字节的包 | `--dump` 报 `CRC 不符：算出 0x38F157B0，头写 0xA2912082`，exit 1 |

⚠️ Keil 默认不出 `.bin`，需要加一步（Options for Target → User → After Build）：

```
fromelf --bin --output=.\Objects\app.bin .\Objects\你的工程名.axf
```

---

## 7. 分区表同步

`board_flash_map.h` 已从旧的"四块划分"（384KB 暂存 / 512KB 资源 / 1MB 缓存 / 128KB 异常记录）改成 11-23 定案的三块：

| 区域 | 地址 | 大小 | 说明 |
|---|---|---|---|
| 元数据 | `0x000000` | 4KB | `fw_header_t` **独占一个扇区**（改状态必须整扇区擦） |
| OTA 暂存 | `0x001000` | `0xFF000`（1,044,480 B） | Bootloader 的信任区 |
| 备份 | `0x100000` | 1MB | 第二阶段回滚用，现在不碰 |

- 宏一律派生，不许手写：`W25_OTA_SIZE = (W25_BACKUP_ADDR - W25_OTA_ADDR)`、`W25_BACKUP_SIZE = (W25_CHIP_SIZE - W25_BACKUP_ADDR)`、`W25_OTA_MAX_FW = W25_OTA_SIZE`。
- 6 条 `#error` 断言（元数据尾接暂存头、`META_SIZE % 4096 == 0`、OTA 不压备份、备份不超 2MB、`OTA_SIZE % 4096 == 0`、`OTA_SIZE >= MCU_APP_SIZE`）。
- 顺手还了两笔文档债：文件头引用的 `docs/W5500-OTA远程升级设计方案.md` 并不存在（断链），改指 `docs/ESP12S-WiFi-OTA实现路线.md`；第 65-79 行的旧分区表注释同步为新三块。

✅ **遗留问题已定案（2026-11-24）**：原来的"温湿度缓存（SD 卡挂了兜底）"和"异常记录"两块，确认不再占用 W25——整片 2MB 只放 OTA。这两块的去向：温湿度历史走 SD 卡；异常记录也走 SD 卡，SD 不可用时该条记录直接丢弃（可接受：不影响升级安全，也不影响实时报警）。分区表不再改动。

---

## 8. 内存与时间账

| 项 | 占用 |
|---|---|
| CRC 查找表 | 1024 B Flash（`.rodata`），0 RAM |
| CRC32 代码 | 约 200 B Flash |
| `crc32_ctx_t` | 8 B，栈上 |
| `FwHeader_Read/Write` 局部 | 各约 64–70 B 栈 |
| 一次擦+写 | 33 ms（阻塞，勿在中断里调） |

符合预期：Bootloader 那 32KB 里塞这些绰绰有余。

---

## 9. 测试代码为什么必须删掉

上板验证临时写在 `task1` 里的那 ~200 行（C1~C4、`fw_*` 辅助函数、`fw_test_fail`）已经全部删除，`FreeRTOS_main.c` 从 389 行回到 **161 行**，`task1` 只剩：

```c
for (;;) { vTaskDelay(1000); }
```

**不删的后果很严重**：那段代码每次上电都会往 `0x000000` 写一个假头（`size=4096`、`crc32=0x12345678`、`state=0x00`）。真机升级时"PC 下发 → App 写起始头 → Bootloader 搬完写 `0x02`"本来是对的，但只要重启一次，`task1` 就会把真的头换成假的——下一次上电 Bootloader 读到"假头 + 真镜像"，CRC 必然不符，**升级永远失败**。而这种现象只在"升级后重启"出现，靠猜基本猜不到。

> 现在 Flash 里还留着这轮测试写的假头（`state=0x00`）。**目前无害**：没有 Bootloader，也没人读它；第一次真实升级开始时会被覆盖。

---

## 10. 待办

- [ ] 提交本步成果（建议 `feat(ota): CRC32 + 固件头 + 打包脚本`，message 里写上"22 项上板 PASS"）。
- [x] 决定 W25 是否保留 SD 卡兜底分区 → **不保留**（2026-11-24 用户拍板，整片只放 OTA，见 §7 末尾）。
- [ ] 第 3 步：先做 **B（ESP-12S 透传数据通道）**，再做 **C（分区迁移 + 最小 Bootloader）**。
  - B 要动 `Communication/ESP12S.c` 三处：`ESP_RING_SIZE` 1024 → **4096**；缓冲满时"丢新"改"丢旧"；第 480 行 `while(1)` 拆成状态机（否则进入透传模式会永久阻塞任务）。
  - C 要同步改三处：IROM1 `0x08008000 / 0x78000`、`.sct` 的 `LR_IROM1 0x08008000 0x00078000`、`system_stm32f4xx.c` 的 `VECT_TAB_OFFSET = 0x00008000U`。改错 = 烧进去不跑，所以放在最后。
- [ ] CRC32 吞吐实测（搬移阶段顺手加上计时）。

---

## 11. 相关文档

| 文档 | 关系 |
|---|---|
| `docs/CRC32与固件头技术文档.md` | 本步的**设计依据**（算法参数、布局、state 铁律、12 条坑表） |
| `docs/ESP12S-WiFi-OTA实现路线.md` | 整条 OTA 路线、分区定案、分块协议 |
| `docs/W25Q16-驱动与SPI1互斥技术文档.md` | 底层驱动与总线互斥 |
| `docs/ESP12S-AT指令集.md` | 下一步（B）要用的透传命令 |

---

**版本记录**

| 版本 | 日期 | 变更 |
|---|---|---|
| v1.0 | 2026-11-24 | 首版：CRC32 + 固件头实现完成，22 项上板验收通过 |
