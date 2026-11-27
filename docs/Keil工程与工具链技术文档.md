# Keil 工程与工具链技术文档

> 适用：`task/MDK-ARM/` 下的两个 Keil 工程 + 工程目录里的 Python 工具脚本
> 内容来源：2026-11-26/27 拆分 Bootloader 工程时踩的全部坑

---

## 0. 一句话

**`.uvprojx` / `.uvoptx` 是 Keil 的私有状态文件**：它启动时读进内存，退出时**整份写回**。
所以"用脚本改工程文件"必须在 **uVision 完全退出**之后做，否则改动必被覆盖——
本次因此白改了三次。

---

## 1. 工程结构

| 工程 | 目标 | IROM | 产物 |
|---|---|---|---|
| `FreeRTOS_F407VET6.uvprojx` | 单 target `FreeRTOS_F407VET6` | `0x08004000` / `0x7C000` | App（≈330 KB） |
| `Bootloader.uvprojx` | 单 target `Bootloader` | `0x08000000` / `0x4000` | Bootloader（≈7.6 KB） |

**为什么要拆成两个工程**：同一个 `.uvprojx` 里放两个 target 时，uVision 会把两个 target 的
分组树混在一起渲染；Bootloader target 又是 App target 的整份拷贝（400+ 文件），
结果一编译就是 `Symbol main multiply defined`。拆成两个 `.uvprojx` + 各自的 `.uvoptx` 后彻底隔离。

⚠ 拆开后 App 工程里还残留一个废弃的 `Bootloader` target（未删）。用
`python task/tools/split_bootloader_project.py --clean-app` 可清除（**需先关 Keil**）。

---

## 2. ★ 铁律：改工程文件前先关 Keil

实测时间线（2026-11-26 晚）：

| 时刻 | 事件 | 结果 |
|---|---|---|
| 19:26 | 脚本把 Bootloader target 改成 3 个文件 | 磁盘 152 KB，读回校验通过 |
| 19:27:53 | **uVision 退出，按内存态整份写回** | 变回 241 KB / 401 文件 |
| 19:32 | 再改一次（399/3 + 清 uvoptx 分组） | 通过 |
| 19:34:50 | 重开 uVision，**启动后 20 秒内又写回** | 再次变回旧状态 |

**结论**：
1. 改之前用 `Get-Process UV4` 确认**没有存活进程**（`tasklist` 里可能有已退出的僵尸条目，不可靠）
2. 改完立刻读回校验，别只信"写成功"
3. 调试期发现"改了没效果"，第一件事是查 Keil 是不是开着

---

## 3. ★ 工程树是 `.uvoptx` 画的，不是 `.uvprojx`

- `.uvprojx` 里存的是**每个 target 的 `<Groups>`**
- `.uvoptx` 里也有一份**顶层 `<Group>` 列表**（含展开状态），Project 窗口显示的是它
- 两者不一致时，**屏幕上看到的是 uvoptx 的那份**

所以脚本改文件清单时**必须两处都写**，否则现象是：
"uvprojx 里明明只有 3 个文件，树上还是 400 个"，或者更迷惑的
**"啥东西都没有"（uvoptx 分组被清空 → 树空白）**。

`.uvoptx` 里 `<Target>` 段（调试器选择、协议、断点、Tracepoint）**要保留**，只动顶层 `<Group>`。

---

## 4. ★ 下载算法存在 uvoptx 里

`Options → Debug → Settings → Flash Download` 里那些算法，物理位置是：

```xml
<Target><TargetOption><TargetDriverDllRegistry>
  <SetRegEntry><Key>UL2CM3</Key><Name>UL2CM3(... -FF0STM32F4xx_512 ...)</Name></SetRegEntry>
  <SetRegEntry><Key>ST-LINKIII-KEIL_SWO</Key><Name>-U... -FF0STM32F4xx_512.FLM -FS08000000 -FL080000</Name></SetRegEntry>
</TargetDriverDllRegistry></Target>
```

**按调试器分条**：ULINK 用 `UL2CM3`，ST-Link 用 `ST-LINKIII-KEIL_SWO`。
从别的工程拷 target 时，如果只拷了 `UL2CM3` 那条，用 ST-Link 下载就会：

```
Error: Flash Download failed - "Cortex-M4"
No Algorithm found for: 08000000H - 08000277H
Erase skipped!
```

**两条纪律**：
1. GUI 里 `Add` 完算法后，**要让 Keil 正常退出一次**才会写进 uvoptx（否则下次打开又要重配）
2. 脚本修法：从已知可用的工程整段复制 `<TargetDriverDllRegistry>`（见 `tools/fix_flash_algorithm.py`）

---

## 5. 分区与工程配置的三处一致性

改了 Flash 划分，必须**三处同时改**，漏一处就是"烧进去不跑且一个字不打印"：

| 位置 | 值 |
|---|---|
| Options → Target → IROM1 | `0x08004000` / `0x7C000` |
| Linker 页勾 `Use Memory Layout from Target Dialog`（`umfTarg=1`） | 由上一行自动生成 `.sct`，**不要同时手写 scatter file** |
| `system_stm32f4xx.c` 的 `USER_VECT_TAB_ADDRESS` | 保持注释（由 App 的 `main()` 首行 `SCB->VTOR = MCU_APP_BASE` 负责） |

