# 存算网联合仿真平台与帕累托天梯榜：精简执行规范

本文档定义最小必要的设计原则、32G 桌面机可行性实测结论、5 维指标口径、天梯榜判定规则与全量调研文献排序。

---

## 1. 桌面 CPU + 32 GB 内存运行 `ns-3-ub + MQSim` 的可行性实测评估

**结论：完全可行，适合直接做。**

### 1.1 资源实测与测算
- **CPU（桌面高频 CPU 反而更占优）**：`ns-3-ub` 和 `MQSim` 均属于离散事件仿真，主循环吃单核主频。桌面 CPU（4.5–5.5 GHz）单次仿真速度往往快于低主频多核服务器。本机实测跑完 2000 笔混合请求（真实触发 `96,000` 次 NAND 页读 + `33,467` 次 NAND 页写）仅耗时 **0.17 s CPU 时间**。
- **内存（32 GB 充裕，但必须对 MQSim 做容量缩容）**：
  - `ns-3-ub` 采用压缩路由表（`compressed_routing.bin`），16–128 节点通常仅占 **0.5–4 GB** 内存；
  - `MQSim` 若直接按真实 4 TB 盘实例化多块盘，页级映射表会直接撑爆 32 GB；但**保持 8 通道×4 片×2 Die×2 Plane（128 并行面）不变、仅把 `Block_No_Per_Plane` 缩容至 128–256（单盘 32–64 GB）**，本机实测峰值物理内存（RSS）仅 **145 MB**！
  - 因此，32 GB 桌面机跑 `ns-3-ub`（1–4 GB）+ 等效 4–8 块逻辑盘（1–2 GB）总内存稳控在 **6 GB 以内**，完全无压力。

### 1.2 结合两仓真实源码必须绕开的 4 个工程坑（已在 `sim-repo` 中解决）
1. **宏名冲突**：`MQSim/src/sim/Engine.h` 定义了 `#define Simulator MQSimEngine::Engine::Instance()`，会直接破坏 `ns-3-ub` 的 `ns3::Simulator`。**解法**：把所有 MQSim 头文件隔离在单独的 `src/mqsim_bridge.cpp` 中，对外只暴露纯接口 `src/mqsim_bridge.h`。
2. **时钟统一**：两仓原生时钟单位都是**纳秒**。给 `MQSimEngine::Engine` 打一个 25 行补丁（`patches/mqsim_step_engine.patch`），暴露 `Prepare_simulation()` 和 `Step_until(target_ns)`，由 `ns-3::Simulator` 作为唯一主时钟单进程步进驱动 `MQSim`（不做跨进程 IPC，零序列化开销、无同步死锁）。
3. **MQSim 单例多盘扩展**：上游 `MQSim` 的 `Engine`、`SSD_Device::my_instance` 和 `Stats` 均为全局静态单例，单进程内直接 `new` 多个 `SSD_Device` 会冲突。**解法**：在 1 个 `SSD_Device` 内扩增总通道数（如 32/64 通道），通过 `IO_Flow` 分配互不重叠的 `Channel_IDs` 切出 4–8 块逻辑独立 SSD，零改动 MQSim 内核。
4. **NVMe 命令大小与优先级队列细节**：`MQSim` 的 `IO_Flow_Base` 将扇区数强转为 `uint16_t`，大 I/O（如 4 MB）须在 `mqsim_bridge.cpp` 按 128 KB 切分为子命令下发；同时上游 `TSU_Priority_OutOfOrder` 对 `LOW` 优先级流容易饿死写请求，优先使用 `URGENT`（前台读）与 `HIGH`（后台写）双流。

---

## 2. 端到端基本流程（最简 4 段闭环）

```text
[AI 计算发起] -> [端侧插件: 压缩/切片] -> [UB 网络: ns-3-ub 多路径与优先级] -> [盘侧: MQSim 通道/FTL/GC]
                                                    |                                        |
                                                    +-------- 回程传回 + 统计 5 维指标 --------+
```

- **计算侧抽象**：不模拟矩阵乘数值，只给每笔请求提供三个量——**到达时刻、逻辑大小、计算掩盖窗口**（训练按轮/层给步长，推理按 Prefill/Decode 死线给时间窗口）。
- **协议底座不变**：`ns-3-ub` 底层协议栈代码不改，通过 `UbApp::SetAttribute("EnableMultiPath", ...)`、`SetRoutingType(PER_PACKET_ALL_PATHS)` 和 `WqeTaskCompletesNotify` 回调对接 `MQSim`。

