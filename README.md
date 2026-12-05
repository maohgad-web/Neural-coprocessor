# Neural Coprocessor / MGPU Bridge（中文维护版）

**让第二张显卡跑游戏的 DLSS 神经渲染，第一张显卡继续渲染游戏。**

本仓库是 [`maohgad-web/Neural-coprocessor`](https://github.com/maohgad-web/Neural-coprocessor) 0.6.0 的一个维护分支（fork），默认分支为 `pr/060-xess-fg`。原作者是 **Marcelo Guibout**；本分支的 scRGB HDR 颜色桥、XeSS-FG 格式门、KCD2 HDR10 quirk 和中文文档由 **NO1950** 维护。许可证仍是 MIT。

> **下载 / Release**：<https://github.com/NO1950/Neural-coprocessor/releases>
>
> 最新构建：`2,008,064 B / D6BF1987… / 2026-12-05 13:04:16`（含 KCD2 HDR10 quirk；默认关）

---

## 2026-12-05 重要结论（先读这一段）

这次更新**只证明了一件事**：

> **scRGB 线性 HDR（FP16，`DXGI_FORMAT_R16G16B16A16_FLOAT`，日志里 `dxgi=10`）的游戏，现在能跑通 NR（DLSS Neural Rendering），画面正常、不崩。**
>
> **但如果想在这种格式的 HDR 游戏里同时开 HDR 和 XeSS 帧生成，scRGB 这条路走不通。** 只有两个选择：
>
> 1. **看看这款游戏是否像 KCD2 一样，官方自己内置了 HDR10 输出通道**（KCD2 是 `r_HDRPipeline=2`）。有，就切到 HDR10（`fmt24` / `R10G10B10A2` / PQ），XeSS-FG 才能接管；KCD2 的官方回调会把 `user.cfg` 里的 2 覆盖回 1，所以本版提供了一个**默认关、只对精确 `WHGame.dll` 版本生效的一字节内存 quirk**（`Kcd2Hdr10=1`）。
> 2. **在这款游戏里放弃 HDR，只开 XeSS-FG。**

原因不是我们的门控，也不是驱动问题：**DLSS Frame Generation 和 XeSS-FG 的开发者指南都明确写着，HDR 只支持 HDR10 / `R10G10B10A2_UNORM` / BT.2100，不支持 FP16 和 scRGB。** XeSS-FG 指南原文：

> *“XeSS-FG provides support for HDR displays with the `R10G10B10A2_UNORM` pixel format. … must be in HDR10 / BT.2100 color space.”*
>
> *“Please note that XeSS-FG does not support the FP16 HDR format and scRGB color space.”*

所以：

- **scRGB 线性 HDR + NR**：本版可以，靠颜色桥（`NrHdrScrgb=auto`）。
- **scRGB 线性 HDR + HDR + XeSS-FG**：**不行**；`XeFgFormatGate=auto` 会安全地退回 1×，不崩，但也没有帧生成。
- **HDR10（fmt24）+ NR + XeSS-FG**：可以；RE4 已验证，KCD2 用 `Kcd2Hdr10=1` 切到它自己的 HDR10 通道后也验证通过。
- **没有 HDR10 通道的 scRGB HDR 游戏**：只能在“HDR 无 FG”和“SDR 有 FG”之间选一个。

---

## 这个版本是什么

MGPU Bridge 是一个 **ReShade add-on**（`.addon64`，日志前缀 `[MGPU]`），不是驱动、不是游戏补丁、不是 SLI。游戏正常渲染完一帧后，add-on 把这帧交给第二张显卡上的 DLSS 神经渲染，再把结果送回主卡合成。它不修改游戏文件，也不要求游戏原生支持 DLSS。

本版在作者 0.6.0 / XeSS-FG 分支的基础上，重点修了三类问题：

1. **FP16 scRGB 的帧读回**：64×4 存活采样把 4 B/px 写死，fmt10 下 `RowPitch` 小于格式需求，每帧 `Close` 返回 `0x80070057`，整局一帧不出。现按 `bpp_of(fmt)` 计算。
2. **模型看到的线性 HDR**：DLSS-NR 的 LDR 输入必须是 display-referred、感知线性（sRGB/gamma），不能是线性光。本版加了 scRGB 颜色桥：`proxy = sRGB(SoftKnee(scene / white))`，模型输出再 `sRGB^-1 * white`，只把残差叠加回原生 HDR 锚点。
3. **XeSS-FG 的 fmt10 崩溃**：XeSS-FG 不接受 FP16/scRGB，`InitFromSwapChain` 返回 `-4` 后进程会死。本版加 `XeFgFormatGate=auto`：fmt10 不交给它，1× 继续，不崩。

另外，simple panel 增加了 `HDR 白点` 滑条（80–1000 nits，实时，默认 203）。KCD2 的 HDR10 通道是**可选**的、默认关的一字节 quirk，只对精确构建生效。

---

## HDR 支持矩阵

| 游戏输出 | NR（颜色桥） | XeSS 帧生成 | 说明 |
|---|---|---|---|
| **SDR**（`fmt28` 等） | 不需要桥，正常 | 可用 | 旧路径；本次未改 |
| **HDR10**（`fmt24`，`R10G10B10A2` / PQ） | 不需要桥；模型直接吃 PQ 码值 | **可用** | RE4 已验证；这是 HDR + FG 的推荐路径 |
| **scRGB 线性 HDR**（`fmt10`，FP16） | **可用**（自动颜色桥） | **不可用** | XeSS-FG 只支持 HDR10；gate 自动退回 1× |
| **scRGB + 游戏自带 HDR10 通道**（如 KCD2 `r_HDRPipeline=2`） | 输出变 `fmt24`，桥自动关 | **可用** | KCD2 需 `Kcd2Hdr10=1`（精确版本的内存 quirk） |
| **scRGB + 没有 HDR10 通道** | 可用 | 不可用 | 只能 HDR 无 FG，或 SDR 有 FG |

**判断游戏走哪条路**：看日志 `[P9.0] … dxgi=`。`10` = scRGB FP16；`24` = HDR10；`28` = SDR。不要凭游戏菜单猜。

---

## 2026-12-05 更新内容

### 1. scRGB 线性 HDR 的颜色桥（NR 能跑）

- 键：`NrHdrScrgb=auto`（缺省/`auto`：`fmt10` 自动开，其它格式自动关；`1` 显式开；`0` 显式关）。
- 白点：`NrHdrWhiteNits=203`（BT.2408 的 SDR 参考白；`203/80 = 2.5375`）。`80` 只是 scRGB 的单位，等于“不做白点缩放”，保留为诊断值。
- 路径：`proxy = sRGB(SoftKnee(max(scene,0) / white))`；模型在 proxy 上工作；输出 `SrgbToLinear(proxy) * white`，只把残差叠回原生 HDR 锚点。
- 只在 `NRScale < 1`（NRS 路）且 `fmt10` 时启动；`NRScale=1` 的 `nr16` 路不在本补丁范围。
- 面板：`HDR 白点` 滑条，实时改 `NrHdrWhiteNits`，下一帧生效，不重建 feature。

### 2. XeSS-FG 格式门自动（不崩）

- 键：`XeFgFormatGate=auto`（缺省/`auto`：`fmt10` 自动不接管；`1` 显式；`0` 是旧的崩溃行为，只作对照）。
- `fmt10 + XeFG=1`：`[MGPU][XFG] format 10 is FP16/scRGB … handover NOT armed (XeFgFormatGate=auto). The stream stays 1x.` 不崩。
- `fmt24/28`：不受影响，照常 handover。

### 3. KCD2 可选 HDR10 通道（默认关）

KCD2 的 HDR 默认走 scRGB（`dxgi=10`）；它自己也有一条 HDR10 管线（`r_HDRPipeline=2`），但玩家菜单不开放，而且 `r_HDROutput` 回调会在应用保存的 HDR 设置后把 `user.cfg` 里的 2 覆盖回 1。本版提供：

```ini
Kcd2Hdr10=0   ; 默认关。KCD2 HDR10 + XeSS-FG 才设 1。
```

`=1` 时，在 `DllMain` 最早时机校验 `WHGame.dll`：

- PE `timestamp = 0x6A350E20`、`SizeOfImage = 0x05B2D000`；
- RVA `0x1DEC4C0` 的 **175 字节** `r_HDROutput` 回调完全匹配；
- 把回调里 `+0x80` 的 `mov edx,1` 改成 `mov edx,2`。

**只改内存 1 字节，不改文件；重启即恢复。** 签名不匹配就只打日志、不动游戏。它只对这一个 KCD2 构建有效；游戏更新后请重新核对，不要盲目开。

### 4. 面板与自动识别

- `NrHdrScrgb` / `XeFgFormatGate` 都可以不写，默认 `auto`；普通玩家不需要研究键。
- 面板 `HDR 白点` 只在 scRGB 桥实际启用时可调；fmt24 下显示 “HDR colour bridge off (not scRGB, or NrHdrScrgb=0)”。

### 5. 实测（2026-12-05）

| 场景 | 结果 |
|---|---|
| KCD2 SDR（A 基线） | `dxgi=28`、54 条 `[SEAL] fmt28`、`[NRHDR]/[HDRD]` 0；通过 |
| KCD2 HDR scRGB + NR（C1/D） | `dxgi=10`、`[NRHDR] ON (auto)`、`[HDRD] 0`；无大块色斑、可玩；80/203 肉眼无差别，默认 203 |
| KCD2 HDR scRGB + `XeFG=1` + auto gate（E） | `[XFG] … handover NOT armed (auto)`、无 `-4`、无崩溃；1× |
| RE4 HDR10（fmt24） | `dxgi=24`、`[NRHDR] auto: format 24 off`、`[XFG][HO] HANDOVER LIVE`、60 条 `[SEAL] fmt24`；通过 |
| KCD2 HDR10 quirk + XeSS-FG（J） | `[KCD2HDR] APPLIED`、`dxgi=24`、`HANDOVER LIVE fmt 24`、64 条 `[SEAL] fmt24`；通过 |

> 以上只覆盖本机测试过的 KCD2 与 RE4，不代表所有 HDR 游戏。换游戏/换驱动/换构建都要先看 `[P9.0] dxgi=`。

---

## 安装

1. 准备一个**启用 add-on** 的 ReShade（add-on API 20）。本版不提供 ReShade 本体。
2. 把 `nvngx.dll_mgpu_bridge.addon64` 放到游戏的 `.exe` 同目录（与 ReShade 的 `dxgi.dll` 同目录）。
3. 放入 `mgpu.ini`（本版新增键见下）和 `panel_simple.txt`（含 `HDR 白点` 行）。
4. `mgpu\` 目录需要 `nvngx_dlssnr.dll`、`libxess_fg.dll`、`libxell.dll`。这些运行库有各自的许可，**不随本仓库/Release 重新分发**；请从你已有的安装或官方 SDK 获取。
5. 启动游戏，确认 `ReShade.log` 出现 `[MGPU][R141]` 与 `[MGPU][R141n]`。

**本版不修改游戏文件。** 唯一的例外是 KCD2 的可选 `Kcd2Hdr10=1`：它在内存里改 `WHGame.dll` 一个字节，默认关，重启恢复。

### 最小 `mgpu.ini` 片段

```ini
; scRGB 线性 HDR：自动识别，fmt10 开、fmt24/28 关
NrHdrScrgb=auto
NrHdrWhiteNits=203

; XeSS-FG：fmt10 自动不接管（1×），fmt24/28 照常
XeFgFormatGate=auto

; 仅 KCD2 HDR10 + XeSS-FG 需要；其它游戏保持 0
Kcd2Hdr10=0
```

`NrHdrScrgb` / `XeFgFormatGate` 不写也等于 `auto`；写 `0` 才是显式关。旧 ini 没有这些键也能直接升级。

---

## 使用 / 排查

| 日志行 | 含义 |
|---|---|
| `[MGPU][R141n] DISK IDENTITY: <bytes> …` | 实际加载的 addon 身份；先核它 |
| `[MGPU][P9.0] … dxgi=10/24/28` | 游戏输出格式：10=scRGB，24=HDR10，28=SDR |
| `[MGPU][NRHDR] COLOUR BRIDGE ON … (NrHdrScrgb=auto)` | scRGB 颜色桥已启用 |
| `[MGPU][NRHDR] auto: format 24 … off` | fmt24 不需要桥，自动关（正常） |
| `[MGPU][XFG] format 10 … handover NOT armed (XeFgFormatGate=auto)` | fmt10 + XeSS-FG 被安全挡下，1×，不崩 |
| `[MGPU][XFG][HO] HANDOVER LIVE … fmt 24` | XeSS-FG 已在 HDR10 链上接管 |
| `[MGPU][KCD2HDR] HDR10 quirk APPLIED` | KCD2 一字节 quirk 已命中 |
| `[MGPU][KCD2HDR] … not the expected build / 175-byte callback does not match` | KCD2 版本不匹配，未改游戏 |
| `[MGPU][HDRD] RECORDING FAILED …` | FP16 读回/pitch 问题；本版应不再出现 |

**scRGB 游戏想开 FG**：先看 `[P9.0] dxgi=`。如果是 10，且游戏没有 HDR10 通道，就不要期待 FG；`XeFgFormatGate=auto` 会保证不崩，但只有 1×。不要 patch `libxess_fg.dll` 的格式检查。

---

## 构建

需要 Windows、CMake、Visual Studio（MSVC，x64）。ReShade 头文件由构建脚本按 `VENDOR_LOCK.md` 固定版本获取；Intel XeSS-FG SDK 头文件因许可不能提交，需自行放入 `third_party/xess_fg/`。

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release --target mgpu_bridge
```

输出：`build/mgpu_bridge.addon64`。本版实测构建身份：

```text
2,008,064 B
SHA-256 D6BF198778ADFB674B07E0A667E2DC1A0A482F2EDAAD52E0F0BD64AB77B92DAC
2026-12-05 13:04:16
```

不提交 `build/`、`ext/`、`third_party/xess_fg/*.h`（见 `.gitignore`）。

---

## 已知限制

- **HDR + XeSS-FG 只支持 HDR10**，这是 DLSS/XeSS 开发者指南的格式契约，不是本项目的门控选择。
- **scRGB 线性 HDR 只能保证 NR**；要 FG 必须找游戏自己的 HDR10 通道，或放弃 HDR。
- KCD2 的 `Kcd2Hdr10=1` 只对 `WHGame.dll` `0x6A350E20 / 0x05B2D000` 且 175 字节回调匹配的构建有效；游戏更新后可能失效（会安全跳过，不会硬改）。
- 颜色桥只在 `NRScale < 1` 的 NRS 路生效；`NRScale=1` 的 `nr16` 路未接。
- 只在 KCD2（SDR / scRGB / HDR10）和 RE4（HDR10）上实测；其它游戏需自行验证。
- 研究/实验代码，不提供商业支持；在线游戏/反作弊环境请自行评估风险。

---

## 版本与文档

- 变更记录：[`CHANGELOG.md`](CHANGELOG.md)
- 本次 HDR 技术说明：[`docs/HDR_20261205_ZH.md`](docs/HDR_20261205_ZH.md)
- 原项目文档（英文）：`ARCHITECTURE.md`、`METHOD.md`、`RESULTS.md`、`VENDOR_LOCK.md`
- Release：<https://github.com/NO1950/Neural-coprocessor/releases>

## 致谢与许可

- 原项目与 0.6.0 代码：**Marcelo Guibout**（`maohgad-web/Neural-coprocessor`），MIT License。
- DLSS-NR 的 HDR 颜色桥、HDR10 格式边界参考：OptiScaler 的 DLSS-NR HDR 实现与 KCD2 HDR10 quirk（同一 MIT 生态；具体出处见 `THIRD_PARTY.md` 与源码注释）。
- 本分支的 HDR 修复、XeSS-FG 门、KCD2 quirk、中文文档：**NO1950**。
- 与 NVIDIA / Intel 无隶属关系；DLSS、XeSS 是其各自所有者的商标。

MIT License，见 [`LICENSE`](LICENSE)。
