# AnyUI 导出 UI 导入与移植指南

> 工程：`第二个项目\task`（STM32F407VET6 + LVGL 9.2.2 + Keil MDK）
> 用途：AnyUI 每次重新导出界面后，把生成代码安全、可重复地同步进固件工程
> 最后验证：2026-11-21，导入温湿度卡片界面，编译 **0 Error(s)**

---

## 1. 先搞清楚：哪些文件要，哪些不要

AnyUI 的导出目录（例如 `C:\Users\86185\Desktop\anyui_test1`）一般是这样：

```text
anyui_test1/
├─ generated/            # 每块屏的 setup_screen_X.c/.h、setup_ui.c/.h、styles、utils
├─ custom/               # custom_event.c/.h（事件回调，带 anyui:preserve 保护）
├─ main.c                # PC SDL 模拟器入口          ← 不要
├─ lv_conf.h             # PC 模拟器用的 LVGL 配置     ← 不要
├─ Makefile              # PC 构建                      ← 不要
├─ SConscript            # PC 构建                      ← 不要
└─ mouse_cursor_icon.c   # 模拟器鼠标图标              ← 不要
```

对应关系：

| AnyUI 导出 | 工程目标 | 说明 |
|---|---|---|
| `generated/*.c` | `task/Core/Src/UI/` | 界面创建代码 |
| `generated/*.h` | `task/Core/Inc/UI/` | 界面结构体、函数声明 |
| `custom/custom_event.c` | `task/Core/Src/UI/` | 事件回调实现 |
| `custom/custom_event.h` | `task/Core/Inc/UI/` | 事件回调声明 |
| `main.c` | **跳过** | 里面有 `main()` 和 SDL 初始化，固件已有自己的 `main.c` |
| `lv_conf.h` | **跳过** | 工程根目录的 `task/lv_conf.h` 才是生效配置（28KB 内存池、RGB565） |
| `Makefile` / `SConscript` | **跳过** | PC 模拟器构建脚本 |
| `mouse_cursor_icon.c` | **跳过** | 模拟器专用 |

固件的启动链路是 `APP_LVGL.c` 里的 `lvgl_task()` → `setup_ui()` → `setup_screen_0()`，不走导出的 `main.c`。

---

## 2. 版本与配置约束（不要随意改）

| 项 | 必须 | 原因 |
|---|---|---|
| LVGL | **9.2.2** | AnyUI 只支持 8.3.7 / 9.2.2 / 9.4 / 9.6，**不支持 9.0**；导出的 `setup_ui.h` 里 `LVGL_TARGET_VERSION` 应等于 `"9.2.2"` |
| 颜色深度 | 16 bit（RGB565） | `setup_ui.h` 的 `COLOR_DEPTH 16` 必须与 `lv_conf.h` 的 `LV_COLOR_DEPTH 16` 一致 |
| 分辨率 | 320×480 | `setup_ui.h` 的 `SCREEN_WIDTH/HEIGHT`，与 ILI9488 一致 |
| 包含路径 | `../Core/Inc`、`../Core/Inc/UI` | 工程内统一写 `#include "UI/xxx.h"` |
| LVGL OS | `LV_OS_NONE` | LVGL 本身不加锁，跨任务刷界面要自己保证互斥，见第 7.2 节 |

> 如果 AnyUI 里把目标版本切到 9.4/9.6 再导出，9.2.2 工程很可能出现一批 `undefined` / 参数不匹配。**导出前先在 AnyUI 里确认目标版本是 9.2.2。**

---

## 3. 标准导入流程（推荐，5 步）

### 3.1 备份旧 UI（30 秒，必做）

```powershell
$ts  = Get-Date -Format 'yyyyMMdd_HHmm'
$bak = "C:\Users\86185\Desktop\第二个项目\_backup_ui_$ts"
New-Item -ItemType Directory -Path "$bak\Src", "$bak\Inc" -Force | Out-Null
Copy-Item 'C:\Users\86185\Desktop\第二个项目\task\Core\Src\UI\*' "$bak\Src" -Force
Copy-Item 'C:\Users\86185\Desktop\第二个项目\task\Core\Inc\UI\*' "$bak\Inc" -Force
Copy-Item 'C:\Users\86185\Desktop\第二个项目\task\MDK-ARM\FreeRTOS_F407VET6.uvprojx' "$bak" -Force
```