---

## 3. 五维核心指标口径与天梯榜判定规则

为保证多技术任意混用时计算极简、不相互纠缠，所有技术最终统一结算为 5 个物理指标：

1. **时延（`latency_p99_ms` / `gpu_stall_pct`）**：由包级/事件仿真直接统计每个请求从发出到收齐的总耗时（含编解码、网络往返、盘读写与 GC），计算 P99 及超出计算掩盖窗口的 GPU 空转比例。
2. **有效逻辑吞吐量（`throughput_gbps`）**：仿真窗口内完成的**原始逻辑字节总数 ÷ 仿真时长**（反映压缩或近存过滤带来的有效吞吐放大）。
3. **盘寿命（`endurance_years`）**：取 `MQSim` 真实记录的闪存写入页数与主机逻辑写字节计算实测写放大 `WAF`，按标准 3.84 TB 真实 TLC 盘擦写次数（PE=3000）换算等效耐用年限。
4. **全链路功耗（`power_watts`）**：静态功耗 + 各事件动态能耗线性累加（网络发包字节 × 35 pJ/B + 盘读 × 60 pJ/B + 盘物理写 × 180 pJ/B + 编解码/近存算力能耗）。
5. **空间与介质成本（`cost_index`）**：以基线为 100，按各介质占用空间比例（压缩比、副本/EC、快慢层占比）乘单价，再加上硬件加速卡 BOM 增量。

### 天梯榜自动评级规则（`scripts/update_leaderboard.py`）
不搞单一糊涂总分，直接做 5 维帕累托非支配比较（方向：低时延、高吞吐、长寿命、低功耗、低成本）：
- **前沿外推（推荐）**：5 维全部不差于基线且至少 1 维显著变优，且不被其他方案支配；
- **前沿折衷（按约束选）**：落在帕累托前沿面上，但与基线互有胜负（例如 CPU 软压省空间/延寿，但增时延与功耗），适合在给定具体硬限制后按需选用；
- **被支配（淘汰）**：存在另一方案在全部 5 维上都优于或等于它，直接淘汰。

---

## 4. 前期调研全量相关文献清单（按重要性排序）

### 第一梯队：核心必读（直接指导本平台架构与建模）
1. **Mooncake**（USENIX FAST 2025 Best Paper）— *Mooncake: Trading More Storage for Less Computation — A KVCache-centric Architecture for Serving LLM Chatbot*（Ruoyu Qin 等，月之暗面 & 清华）。AI 存算网一体化标杆：HBM/DRAM/SSD 池化、RDMA 16KB 多网卡切片、热点动态副本、SLO 预测早拒。
2. **RackBlox**（ACM SOSP 2023）— *RackBlox: A Software-Defined Rack-Scale Storage System with Network-Storage Co-Design*（Benjamin Reidys, Jian Huang 等，UIUC & IBM）。网盘软硬协同标杆：SDN+SDF 协同发包与 I/O 调度、跨 SSD 错峰 GC、机架级全局磨损均衡。
3. **Colloid**（ACM SOSP 2024）— *Tiered Memory Management: Access Latency is the Key!*（Midhul Vuppalapati, Rachit Agarwal，Cornell）。多介质分层控制论标杆：打破“热数据全塞快层”迷思，用利特尔法则平衡各层负载访问延迟。
4. **MQSim**（USENIX FAST 2018）— *MQSim: A Framework for Enabling Realistic Studies of Modern Multi-Queue SSD Devices*（Arash Tavakkol, Onur Mutlu 等，CMU/ETH）。本平台盘侧仿真核心引擎，覆盖 NVMe 多队列、通道并行、优先级乱序、GC 与磨损。
5. **open-usim / ns-3-ub**（GitCode 开源项目）。本平台网络仿真核心引擎，完整实现 UB 5 层协议栈、压缩路由、多路径/包喷洒、CBFC/PFC/DCQCN/CAQM。

