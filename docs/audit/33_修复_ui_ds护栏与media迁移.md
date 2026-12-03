# 33 修复：ui_ds 护栏自检 + ds_lint + media 页迁移（阶段 3-A）

- 日期：2026-12-04
- 依据：`docs/audit/00_总报告.md`、`docs/audit/10_设计系统一致性.md`（§5.3 越界护栏建议 / §5.4 豁免机制）、`docs/design_system_v2.md` §6.2-B
- 真实构建源：`/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/`
- 同步镜像：`/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/`
- 版本：0.13.0（不变）
- 边界：只动设计系统与 media 页；settings/chat/wifi/bt/sessions 及其他页面未改；相机/录音/仲裁业务调用零改动。

---

## 任务 1：ui_ds 子件越界自检（防回潮）

### 1.1 加了什么检查

`ui_ds.c` 新增静态函数 `ds_check_bounds(parent, obj, y, h, name)`：

```
if (parent 为空 || obj 为空) return;
if (parent 具备 LV_OBJ_FLAG_SCROLLABLE) return;      /* 滚动容器豁免 */
parent_h = lv_obj_get_height(parent);
if (parent_h > 0 && y + h > parent_h)
    PR_WARN("<ds-overflow> %s y=%d h=%d 越过父高 %d（y+h=%d>parent_h=%d）", ...);
```

纪律：

- **只告警、不拒绝创建**：越界后仍完整创建并返回原对象。正常但紧凑的布局不会因告警崩掉，串口留痕即止。
- 检查在 `set_pos/set_size` **之后**执行：`lv_obj_get_height` 此时才返回已设定父高，避免读到 0/旧值。
- 告警含组件名、y、父内容高，并把 `y+h` 与 `parent_h` 一起打印，可直接验算定位。

接入点（所有接受绝对 y 的工厂）：

| 工厂/内部件 | 组件名标签 | 参与检查的高度 |
|---|---|---|
| `ds_deco()`（页根/header/body/弹窗遮罩/面板/列表盒/内容区共用） | `ds_deco` | 入参 h |
| `ds_label()`（shell 标题/状态行/副头/提示行；仅 w>0 绝对定位时） | `ds_label` | 实测行高（取不到按 16px 字高） |
| `ui_ds_btn_at()` | `ui_ds_btn_at` | 恒 `UI_DS_BTN_H`(40) |
| `ui_ds_btn_bar_at()` | `ui_ds_btn_bar_at` | clamp 后实际 h（24~39 豁免带按实际高判，不因先建 40 误报） |
| `ui_ds_textfield()` | `ui_ds_textfield` | 入参 h |
| `ui_ds_list()` | 经 `ds_deco` 覆盖 | 入参 h |
| `ui_ds_hint()` / `ui_ds_status_line()` | 经 `ds_label` 覆盖 | 实测行高 |
| `ui_ds_empty/empty2/loading()` | 经 `ds_deco`（铺满 parent） | parent 尺寸 |

> `ui_ds_btn()`（流式）不接收绝对 y，不检查；`ui_ds_cell()` 用网格布局（非绝对 y），不检查。
> 实现为避免 bar 变体"先建 40 再改 h"造成重复/误报，`ds_btn_build()` 不做检查，由 `ui_ds_btn_at` 与 `ui_ds_btn_bar_at` 按最终高度各自检查一次。

### 1.2 滚动容器如何豁免

`ds_check_bounds` 先查 `lv_obj_has_flag(parent, LV_OBJ_FLAG_SCROLLABLE)`，为真直接 return。
理由：滚动容器内子件 y 超出视口是滚动存在的正常预期。settings 页阶段 2 已做滚动式重排
（内容约 554px > 容器 412px），其页面容器在 `ui_settings.c:992` 显式
`lv_obj_add_flag(page, LV_OBJ_FLAG_SCROLLABLE)`；即便该页子件以后改走 ui_ds 工厂也不会误报。
`ui_ds_list` 的滚动区（flex 列 + 自动滚动条）同样天然豁免。

### 1.3 告警示例

```
<ds-overflow> ui_ds_btn_at y=312 h=40 越过父高 332（y+h=352>parent_h=332）
```

即审计 10 号描述的 memo 动作行历史形态（body 332 高，按钮 y312+40=352，底部 20px 被裁；
该行阶段 2 已上移修复），此示例仅演示护栏文案。滚动容器内同形态不告警。

### 1.4 编译

T1 单次编译：BUILD SUCCESS，版本 0.13.0（详见文末「编译结果」）。

---

## 任务 2：ds_lint 护栏脚本

文件：`/home/luyicheng/Documents/projects/t5-board/tools/ds_lint.py`（Python 3，仅标准库）。

### 2.1 检查项