备份目录名沿用 `_backup_ui_日期_时间`，回退时整目录拷回即可（见第 8 节）。

### 3.2 一键同步

双击：

```text
task\sync_anyui.bat
```

或在项目根目录执行：

```powershell
python task\sync_anyui.py
```

正常情况下会看到：

```text
√ 已同步 10 个文件
没有新文件，工程文件未改动
```

如果 AnyUI 新增了屏幕/控件文件，会多出：

```text
  新增 .c: setup_screen_1.c
  新增 .h: setup_screen_1.h
√ 已把 2 个新文件加入工程 UI 组
```

脚本做了四件事：

1. 只复制 `generated/` 和 `custom/` 下的 `.c/.h`，跳过 `main.c`；
2. 复制后把 `#include "setup_ui.h"` 一类改成 `#include "UI/setup_ui.h"`；
3. 把新出现的 `.c/.h` 自动插进 Keil 工程的 `UI` 组；
4. 如果检测到 Keil 正在运行，**跳过**改工程文件，并提示手动添加（避免把 uvprojx 写坏）。

### 3.3 检查 include 前缀

同步后随手确认一下：

```powershell
Select-String -Path 'task\Core\Src\UI\*.c','task\Core\Inc\UI\*.h' -Pattern '#include "UI/'
```

应该全是 `#include "UI/xxx.h"`。如果出现裸的 `#include "setup_screen_1.h"`，说明脚本里的正则没覆盖这个新头文件，见第 4 节。

### 3.4 编译

在 `cmd` 里执行（路径按实际工程改）：

```bat
cmd /c ""D:\Keil5 C51\UV4\UV4.exe" -b "C:\Users\86185\Desktop\第二个项目\task\MDK-ARM\FreeRTOS_F407VET6.uvprojx" -j0 -o "C:\Users\86185\Desktop\第二个项目\task\MDK-ARM\build_import.log""
```

然后只看日志末尾：

```powershell
Get-Content 'task\MDK-ARM\build_import.log' -Tail 5
```

期望结果：

```text
Program Size: Code=237954 RO-data=28794 RW-data=372 ZI-data=102012
"FreeRTOS_F407VET6\FreeRTOS_F407VET6.axf" - 0 Error(s), 267 Warning(s).
```

> ⚠ **UV4 命令行有警告时退出码也可能是 1，不要用 `$LASTEXITCODE` 判断成败。** 唯一可信的是日志里的 `0 Error(s)`。267 个警告基本都是 LVGL 内核的 `#188-D` 枚举警告，与 UI 无关。

### 3.5 下载并上电验证

Keil 里按 `F8`（Load）下载，或使用你惯用的 ST-Link 工具。上电后确认：

- [ ] 屏幕背景是蓝色（`0x549ef7`），不是白屏/黑屏
- [ ] 能看到 `Temp` / `Humi` 两个标签和两个 `00.0`
- [ ] 进度条显示在约 25% 位置
- [ ] 触摸仍能响应（本次界面没有按钮，可用触摸日志/其他控件验证）

---

## 4. `sync_anyui.py` 的关键逻辑

脚本位置：`task/sync_anyui.py`；批处理：`task/sync_anyui.bat`。

| 变量/函数 | 作用 | 注意 |
|---|---|---|
| `SRC` | AnyUI 导出目录，当前写死 `C:\Users\86185\Desktop\anyui_test1` | 导出目录换了就要改这里 |
| `DST` | `os.path.dirname(os.path.abspath(__file__))`，即脚本所在的 `task/` | 整个工程复制/改名后仍指向自己，不会同步到旧工程 |
| `PROJ` | `task/MDK-ARM/FreeRTOS_F407VET6.uvprojx` | 改工程名前要同步改 |
| `SKIP` | `{"main.c"}` | 只跳过 `main.c`，其余 `.c` 全同步 |
| `collect_pairs()` | 收集 `generated/*.c`、`generated/*.h`、`custom/*.c`、`custom/*.h` | 不递归子目录；若 AnyUI 新增子目录要扩展 |
| `normalize_includes()` | 把裸头文件名改成 `UI/` 前缀 | 正则只认 5 个旧头文件，见下 |
| `add_to_project()` | 在 `UI` 组的 `</Files>` 前插入 `<File>` 节点 | Keil 运行时跳过；插入前会检查锚点 |
| 末尾 `input()` | 双击运行时停住窗口 | 自动化调用要 `"" \| python task\sync_anyui.py` |

