# 计划 2026-12-02 深度尺寸：选源 / 容量 / 交集（含每刀踩坑回避）

> 依据：`xess_fg_developer_guide_8fe81bd.md`（Intel）L791-799、L847-853、L967-978（letterboxing）；
> `ProgrammingGuideDLSS_G.md` §10.0（动态尺寸 + `dynamicResWidth/Height`）。
> 现状：R376c 把"声明深度"的**尺寸和格式**一起吞进了 lane（`gpu1_context.cpp:23696-23725`），
> 而 provider 层的"同尺寸"门控把 tag 约束实现成了资源约束 + 拒帧（`xess_fg.cpp:1813-1825`）。

## 0 目标 / 不做什么

**目标**：PBZ 恢复深度与 XeSS-FG；RE4 不回退；鬼武者（1 像素）这类有解；规则不含游戏名、不含实测常数。
**不做**：不改游戏资源的句柄/内容/状态；不做缩放 pass（默认关）；不拒帧；不动颜色/UI/backbuffer 的 tag；不动 `Pipe`/`NRScale`/`XeFGFrames`/`RingWindow`。

## 1 四条规则（写死，后面每刀都对着它）

### 1.0 原来错在哪（这一节是本次修复的定性，后面四条规则都由它推出）

指南的**要求是真的**，三处原文：

- L798：`motion vectors and depth have the same resourceSize`
- L853：`Buffer size must be the same as the Motion Vectors buffer size.`
- L677：`Buffer size must be the same as the motion vectors buffer.`

但同一份指南把"有效区域"和"资源尺寸"分开了：

- L791-794：`resourceBase` / `resourceSize` 描述的是 `pResource` 内的**有效区域**（valid region），不是资源本身的尺寸；
- L967-978（Letterboxing）：官方就是拿这两个字段处理"资源比有效区域大"，并且要求插值区域在 HUD-less / UI / back buffer 之间**彼此相同**——与 depth/mvec 是同一个模式。

我们原来的写法（`xess_fg.cpp:1813-1825`）比较的是**我们自己 lane 资源的尺寸**，不等就 `return false`（拒帧、不花 present id）。
⇒ **要求读对了，实现层次读错了**：把"tag 上的 `resourceSize` 约束"实现成了"资源尺寸约束"，把"子区域机制"换成了"拒帧"。
⇒ 正确做法只在一处：**在 tag 边界取交集**（两个整数写进我们自己的 tag 结构），资源 / 句柄 / 状态一个字节不动。
⇒ 可迁移判据：*provider 的尺寸约束只存在于 tag；`resourceSize` 是有效区域不是资源大小；凡是"尺寸不符所以不出帧"的代码，都该改成"选源 → 留容量 → 标交集"。*

| # | 规则 | 一句话判据 |
|---|---|---|
| **R1** | 插值网格由 motion vectors 定义 | `guide_extent = mvec.extent`；depth 向它对齐，而不是"两者不等就放弃" |
| **R2** | 传输层只负责"搬得过来" | lane/ring = **容量**（= max 候选源）；逐帧按源自己的 desc 算 footprint；尺寸不符**不丢帧** |
| **R3** | provider 的尺寸约束只存在于 tag | 两边 tag 同一个 `resourceSize = (min w, min h)`、`resourceBase=(0,0)`；相等时与今天逐字节相同 |
| **R4** | 尺度差异才谈缩放 | 某轴 `min/max < 0.75` 才标 `guide-degraded`；缩放 pass 独立、默认关、必须截屏 A/B |

## 2 分阶段（一次一变量；每刀都要：备份 → 构建 → `[R141n]` 自证 → 部署 → 一臂 → 判据 → 回退命令）

### P0 基线（不改代码，只取证）

1. 记下两个游戏的部署件身份：RE4 `1,991,680 / 5D4F6112…`（写盘 19:22:28）；PBZ `1,986,560 / 63B5298…`（14:17:54）。
2. **PBZ 基线**：现有 `E:\...\PBZ\platform\steam\ReShade.log`（19:19）就是 R376c 的行为，可直接当基线；若要复跑，必须**进到可玩画面**（菜单无深度，`[R63]` 会 invalid），录 60–90 s。
3. 判据：`[R63] ... 0.0% of sealed frames carried depth`、`size-rejected` 与 f 同步涨、`[XFG][HO] tag skipped ... depth=NULL`、`framesPresented=1 genResult=-14`。
4. 回退：无（没改东西）。