| 编号 | 检查 | 级别 | 实现口径 |
|---|---|---|---|
| C1 | `ui_*.c` 裸 hex 色值 `0x[0-9A-Fa-f]{6}`，且不在 `ui_ds.c`/`ui_theme.h` | **违规** | 注释先剥离（保行号）；`HEX_EXEMPT` 登记表支持"画布像素 buffer"类白名单（当前空——media 画布底已收编为 `UI_COL_CANVAS`） |
| C2 | `ui_*.c` 直接 `lv_style_set_*`（非 ui_ds/ui_theme 内部） | 警告 | 当前全仓库 0 命中（各页用的是 `lv_obj_set_style_*`，检查保留防新增） |
| C3 | 可点击控件高度 < 40：`lv_obj_set_size` 第 2/3 参数、`lv_obj_set_height` 数值 <40 | 警告 | 豁免单列且不计违规：`ui_kbd.c` 键帽 34~36、`ui_ds_btn_bar_at` 24~39 豁免带、`ui_app.c` tab 钮 32、`ui_ds.c` 组件内部（行内删钮 26/徽标 12/自测壳） |
| C4 | 直接引用 `lv_font_*`（现无 `UI_FONT_*` 令牌体系） | 警告 | `ui_ds.c` 组件内部除外；应用应经 ui_ds 标签/按钮 |

使用方式：

```bash
python3 tools/ds_lint.py                    # 全部 ui_*.c，只报告，exit 0
python3 tools/ds_lint.py --strict           # 任一违规/警告 → exit 1
python3 tools/ds_lint.py ui_media.c         # 只审单文件（迭代用）
python3 tools/ds_lint.py --strict ui_media.c
```

已实测退出码：media 默认 0、`--strict` media 0、`--strict ui_files.c` 0、`--strict` 全量 1（
未迁页存量问题，符合预期）。

### 2.2 media 迁移前后违规数对比（脚本口径）

| 检查项 | 迁移前 | 迁移后 |
|---|---|---|
| C1 裸 hex | **3**（`0xffffff` / `0x0d1420` / `0x7c3aed`） | 0 |
| C2 lv_style_set_* | 0 | 0 |
| C3 高度 <40 | 0（六钮本就 40 高） | 0 |
| C4 lv_font_* | **6** | 0 |
| **合计 违规+警告** | **9** | **0** |

`[ds-lint] ui_media.c: 全绿`（--strict 也通过）。

全仓库前后（含未迁页存量，供趋势参考；C3 基线含 ui_ds 组件内部 3 项，加豁免后归豁免）：

| 项 | 迁移前 | 迁移后 |
|---|---|---|
| C1 违规 | 116 | 113（−3） |
| C2 | 0 | 0 |
| C3 警告 | 18 | 15（另 3 项登记豁免） |
| C4 警告 | 94 | 88（−6） |
| 合计 | 228 | 216 |

### 2.3 剩余豁免清单（media + 脚本登记）

脚本对 media 的豁免计数为 **0**。设计层面的合理例外仅有：

1. **相机预览画布**：`lv_canvas_create` + 2 处 `lv_obj_set_style_border_*`（无 ui_ds 画布组件，设计文档 §6.2-B1 明确画布像素 buffer 例外）。颜色全部走令牌（`UI_COL_CANVAS` / `UI_COL_PRIMARY`），无裸 hex。
2. **"拍照"紫**：改用 `UI_DS_BTN_PURPLE`（与迁移前 `0x7c3aed` 同值，外观不变）。审计 10 号 P3 指出"同值不同义"；按本任务"外观/行为不变"约束保留紫语义，登记为**语义豁免**（后续若要收敛，可改 SECONDARY 或新增 CAMERA 令牌，属设计决策）。
3. **"停止"灰钮**：新增 `UI_DS_BTN_MUTED`（`UI_COL_DISABLED` 底白字、**仍可点**），刻意不用 `ui_ds_btn_set_enabled(false)`——后者会清 CLICKABLE 改变行为。
4. 脚本登记但当前无命中的豁免：`ui_kbd.c` 键帽 34~36、`ui_app.c` tab 钮 32、`ui_ds.c` 组件内部（C3）；`HEX_EXEMPT` 机制留给未来画布 buffer 登记。

### 2.4 如何接入（本任务**未**接入构建，遵守"不阻塞编译"）

- **提交前钩子**（推荐，增量严格）：
  ```sh
  # .git/hooks/pre-commit
  files=$(git diff --cached --name-only --diff-filter=ACM \
          | grep 'apps/t5_terminal/src/ui_.*\.c$' | xargs -r -n1 basename)
  [ -z "$files" ] || python3 tools/ds_lint.py --strict $files || exit 1
  ```