### 正则的覆盖范围（最容易踩）

```python
UI_HEADER_RE = re.compile(
    r'#include "(custom_event|utils|styles|setup_ui|setup_screen_0)\.h"'
)
```

它只认这 5 个头文件。**AnyUI 一旦新增 `setup_screen_1.h`、`ui_events.h` 之类，必须把新名字加进正则**，否则新文件里的 include 不会加 `UI/` 前缀。虽然工程 IncludePath 同时有 `../Core/Inc` 和 `../Core/Inc/UI`，裸文件名可能也能编过，但风格不统一、后面容易出重名歧义，建议补齐。

建议改成能覆盖多块屏的写法：

```python
UI_HEADER_RE = re.compile(
    r'#include "(setup_screen_\d+|setup_ui|styles|utils|custom_event)\.h"'
)
```

**不要**图省事写成 `#include "([A-Za-z0-9_]+\.h)"` 这种通配，它会把 `#include "lvgl.h"`、`#include "main.h"` 也改成 `UI/lvgl.h`，直接编译失败。

---

## 5. 没有脚本时：手工导入

1. **备份**：同 3.1。
2. **复制**：把 `generated/*.c`、`custom/custom_event.c` 复制到 `task/Core/Src/UI/`；`.h` 复制到 `task/Core/Inc/UI/`。不要复制 `main.c`、`lv_conf.h`、`Makefile`、`SConscript`。
3. **改 include**：把 `#include "setup_ui.h"` 改成 `#include "UI/setup_ui.h"`，其余同理。
4. **加入 Keil 工程**：打开 uvprojx → 右键 `UI` 组 → `Add Existing Files to Group 'UI'...` → 选中新增的 `.c`（`.h` 可加可不加，加了便于浏览）。不要加到别的组，否则会 `L6200E: multiply defined`。
5. **编译**：同 3.4。

---

## 6. 常见坑

| # | 现象 | 原因 | 处理 |
|---|---|---|---|
| 1 | 编译报 `main` 重定义、`SDL_*` 未定义 | 把导出的 `main.c` 一起拷进来了 | 只同步 `generated/`、`custom/`，跳过 `main.c` |
| 2 | 同步完发现旧工程 `Desktop\task` 被改了 | 脚本 `DST` 曾写死旧路径 | 已修为脚本自身目录；换工程后先看脚本打印的“目标:” |
| 3 | 新界面按钮点了没反应 | 新导出界面没有绑定事件，旧 `ui_btn1_toggle` 成了死代码 | 在 AnyUI 里重新给按钮配事件，再导出；见 7.1 |
| 4 | 标签一直是 `00.0` | 只画了静态文本，没绑采集数据 | 在 `app_logic.c` 里刷标签，见 7.2 |
| 5 | `L6200E: Symbol xxx multiply defined` | 同一个 `.c` 被加进两个组 | 在 Keil 里删掉重复项，只保留 `UI` 组 |
| 6 | `undefined symbol setup_screen_1` | 新文件没进工程（脚本因 Keil 打开而跳过） | 关掉 Keil 重跑脚本，或手动 Add Existing Files |
| 7 | 重新导出后自己改的 UI 代码没了 | 改的是 `generated/` 下的生成文件 | 业务代码写 `Core/Src/APP/app_logic.c`；事件回调写在 `custom_event.c` 的 preserve 块内 |
| 8 | 在工程副本里改 `custom_event.c`，下次同步被覆盖 | 同步源是 AnyUI 那边的文件 | preserve 代码在 AnyUI 里改，或改 `anyui_test1/custom/custom_event.c` 后再同步 |
| 9 | 编译大量 LVGL API 未定义/参数不匹配 | AnyUI 目标版本不是 9.2.2 | 在 AnyUI 里切回 9.2.2 重新导出 |
| 10 | 新增 `setup_screen_1` 后 include 没前缀 | 脚本正则只覆盖 5 个旧头文件 | 扩展 `UI_HEADER_RE`，见第 4 节 |
| 11 | 改完 uvprojx 后 Keil 打不开/文件重复 | 手工编辑 XML 出错 | 用备份的 uvprojx 覆盖回去，重新用脚本或 GUI 添加 |
| 12 | 从采集任务直接刷标签，偶发死机/花屏 | `LV_USE_OS = LV_OS_NONE`，LVGL 不是线程安全的 | 在 `lvgl_task` 上下文刷新，或加互斥锁，见 7.2 |

