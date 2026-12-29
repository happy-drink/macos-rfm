# 本机 Rowhammer 防护中 RFM（Refresh Management）启用情况检测报告

> [!IMPORTANT]
> **综合结论**：在当前测试主机（MacBook Air 13-inch, M4, 2025；16 GB SK Hynix LPDDR5X）上，**用户态配置接口不暴露 JEDEC MR27 / AMCC RFM 寄存器**；而在实证侧，我们在同 Bank 满载激活速率达到物理 `tRC` 极限（**~60.5 ACT / 3.9 µs**，对应实测 `9.75 µs` 逐 Bank 刷新周期内 **~151 ACT / REFpb**）、持续 **1,792 次连续同 Bank 行激活（~115.4 µs）** 的条件下，**未观测到任何 `RFMpb` 或 `RFMab` 触发特征**。实验以高置信度排除常规阈值配置（`RAAIMT ≤ 80`、`RAAMMT ≤ 480`）的 Per-Bank / All-Bank RFM 处于激活状态；本机对 Rowhammer 的防护更可能依赖 DRAM 颗粒内部在常规 `REFpb` 窗口内静默执行的 TRR/片上采样机制，而非显式主机侧 RFM 命令流。

---

## 1. 系统与硬件配置排查（静态视角）

| 检查项 | 实测结果 | 来源 |
| :--- | :--- | :--- |
| 机型与芯片 | MacBook Air (13-inch, M4, 2025), `Mac16,12`, `J713AP`, `Apple M4 (T8132)` | `system_profiler`, `sysctl` |
| 系统与固件 | macOS 15.5 (`24F74`), Firmware `11881.121.1` | `sw_vers`, `ioreg` |
| 内存颗粒与容量 | `16 GB`, `dram-type = "LPDDR5"` (LPDDR5X-7500), `dram-vendor = "Hynix"` (`0x06`) | `ioreg -p IODeviceTree -n chosen` |
| 内存控制器拓扑 | `mcc@80780000` (`AppleH16GFamilyMemCacheController`): 2 AMCC × 4 DCS = **8 × 16-bit DCS** (128-bit) | `ioreg` |
| 公开配置项 | `dramcfg-data = <33010000 40535555>`；`debug.mcc_debug=2`、`debug.mcc_clampwaycount=-1` | `ioreg`, `sysctl` |
| RFM / MR27 可见性 | **不可见**：IODeviceTree 与 `sysctl` 均未暴露 LPDDR5/5X `MR27` (`OP[0]` RFM Required、`RAAIMT`、`RAAMULT`) 或 AMCC RFM 寄存器；`allowed-boot-args` 中的 `trm_enabled` 为 TrustRuntime，与 TRR/RFM 无关 | 静态排查 |

> [!NOTE]
> 由于 Apple Silicon 的 AMCC 初始化在 iBoot/LLB 与受保护的固件/内核态完成，无法从用户态直接读取 `MR27` 或 AMCC 内部控制寄存器，因此必须借助高精度时序与硬件计数实验进行侧面判定。

---

## 2. 微架构校准与实验设计（方法学）

在正式检测前，我们逐层校准了 Apple M4 的内存子系统与计时链路（源码均位于 [`src/`](../src/)）：

1. **缓存驱逐与 `IOReport` 验证**（[probe_hw.c](../src/probe_hw.c)、[test_evict_slc.c](../src/test_evict_slc.c)）：
   - Apple M4 P-core 缓存延迟：L1D 128 KB (`0.69 ns`) → L2 16 MB (`4.7–13.4 ns`) → SLC ~8 MB (`20–37 ns`) → DRAM (`55–84+ ns`)。
   - EL0 下 `dc civac` 可无异常执行，但仅将缓存行刷至 SLC（延迟 `~10.2 ns`，`PCPU DCS RD ≈ 0`）；**2 遍 48 MB 顺序读**实测可实现 **128/128 (100%) L1+L2+SLC 彻底驱逐至 DRAM**。
   - 通过 `libIOReport.dylib` (`AMC Stats`) 免 root 获取 `DCS RAS`/`DCS CAS`/`PCPU DCS RD` 及 DRAM 频点 `F1..F6`（负载下锁定 `F6`）。
2. **DRAM Bank 拓扑与纯 Bank-0 地址池**（[drama_real.c](../src/drama_real.c)、[rfm_stage0.c](../src/rfm_stage0.c)）：
   - 全对并发测时验证本机为 **128 个 DRAM Bank**（聚类系数 `0.974`）与 **32 个 Bank Group**（聚类系数 `0.681`）。
   - 采用质数置换遍历（规避 M4 硬件流预取器）、新鲜随机对照组无量纲比值门控及 3-Witness 交叉验证，从 1.0 GB 缓冲区采集到 **1,024 / 1,792 个互异 16 KB 页（均映射至同一 Bank 0）**，以及 `SameBG_OtherBank`、`DiffDCS_Bank`、`AllBank_Spread` 三个对照组。
   - **纯度与满载验证**：50 组互不相交 Bank-0 随机对 SBDR 冲突率 **49/50 (98.0%)**；冷加载 `MLP=8` 耗时 `Bank0 = 67.24–67.46 ns/load` vs `Spread = 3.40–3.62 ns/load`（**18.6×–19.8× 墙钟比**，`dom = F6`）；全程计时器漂移仅 **0.20%–0.52%**。

---

## 3. 多角度实验结果汇总

完整原始日志见 [5 阶段主测试输出](logs/01_rfm_suite_ioreport.log)（及第二轮日志 [`logs/`](logs/)），源码按模块拆分为 [rfm_common.h](../src/rfm_common.h)、[rfm_infra.c](../src/rfm_infra.c)、[rfm_stage0.c](../src/rfm_stage0.c)、[rfm_stage1.c](../src/rfm_stage1.c)、[rfm_stage2.c](../src/rfm_stage2.c)、[rfm_stage3.c](../src/rfm_stage3.c)、[rfm_stage4.c](../src/rfm_stage4.c)、[rfm_main.c](../src/rfm_main.c) 及长突发深度验证 [rfm_deep.c](../src/rfm_deep.c)。