### P1a 只修"lane 格式"（一刀一行，先看 PBZ 会不会回来）

- 改：`gpu1_context.cpp:23712` 去掉 `s.depth_format = (unsigned)dd.Format;`——lane 永远是它自己的单平面浮点格式（R32_FLOAT / 由 tap 决定）；尺寸仍可按声明。
- 理由：PBZ 的 `[R376]` 自己写了"the game's depth is format 19 and the depth lane is format 19 - not one copyable family"；`same_family(19, *)=false` ⇒ 任何源都进不来。这一行就是 PBZ 的元凶候选。
- 构建 + 部署到 PBZ（RE4 不动，先不部署）。
- 判据（PBZ，可玩画面）：`[R63] valid>0`、`100% carried`、`size-rejected=0`、`framesPresented=2`；`[R141n]` 与构建产物一致。
- 若 PBZ 深度回来但 `framesPresented` 仍 1 ⇒ 记录，进 P2（tag 层），不要回退 P1a。
- 回退：换回 PBZ 备份 addon（`nvngx.dll_mgpu_bridge.addon64.prev`）。

### P1b lane 选源（R1/R2 的"选对源"）

- 改：`gpu1_context.cpp:23703-23707` 增加"会不会被拷"的判据：
  ```cpp
  const bool decl_route = (mgpu::depthsrc::mode() != 0) /* 或 DepthContract 生效 */;
  const bool decl_ok    = decl_route && r376c_declared_depth_desc(&dd)
                          && mgpu::depthsrc::same_family(lane_fmt, (unsigned)dd.Format);
  // decl_ok 才用声明的 w/h；否则用 tap 的 w/h
  ```
  注意：**lane 格式不参与这次选择**（P1a 已定）。
- 判据：RE4 仍取声明 2560×1440、深度 100%、`framesPresented=5`、present 不退化；PBZ 仍 `100%`、`framesPresented=2`。
- 回退：换回构建前 addon + `git apply -R` 本刀 patch。

### P2 tag 交集（R3，provider 层真正的解）

- 改：`xess_fg.cpp:1813-1825` 把"拒帧"换成"算交集、继续 tag"：
  ```cpp
  const unsigned cw = depth_w < mvec_w ? depth_w : mvec_w;
  const unsigned ch = depth_h < mvec_h ? depth_h : mvec_h;
  // 两边 tag 都传 (cw, ch)；base 仍 (0,0)
  ```
  并新增键 `XeFGGuideCrop`（0/1，**部署默认 0**，臂里开 1）。
- 日志（只增不改）：`[XFG][HO]` 那行加 `guide: depth=DxH mvec=MxM tagged=CxH`，crop 发生时每 600 次一行。
- 判据（RE4，菜单即可）：`framesPresented=5`、`tag REFUSED`=0、`dc>=2` 不升；开了 crop 但两边相等时行为与本刀前**逐字节可观测一致**（present/帧数不变）。
- 回退：`XeFGGuideCrop=0`。

### P3 合成错位阳性对照（证明"子区域 tag"真的被 provider 接受）

- 改：加测试键 `XeFGGuideCropPx=1`（**只在 P3 用**）：人为把 depth/mvec 的 tag 各缩 1 像素。
- 目的：本机没有鬼武者，用它证明"tag 一个比资源小的 `resourceSize` 不会让 provider 拒绝"，即 R3 的正面对照。
- 判据：RE4/PBZ `framesPresented` 保持（5/2）、`genResult` 仍 0/2、`tag REFUSED`=0；若 provider 拒绝，说明此路不通，**停止 P3 并回退 P2 的 default 到 0**。
- 回退：删 `XeFGGuideCropPx` 行 / `=0`。

### P4 容量化（R2 完整；**只在 P1a/P1b 之后仍需"换尺寸就丢帧"时才做**）

- 改：ring/lane 容量 = max(候选源)（round up 到 512 边界）；拷贝前按源 desc 重算 placed footprint；守卫从"完全相等"改成 `same_family` + 字节 ≤ 容量；拒绝行打两边 w/h/fmt。
- 判据：动态分辨率变化（PBZ 的 1256→1253）期间 `[R63]` 不掉到 0；RE4 不回退。
- 回退：换回 P2 的 addon。