> 现状：`USER_VECT_TAB_ADDRESS` 是注释掉的，`SystemInit()` 不碰 VTOR。所以
> **Bootloader 显式设 VTOR、App 在 main 首行再设一次**，两边都不依赖 CubeMX 的宏。

### 5.1 生成 .bin

Keil 默认只出 `.axf` / `.hex`。要在 `Options → User → After Build/Rebuild` 跑：

```
$K\ARM\ARMCC\bin\fromelf.exe --bin --output=.\Bootloader\Bootloader.bin .\Bootloader\Bootloader.axf
```

**拆工程时要记得改这行**——从 App 拷过来的 target 里它是 `.\\FreeRTOS_F407VET6\\...`，
不改的话 Bootloader 的 bin 会覆盖到 App 的目录里。

---

## 6. 工具脚本清单（`task/tools/`）

| 脚本 | 用途 | 需要关 Keil |
|---|---|---|
| `fix_bootloader_target.py` | 把 Bootloader target 的文件清单压成最小三件套 | ✅ |
| `fix_keil_project_tree.py` | uvprojx 兜底 + 清 uvoptx 顶层分组（治"树不刷新/树空白"） | ✅ |
| `fix_flash_algorithm.py` | 从 App 工程复制 ST-Link 下载算法记录 | ✅ |
| `add_hal_to_bootloader.py` | 把 HAL/CRC32/OTA 源文件加进 Bootloader 工程（uvprojx + uvoptx 同步） | ✅ |
| `split_bootloader_project.py` | 从 App 工程拆出独立 `Bootloader.uvprojx/.uvoptx` | ✅ |
| `gen_crc32_table.py` | 生成 CRC32 查表（1 KB） | — |
| `make_fw.py` | PC 侧固件打包（32 B 头 + 镜像）｜**当前 OTA 流程用不到**，板上自己算头 | — |

脚本约定：幂等、先备份（`.bak_xxx`）、写完立刻读回校验并打印结果。

---

## 7. 编译与烧写分工

- **编译 / 烧写由人执行**（Keil GUI：Rebuild / F8），脚本不跑 `UV4.exe`
- 脚本只做**静态核对**：文件清单、路径存在性、XML 合法性、宏值
- 判定成败只看 Build Output 里的 `0 Error(s)`，**不要用 UV4 的退出码**（有警告时也可能返回 1）

---

## 8. 常见错误对照

| 错误 | 根因 | 处置 |
|---|---|---|
| `L6200E: Symbol main multiply defined` | 两个 target 共享同一套文件清单（boot_main.c 与 main.c 同时在） | 拆工程或重写 target 的 Groups |
| `L6200E: Symbol w25_read_id multiply defined` | 同一个函数的定义被粘贴了两遍 | 删掉重复块（C 里函数只能定义一次） |
| `L6218E: Undefined symbol HAL_Init` | bootloader 工程没加 HAL 源文件 | 加 `stm32f4xx_hal*.c`（见 §9） |
| `L6218E: Undefined symbol HAL_DMA_Abort` | `hal_spi.o` 里 DMA 分支引用了它，所以 `hal_dma.c` 必须加 | 加 `stm32f4xx_hal_dma.c` |
| `No Algorithm found for: 08000000H` | uvoptx 缺 ST-Link 的算法记录 | GUI Add 并正常退出，或用 `fix_flash_algorithm.py` |
| 改完 uvprojx 树不刷新 / 树空白 | 树取自 uvoptx 的分组列表 | 两处同步，或用 `fix_keil_project_tree.py` |
| Keil 打不开工程 / 文件重复 | 手工编辑 XML 出错 | 用 `.bak` 覆盖回去，改用脚本/GUI |
| `Encountered an improper argument` 弹窗 | MDK5 老 bug（调试中开 Memory 窗口 / 改 Options 触发） | 点确定 → Ctrl+F5 停调试 → 重进；读内存改用 Watch 表达式 `*(unsigned int*)0x...` |

### 8.1 Bootloader 需要的 HAL 源文件（共 9 个）

```
stm32f4xx_hal.c              stm32f4xx_hal_cortex.c
stm32f4xx_hal_rcc.c          stm32f4xx_hal_rcc_ex.c
stm32f4xx_hal_gpio.c         stm32f4xx_hal_spi.c
stm32f4xx_hal_dma.c          ← 少了它 hal_spi.o 的 DMA 引用就报 L6218E
stm32f4xx_hal_flash.c / _flash_ex.c / _flash_ramfunc.c
```

外加 `Core/Src/Utils/CRC32.c`。体积估算：约 **11 KB**（16 KB 的 bootloader 区放得下）。

> **一条通用规律**：HAL 模块之间是连带依赖的，缺一个补一个；
> 报 `Undefined symbol HAL_xxx` 时，先看符号前缀属于哪个 `stm32f4xx_hal_yyy.c`。

---

## 9. Git 约定（本机）

- 备份文件（`.bak_*`）、编译产物（`.o/.axf/.bin`）都在 `.gitignore` 里，不会进库
- **push 会失败**：环境变量 `http_proxy=http://127.0.0.1:49618` 是内部代理，出 github 返回 502；
  本机 Clash 在 7897，但走它也 TLS 握手失败。**正确做法是直连**：

```bash
env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY git push origin main
```

- commit 前缀沿用 `feat(...)` / `fix(...)` 风格，正文写清"改了什么 + 上板验证结论"