### 3.1 实验 1（阳性对照）：周期性刷新 `REFpb` 精确检出

- 在 10 轮 × 1,024 次串行冷加载中，`Bank0` 基线 `p50 = 138.9 ns`，`p99.5 = 255.3 ns`，`max = 295.5 ns`。
- 超过 `p50 + 100 ns` 的延迟尖峰（幅度 **+110–150 ns**，吻合 16Gb LPDDR5X `tRFCpb ≈ 140 ns`）在间隔直方图上呈现极尖锐的周期峰：**`9.50–10.00 µs` 集中 31 次**（及整数倍 `19.5 / 29.3 / 39.0 µs`），中心周期 **`~9.75 µs`**（常温下 LPDDR5X 低温降频刷新，约 `2.5×` 标准 `3.9 µs`）。
- 同期 `AllBank_Spread`（`p50 = 128.0 ns`）在 `9.50–10.00 µs` 处为 **0 次**，证实本机采用 **Per-Bank Refresh (`REFpb`)**，且本套测时流水线具备分辨 `+100–150 ns` 单次刷新停顿的能力。

### 3.2 实验 2 & 深度测试 1：高 MLP 同 Bank 突发长度扫描（`N = 16 → 1,792`）

| 突发长度 `N` | `T_p50` (µs) | 均摊 `ns/ACT` | 边际 `dT/dN` (ns) | 速率 (`ACT/3.9 µs`) | 速率 (`ACT/9.75 µs`) |
| :---: | :---: | :---: | :---: | :---: | :---: |
| 128 | 8.46 | 66.09 | 66.09 | 59.0 | 147.5 |
| 256 | 16.62 | 64.94 | 63.80 | 60.1 | 150.1 |
| 512 | 33.23 | 64.90 | 65.90 | 60.1 | 150.2 |
| 896 | 57.74 | 64.45 | 61.84 | 60.5 | 151.3 |
| 1,024 | 65.91 | 64.37 | 63.80 | 60.6 | 151.5 |
| 1,408 | 91.09 | 64.70 | 63.80 | 60.3 | 150.7 |
| **1,792** | **115.43** | **64.41** | **62.49** | **60.5** | **151.4** |

- **双线程饱和对比**（`N = 1,024`, 2 × 512）：`T_p50 = 66.22 µs`（`64.67 ns/ACT`, `60.3 ACT/3.9 µs`, `dom = F6`），与单线程 `MLP=8`（`66.83 µs`）仅差 `0.9%`，证明已贴近物理 `tRC` 天花板。
- **前后半段斜率对比**（`rfm_deep`）：前半段（`N = 128..896`）= **`64.17 ns/ACT`**，后半段（`N = 896..1,792`）= **`64.38 ns/ACT`**，差值仅 **`+0.21 ns/ACT`（0.33%）**。
- **定量排除界**：在实测 `151 ACT / REFpb (9.75 µs)` 下，若启用 JEDEC `RFMpb`（`tRFMpb ≈ 190 ns`），当 `RAAIMT = 16 / 32 / 48 / 64 / 80`（且 `RAAMMT ≤ 480`）时，后半段应出现 `+10.6 / +4.7 / +2.7 / +1.7 / +1.1 ns/ACT` 的斜率抬升；实测 `+0.21 ns/ACT` 彻底排除上述区间。

### 3.3 实验 3 & 深度测试 2：激活速率调制扫描（`K = 8` 与饱和 `K = 32`）

- **`K = 8` 扫描**（`D = 0..3500 ns`，速率 `7.4 → 46.2 ACT/3.9 µs`）：`Bank0` 满速 `D = 0` 时前半段与后半段超额停顿几乎一致（`10.05` vs `10.62 ns/win`），每 `3.9 µs` 尖峰超额停顿仅 `26.3 ns`（低于单个周期性 `REFpb` 的折算均值）。
- **饱和 `K = 32` 扫描**（`56 × 32 = 1,792` 次冷激活，`D = 0..2800 ns`，速率 `24.4 → 55.1 ACT/3.9 µs`，即 **`60.9 → 137.8 ACT/9.75 µs`**）：
  - `D = 0` 时前半段（`ACT 1..896`）`mean_ex = 53.20 ns/win (s100 = 24.71%)` vs 后半段（`ACT 897..1792`）`49.34 ns/win (s100 = 22.14%)`，**无任何 RAA 累积上升趋势**。
  - 每 `9.75 µs` 尖峰超额停顿为 `166.3 ns`（与单次 `REFpb ≈ 140 ns` 吻合），随 `D` 增大仅按占空比平滑下降（`166 → 101 → 48 → 30 ns`），无阈值拐点。

### 3.4 实验 4：跨 Bank 探测（排除 `RFMab` 全 Bank 停顿）

在另一 P-core 持续满速执行 `Bank0` 突发（`~62.5–62.9 µs`，探针重叠率 **99.8%–100.0%**）期间，主线程串行探测其他 Bank：

| 目标 Bank 池 | 条件 A（Idle）`p50 / p99 / s150‰` | 条件 B（Spread 等速率）`p50 / p99 / s150‰` | 条件 C（Bank0 满载）`p50 / p99 / s150‰` |
| :--- | :---: | :---: | :---: |
| `SameBG_OtherBank`（同 DCS 同 BG） | `134.0 / 243.7 ns / 0.67` | `134.1 / 216.8 ns / 0.00` | `140.8 / 228.6 ns / 0.83` |
| `DiffDCS_Bank`（跨 DCS 通道） | `133.9 / 227.4 ns / 0.00` | `134.1 / 205.3 ns / 0.33` | `134.3 / 158.7 ns / 0.00` |