### P5 收尾

- 清理实验键（`XeFGGuideCropPx` 删除；`XeFGGuideCrop` 默认值按结果定）。
- 报告：三案例矩阵 + 四本账 + 回退了哪些键。

## 3 每刀的踩坑回避（逐条对应记忆里的血账）

| 坑 | 这轮怎么回避 |
|---|---|
| 改游戏声明（句柄/内容/状态）会崩 | 只改**我们自己的** lane 尺寸、tag 的 `resourceSize`；`incomingState` 一个字节不动；不换句柄 |
| "拒帧"一次会让之后全 -12（1x 永久） | P2 之后**任何尺寸不符都不 return false**，只标交集；拒绝只留给"资源为空/无深度" |
| 共享事件 ≠ 围栏到达 | 本计划不新增任何等待/事件 |
| 无快照不呈现 `nr_final` | 不碰呈现路径 |
| `DepthSourceState` 的 ASSUMED 0xC0 | 不碰 depth 的 incomingState / 状态 |
| lane 格式被声明深度污染（fmt19） | P1a 一行固定；P1b 只选尺寸不选格式 |
| 构建自证 | 每刀记 `[R141n]` 字节数 + 写盘时间 = 部署文件；留 `before.patch` + 命名回退目录 |
| 一把改两个变量 | P1a/P1b/P2 各自单独构建、单独一臂；P3 是纯测试键 |
| 日志 schema | 只追加字段/新 tag，不改旧名；周期行（每 120 presents），不挂收尾块（`Frames=0` 时收尾不执行） |
| 场景漂移 | 每刀同场景；PBZ 必须 gameplay，RE4 菜单即可；每臂 ≥2 跑或与同刀前值比 |
| TDR | 一出现立即停、取证、**重启 Windows** 再继续 |
| 选卡/假卡 | PBZ 的 Zako 虚拟显示驱动不碰；`[T2p]` 的 physical-bus 选卡不动 |
| 部署件混淆 | RE4 与 PBZ 分别记录身份；每次只在目标游戏目录替换 |

## 4 停止条件（出现即停，不"救"）

1. 任何 TDR / device removed / 进程崩溃 → 停，取证，重启。
2. PBZ 深度回来了（`[R63] 100%`）但 `framesPresented` 仍 1 → 说明尺寸不是唯一原因；回退 P2 默认，保 P1，另立调查。
3. RE4 深度或帧生成退化 → 立即回滚该刀。
4. `tag REFUSED` 消失但 `genResult=-12`（永久）→ 停：说明有 present 被"半拒绝"过。
5. `[R376c]` 的尺寸与 `[R801]` 的句柄尺寸再次分叉且无法解释 → 停，先修量（把两边尺寸打进日志）。

## 5 顺序与工时

P0 取证（0.5 h）→ P1a（0.5 h 改 + 0.5 h 验）→ P1b（1 h）→ P2（0.5 h）→ P3（1 h）→ P4（条件触发）→ P5（0.5 h）。
每刀完成后把结果写回本文件下面（不改上面的预测，只追加"实测"）。

---

## 6 实测回写（2026-12-02 21:28–21:35，PBZ）

### P1a —— 成立（1,992,192 B / `C85A4DB5…` / 21:28:37）

```
[R376c] lane format: tap fmt=41 declared fmt=19 -> lane fmt=41
[R376c] DEPTH LANE sized from the declared depth: 2228x1256 fmt=41
[R63] producer valid=302 invalid=0 size-rejected=0 | consumer valid=297 invalid=0 | 100.0% carried
      GPU1: unpacked=298 bound=291 skipped=0
[XFG][HO] tag REFUSED: depth is 2228x1256 and motion vectors are 2228x1253
[XFG][HO] presents=1200 framesPresented=1 genResult=-14
```

⇒ 深度传输整条恢复（`size-rejected` 603→0）；余下唯一失败是 tag 的两边尺寸。

### P2 —— 成立（1,993,216 B / `7996C6FC…` / 21:32:45；PBZ ini `XeFGGuideCrop=1`）

