# NOTE 2026-12-02 深度链路收尾：交付 / 未决 / 回退（归档用）

> 关联：`PLAN_20261202_深度尺寸_选源容量交集_ZH.md`（过程与每刀实测）、
> `REPORT_20261202_pres28_归因与流水线延迟_ZH.md`（另一条线：present 28 ms 与 Pipe）。
> 分支：`pr/060-xesx-fg` → 实际 `pr/060-xess-fg`；部署件：**1,992,704 B / `972DD3F9…` / 2026-12-02 22:18:17**。

## 1 今天交付了什么（一行一刀，全部实机验证）

| 刀 | 内容 | 身份 | 验证 |
|---|---|---|---|
| R376c + P1a | lane 尺寸按"即将拷贝的源"定；**lane 格式只认 tap**，不再吞声明深度的 fmt19 | 1,992,192 / `C85A4DB5` | PBZ：深度 0%→100%，`size-rejected` 603→0 |
| P2 | depth/mvec 尺寸不等 → **tag 公共子区域**（`resourceSize=min`），不再拒帧 | 1,993,216 / `7996C6FC` | PBZ：`REFUSED` 0、3×/4× 出帧 |
| P2b | 交集默认开 | 1,993,216 / `915E1488` | 无键生效 |
| P4 | 比 lane 小的源接受；seal/tag 用**帧的真实尺寸**；契约检查器区分"lane 布局"与"图像尺寸" | 1,994,240 / `31F5979E`→`7C553B38` | PBZ：`size-rejected` 442→0、`mismatches` 273→0 |
| P4b | `DepthCapacity` 默认开 | 1,994,240 / `4D6D1C2F` | PBZ 5m39s / 12,002 帧：100% carried、`HOLE`=0 |
| **P5** | **删掉 `XeFGGuideCrop`、`DepthCapacity` 两个键与两条老路**，只剩"空交集"一种拒绝 | **1,992,704 / `972DD3F9`** | RE4 + PBZ 各一局无键通过 |

边界（整条线一次没破）：**只动我们自己的拷贝与 tag 字段**；游戏资源的句柄、状态、内容零改动。

## 2 未决（记帐，按优先级）

### 2.1 NR 的深度被判"尺寸不符"（今天之前就有，不是本轮回归）

- 证据（PBZ 日志）：`[MGPU][OURS][NRS] depth buffer rejected for the resolve (srv/size/format) - compositing without the silhouette guard, exactly as the proxy does.`
- 机制：NR 在 **0.73 缩放**下工作，而深度是游戏的渲染尺寸（PBZ 2228×1256）；NR 的深度绑定判据要求 `s.depth_w == s.width`（`gpu1_context.cpp` 的 NR 深度门），两者不等 ⇒ 不绑深度。
- 影响：NR 少了 silhouette guard（边缘/细结构可能更容易被历史拖脏）；**与 XeSS-FG 无关**，不影响今天的结论。
- 下一步（若要修）：先量"带/不带 silhouette guard"的画面差分（静止边缘 + 运动边缘），再决定是让 NR 接受缩放的深度（需要一次深度下采样 pass）还是让 NR 在深度尺寸上工作（成本更高）。**先量杠杆再投入**。

### 2.2 鬼武者（第三方）验证

- 他们的形态是 depth 1707×960 vs mvec 1708×960（差 1 像素），正好落在本轮 P2（tag 交集）+ P4（小源适配）覆盖范围内。
- 送验：给一份 `1,992,704 / 972DD3F9` 的 addon + 一页"看什么"（`[R63] 100% carried`、`[XFG][HO] guide crop`、`framesPresented=2`、`tag REFUSED=0`）。
- 这是本机拿不到的第三方阳性，值得回。

### 2.3 未验证的边界（写清，不外推）

- 只在本机两标题（RE4 / PBZ）验证；4K、165 Hz、DispHitThrough=1、DcompOverlay=0。
- RE4 是菜单场景；PBZ 是 gameplay。没有 PresentMon（非管理员，ETW 未提权），上屏帧数只有 in-process frame statistics。
- 未做主观画质 A/B（1 像素级别的裁剪，肉眼未见差异，但没有截屏对照）。

## 3 回退清单（按时间倒序）

| 要回到 | 二进制 | 位置 |
|---|---|---|
| P4b（两键默认开、可调） | 1,994,240 / `4D6D1C2F` | `00_backups\20261202_221825_p5_cleanup\mgpu_bridge.addon64.p4b`（键加回 ini 即可关） |
| P4 之前（P2b） | 1,993,216 / `915E1488` | `00_backups\20261202_214434_p2b_default_on\` |
| 深度修复前（19:22） | 1,991,680 / `5D4F6112` | `00_backups\20261202_212821_p1a_lane_format\mgpu_bridge.addon64.prev` |
| PBZ 原始件 | 1,986,560 / `63B5298` | `00_backups\20261202_212852_pbz_before_p1a\` |

## 4 一句话

**深度链路的问题不在"深度是不是线性"，而在"我们替 provider 决定的尺寸/格式，和实际要拷贝的那一份不是同一个东西"。** 修法是把它拆成三层：选源（传输）、容量（拷贝）、交集（tag）——每层各管一件事，资源永远不动。