- `SameBG_OtherBank` 在条件 C 下仅出现 `+6.7 ns` 的同 Bank Group 命令总线仲裁偏移（`tRRD_L/tCCD_L`），高延迟尖峰率（`s80/1k = 11.33`, `s150/1k = 0.83`）与 Idle 持平；`DiffDCS_Bank` 完全无扰动。**明确排除 `RFMab` 触发。**

---

## 4. 方法学边界与说明

1. **已严格覆盖的范围**：所有依赖主机内存控制器按 Bank 计数全部 `ACT` 并下发显式 `RFMpb`/`RFMab` 命令的 JEDEC LPDDR5/5X RFM 机制（覆盖到 `60.5 ACT / 3.9 µs`、`151 ACT / 9.75 µs`、连续 `1,792` 次激活，`RAAIMT ≤ 80` 且 `RAAMMT ≤ 480`）。
2. **无法直接判定的机制**：
   - **DRAM 颗粒内部静默 TRR**：在常规周期性 `REFpb`（`~9.75 µs`, `tRFCpb ≈ 140 ns`）内部偷窃部分刷新时间片执行的片上邻行刷新不会产生额外时序尖峰，无法通过外部时序否定其存在。
   - **极高阈值 RFM 或 Per-Row PRAC (ABO)**：若 `RAAMMT > 800`（远超常见 JEDEC 规格），或针对单一行反复高频激活触发的 PRAC（因 EL0 缺乏快速 SLC 单行驱逐指令，无法对同一物理行维持高频冷激活），超出本次用户态测时实验的可观测范围。

---

## 5. 第二轮深度排遗实验（排除 7 类潜在盲区）

为彻底排查“极高阈值 `RAAMMT`、延迟/空闲触发 `RFMpb`、写负载触发、通道级 `RFMab`、温度刷新档位切换、隐藏遥测通道及单行 PRAC”等盲区，补充设计并运行了 7 组针对性实验：

| 实验编号与代码 | 针对的潜在遗漏 | 关键实测数据 | 判定结论 |
| :--- | :--- | :--- | :--- |
| **Probe A**<br>[dump_ioreport.c](../src/dump_ioreport.c) | 隐藏的硬件/驱动 RFM 计数器 | 完整枚举全系统 **9,162 个 `IOReport` 通道**（含 `AMC Stats`、`SoC Stats`、`PMP`、`Energy Model`） | 无任何 `RFM/RAA/MR27/TRR` 计数通道（`AMC Stats` 仅含客户端 RD/WR、`DCS RAS/CAS`、`SR/PD` 及 `DSID 0 Hits/Misses`） |
| **Test B1**<br>[rfm_deep2.c](../src/rfm_deep2.c) | 极高 `RAAMMT`（`640–2,000+`）未在 1,792 页内打穿 | 2.0 GB 采集 **6,144 纯 Bank-0 页**（50 对 SBDR **100.0%**），连续 `~399 µs`（约 51 个 `REFpb` / 102 个 `3.9 µs` 窗）；四分段斜率 `Q1=63.32 / Q2=66.41 / Q3=65.67 / Q4=63.73 ns/ACT` | **阴性**：`Q4` 回落至 `63.73 ns/ACT`，排除 `RAAMMT` 直至 `~2,000` 的显式 `RFMpb` |
| **Test B2 / D1 / D2 / E**<br>[rfm_b2_zoom.c](../src/rfm_b2_zoom.c)<br>[rfm_b2_discriminate.c](../src/rfm_b2_discriminate.c)<br>[rfm_duration_vs_act.c](../src/rfm_duration_vs_act.c) | 突发结束后才下发的**延迟/机会式 `RFMpb`** 或合并至 `REFpb` | 初测在 `Bank0` 突发后 `0–5 µs` 捕捉到 **3× 尖峰跃升**，且 `Gap=1 µs` 后消失；但 **Test E 解耦实验**显示：`B0(32)` 降速至 `8.47 µs` 出现 **76%** 尖峰，而 `B0(128)`（4× 激活数）在 `16.14 µs` 反而降至 **8%**（基线 6%），且幅值 `110–124 ns` 与常规 `REFpb` 完全一致 | **伪信号已证伪**：系 **`7.81 µs` 周期性 `REFpb` 相位锁定**，非激活次数触发的 `RFMpb` |
| **Test B3 / D3**<br>[rfm_b2_discriminate.c](../src/rfm_b2_discriminate.c) | 仅由写操作（`STR`/脏写回）触发的 RFM | 初测 `N=5,120` 写突发偏慢；经双次驱逐彻底排空上一轮脏行后，`WR = 69.24 ns/ACT` vs `RD = 68.00 ns/ACT`（差 `+1.24 ns/ACT`） | **阴性**：写操作与读操作行为一致 |
| **Test G1**<br>[rfm_multibank_warm.c](../src/rfm_multibank_warm.c) | 多 Bank 并发触发的通道级 `RFMab` | 全 8 DCS 通道连续 `N = 16,384` 次冷加载（达 **`91.9 ACT/DCS/3.9 µs`**），边际耗时全程平稳 `3.60–4.54 ns/load` | **阴性**：无通道级 `RFMab` |
| **Test G2**<br>[rfm_multibank_warm.c](../src/rfm_multibank_warm.c) | 不同 `MR4` 温度刷新档位下才启用的 RFM | 连续 8 秒满带宽热负荷（3,801 轮）驱动本机 `REFpb` 周期经历三档连续切换：**`9.75 µs` → `7.81 µs` → `6.60 µs`**（48 次落入单一 `6.50–6.75 µs` 桶）；热态下 `N=6,144` 均摊 **`59.99 ns/ACT`**（**`65.0 ACT/3.9 µs`**，触及 LPDDR5X `tRC=60 ns` 物理底），`Q1..Q4` 无斜率抬头 | **阴性**：AMCC 具备细粒度温控刷新调度，但在三档刷新周期下均未观测到 RFM |
| **Probe C**<br>[slc_evset_full.c](../src/slc_evset_full.c)<br>[slc_evset_l2spill.c](../src/slc_evset_l2spill.c) | 针对同一物理行反复激活的 Per-Row **PRAC (ABO)** | 实测 Apple M4 8 MB SLC 为 **L2 逐出分配（victim-allocated）**、`dirty dc civac` 绕过 SLC，且 L2 与 SLC 哈希正交（`PA[13:0]=0` 需 32,768 页 ≈ 4 MB 才溢出击穿 SLC） | **方法学边界确认**：EL0 无法用极小驱逐集对单行维持高频冷激活，Per-Row PRAC 仍属未覆盖区 |