```
[XFG][HO] guide crop: depth=2228x1256 mvec=2228x1253 -> resourceSize=2228x1253   (x1, x601, x3001)
[XFG][HO] tag REFUSED: 0 次
[XFG][HO] presents=600  framesPresented=3  genResult=0      ← 启动时 3x
[XFG][HO] presents=1200 framesPresented=4  genResult=0      ← 面板现场切 4x 后
[SEAL] new gap= 直方图 {1:58}                                ← 零源帧跳
源 39.0 fps（600 presents / 15.4 s）→ 上屏 156 fps（165 Hz 的 94.5%）
[R63] 92.3% carried；size-rejected=334                      ← 动态分辨率帧，P4 的余量
```

⇒ **P2 成立，而且这一局是真实的"3 像素错位 + 4× 不掉帧"阳性对照。**
⇒ **P3（合成错位对照）不再需要**：PBZ 就是真实的错位源，没必要人为注入。
⇒ 剩余 7.7% 的 `size-rejected` 是"声明句柄在运行中换尺寸"（P4 容量化可消），不影响本刀的结论。

### P2b 默认值翻正 —— 已构建并部署（1,993,216 B / `915E1488…` / 21:44:47）

- 改动：`g_guide_crop` 的全局初值与缺省读取都改成 1；`XeFGGuideCrop=0` 保留为**紧急回退**。
- 部署：RE4 与 PBZ 都换成这一版；**PBZ 的 ini 里那行 `XeFGGuideCrop=1` 已删除**（用来验证默认值本身生效）。
- RE4 冒烟（21:45–21:47，`80_logs\20261202_214456_P2b_default`）：
  `[R141n] 1993216 / 21:44:47`；`guide crop` **0 次**（尺寸相等，预期）；`tag REFUSED`/`skipped` 0；
  `[R63] valid=2402 invalid=0 size-rejected=0`；5×；`present` 窗口均值 21.09、`poll` 0.51、`interval p50 32.75` —— 与 P2 前同水平。
- **PBZ 验证（21:47–21:49，ini 里已无 `XeFGGuideCrop` 行）**：`[R141n] 1993216 / 21:44:47`；
  `guide crop: depth=2228x1256 mvec=2228x1253 -> resourceSize=2228x1253`（x1/x601/x1201）**仍出现** ⇒ **默认值生效**；
  `tag REFUSED` 0；`framesPresented=3 genResult=0`（该局 `XeFGFrames=2`，即 3×）；
  `[R63] valid=1360 invalid=442 size-rejected=442`（≈75.5% carried）——422 条是动态分辨率帧，见 P4，不是本刀的回归。
- 终态（P4 落地后）：删掉键与"拒帧"分支，裁剪成为唯一行为，只留尺寸诊断行。

### P4 容量/适配（1,994,240 B / `31F5979E…` / 21:54:51）—— 已部署 PBZ，待验

- 改动：`DepthCapacity=1` 时，**比 lane 小的源被接受**：
  - tap 路径：`fits`（宽高 ≤ lane、格式同族）+ 记录该 slot 的真实图像尺寸；
  - 声明路径（`depth_src`）：`fits` + **拷贝 box 按源的真实 extent 裁**（不再按 lane 尺寸越界读）+ 回报尺寸；
  - seal 与 `xfg_note_depth` 改用**该帧的真实尺寸**（不再是 lane 容量），于是 P2 的交集裁到的是"帧的 depth"与"帧的 mvec"。
  - 比 lane **大**的源仍按老规矩拒绝（避免越界），只做"小源适配"。
- 键：`DepthCapacity`（0/1，默认 **0** = 今天行为逐字节不变）；PBZ 的 ini 已加 `=1` 做臂。
- 预期（PBZ）：`[R63] size-rejected` **≈0**、`carried` 回到 ~100%；`[XFG][HO] guide crop` 的 depth 变成**帧尺寸**（可能 1253）；`framesPresented=3/4 genResult=0`。
- 回退：换回 P2b 的 addon（`pbz.addon64.prev`）+ 删 `DepthCapacity` 行。

### P4 容量/适配 —— 通过（两小刀：1,994,240 B / `31F5979E…` / 21:54:51 → `7C553B38…` / 22:00:20）

**P4a（21:59 局，PBZ，`DepthCapacity=1`）**

