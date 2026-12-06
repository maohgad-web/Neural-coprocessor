# Changelog

> 本条目只记 2026-12-05 的 HDR 改动。`pr/060-xess-fg` 相对 0.6.0 的完整差异（XeSS-FG、向量/深度通道、窗口/面板、R301、FgCutReset 等）见 README 的“我们和 0.6.0 的差别（完整版）”。

## 2026-12-05 — scRGB 线性 HDR 的 NR 颜色桥、XeSS-FG 自动门、KCD2 HDR10

### 一句话

**这次只证明：scRGB 线性 HDR（FP16，`dxgi=10`）的游戏能跑通 NR、画面正常、不崩。**
**如果要在这种格式的 HDR 游戏里同时开 HDR 和 XeSS 帧生成，scRGB 走不通；只有找游戏是否像 KCD2 一样内置了 HDR10 通道，或者在该游戏放弃 HDR。**

原因：DLSS Frame Generation 与 XeSS-FG 的开发者指南都明确，HDR 只支持 **HDR10 / `R10G10B10A2_UNORM` / BT.2100**，不支持 FP16 / scRGB。XeSS-FG 指南原文：

> *“XeSS-FG provides support for HDR displays with the `R10G10B10A2_UNORM` pixel format. … must be in HDR10 / BT.2100 color space.”*
>
> *“Please note that XeSS-FG does not support the FP16 HDR format and scRGB color space.”*

### 修复

- **FP16 读回 / pitch**：64×4 存活采样把 4 B/px 写死，`fmt10` 下读回缓冲 1024 B、`RowPitch=256`，每帧 `Close` 返回 `0x80070057`，整局无帧。改为按 `bpp_of(fmt)` 计算（`64 × bpp`）。
- **scRGB 颜色桥**：NR 的 LDR 输入必须是 display-referred、感知线性（sRGB/gamma），不能是线性光。新增：
  - `proxy = sRGB(SoftKnee(max(scene,0) / white))`
  - `decode = SrgbToLinear(proxy) * white`
  - 锚点 `nr_color` 保持线性；只把模型残差叠回原生 HDR 帧；NRS 残差数学未改。
  - 白点默认 **203 nits**（BT.2408；`203/80 = 2.5375`）。
- **XeSS-FG fmt10 崩溃**：`InitFromSwapChain` 对 fp16/scRGB 返回 `-4`，失败路径约 50 ms 后崩。新增 `XeFgFormatGate=auto`：fmt10 不 handover，1× 继续，不崩。
- **KCD2 HDR10 quirk（可选，默认关）**：KCD2 自带 `r_HDRPipeline=2`（HDR10），但 `r_HDROutput` 回调会覆盖 `user.cfg`。`Kcd2Hdr10=1` 时，校验 `WHGame.dll` 的 `timestamp=0x6A350E20 / image=0x05B2D000` 和 175 字节回调，把 `RVA 0x1DEC4C0 + 0x80` 的 `mov edx,1` 改成 `mov edx,2`。**只改内存 1 字节，不改文件，重启恢复；签名不匹配自动跳过。**

### 新增键

```ini
NrHdrScrgb=auto        ; 缺省/auto：fmt10 开，fmt24/28 关；1 显式开；0 关
NrHdrWhiteNits=203     ; 白点；80 = scene/1.0（诊断）
XeFgFormatGate=auto    ; 缺省/auto：fmt10 不交给 XeSS-FG；1 显式；0 旧崩溃行为
Kcd2Hdr10=0            ; 默认关；仅 KCD2 HDR10 + XeSS-FG 设 1
```

### 面板

- 新增 `HDR 白点` 滑条（80–1000 nits，实时；默认按钮 203）。
- 拖动写 `NrHdrWhiteNits` 并原子更新，下一帧生效，不重建 feature。
- fmt24/28 时该行显示颜色桥关闭（正常）。

### 实测

| 场景 | 结果 |
|---|---|
| KCD2 SDR（A） | `dxgi=28`、54 条 `[SEAL] fmt28`、`[NRHDR]/[HDRD]` 0 |
| KCD2 HDR scRGB + NR（C1/D） | `dxgi=10`、`[NRHDR] ON (auto)`、`[HDRD] 0`、无大块色斑、可玩；80/203 肉眼无差别 |
| KCD2 HDR scRGB + `XeFG=1` + auto gate（E） | `handover NOT armed (auto)`、无 `-4`、无崩溃；1× |
| RE4 HDR10（fmt24） | `dxgi=24`、`[NRHDR] auto off`、`[XFG][HO] HANDOVER LIVE`、60 条 `[SEAL] fmt24` |
| KCD2 HDR10 quirk + XeSS-FG（J） | `[KCD2HDR] APPLIED`、`dxgi=24`、`HANDOVER LIVE fmt 24`、64 条 `[SEAL] fmt24` |

### 构建

```text
2,008,064 B
SHA-256 D6BF198778ADFB674B07E0A667E2DC1A0A482F2EDAAD52E0F0BD64AB77B92DAC
2026-12-05 13:04:16
```

### 注意

- KCD2 quirk 只对特定 `WHGame.dll` 版本有效；游戏更新后请重新核对，失败会安全跳过。
- 颜色桥只在 `NRScale < 1` 的 NRS 路生效；`NRScale=1` 的 `nr16` 路未接。
- 只在 KCD2 与 RE4 上实测；其它 HDR 游戏需自行看 `[P9.0] dxgi=` 并验证。
- 不要在 scRGB 游戏里期待 XeSS-FG；`XeFgFormatGate=auto` 只保证不崩，画面是 1×。
- 不要 patch `libxess_fg.dll` 的格式检查。

## 2026-12-06 — FSR2 → DLSS：原生 FSR2 换超分，帧生成改从 DLSS evaluate 取料

- 新增 `fsr2_core`（FSR2 pass 链、cbFSR2 契约、accumulate 替换点）、`fsr2_dlss`（游戏设备上的 NGX SR：create / 每帧参数 / evaluate / release）、`alt_fsr2_hook`（legacy `ffxFsr2ContextDispatch`）、RE4 2.1 与 DI2 2.2 的 profile、camera provider、AOB scan。
- 结构：A（FSR2 取料）/ B（换 DLSS）/ C（DLSS 取料）三段解耦；`FfxBackend=1` 时 A 让位，C 在自己的 evaluate 处取契约，一事实一写者。
- 部署：`nvngx_dlss.dll` 必须与 exe 同目录（缺 → `Available=0`、`CreateFeature 0xBAD0000B`）。`Calib` 保持 0，内联钩是唯一入口。
- 实测：DI2 evaluate 2400/2400、深度 kept 2322/2402；RE4 evaluate 600/600、kept 1197/1201（stale=0）；KCD2 原生 DLSS 只走 C（`captured 1880/1880`）；三款 0 崩溃。不转换路径（`FfxBackend=0`）保留，FSR2 自身的条纹仍在。