> [!TIP]
> **更新后的综合把握**：经过上述 7 轮排遗实验后，对于“本机在常规及中高温运行态下**未启用**显式主机侧 `RFMpb`/`RFMab`（含延迟下发、写触发、多 Bank 通道级及极高 `RAAMMT ≤ 2,000`）”这一结论，把握已从 8.5–9 成提升至 **~9.5 成**；剩余 0.5 成仅限于无权读取 `MR27`/AMCC 寄存器、未触及 `>50–85°C`（`tREFI ≤ 3.9 µs`）高温档位，以及 EL0 不可观测的片内静默 TRR 与 Per-Row PRAC。

---

## 6. 第三轮微架构细粒度定标与学术文献对照（实验 H / I / J / K / L）

结合最新硬件安全研究（USENIX Security *Not so Refreshing: Attacking GPUs using RFM Rowhammer Mitigation*、USENIX Security '26 *Charting the Cache Side-Channel Frontier (Apple M4)*、IEEE S&P *Phoenix* 及 *RogueRFM / LeakyHammer*），进一步完成了 5 组微架构细粒度实验：

### 6.1 行缓冲区、相邻行预取与低功耗门限（实验 H，[detail_row_policy.c](../src/detail_row_policy.c)，日志 [08_detail_row_policy.log](logs/08_detail_row_policy.log)）
- **同 Bank 同行 vs 异行精确分离**：并发对测时 `Adj256 (+0,+256 跨 Bank) = 139.4 ns`、`SBSR (+0,+128 同 256 B 块内同行) = 158.6 ns`（`+19.2 ns` 串行 CAS）、`SBDR (同 Bank 异行) = 236.8 ns`（较 `SBSR` 高 **`+78.2 ns`**）。
- **256 B 块内伙伴行自动预取**：读 `+0` 后等待 `Gap ≥ 40 ns`，同一 256 B 块内的 `+128` 缓存行延迟从 `154.7 ns` 骤降至 **`40.0–53.0 ns`**（L2/SLC 预取命中）。
- **AMCC 停钟/低功耗空闲门限**：`SBDR` 在 `Gap = 2,500 ns` 时为 `184.1 ns`，在 `Gap = 5,000 ns` 时跃升至 **`492.1 ns`**，锁定 AMCC 空闲停钟/低功耗进入门限位于 **`2.5–5.0 µs`** 之间。
- **随机化 `N = 8..160` 细扫描**：消除固定地址顺序后，此前 `N = 32..64` 的微小波动消失，斜率稳定在 `64.1–65.1 ns/ACT`（无自适应翻页拐点）。

### 6.2 双线程互相关解析 `REFpb` 架构与 `tRFCpb` 精测（实验 I，[detail_ref_sync.c](../src/detail_ref_sync.c)，日志 [09_detail_ref_sync.log](logs/09_detail_ref_sync.log)）
- **同 Bank 双线程同步检验**：两颗 P-core 独立探测互异 Bank-0 页时，刷新尖峰在 `|Δt| < 0.25 µs` 处重合 **`240 / 283`（85%）**，形成 20× 互相关主峰。
- **物理 `tRFCpb` 上沿精测**：单线程 `Bank0` 刷新尖峰超额幅值 `p50 = +116.2 ns`、`p90 = +140.6 ns`、`p95 = +145.2 ns`，精确吻合 16Gb SK Hynix LPDDR5X 规范值 **`tRFCpb ≈ 140 ns`**。
- **跨 Bank / 跨 DCS 异步性**：`Bank0` 与 `DiffDCS_Bank` 在 `[-4, +4] µs` 内无任何同步峰，证实 Apple M4 的 8 个 DCS 通道采用**各通道独立、逐 Bank（`REFpb`）异步刷新**。

### 6.3 多核温控刷新阶梯与热态 `Bank0(6144)` 复测（实验 J & L，[detail_thermal_trefi.c](../src/detail_thermal_trefi.c)、[detail_hot_39us_rfm.c](../src/detail_hot_39us_rfm.c)，日志 [10_detail_thermal_trefi.log](logs/10_detail_thermal_trefi.log)、[12_detail_hot_39us_rfm.log](logs/12_detail_hot_39us_rfm.log)）
- **实测 4 档离散 `REFpb` 温控台阶**：4 线程（20 s）与 6 线程（35 s）满带宽升温及降温实验证实，Apple M4 AMCC 并非连续微调刷新周期，而是按 **4 个离散平台**切换：
  - **Step 1（冷态空闲）**：**`9.76 µs`**（`~2.50×` 标准 `3.906 µs`）
  - **Step 2（微热/降温恢复）**：**`7.76–7.81 µs`**（`2.00×`，JEDEC `0.5×` 档）
  - **Step 3（持续负载 5–15 s）**：**`6.64 µs`**（`74/82 = 90.2%` 命中 `±0.35 µs` 窗口）
  - **Step 4（6 线程强热 20–35 s）**：**`5.04 µs`**（`82/107 = 76.6%` 命中；无风扇 Air 温控在热稳态下将其锁定于此，未继续跌入 `3.90 µs`）
- **最热态 RFM 复测**：在 `REFpb = 5.027 µs` 稳态下运行 `Bank0(6144)`（跨约 80 个 `REFpb` 周期，`400.52 µs`），四分段斜率 `Q1=62.66 / Q2=66.25 / Q3=64.23 / Q4=66.82 ns/ACT`（`Q3` 回落，无递增拐点），仍未观测到 RFM。