- **CI 步骤**（全量迁移完成前用白名单，避免存量未迁页挡住流水线）：
  ```sh
  ok="ui_files.c ui_kitchen.c ui_media.c ui_memo.c ui_dl.c ui_term.c ui_vnc.c"
  for f in $ok; do python3 tools/ds_lint.py --strict "$f" || exit 1; done
  ```
  规划 3-B/3-C 迁完后改为 `python3 tools/ds_lint.py --strict` 全量门禁。
- 明确**不加**到 CMake/`tos.py build`：此脚本为报告型护栏，避免编译期误伤。

---

## 任务 3：media 页迁移到 ui_ds

### 3.1 迁移前清点（`ui_media.c`，HEAD 版 490 行）

| 类别 | 数量 | 明细 |
|---|---|---|
| 手写按钮工厂 | 1 | 私有 `btn_new()`（自建 bg/按下态/圆角/白字/事件） |
| 手写按钮实例 | 6 | 录音/停止/回放/保存/拍照(JPEG)/录像（6×(x,y,w,h)=24 个数值字面量） |
| 手写标签实例 | 6 | 页面标签 5（存储/相机/REC/录音/拍照结果）+ 工厂内按钮文字标签 1 |
| 手写列表 | 0 | 无 |
| 手写弹窗 | 0 | 无 |
| 手写空态 | 0 | 无 |
| 结构化信息条 | 0 | 实际情况：5 条裸 label 承担状态/信息行（未走组件） |
| 手写画布 | 1 | `lv_canvas_create`（相机预览 240x240，保留） |
| 直接 `lv_obj_set_style_*` | 22 | 按钮 8、标签 8、画布 2、动态态 4（录像/存储） |
| 裸 hex 色值（代码） | 3 | `0xffffff`、`0x0d1420`、`0x7c3aed`（注释另 1 处） |
| 直接 `lv_font_cjk_16` | 6 | 工厂 1 + 标签 5 |
| 硬编码尺寸/坐标 | ~35 | 六钮 24 数值 + 5 标签坐标 10 + 拍照标签宽 304；另有预览坐标宏 2 |

### 3.2 迁移后清点

| 类别 | 迁移后 | 实现 |
|---|---|---|
| 手写按钮工厂/实例 | **0 / 0** | 6 钮全部 `ui_ds_btn_at`（语义 style + 组件内建按下态/白字/字表核对） |
| 手写标签实例 | **0** | 5 条全部 `ui_ds_status_line`（REC/录音/拍照/存储/相机），文字更新走 `ui_ds_status_line_set` |
| 手写列表/弹窗/空态 | 0 | 原本就没有 |
| 手写画布 | 1 | 保留（设计文档明确的画布例外），颜色改令牌 |
| 直接 `lv_obj_set_style_*` | 22 → **2** | 仅剩画布边框（无组件可用，颜色走令牌） |
| 裸 hex 色值（代码） | 3 → **0** | 白字→组件内 `UI_COL_BTN_TEXT`；画布底→新令牌 `UI_COL_CANVAS`；拍照紫→`UI_DS_BTN_PURPLE` |
| 直接 `lv_font_cjk_16` | 6 → **0** | 字体由 ui_ds 标签/按钮统一 |
| 硬编码尺寸/坐标 | 保留 6 钮坐标尺寸（行为不变要求） | 标签位置同值传入工厂；文件行数 490 → 452 |

### 3.3 行为/布局不变性论证

1. **几何逐字保持**：六钮仍为 (8,272,70x40) (86,272,70x40) (164,272,70x40) (242,272,70x40)
   (8,316,148x40) (164,316,148x40)；标签仍为存储(8,0)、相机(200,0)、REC(264,358)、
   录音(8,358)、拍照结果(8,380,宽304)。预览画布仍 (40,24) 240x240。
2. **颜色取值等价**：DANGER=0xdc2626、MUTED=0x475569(原 UI_COL_DISABLED)、PRIMARY=0x2563eb、
   TEAL=0x0f766e、PURPLE=0x7c3aed、WARN=0xb45309(原 UI_COL_AMBER)、按下态=0x4b5f7d(原
   UI_COL_PRESSED) 全部与迁移前同值；文字统一 `UI_COL_BTN_TEXT`(白)。
3. **交互通道不变**：六个回调函数体（`audio_app_start_rec/stop_rec`、`arb_owner/arb_release/
   arb_request`、`audio_app_save_wav`、`voice_memo_import_from_root`、`camera_app_shoot/rec_*`）
   逐行未改，仅签名从 `lv_event_cb_t` 改为 `ui_ds_btn_cb_t(void*)`（原实现本就忽略事件参数）。
   `git diff` 中 audio/camera/arb 相关行 **零增删**（已核对）。