---

## 7. 新界面的业务逻辑怎么接

### 7.1 事件回调：在 AnyUI 里配，不要手改生成文件

AnyUI 导出时，如果按钮配了事件，`setup_screen_0.c` 里会自动生成类似：

```c
lv_obj_add_event_cb(screen_0.button_1, Event, LV_EVENT_CLICKED, NULL);

static void Event(lv_event_t *event) {
    LV_UNUSED(event);
    ui_btn1_toggle(event);
}
```

而 `ui_btn1_toggle()` 的实现放在 `custom_event.c` 的 `anyui:preserve` 块里。**每次导出只刷新 preserve 块外面的代码，块里的实现会保留。**

所以正确姿势：

1. 在 AnyUI 界面编辑器里给控件添加事件，选择对应的 custom 函数；
2. 在 AnyUI 的自定义代码里写函数实现（或改 `anyui_test1/custom/custom_event.c` 的 preserve 块）；
3. 重新导出 → 同步。

如果新界面没有按钮，`ui_btn1_toggle` 会留在文件里但没人调用。想保留就留着，想清理就在 AnyUI 侧删掉对应 preserve 块，避免以后误以为它还生效。

### 7.2 数据绑定：在 `app_logic.c` 里刷控件

`setup_screen_0.c` 里的 `screen_0` 结构体是 `static`，外部拿不到。最省事的办法是用 LVGL 的子对象顺序访问（顺序就是创建顺序）：

```c
/* Core/Src/APP/app_logic.c */
#include "UI/setup_screen_0.h"

void ui_refresh_temp_humi(float temp, float humi)
{
    lv_obj_t *scr = setup_screen_0();          /* 已创建则直接返回 */
    if (scr == NULL || lv_obj_get_child_count(scr) < 6)
        return;

    lv_obj_t *l_temp = lv_obj_get_child(scr, 3);   /* label_46 */
    lv_obj_t *l_humi = lv_obj_get_child(scr, 4);   /* label_47 */
    lv_obj_t *bar    = lv_obj_get_child(scr, 5);   /* bar_48 */

    lv_label_set_text_fmt(l_temp, "%d", (int)(temp + 0.5f));
    lv_label_set_text_fmt(l_humi, "%d", (int)(humi + 0.5f));
    lv_bar_set_value(bar, (int32_t)(humi + 0.5f), LV_ANIM_OFF);
}
```

注意：

- **子对象索引依赖创建顺序**，AnyUI 改布局后索引可能变。每次换界面后对照 `setup_screen_0.c` 重新确认一遍（`container_43` 是 0，`label_44` 是 1，依次到 `bar_48` 是 5）。
- `lv_conf.h` 里 `LV_USE_FLOAT = 0`，**`lv_label_set_text_fmt(..., "%.1f", x)` 不会输出小数**。要一位小数就自己拆整数/小数位拼字符串，或先把 `LV_USE_FLOAT` 打开（会增加代码体积）。
- **线程安全**：`LV_USE_OS = LV_OS_NONE`，LVGL 没有内置锁。不要在 RS485/采集任务里直接调 `lv_label_set_text`。推荐把最新温湿度放进全局变量，在 `lvgl_task()` 的循环里调用 `ui_refresh_temp_humi()`；或者用 FreeRTOS 互斥锁把 LVGL 调用包起来。

