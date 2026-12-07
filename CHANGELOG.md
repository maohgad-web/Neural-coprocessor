# Changelog

> `pr/060-xess-fg` 相对 0.6.0 的完整差异（XeSS-FG、向量/深度通道、窗口/面板、R301、FgCutReset、HDR、FSR2→DLSS、REFramework 整合）见 README 的“我们和 0.6.0 的差别（完整版）”。

## 2026-12-08（续）— FFX 路线的证据纪律（`fsr-evidence-20261208`）

### 一句话

不扩能力，只把 FFX（A 段）路线上的**量具与结论**变成有证据的：测试注入有界、create 期的尺寸上限真的被检查、调试视图被拒、镜头行可判读、写进 ini 的标题结论必须先见过一次契约、非 NVIDIA 渲染设备有一行能读懂的诊断。

### 新增

- **`FfxDescTestCount`**（测试键，默认 1）：`FfxDescTest=1` 现在只拒前 N 个 upscale 帧，之后照常发布。旧行为是整局拒绝（`dispatch=2276 published=0`），会把这一局伪装成"没有契约的标题"——12-07 23:30 的 ini 污染正是从这里开始的。
- **`debug-view=` 计数**与一次性行 `[R381] FSR DISPATCH DRAW_DEBUG_VIEW`：`ffxDispatchDescUpscale::flags` 的唯一已定义位 `FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW` 置位时，该帧不发布、不进车道、不喂相机。
- **`FSR LENS … DECLARED / NOW USABLE / CHANGED`** 三段式行 + `implies hFOV=` + 一次性 `FOV SUSPECT`：镜头 one-shot 不再能锁死首帧的退化值，`fovY=` 打生效值（配置兜底时另标标题原始值）。
- **`title_verdict_needs_a_contract()`**：`[R311e]` 与 `[R278]` 的"关掉向量"类写入必须先在本会话见过一次生产者发布契约，否则不写盘并打 `is NOT written (no contract was observed in this session)`。tap 自己的键（candidate/units/signs/正向 learned）豁免。
- **`[R381p] FfxBackend=1 ON A RENDER DEVICE THAT IS NOT NVIDIA`**：B 段首次开 DLSS 会话时读游戏设备厂商并警告一次（只诊断，不拒绝）。

### 修复

- **`[R381] UPSCALE CREATE` 的注释宣称了代码里不存在的检查**：`maxRenderSize`/`maxUpscaleSize` 此前只被打印，从未被守卫使用。现进 `desc_fields`，`render-exceeds-create` / `upscale-exceeds-create` 两条具名检查超上限即拒（低于上限合法，动态分辨率必须通过），离线测试逐条自证。
- **`[R311e]` 不再写 `MVecLearned=99`**：该键被 arm 路径读成"从 arm 起绑零场"（一个关于**标题**的断言），而 R311e 只测到了"我们自己的提取不是本作运动"。改写 `MVecTap=0 + MVecExtractOff=1`，并说明真无向量的标题用 `MVecHoldD3D12=` 收口。
- **`cam=lens(no view)`**：`cam=absent` 此前只表达"没有视图基"，于是"有镜头、没矩阵"的 FFX 相机在 feed 行上被写成 `proj=derived | cam=absent`。新增只读字段 `cam_lens`（guides → pipe 快照 → feed），只增值、无消费者分支。

### 实测

- 注入局（KCD2，01:18）：`desc-bad=1` 后 `published=81 → 1281`，`presents=600/1200 framesPresented=2 gen_enabled=1 genResult=0`；旧版同路线 `published=0 desc-bad=2276`。
- 正常局（KCD2，02:00，`A6806383`）：`desc-bad=0 | debug-view=0`、`[R309]/[R311e]/[R278]` 0 条、`[R280] MVEC EXTRACT armed` 0 条、`xfg_note_mvec=577 → 2377`、`presents=2400 framesPresented=2 gen_enabled=1 genResult=0`、`[R63] 2701/2701`、`DEVICE_HUNG 0`、非 N 卡警告 0 条（N 卡，正确沉默）。
- 镜头局（KCD2，01:29）：`fovY=1.2492 rad (71.57 deg) … implies hFOV=105.00 deg at aspect 1.808 | usable=yes`、`cam=lens(no view)`、无 `FOV SUSPECT`。
- 离线：`tests/ffx_desc_guard_test.cpp` → `RESULT: PASS (0 failures)`（12 个 id 全部有名字且互异）。