```
[R141n] 1994240 / 21:54:51
[R63] f=7201 producer valid=7202 invalid=0 size-rejected=0 | 100.0% carried
      consumer valid=7067 invalid=0 contract mismatches=273      ← 旧检查器不认新设计
[XFG][HO] framesPresented=3 genResult=0 ; REFUSED=0 ; skipped=0 ; 无 TDR
```

- 功能目标达到（442→0 size-rejected，100% carried）。
- 但 `depth_contract` 检查器（`gpu1_context.cpp:26234`）要求 seal 的 w/h **等于 lane**，而 P4 让 seal 描述"帧的真实图像"（1253 < lane 1256）⇒ 273 条误报。

**P4b（22:03 局，PBZ）—— 检查器同刀修正**

```
[R141n] 1994240 / 22:00:20
[R63] f=5701 producer valid=5702 invalid=0 size-rejected=0
      consumer valid=5580 invalid=0 contract mismatches=0
framesPresented=4 genResult=0 ; REFUSED=0 ; skipped=0 ; 无 TDR
```

- 判据拆分：**lane 布局字段**（mode/offset/bytes/format/pitch）仍要求完全相等；**图像尺寸**（w/h）在键开时改为"非 0 且 ≤ lane"。
- ⇒ P4 的全部目标达成，且日志自洽（`contract mismatches=0`）。

### P4 的 RE4 回归 —— 通过（同一二进制 1,994,240 B / `7C553B38…` / 22:00:20，`DepthCapacity` 缺省 = 0）

```
[R141n] 1994240 / 22:00:20
[R63] f=2401 producer valid=2402 invalid=0 size-rejected=0
      consumer valid=2398 invalid=0 contract mismatches=0
guide crop: 0 ; tag REFUSED: 0 ; tag skipped: 0 ; DEPTH CONTRACT MISMATCH: 0
[R440] 末窗 present 20.01 / poll 0.51 / interval p50 32.25     ← 与改前同水平
```

⇒ P4 在 RE4 上是严格 no-op（键关、尺寸相等）；两标题都过。

### P4b 默认值翻正（1,994,240 B / `4D6D1C2F…` / 22:07:02）—— 已部署两处

- `depth_capacity_on()` 改成：**键缺省 = 1**；`DepthCapacity=0` 是紧急回退。
- 部署：RE4 与 PBZ 都是这一版；**PBZ 的 ini 里 `DepthCapacity` 与 `XeFGGuideCrop` 两行都已删除**（默认值验证）。
- RE4 冒烟（22:07–22:09，`80_logs\20261202_220710_P4b_default_re4`）：
  `[R141n] 1994240 / 22:07:02`；`[R63] valid=1801 invalid=0 size-rejected=0`、`mismatches=0`；
  `guide crop` 0；无 REFUSED/skipped/崩溃；`[R440]` 末窗 present 18.38 / poll 0.55 / interval p50 33.25。
- **待做：PBZ 再跑一局（无键）**，确认 `[R63] size-rejected=0` 且 `guide crop` 仍出现。

### P4b 默认值翻正 —— 稳定性跑通过（PBZ，22:09:34–22:15:13，5m39s / 12,002 帧，两键都不在 ini 里）

```
[R141n] 1994240 / 22:07:02
[R63] 每 300 帧一条，全程：producer valid=+1:1 invalid=0 size-rejected=0
      consumer valid 同步 invalid=0 contract mismatches=0   （36 条采样，无一条例外）
guide crop: 20 次（每 600 presents 一条）  ← 无键仍生效，默认值确认
framesPresented=4 全部 19 个采样点（genResult=0），无一次 1x
PRESENT HOLE: 0 ；ERROR: 0 ；TDR/崩溃: 0 ；实际会话 5m39s
```

- 唯一剩下的 WARN 都是启动期已知项（ReShade loader、`[L5] PresentVsync=0`、`[R28] CopyQueue=2`、`[SL]/[R379]` 的 blind bind path、`[P7.9] TUNING ON`），以及一条与 XeFG 无关的 `[OURS][NRS] depth buffer rejected for the resolve (srv/size/format)`——那是 **NR 模块自己的深度尺寸约束**（PBZ 的 depth 2228×1256 ≠ NR 的 3840×2160），不是本刀的回归。
- ⇒ **两个默认值（`XeFGGuideCrop`、`DepthCapacity`）都在无键状态下被实机验证过。**