---

## 8. 回退

1. 关闭 Keil（避免它把 uvprojx 再写回）。
2. 把备份目录里的 `Src/*` 拷回 `task/Core/Src/UI/`，`Inc/*` 拷回 `task/Core/Inc/UI/`。
3. 如果那次导入新增过文件，把备份的 `FreeRTOS_F407VET6.uvprojx` 也拷回 `task/MDK-ARM/`。
4. 重新编译，确认 `0 Error(s)`。

---

## 9. 多屏 / 升级时的额外检查

- **新增屏幕**：脚本会复制 `setup_screen_1.c/.h` 并加入工程，但 `UI_HEADER_RE` 不会给新头文件加前缀；同时 `setup_ui.c` 里要有人调用 `setup_screen_1()`（AnyUI 导出会处理），否则新屏不会显示。
- **新增图片/字体**：AnyUI 若导出 `generated/` 下的资源 `.c`，脚本会一并复制；但要确认 `lv_conf.h` 里对应字体/图片解码开关已打开，否则链接或运行时会缺符号。
- **升级 LVGL**：AnyUI 目标版本、`lv_conf.h`、工程里 `lvgl/` 源码版本三者必须一致，不能只换其中一个。
- **换屏/换分辨率**：`setup_ui.h` 的 `SCREEN_WIDTH/HEIGHT`、`lv_port_disp.c` 的缓冲尺寸、ILI9488 初始化要一起改。

---

## 10. 一次性检查清单

导入前：

- [ ] AnyUI 目标 LVGL = 9.2.2，颜色深度 16
- [ ] 已备份 `Core/Src/UI`、`Core/Inc/UI`、`uvprojx`
- [ ] Keil 已关闭（让脚本能改工程文件）

导入后：

- [ ] 同步输出“已同步 N 个文件”，新增文件已加入 `UI` 组
- [ ] 所有 UI 头文件引用都是 `#include "UI/xxx.h"`
- [ ] 编译日志末尾 `0 Error(s)`
- [ ] 下载后界面元素、颜色、进度条正常
- [ ] 触摸正常
- [ ] 若界面有按钮：点击有反应（事件已重新绑定）
- [ ] 若界面有数值：数值会随采集更新（已绑数据）
- [ ] 没有从其他任务直接操作 LVGL 对象

---

## 11. 本次导入记录（2026-11-21）

| 项 | 内容 |
|---|---|
| 导出源 | `C:\Users\86185\Desktop\anyui_test1` |
| 导入文件 | 10 个（`generated/` 8 个 + `custom/custom_event.c/.h`） |
| 旧界面 | `button_1` + `label_2 "D3"` + `label_3 "ON\n"`，点击翻转 PA7 |
| 新界面 | 蓝底卡片 + `Temp`/`Humi` 标签 + 0~100 进度条，**无按钮、无事件** |
| 备份 | `_backup_ui_20261121_2149`（Src/、Inc/、uvprojx） |
| 编译 | `Code=237954 RO-data=28794 RW-data=372 ZI-data=102012`，0 Error / 267 Warning |
| 对比旧版 | `Code` 236594 → 237954（+1.3KB）；`ZI` 102204 → 102012 |
| 遗留 | `ui_btn1_toggle` 仍在但无人调用；`label_46/label_47` 仍是静态 `00.0` |

---

## 12. 命令速查

```powershell
# 同步
python task\sync_anyui.py

# 编译
cmd /c ""D:\Keil5 C51\UV4\UV4.exe" -b "C:\Users\86185\Desktop\第二个项目\task\MDK-ARM\FreeRTOS_F407VET6.uvprojx" -j0 -o "C:\Users\86185\Desktop\第二个项目\task\MDK-ARM\build_import.log""

# 看结果
Get-Content 'task\MDK-ARM\build_import.log' -Tail 5

# 检查 include 前缀
Select-String -Path 'task\Core\Src\UI\*.c','task\Core\Inc\UI\*.h' -Pattern '#include "UI/'
```