4. **"停止"仍可点**：`UI_DS_BTN_MUTED` 不清 CLICKABLE；未用 `ui_ds_btn_set_enabled`，
   与迁移前"灰底但可点"完全一致。
5. **录像钮状态机不变**：仍只在状态翻转时改控件；文案"录像/停止录像"经
   `ui_ds_btn_set_text`，底色经 `ui_ds_btn_set_style(WARN/DANGER)`，取值同迁移前。
6. **标签语义色不变**：存储 OK→`UI_DS_ST_OK`/拔卡 WARN→`UI_DS_ST_WARN`；相机 DIM；
   REC ERR_TEXT；录音 INFO(TEXT_MID)；拍照结果 DIM(TEXT_LO)。
7. **唯一观感增量**：ui_ds 按钮按下时有 2px 下移反馈（组件既定默认，非交互逻辑改动）；
   存储/相机标签新增定宽（184/120，DOT 截断）——现有文案实测均在宽度内，无可见变化。
8. **业务边界**：camera_app/audio_app/audio_arbiter 调用、定时器、生命周期、TF 热插拔逻辑均未触碰。

---

## 镜像同步清单

固件源码镜像范围为 `apps/t5_terminal/src/` 全部文件（tools/docs 不在镜像范围）。

| 变更文件（绝对路径） | 镜像目标 | cmp |
|---|---|---|
| `/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/ui_ds.c` | `/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/ui_ds.c` | 一致 |
| `/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/ui_ds.h` | `/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/ui_ds.h` | 一致 |
| `/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/ui_theme.h` | `/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/ui_theme.h` | 一致 |
| `/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/ui_media.c` | `/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/ui_media.c` | 一致 |

全量自检：`for f in SRC/*; do cmp -s ...; done` → **112/112 文件零不一致**。
镜像侧另有 `CMakeLists.txt`、`app_default.config` 两个镜像工程文件（构建源目录本就没有，
属既有结构差异，非本次改动）。

新建文件（不在镜像范围）：

- `/home/luyicheng/Documents/projects/t5-board/tools/ds_lint.py`
- 本报告 `/home/luyicheng/Documents/projects/t5-board/docs/audit/33_修复_ui_ds护栏与media迁移.md`

---

## 编译结果

命令（串行，flock 互斥）：

```bash
cd /home/luyicheng/Documents/projects/t5-board/src/TuyaOpen && source ./export.sh \
  && cd apps/t5_terminal \
  && flock /tmp/t5_build.lock ../../.venv/bin/python ../../tos.py build
```

| 轮次 | 内容 | 结果 |
|---|---|---|
| T1 | 任务 1（越界自检）后 | **BUILD SUCCESS**，`t5_terminal_QIO_0.13.0.bin` |
| T3 | 任务 3（media 迁移 + MUTED 样式 + CANVAS 令牌）后 | **BUILD SUCCESS**，`t5_terminal_QIO_0.13.0.bin` |

两轮版本均 **0.13.0 未变**。命令尾部 shell 报 `exit: command not found (127)` 是
`export.sh` 退场脚本的环境噪音，构建本体已打印 `[ BUILD SUCCESS ]` 并产出产物。

---

## 未真机验证声明

**本次改动未烧录、未接串口、未在 T5 真机运行**，全部结论来自静态检查、`tos.py build`
与代码推演。以下 media 页行为需真机回归：

1. 六钮位置/尺寸/文字与迁移前一致（尤其 70 宽四钮文字不挤、148 宽两钮居中）。
2. "停止"灰钮**仍可点**（MUTED 样式不清 CLICKABLE）：空闲点停止无副作用、录音中点停止能收尾。
3. 录像钮待机=暖橙、录制中=危险红，文案"录像/停止录像"随状态翻转（100ms 定时器路径）。
4. 按下态视觉：统一 `UI_COL_PRESSED` 底 + 2px 下移（新增观感，确认不误触）。
5. 存储/相机标签 DOT 截断：插拔 TF 时"存储：TF/NONE"变色且不被截断；相机状态文案完整。
6. REC 红点仅录制中显示；录音/回放/保存/拍照结果文案原样更新（含错误文案）。
7. 相机预览 240x240 位置/边框/首帧前底色（`UI_COL_CANVAS`=原 0x0d1420）无变化。
8. 录音回放仲裁：白噪音播放时点回放提示"音频被占用"；本页录音回放可被再次点击停止；
   切页后 `arb_release` 只释放本页声源。
9. 串口观察新增护栏：正常页面不应出现 `<ds-overflow>`（media 页子件最高 380+16=396<412，
   按钮 356<412）；若出现即真实越界，按告警行定位。
10. 息屏唤醒/来回切页后 media 页控件无重建残留（RESIDENT 常驻语义未变）。