### 已知边界

调试视图标题、非 NVIDIA 渲染设备、首帧退化标题三者**没有实机样本**；R2 的注入验收局仍待跑；相机 fov 的垂直/水平语义只能靠"改游戏内 FOV 看 `FSR LENS CHANGED`"判定。详见 `docs/UPDATE_20261208_ZH.md`。

## 2026-12-08 — FSR 全系适用性（A1–A3）

### 一句话

FSR 4 与 FSR 3.1 **共用 FFX API 与同一个 432 字节 dispatch 布局**（编译 AMD v1.1.3 / v2.1.0 / v2.4.0 三个头核对），变的是**创建期版本协商**；所以适用性只取决于"走不走 FFX API"，与 FSR 大版本号无关。本轮把这条从"推断"变成"编译期 + 运行期双重自证"，并把描述符读错从静默变成点名失败。

### 新增

- **A1**：SDK 钉 `7539ae8b`（v2.4.0 / `FFX_UPSCALER_VERSION=4.1.2`）；新增 12 条 `static_assert`（dispatch 的 `exposure@168`、`enableSharpening@392`、`sharpness@396`、`frameTimeDelta@400`、`preExposure@404`、`cameraNear@412`、`cameraFar@416`、`cameraFov@420`、`flags@428`；create 的 `maxRenderSize@20`、`maxUpscaleSize@28`、`sizeof==48`；版本 desc `version@16` 与类型 `0x0001000B`）。启动行打印 `FFX_UPSCALER_VERSION` 与 `sizeof(resource)`（取自头文件，不再写字面 48）。
- **A2**：`ffxCreateContext` 钩子有界遍历 pNext（≤8 跳 / 16 B/跳 / SEH），识别 `0x0001000B` 并把 `version` 解成 `major.minor.patch`；三行一次性日志：`UPSCALER VERSION:`（含"标题没发版本 desc"的诚实缺席分支）、`version table:`、`UPSCALE CREATE:`（flags + 两个 max 尺寸 + backend desc 是否在链上）。首帧契约行末尾追加与 create 尺寸的对账结论。
- **A3**：`src/ffx_desc_guard.hpp`（新，纯头，纯函数）九条具名检查 + 注入项；`on_upscale` 在发布前调用，失败帧不发布契约、不喂向量/深度车道，游戏的 FSR 照画；每条检查一生一条 `[R381] UNKNOWN FSR DESCRIPTOR VERSION (… check=<名>)`；计数 `desc-bad=`。故障注入键 **`FfxDescTest=1`**。
- **`RESOURCE FORMATS` 行**：把描述符里的 `FfxApiSurfaceFormat` 与资源自身的 `DXGI_FORMAT` 同帧并列（本条是本轮抓到静默错读的产物）。
- `tests/ffx_desc_guard_test.cpp`：九条检查各构造一次失败、基线必须通过、AMD 格式名表钉住；不依赖游戏/D3D12。

### 修复

- **向量格式白名单用错了编号体系**：`FfxApiResourceDescription::format` 是 AMD 的 `FfxApiSurfaceFormat`（`ffxApiGetSurfaceFormatDX12` 映射而来），不是 DXGI。旧写法（DXGI 编号）既会拒绝真的 `R16G16_FLOAT`（AMD 叫 18、DXGI 叫 34），又会把 `R8G8B8A8_UNORM`（AMD 编号 10）当向量接受。已改为 AMD 编号 `{4, 6, 18}`，并在离线测试里把"旧编号必须被拒"写成断言。

### 实测（同一构建 `CB1E1ACC` / 2,148,352 B）