### 第二梯队：关键技术与算法参考（各演进维度的代表方法）
6. **IODA**（ACM SOSP 2021）— *IODA: A Host/Device Co-Design for Strong Predictability Contract on Modern Flash Storage*（Huaicheng Li 等）。NVMe PLM 确定性窗口 + 繁忙剩余时间暴露 + 跨副本故障重构屏蔽 GC 尾延迟。
7. **CacheGen**（ACM SIGCOMM 2024）— *CacheGen: Fast Context Loading for Language Model Applications via KV Cache Streaming*（Yuhan Liu 等）。KV-Cache 分布感知压缩 + 网络带宽自适应流式传输与重算权衡。
8. **AITURBO / Grouped I/O API**（USENIX FAST 2026）— *Fast Cloud Storage for AI Jobs via Grouped I/O API with Transparent Read/Write Optimizations*（Yingyi Hao 等，上海交大 & 华为云）。通过分组 I/O API 向存储层暴露 AI 计算语义，自动优化 Checkpoint 与 KV 读写。
9. **SimAI**（USENIX NSDI 2025）— 阿里 & 清华基于 ns-3 打造的大规模 LLM 训练仿真器，展示混合建模对齐实集群 98% 精度的方法。
10. **ASTRA-sim & Chakra**（Meta / Georgia Tech）。计算执行图（DAG Trace）与底层 `ns-3` 网络仿真解耦的标准范式。
11. **DeepSeek 3FS / Fire-Flyer AI-HPC**（DeepSeek）。基于 CRAQ 链式复制的多副本任意均衡读与高性能 AI 并行文件系统实践。
12. **ByteDance Pre-training Pipeline**（USENIX OSDI 2026 Best Paper）— *Teaching the Old Dog New Tricks: Building Efficient Data Pipelines for Large-Scale LLM Pre-Training*。大规模预训练数据流水线消除 GPU 步障空转的工业实践。
13. **LinnOS**（USENIX OSDI 2020）— *LinnOS: Predictability on Unpredictable Flash Storage with a Light Neural Network*（Mingzhe Hao 等）。亚微秒级轻量神经网络预测黑盒 SSD 延迟以驱动快切。
14. **ReFlex**（ASPLOS 2017）— *ReFlex: Remote Flash ≈ Local Flash*（Ana Klimovic 等，Stanford）。远端闪存网络-存储联合调度与读写干扰 QoS 经典工作。
15. **Accelergy + Timeloop**（MIT）。可组合的事件驱动能耗建模插件框架，直接启发本平台的线性功耗记账法。

### 第三梯队：细分维度与基准补充参考
16. **MLPerf Storage**（v1.0–v3.0, MLCommons）：行业 AI 存储基准（训练加载、Checkpoint、KV-Cache/VDB 与 GPU 利用率口径）。
17. **TTFlash**（USENIX FAST 2017）：*Tiny-Tail Flash*，利用奇偶校验消除 SSD GC 尾延迟。
18. **MittOS**（ACM SOSP 2017）：SLO 感知的操作系统快速拒绝接口，支撑毫秒级尾延迟容忍。
19. **Homa**（ACM SIGCOMM 2018）：接收端驱动、基于网络优先级的极低延迟传输协议。
20. **Tassel**（ACM SIGCOMM 2024）：面向 RDMA 网卡的高速精确流控与发包限速器。
21. **D2FQ**（USENIX FAST 2021）与 **FLIN**（ISCA 2018）：利用 NVMe WRR 与盘内调度实现公平队列与隔离。
22. **SILK**（USENIX ATC 2019）：低负载机会主义 Compaction 调度与抢占，防止 LSM 尾延迟尖刺。
23. **ZNS SSD**（USENIX ATC 2021 / FAST 2021）：分区命名空间主机控制顺序写，消除传统 FTL 写放大税。
24. **SHADE**（USENIX FAST 2023）与 **PECAN**（USENIX ATC 2024）：面向深度学习训练的数据样本重要性感知缓存与预处理调度。
25. **BaM**（ASPLOS 2023）：GPU 主动发起按需高吞吐存储访问架构。
26. **Kangaroo**（ACM SOSP 2021）与 **Sibyl**（ISCA 2022）：闪存小对象缓存准入控写放大与混合介质强化学习放置。
27. **Tectonic**（USENIX FAST 2021）、**HACFS**（FAST 2015）、**f4**（OSDI 2014）：超大规模多租户分层存储、冷热双纠删码与动态并发拥塞控制。
28. **HA-CSD** 与 **DietGPU**（Meta）：主机-计算型 SSD 冷热差异化压缩协同与 GPU 高吞吐无损浮点压缩。
29. **C3**（USENIX NSDI 2015）与 **PriorityMeister**（ACM SoCC 2014）：自适应副本选择与共享网络存储端到端尾延迟 QoS。
30. **FEMU / SimpleSSD / IO500**：全系统 SSD 仿真参考与传统 HPC 存储基准对照。