### P5 终态清理（1,992,704 B / `972DD3F9…` / 22:18:17）—— 已部署两处

- 删除 `XeFGGuideCrop` 与 `DepthCapacity` 两个键、以及它们的**两条老路**：
  - `xess_fg.cpp`：删除 `g_guide_crop`、键读取、tracked 列表项、以及 `tag REFUSED`（尺寸不等）分支；**只剩"空交集"一种拒绝**（那是 `resourceSize` 无法表达的唯一情况）。
  - `gpu1_context.cpp` / `depth_src.cpp`：删除 `depth_capacity_on()`；尺寸守卫与契约检查器都改成**无条件"fits"**（`w/h ≤ lane`、格式同族）；banner 只留"装不下才拒"。
- ini 里若还留着这两行，现在**不会被读取**（过期键，应删除）。
- 判据：两处部署后各跑一局——RE4（尺寸相等，crop 不触发）+ PBZ（3 像素错位，crop 触发），两者都要求 `size-rejected=0 / mismatches=0 / framesPresented` 正常。
- **RE4 冒烟（22:19–22:21，`80_logs\20261202_221830_P5_cleanup_re4`）**：`[R141n] 1992704 / 22:18:17`；
  `[R63] valid=1802 invalid=0 size-rejected=0`、`mismatches=0`；`guide crop` 0（尺寸相等，预期）；
  无 REFUSED/skipped/崩溃；`[R440]` 末窗 present 19.92 / poll 0.55 / interval p50 33.25。
- **PBZ 验证（22:20–22:22，无键，`80_logs` 未归档，日志在游戏目录）**：`[R141n] 1992704 / 22:18:17`；
  `[R63] f=1502 producer valid=1503 invalid=0 size-rejected=0`、`consumer mismatches=0`；
  `guide crop` 2 次（无键仍触发）；`framesPresented=4`（两个采样点）`genResult=0`；
  `PRESENT HOLE` 0、`tag REFUSED` 0、`tag skipped` 0、无 TDR。
- ⇒ **P5 闭环：两个键已删除，只有一条正确的路，两标题实机验证过。**
- 回退：P4b 的二进制（`00_backups\20261202_221825_p5_cleanup\mgpu_bridge.addon64.p4b`，1,994,240 / `4D6D1C2F`），把两个键加回 ini 即可恢复旧行为。

### 尚未做

- **PBZ 再跑一局**：验证"ini 里没有键时默认值 1 仍生效"。
- **P4（容量化）**：消掉 PBZ 那 ~9% 的 `size-rejected`，并覆盖 Onimusha 的"声明句柄 1707 vs lane 1708"传输层尺寸问题。
- **终态清理**：P4 落地后删掉 `XeFGGuideCrop` 键与拒帧分支，裁剪成为唯一行为。

### RE4 回归 —— 通过（1,993,216 B / `7996C6FC…`，21:40 结束）

```
[R141n] DISK IDENTITY: 1993216 bytes, written 2026-12-02 21:32:45
GATE 1/5 keys: XeFGFrames=4 (=5x output) ; SetNumInterpolatedFrames(4) -> 5x
guide crop: 0 次        ← 预期：RE4 的 depth/mvec 都是 2560x1440，min==自身，不触发
tag REFUSED: 0 ; tag skipped: 0
framesPresented=5（R440 窗口里 frames displayed 4=21 5+=99）
[R63] producer valid=3001 invalid=0 size-rejected=0 | 100.0% carried | region 2560x1440 fmt=41
[R440] 末窗: present p50 19.16 / poll 0.50 / interval 33.25 / 源帧 1=120
```

⇒ **P2 在 RE4 上是严格 no-op，深度与 5× 均未回退。** 两标题都过。
⇒ Onimusha 那类"1707 vs 1708"在本机无法复现，但 PBZ 的"1256 vs 1253"是同一形态的真实阳性。
⇒ 注意：Onimusha 还有一层**传输**尺寸问题（声明句柄 1707 vs lane 1708）不在本刀范围，要靠 P4；
本刀只保证"到了 tag 层不再因尺寸拒帧"。
