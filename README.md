# Apple M4 LPDDR5X RFM (Refresh Management) 检测实验记录

本仓库记录针对本机 **MacBook Air (13-inch, M4, 2025) / 16 GB SK Hynix LPDDR5X / macOS 15.5** 上 JEDEC RFM（Refresh Management）启用情况的系统配置检查与多角度微架构实验。

## 结论速览

- **静态配置**：`IODeviceTree`、`sysctl` 与全量 **9,162 个 `IOReport` 通道**均未向用户态暴露 `MR27` 或 AMCC RFM 控制/计数寄存器。
- **实证结果**：未观测到任何显式主机侧 `RFMpb` 或 `RFMab` 触发现象（涵盖最高 6,144 次连续同 Bank 冷激活 `~60.0–65.3 ns/ACT`、`0.98 RAS/load` 硬件计数闭环、突发后延迟触发解耦鉴别、写负载排空验证、16,384 页全 8 DCS 多 Bank 通道饱和、Metal GPU 跨组件轰击，以及 `9.76 → 7.80 → 6.64 → 5.04 µs` 四档离散热态 `REFpb` 阶梯）。
- **方法学边界**：本结论覆盖主机侧显式按 Bank / 全 Bank RFM（约 9.5 成把握）；不否定颗粒内部在 `REFpb` 内静默执行的 TRR，且 EL0 下受 M4 8 MB 逐出分配 SLC 限制暂无法直接证伪单行 PRAC (ABO)。

完整定量报告见 [`docs/rfm_check_report.md`](docs/rfm_check_report.md)。

## 目录结构

- `docs/rfm_check_report.md`：完整排查报告（静态配置 + 两轮全部实验数据与分析）
- `src/`：全部模块化诊断与校准源码
  - 校准与拓扑：`probe_hw.c`, `test_evict_slc.c`, `drama_real.c`, `dump_ioreport.c`
  - 5 阶段主诊断套件：`rfm_common.h`, `rfm_infra.c`, `rfm_stage0.c`~`rfm_stage4.c`, `rfm_main.c`
  - 长突发与深度排遗：`rfm_deep.c`, `rfm_long_collect.c`, `rfm_deep2.c`, `rfm_b2_zoom.c`, `rfm_b2_discriminate.c`, `rfm_duration_vs_act.c`, `rfm_multibank_warm.c`
  - SLC 驱逐集与单行边界：`slc_evset_full.c`, `slc_evset_l2spill.c`
  - 细粒度微架构、温控阶梯与 GPU 探测：`detail_row_policy.c`, `detail_ref_sync.c`, `detail_thermal_trefi.c`, `detail_hot_39us_rfm.c`, `detail_gpu_metal_rfm.m`
- `docs/logs/`：全部 12 份原始实验运行日志

## 构建与运行

```bash
make all
./bin/rfm_suite --ioreport
./bin/rfm_deep2
./bin/rfm_duration_vs_act
./bin/rfm_multibank_warm
./bin/dump_ioreport
```