| 标题 | 读数 |
|---|---|
| KCD2（FFX API，正常局） | `UPSCALER VERSION: … sends no version descriptor … (1 pNext link)`、`UPSCALE CREATE: flags=0x9 maxRender=2560x1416 maxUpscale=3840x2124`、`dispatch=710 upscale=710 published=710 desc-bad=0`、`[R63] f=901 valid=902`、`[R78] copies=902`、`[XFG] framesPresented=2 genResult=0`、`DEVICE_HUNG 0` |
| KCD2（`FfxDescTest=1`） | 恰好 1 条 `check=injected`、`published=0`、`desc-bad=2276`、`[R63] 1801`、`[R78] copies=1802`、`[XFG] framesPresented=2 genResult=0`、`DEVICE_HUNG 0` |
| RE4（pass 链） | `[R381o] REPLACE accumulate #600`、`[R63] f=601 valid=601`、`[R78] copies=601 missing=0`、`[XFG] presents=600 framesPresented=5 genResult=0`、0 条 UNKNOWN |
| DI2（pass 链，legacy FSR2） | 只换二进制、ini 不动（`FfxBackend=0`）：`[R381] no FidelityFX API DLL is loaded yet`、`[R381f] HOOK LIVE via exe export`、`[R63] f=2701 valid=2701`、`[R78] copies=2548 missing=153`、`[R809c] kept=2542 stale=85`、`[XFG] presents=2400 framesPresented=5 genResult=0`、`DEVICE_HUNG 0` |

`DEVICE_HUNG: 0` 四局。DI2 的 `[R63]`/`[XFG]` 与 12-07 基线逐字相同，`[R78]` 略低（94.3% vs 97.4%，不同存档/场景，未归因）。

## 2026-12-07 — REFramework 整合（A 段识别者；RE Engine 全系）

### 一句话

**REFramework 编进游戏进程做 A 段识别**：每帧从 Scene render layer 发布 colour/depth/velocity（provider `src=5`，与 NGX/FFX/FSR2 并列），桥继续做 DLSS-NR 与 XeSS-FG。识别来自框架 SDK 而非每标题数据，**理论上支持所有 REFramework 适配的 RE Engine 游戏**；实测 RE2（纯 TAA）、RE4（FSR2）、KCD2（原生 DLSS + 24 位深度）、DI2（FSR2 2.2）。

### 修复

- **键盘被抢 / Alt+Tab 失效**：REFramework 的 `DInputHook` 对游戏键盘设备执行 `Unacquire → SetCooperativeLevel(FOREGROUND) → Acquire`；保留钩子、移除副作用，`WindowsMessageHook` 不再安装，ImGui 帧不再启动。
- **神经画面被游戏窗口盖住**：`DispFollow=0` 时桥窗口只在创建时 topmost 一次；公共键 `DispFollow=1`。
- **arm 时机**：桥的启发式（600 帧 + 3 s 静默）改为框架在第一帧 gameplay 调 `mgpu_re_arm_now()`。
- **`MVecScale` 符号**：`xess_fg.cpp` 去掉 `fabs`，声明值带符号透传（RE2 的 `-830.5` 不再被翻成正值）。
- **框架菜单退休**：启动即关（`MenuKey_V2=-1`），ReShade 面板只剩 `MGPU Bridge` 页签。
- **24 位深度**（`src/depth_fmt.hpp`）：按格式类建车道，声明 44/45 → 车道 **fmt 46**（44→46 位精确），不再退回 tap。

### 实测（同一构建 `520A1D3E` / 2,141,184 B / built 2026-12-07 01:01:39）

| 标题 | 读数 |
|---|---|
| RE2 | `[A3-PROBE] publish=1`、`[REP] publish=1 src=5`、`[P4.1] Success`、`[R63] mode=1` |
| RE4 | `[R63] f=4501 valid=4501`、`[R78] copies=4501 missing=0`、`[XFG] presents=4200 framesPresented=5 genResult=0` |
| DI2 | `[R63] f=2701 valid=2701`、`[R78] copies=2631 missing=70`、`[XFG] presents=2400 framesPresented=5 genResult=0` |
| KCD2 | `[R376d] lane class=UNORM24`、`[R63] f=1201 valid=1201`、`[R78] copies=1201 missing=0`、`[R809c] kept=1185 stale=0`、`[R811b] fmt=46 zero=0.0%`、`[XFG] presents=1200 framesPresented=2 genResult=0` |

四款均 `DEVICE_HUNG: 0`。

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