### 6.4 Apple M4 Metal GPU 跨组件 RFM 探测（实验 K，[detail_gpu_metal_rfm.m](../src/detail_gpu_metal_rfm.m)，日志 [11_detail_gpu_metal_rfm.log](logs/11_detail_gpu_metal_rfm.log)）
- 参照 *Not so Refreshing*（在 NVIDIA Jetson Orin LPDDR5 上通过 GPU 轰击 Bank 触发并测出跨组件 RFM 侧信道）的方法，在 1.0 GB 统一内存 `MTLBuffer` 上验证：
  - **1:1 硬件计数器闭环**：`Cold Bank0 MLP8 (N=1,792)` 首次直接测得纯净 **`DCS RAS = 1,750`（`0.98 RAS/load`）**、`dom = F6`，彻底实锤每次冷加载对应 1 次真实 DRAM `ACT`。
  - **GPU 端冷突发**：64 线程 Metal Shader 流式读取 `Bank0`（`168.79 µs`）vs `Spread`（`63.50 µs`），净差 **`58.8 ns/ACT`**（与 CPU 端物理 `tRC ≈ 60 ns` 一致）；重复访问 1,792 页时受共享 8 MB SLC 缓存影响（吻合 *SLAC* 论文结论）。
  - **GPU→CPU 跨组件探测**：GPU 持续轰击 Bank 0 期间，CPU 侧 `SameBG_OtherBank` 尖峰率（`s80/1k = 19.05`, `s150/1k = 1.43`）与 `DiffDCS_Bank`（`s80/1k = 18.33`, `s150/1k = 1.67`）均不高于 `GPU_Spread` 对照组（`21.43 / 2.86`），与启用 RFM 的 Jetson Orin 表现相反，进一步印证 Apple M4 未启用显式跨 Bank/单 Bank RFM。

### 6.5 与公开文献的互证
- **商用平台常态**：*Phoenix*（IEEE S&P）与 *RogueRFM*（arXiv '25）指出主流商用 CPU 平台（如 Intel/AMD DDR5）默认亦不主动下发主机侧 RFM 命令，而主要依赖 SK Hynix 等颗粒内置的片上 TRR；本机 Apple M4 + SK Hynix LPDDR5X 的实证行为与此高度一致。
- **M4 SLC 被害者缓冲区（Victim Buffer）**：USENIX Security '26（Han Wang 等）报告 Apple M4 存在未公开的 **SLC Victim Buffer**，与本仓库 `slc_evset_l2spill.c` 独立测得的三级延迟阶梯（`34.0 ns` SLC 主体 → **`50–55 ns` SLC Victim Buffer** → `114.5 ns` DRAM）完全吻合。


---

## 7. 第 4 轮深挖：是否存在未开启的 RFM 开关与文档未注明的 Apple M4 底层细节

