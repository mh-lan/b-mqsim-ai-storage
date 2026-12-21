# 天梯榜范例 02：Mooncake（512GB DRAM/UB 热内存池 + 4 路 UB 多路径与高优 VL）

## 1. 原始论文信息
- **论文标题**：*Mooncake: Trading More Storage for Less Computation — A KVCache-centric Architecture for Serving LLM Chatbot*
- **作者与机构**：Ruoyu Qin, Zheming Li, Weiran He, et al.（月之暗面 Moonshot AI & 清华大学）
- **发表会议与年份**：USENIX FAST 2025（**Best Paper Award**）
- **论文链接**：[USENIX FAST '25](https://www.usenix.org/conference/fast25/presentation/qin) ｜ [arXiv:2407.00079](https://arxiv.org/abs/2407.00079)

---

## 2. 核心改动思想
针对 Llama3-70B 长上下文服务中的 **HBM 受限、单路 UB 队头阻塞与盘侧读写干扰**：
1. **多级 KVCache 池化（Mooncake Store）**：引入 512 GB 级主机 DRAM/UB 热内存池，按前缀哈希将 55% 热 KV 前缀留在内存层（2 μs）直接服务、旁路底层 4 块 SSD，同时吸收约 30% 短生命周期临时写；
2. **4 路 UB 并行条带（Transfer Engine）**：在真实 `ns-3-ub` 中开启 `EnableMultiPath=true` + `PER_PACKET_ALL_PATHS`，把流量通过 TPG 条带分发到 4 条 100G UB 交换路径（400G 聚合）；
3. **全链路前台优先级保护**：`ns-3-ub` 前台 KV 读走高优 `VL 1`（交换机 SP 严格优先于后台 `VL 7`），`MQSim` 开启原生 `PRIORITY_OUT_OF_ORDER`（`URGENT / HIGH`）与 `Preemptible_GC`。

---

## 3. 在本仿真平台中的具体改动体现

| 改动维度 | 涉及文件与位置 | 具体改动内容 | 建模方式 |
| :--- | :--- | :--- | :--- |
| **热前缀 DRAM/UB 池分流** | `src/plugins.h` (`MooncakePoolPlugin`) | 55% 前台热 KV 读（246 笔）命中 DRAM 池旁路 SSD；30% 短寿命写由 DRAM 缓冲吸收 | **事件级分流 + 真实 MQSim 减压** |
| **4 路 UB 多路径 + VL 严格优先级** | `ns3_ub_integration/ub-mqsim-example.cc`、`configs/ub_topo_4rail/` | 启用原生 `UbApp::EnableMultiPath=true`、`PER_PACKET_ALL_PATHS`，前台走 `VL 1`、后台走 `VL 7` | **真实 `ns-3-ub` 5 层包级仿真** |
| **4 盘 MQSim 优先级与可抢占 GC** | `src/mqsim_bridge.cpp` | 启用原生 `PRIORITY_OUT_OF_ORDER` 与 `Preemptible_GC_Enabled` | **真实 `MQSim` 硬件队列仿真** |
| **DRAM 池功耗与成本折衷** | `src/metrics.h` | 如实累加 512 GB DDR5/UB 热池静态功耗（+140 W）与硬件采购成本（+55.0 指数） | **稳态公式记账** |

---

## 4. 真实 `ns-3-ub + 4-SSD MQSim` 实测效果对比（Llama3-70B 8-GPU 基准）

| 评测指标 | Baseline 基线 | **Mooncake (FAST'25)** | 相对变化 |
| :--- | :---: | :---: | :---: |
| **总体 P99 / 前台 KV P99** | 207.74 / 12.86 ms | **133.02 / 1.19 ms** | **-36% / -91%** |
| **UB 网络均值时延** | 0.11 ms | **0.03 ms** | **-73%** |
| **有效逻辑吞吐** | 2.78 GB/s | **3.87 GB/s** | **+39%** |
| **4 盘 TLC 寿命** | 2.65 年 | **3.76 年** | **+42%** |
| **全链路功耗** | 63.4 W | **228.5 W** | **+260%** |
| **成本指数** | 100.0 | **155.0** | **+55%** |
| **MQSim 闪存读/写页** | `35,830 / 19,120` | **`21,264 / 13,551`** | **读 -41% / 写 -29%** |

---

## 5. 天梯榜自动判决与启示
单开 `Mooncake` 虽能把前台 KV P99 压低 91%、彻底消除 GPU 空转，但未压缩状态占满昂贵高耗电的 DRAM 热池，导致功耗与成本大幅飙升。放入全量天梯榜后被 **`cachegen_plus_mooncake` 在全部 5 维严格支配**，自动标为“被支配（不推荐单开）”。