针对“能否通过隐藏开关、未公开配置或特殊访问模式在本机上唤出 RFM”这一问题，我们对本机进行了**严格只读、无破坏性**的配置与内核扩展审计，并补测了 3 项尚未覆盖的硬件触发机制（完整日志见 [13_config_audit_and_perrow_multibank.log](file:///Users/zt/xlq/docs/logs/13_config_audit_and_perrow_multibank.log)）。

### 7.1 只读系统配置与驱动审计（无任何用户/OS 级 RFM 开关）
1. **JEDEC LPDDR5X 协议层级约束（`JESD209-5B/5C`）**：
   - `MR27`（`MA=1Bh`）是 DRAM 颗粒内的**只读能力寄存器**（`OP[0]=RFM Required`、`OP[5:1]=RAAIMT`、`OP[7:6]=RAAMULT`）；
   - 标准 `RFMpb`/`RFMab` 命令必须由**主机内存控制器（AMCC/DCS）主动发起**，DRAM 颗粒自身无法在无主机发令的情况下凭空产生 RFM（除非支持更新的 DDR5/LPDDR5X `PRAC + ABO` 主动告警回退协议）。
2. **`IODeviceTree/chosen` 与 `nvram -p` 启动链锁死**：
   - 本机启动链为生产签名态：`firmware-version = iBoot-11881.121.1`、`effective-production-status-ap = 1`、`effective-security-mode-ap = 1`、`debug-enabled = 0`、`csr-allow-device-configuration = 0`；
   - `allowed-boot-args` 白名单仅允许 7 项：`trace,trace_wake,kperf,-x,-v,trm_enabled,trace_typefilter`（其中 `trm_enabled` 为 Apple Trust/Runtime Manager 标志，与 DRAM 无关）；`nvram -p` 当前未设置任何 `boot-args`。LPDDR5X 训练与 AMCC 寄存器初始化完全封闭在签名 `LLB/iBoot` 早期阶段，无 BIOS/UEFI 菜单、无 `boot-args`、亦无 `sysctl`（`debug.mcc_clampwaycount` 仅为 SLC 路数限制）可切换 RFM。
3. **`mcc@80780000`、`pmp@80E00000` 与 5 个内存相关 Kext 只读核查**：
   - 完整扫描 `IODeviceTree`（6.5 MB）：`rfm / raaimt / mr27 / prac / arfm / drfm` 均为 **0 命中**（`amcc-ctrr-a..d` 是内核只读代码保护 CTRR，不是 Rowhammer TRR）；
   - `mcc@80780000`（`AppleH16GFamilyMemCacheController`，`AppleT8132.kext`）仅暴露：`dram-vendor = "Hynix"`（`id=6`）、`dramcfg-data = <3301000040535555>`、`config-data`（50 个 `u32` MCC/SLC 统计与错误阈值）、`dcs-odts-panic-threshold = 8`（MR4 片上温度传感器 ODTS 熔断阈值）、`dcs-tvm = 1`、`dcs-count-per-amcc = 4`、`amcc_aperture_count = 2`、`AppleMCCUserClient`；
   - `pmp@80E00000` 的 `registry-dictionary` 共 345 项（含 120 项 DCS/温度键），全部为 **DCS 带宽驱动 DVFS 阈值**（`dcs-bw-thr-dcs-f1..f6`、`agx-p0..p10-min-dcs-state`）和 Die 温度传感器配置；
   - `AppleT8132`、`AppleT6041MCC`、`ApplePMP`、`ApplePMPFirmware`、`AppleT8132SOCTuner` 5 个 kext 的 `Info.plist` 均无任何 RFM/刷新调控项。

### 7.2 补测结果与新发现的 Apple M4 未公开微架构细节（Tests M / N / O）
- **M0a — 16 KB 页内 256 B 粒度 8-DCS 交织（[detail_perrow_prac_rfm.c](file:///Users/zt/xlq/src/detail_perrow_prac_rfm.c)）**：
  - `SBDR(bank0[0]+0, bank0[1]+0) = 186.9 ns`，但页内所有偏移 `off ∈ {256, 512, 1024, 2048, 4096, 8192, 12288}` 满足 `(pA+0, pA+off) = 113.5–119.9 ns` 且 `(pA+off, pB+0) = 116.8–122.9 ns`（均落入不同 Bank/DCS）。结合第 3 轮 `+0/+128` 为 `SBSR=158.6 ns` 且自动预取相邻 128 B 伙伴行，证实 Apple M4 AMCC 按 **256 字节（2×128 B 缓存行）粒度**在 8 个 DCS 通道间交织。
- **M0b & M1 — EL0 `dc civac` / `ldnp` / `stnp` 无法穿透 8 MB SLC**：
  - 在 `K = 2, 4, 8` 行反复交替（`N = 16,384` 次）且每次显式执行 `dc civac + dsb sy + isb` 时，无论普通 load/store 还是非临时 `ldnp`/`stnp`，每步延迟均牢牢锁在 **`p50 = 34.2–35.0 ns, p99 = 34.5–35.8 ns`（8 MB SLC 命中）**，`spk = 0`。与 x86 `clflush` 直接刷穿 LLC 到 DRAM 不同，Apple M4 用户态不存在单指令刷穿 SLC 到 DRAM 的路径，必须通过 SLC 驱逐集才能重复触发同一物理行的 DRAM `ACT`。
- **N — RowPress 长 `tRAS` 持行切换探针（[detail_perrow_prac_rfm.c](file:///Users/zt/xlq/src/detail_perrow_prac_rfm.c)）**：
  - 在 `Bank 0` 持行 `H = 1, 4, 16, 48` 个偏移（`71 ns → 325 ns`）后切换至同行组不同行 `B`，切换延迟保持 `p50 = 104.4–116.1 ns`、`spk = 0–3/240`，无 RowPress 额外惩罚或 RFM 尖峰。
- **O — 同 DCS / 同 Bank Group 4-Bank 并发饱和探针（[detail_multibank_dcs_rfm.c](file:///Users/zt/xlq/src/detail_multibank_dcs_rfm.c)）**：
  - 从 `SameBG` 聚类并扩充出同一 Bank Group / 同一 DCS 通道上的 4 个独立 Bank（`B0=512, B1=145, B2=104, B3=112` 页），用 1–4 个 P-core 线程并发轰击将单 DCS 通道聚合速率从 `24.2` 推高至 **`104.4 ACT / 3.9 µs`**（突破单 Bank `tRC` 上限 `~65 ACT/3.9 µs` 的 1.6×）：`B0` 延迟反而从 `128.8 ns` 略降至 **`122.9 ns`**，`p99 = 183.9 ns`，尖峰 `0.7/rep`，**排除通道级/全 Bank 聚合触发 `RFMab`**。

### 7.3 若研究目标必须实际观测 RFM，推荐的可复现实验平台
结合学术文献（*McSee* USENIX Security '25、*Phoenix* 2025、*Not so Refreshing* USENIX Security '25）与实测结论，当前 Apple M4 Mac 上无法无损“打开”RFM；若确实需要采集真实 RFM 现象，建议转向以下原生支持或开放开关的硬件平台：
1. **AMD AM5（Ryzen 7000/9000 + DDR5）**：主板 AGESA UEFI 直接提供 `Advanced → AMD CBS → DDR Options → DDR Controller Configuration → Refresh Management (RFM)` 与 `Bank Refresh Mode` 开关，可自由对比 `RFM = Disabled` 与 `RFM = Enabled`。
2. **NVIDIA Jetson AGX Orin（LPDDR5）或 NVIDIA RTX 独显（GDDR6）**：*Not so Refreshing*（USENIX Security '25）已证实其内存控制器在默认固件下实际发出 RFM，可直接观测到跨 Bank 延迟尖峰与 DoS/侧信道效应。
3. **FPGA DRAM 测试平台（DRAM Bender / SoftMC）**：可直接向 DDR4/DDR5 颗粒下发可控的 `ACT`/`RFMpb`/`RFMab`/`MR27` 读命令，实现周期级精度的 RFM 机制研究。


---

## 8. 第 5 轮极限验证：拉满 Apple M4 硬件机制的超高激活次数压测（Tests P / Q / R）

为彻底排除“此前激活次数仍不够高导致未越过超大 `RAAMMT` 阈值”的猜测，本轮充分调动了 Apple M4 的 3 GB 物理大页池、多核并发 SLC 驱逐与 **10 核 Metal GPU（120 GB/s）** 机制，将单 Bank 连续冷激活与全芯片物理 `DCS RAS` 推至极限（完整日志见 [14_extreme_act_cpu_gpu_16k.log](file:///Users/zt/xlq/docs/logs/14_extreme_act_cpu_gpu_16k.log)）：

| 实验 | 硬件机制与激活规模 | 核心实测数据 | 判定 |
| :--- | :--- | :--- | :--- |
| **Test R**（[detail_extreme_cold20k.c](file:///Users/zt/xlq/src/detail_extreme_cold20k.c)） | 3 GB 池严格双见证收集 **16,384 个互不重复、零复用的纯冷 Bank-0 行**（50 对 SBDR 纯度 **`49/50 = 98.0%`**），单次无间断突增 `1.172 ms`（覆盖 120–230 个连续 `REFpb` 周期） | 均速 **`71.52 ns/ACT`**（`54.5 ACT/3.9 µs` = `136 ACT/9.75 µs`，对比 `Spread` `3.81 ns/ACT` 慢 `18.8×`）；8 个时间八分位 **`O0=72.51, O1=73.77, O2=71.98, O3=71.50, O4=70.21, O5=69.76, O6=71.80, O7=70.38 ns/ACT`**；32 个 512-ACT 块 `min=65.95, p50=70.71, max=80.52 ns/ACT` | **完全平直（`O7 ≈ O0`）**，排除直至 **`RAAMMT ≤ 16,000`** 的任何 RFM（远超 JEDEC LPDDR5X 标准最大值 `8×RAAIMT ≤ 1,024`） |
| **Test P**（[detail_extreme_act_cpu.c](file:///Users/zt/xlq/src/detail_extreme_act_cpu.c)） | P-core `dc civac` + 6 核并行 SLC 冲刷（`297 GB/s`）流式轰击 `6,144` Bank-0 行；以及 **8 核 500 ms 全核极限风暴** | `P1b` 前 3 轮维持 `77.8 → 55.0 → 51.8 ns/ACT`（约 2 万次真 Bank-0 激活），随后被 M4 **SLC Sticky RRIP** 锁定；`P3` 500 ms 全核风暴实测 **`TOTAL_DCS_RAS = 37,809,145`（`75.6 M ACT/s`）** | 无 RFM 触发，同时再次印证 M4 8 MB SLC 的 Sticky RRIP 会主动吸附高频复用行 |
| **Test Q**（[detail_extreme_act_gpu.m](file:///Users/zt/xlq/src/detail_extreme_act_gpu.m)） | **10 核 Metal GPU** `TG 0` 连续轰击 Bank-0 **537,600 次** + `TG 1..63` 同步冲刷 128 MB 缓冲，并发 CPU Bank-0 实时见证；以及 `4,096` 线程全芯片行风暴 | `Q1c`（Bank-0 `537,600` 次、`160.85 ms`、总 **`DCS_RAS = 27,852,430` = `173.2 M ACT/s`**）CPU 见证 **`spk = 198/4096`**，与 `Q1d`（Spread 对照 `25.43M RAS`）的 **`spk = 198/4096`** **分毫不差**；`Q2` 20.7 ms 达成 `81.9M` 行加载、`166.7 M DCS_RAS/s`，`spk = 166` | **零跨组件 RFM 尖峰**，彻底排除“激活次数不足”的假设 |

**极限压测总结**：单 Bank 纯冷无间断激活已推至 **`16,384` 次**（`98%` 纯度，全程贴着物理 `tRC` 墙平直运行），GPU 并发单 Bank 轰击达 **`537,600` 次**，全芯片硬件实测 **`DCS RAS` 峰值高达 `173.2 M ACT/s`（单次 500 ms 风暴达 `3,781 万` 次物理激活）**，均未出现任何 RFM 停顿或额外刷新尖峰。因此可以排除“激活次数不够”导致的假阴性。


---

## 9. 第 6 轮跨机实证：GitHub Actions 免费 Apple Silicon（M1 虚拟机）实测与噪声底界定量证明

为验证能否利用 **0 元 GitHub Actions 免费 macOS Runner**（`macos-15` / `macos-latest`，底层为 `VirtualMac2,1` / `Apple M1 (Virtual)`，3 vCPU / 7 GB RAM）完成跨代 Mac 的 RFM 普查，我们通过远端构建机 `happy@192.168.31.100:/home/happy/work/macos-rfm` 在公开仓库 `happy-drink/macos-rfm` 上连续迭代了 6 轮探针（覆盖 `sjc22`、`sat12`、`iad20` 三个数据中心共 7 台物理宿主机，完整数据见 [15_github_actions_m1_vm_study.log](file:///Users/zt/xlq/docs/logs/15_github_actions_m1_vm_study.log)），并专门构建了跨代通用探针 [rfm_ci_probe.c](file:///Users/zt/xlq/src/rfm_ci_probe.c) + [rfm_ci_collect.c](file:///Users/zt/xlq/src/rfm_ci_collect.c)。

### 9.1 逐项排除了全部软件与虚拟化干扰因素
1. **跨代 `cntfrq_el0` 计时器差异**：[rfm_common.h](file:///Users/zt/xlq/src/rfm_common.h) 修复 `rdcntvct()` 自动按 `cntfrq_el0`（M1 为 `24 MHz = 41.67 ns/tick`，M4 标称 `1 GHz` 但硬件步进同样为 `41.67 ns`）换算纳秒；
2. **SLC 自适应探测（`16–256 MB`）**：消除 M1/Pro/Max/Ultra 不同 SLC 容量（8–96 MB）带来的驱逐不全；
3. **Stage-2 TLB 溢出修复**：定位到在 `Virtualization.framework` 下批量预热 `256–512` 页会打穿宿主机 Stage-2 TLB 引发 `+120–900 ns` 嵌套页表假阳性，改为紧贴每次 `ci_pair_ctr` 前逐页预热 `ci_warm_page_tlb`；
4. **0.4 ns 亚纳秒精细光谱**：恢复 `counter_thread`（带抢占 0-tick 过滤 + 5 轮取最小）打出 `80–370 ns` 10 ns 分箱直方图。

### 9.2 同一二进制文件在“本机裸金属 M4”与“GitHub Actions M1 虚拟机”的定量对比

| 指标（同一二进制 `rfm_ci_probe v6`） | 本机裸金属 Apple M4（`Mac16,12`） | GitHub Actions `macos-15`（`Apple M1 Virtual`，`sjc22-bm208`） |
| :--- | :--- | :--- |
| `p10 → p90` 延迟展宽 | **`6.8 ns`**（`111.6 → 118.4 ns`） | **`64.8 ns`**（`104.3 → 169.1 ns`，**宽 `9.5×`**） |
| `10 ns` 精细双峰分布 | `[110]=16316, [130]=181, [140..160]=0, [170..180]=63`（**30 ns 清晰空档**） | `4265→2175→749→397→226→158→103→34→26→11`（**纯单峰高斯钟形曲线**） |
| 50 对 `SBDR` 纯度自检 | **`96.0% – 100.0%`**（`ctrl 116 vs b0 180 ns`） | **`1/50 = 2.0%`**（`ctrl 166.1 vs b0 163.4 ns`） |
| Stage 1 `REFpb` 阳性对照 | 锐利单峰 `[6.5–7.0] / [9.5–10.0] µs` | `11.4%` 尖峰、`max = 230.5 µs`（纯多租户抢占指数衰减，无 `REFpb` 峰） |
| Stage 2 `Bank0` vs `Spread` | `65.46` vs `3.42 ns/ACT`（**`19.1×`**） | `8.79` vs `7.81 ns/ACT`（`1.13×`，无法锁定单 Bank） |

**结论**：GitHub Actions 免费 macOS Runner 是多租户共享物理机的 `VirtualMac2,1` 虚拟机，同机邻居 VM 造成的 **`~65 ns` 内存总线抖动与 `230 µs` vCPU 抢占** 直接淹没了 Apple M1 约 `50–60 ns` 的物理 `SBDR` 行冲突差值，导致 Stage 0（单 Bank 分离）与 Stage 1（`REFpb` 阳性对照）均无法通过，**不具备在免费 CI 虚拟机里做出有效 RFM 判定的物理信噪比**。跨 Mac 机型普查必须使用**独享裸金属 Mac**（如 Scaleway Mac mini M1/M2/M4，约 ¥20–40/天，或借用本地实体机直接跑本仓库探针）。


---

## 10. 第 7 轮收官深测：击穿 SLC Victim Buffer 的真同 2 行 PRAC 锤击、5 档温控突破 `3.88 µs`（MR4 1×）与冷写突增（Tests S / T / U）

为彻底封死最后 3 个物理盲区（单行重复激活 PRAC/ABO、高温 `3.90 µs` MR4 刷新档位、冷写 RFO + 2 MB 大页位哈希），本轮在本机裸金属 Apple M4 上完成了 3 组新实验（原始日志见 [16_perrow_prac_superpage_39us_hot.log](file:///Users/zt/xlq/docs/logs/16_perrow_prac_superpage_39us_hot.log)）：

| 探针 | 实验设计与盲区封堵 | 关键实测结果 | 结论 |
| :--- | :--- | :--- | :--- |
| **Test S**（[detail_slc_evset_perrow_prac.c](file:///Users/zt/xlq/src/detail_slc_evset_perrow_prac.c)） | 标定完整击穿 8 MB SLC + **SLC Victim Buffer** 的最小驱逐规模（`24 MB→52 ns` 落入 Victim Buffer，`48 MB×2→181.0 ns` 100% 真 DRAM SBDR），随后对**完全相同的 2 个 Bank-0 物理行** `bA <-> bB` 连续锤击 **`2,048` 对（`4,096` 次真实物理行激活）**，同步 `IOReport DCS RAS` 并与 `DiffDCS` 对照 | `Bank0-Same2Rows(bA<->bB)`：`p50=188.3 ns`，四分位 **`Q1=188.3 / Q2=188.3 / Q3=188.1 / Q4=187.0 ns`**，`>+100 ns` 尖峰仅 **`17/2048 (0.83%)`**（甚至低于 `DiffDCS` 对照组的 **`31/2048 = 1.51%`**），总 **`DCS_RAS = 1.108 亿`** | **完全平直，排除单行级 PRAC / ABO / DRFM 激活计数停顿** |
| **Test T**（[detail_gpu_cpu_hot_39us.m](file:///Users/zt/xlq/src/detail_gpu_cpu_hot_39us.m)） | **10 核 Metal GPU + 8 核 CPU 同步 40 秒双烤**，尝试突破纯 CPU 时的 `5.04 µs` 限制，并在最高温瞬间执行 `N = 64..1,792` 纯冷 Bank-0 突增 | 成功打通 Apple M4 完整的 **5 档离散温控 `REFpb` 阶梯**：`9.76 → 7.76–7.81 → 6.62 → 5.12 →` **`3.88 µs`（`t=24s/32s/40s` 连续锁死在标准 JEDEC 1× `3.90 µs` 高温 MR4！）**；在 `3.88 µs` 高温态下 `Bank0 N=64..1792` 仍全程稳定在 **`64.45–66.69 ns/ACT`**（`58.5–60.5 ACT/3.9 µs`） | **首次实测确认第 5 档 `3.88 µs` 高温刷新，且高温 MR4 下依然 0 RFM** |
| **Test U**（[detail_superpage_hash.c](file:///Users/zt/xlq/src/detail_superpage_hash.c)） | 检测 macOS ARM64 `VM_FLAGS_SUPERPAGE_SIZE_2MB` 支持性、单比特延迟扫描，以及 `50/50 (100%)` 纯度下的 **纯冷 Bank-0 WRITE（RFO+脏回写）vs READ** 突增对比（`N=128..1,792`） | `VM_FLAGS_SUPERPAGE_SIZE_2MB` 在用户态被内核拒绝；`Bank0 WRITE`（`65.24–68.56 ns/ACT`）与 `Bank0 READ`（`63.54–67.38 ns/ACT`）曲线完全重合（`Spread WRITE = 3.84 ns/wr`） | 排除写请求/RFO 专属触发的 RFM 路径 |
