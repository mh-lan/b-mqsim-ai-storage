# 天梯榜范例 02：Mooncake（以 KVCache 为中心的多级内存池与 16 KB 多路径条带传输）

## 1. 原始论文信息
- **论文标题**：*Mooncake: Trading More Storage for Less Computation — A KVCache-centric Architecture for Serving LLM Chatbot*（预印本标题：*Mooncake: A KVCache-centric Disaggregated Architecture for LLM Serving*）
- **作者与机构**：Ruoyu Qin, Zheming Li, Weiran He, Jialei Cui, Feng Ren, Mingxing Zhang, Yongwei Wu, Weimin Zheng, Xinran Xu（月之暗面 Moonshot AI & 清华大学）
- **发表会议与年份**：USENIX FAST 2025（**Best Paper Award**）
- **论文链接**：[USENIX FAST '25](https://www.usenix.org/conference/fast25/presentation/qin) ｜ [arXiv:2407.00079](https://arxiv.org/abs/2407.00079)

---

## 2. 核心改动思想
针对长上下文 LLM 服务中**算力昂贵、HBM 容量受限、单路径大张量传输队头阻塞与盘侧尾延迟**四大痛点：
1. **“以存换算”的多级 KVCache 池化（Mooncake Store）**：盘活集群内闲置 CPU DRAM / UB 共享内存池与本地 NVMe SSD 组成多级池，按前缀哈希（Prefix Hashing）将高频热点前缀块留在上层 DRAM/UB 内存池中直接命中返回，**旁路底层 SSD**，把绝大多数热读从毫秒级盘访问拉到微秒级内存访问，并吸收部分短生命周期临时写；
2. **16 KB 微片多网卡并行条带化（Transfer Engine）**：将大块 KV Tensor 细粒度切分为 **16 KB 微片**，在多条 UB/RDMA 路径间动态负载均衡轮询发送，消除单路微突发与队头阻塞；
3. **前台计算 SLO 优先级与盘侧抢占**：前台热读绑定高优队列（网络高优抢占 + MQSim NVMe `URGENT` 优先级流 + 可抢占 GC），后台落盘走低优队列，避免写干扰拖垮前台读。

---

## 3. 在本仿真平台中的具体改动体现

**底层零侵入原则**：底层 UB 协议栈与 `MQSim` 核心算法代码 **0 修改**，全部通过已有开关与插件接入：

| 改动维度 | 涉及文件与位置 | 具体改动内容 | 建模方式（包级仿真 vs 公式估算） |
| :--- | :--- | :--- | :--- |
| **热前缀 DRAM/UB 池命中与写吸收** | `src/plugins.h` (`MooncakePoolPlugin`)、`src/main.cpp` | 确定性哈希模拟 55% 热前缀读命中 DRAM 池（耗时 2 μs）与 30% 短寿命写被 DRAM 吸收，直接旁路 `MQSim`；其余 45% 温冷读与 70% 持久写真实进入 `MQSim` | **事件级分流 + 真实 MQSim 减压** |
| **16 KB 多路径切片条带发包** | `src/ub_net_adapter.h`、`ns3_ub_integration/ub-mqsim-example.cc` | 启用 `enable_multipath=true` + `chunk_bytes=16384`，多路径最闲轮询（完整 `ns-3-ub` 中映射至 `EnableMultiPath` + `PER_PACKET_ALL_PATHS`） | **真实包级/微片级多路径仿真** |
| **高低优先级队列与可抢占 GC** | `src/mqsim_bridge.cpp`、`src/ub_net_adapter.h` | 开启 `enable_priority=true`（MQSim `TSU_Priority_OutOfOrder` 的 `URGENT/HIGH` 双流 + UB 高优抢占）与 `enable_preempt_gc=true` | **真实 MQSim 硬件队列仲裁仿真** |
| **DRAM 池功耗与成本折衷记账** | `src/metrics.h` | 如实计入 DRAM/UB 内存池带来的静态刷新功耗（+38 W）、读写能耗（16 pJ/B）以及 DRAM 高昂介质成本（+42 指数） | **稳态公式线性记账** |
| **实验配置文件** | `configs/mooncake_fast25.json` | 启用 `enable_mooncake_pool`、`enable_multipath`、`chunk_bytes: 16384`、`enable_priority`、`enable_preempt_gc` | 声明式 JSON 配置 |

---

## 4. 关键数值设置与依据

| 参数字段 | 设置值 | 取值依据与物理含义 |
| :--- | :---: | :--- |
| `chunk_bytes` | `16384` (16 KB) | 严格对齐 Mooncake 论文 Transfer Engine 实测最优 16 KB 多网卡条带切片粒度 |
| `num_ub_paths` | `4` | 对应典型多网卡/多端口超节点 4 路并行 UB 互联 |
| `dram_hit_ratio` | `0.55` | 生产长上下文/多轮对话中典型热前缀命中上层 DRAM/UB 内存池比例（55%） |
| `dram_access_us` | `2.0 us` | 本地/UB 池化 DRAM 读取访问延迟 |
| `dram_static_power_w` | `+38.0 W` | 配置大容量 DRAM 内存池带来的静态刷新功耗增量（忠实反映电力墙代价） |
| `dram_cost_add` | `+42.0` | DRAM 相对 TLC SSD 单价高昂，折算后的系统介质成本增量 |

---

## 5. 真实 `MQSim` 实测效果对比（2000 笔混合 AI 请求）

| 评测指标 | Baseline 基线 | **Mooncake (FAST'25)** | 相对变化 ($\Delta$) | 物理归因 |
| :--- | :---: | :---: | :---: | :--- |
| **P99 端到端时延** | 565.31 ms | **135.55 ms** | **-76%** | 55% 热读旁路 SSD + 16 KB 多路切片 + 盘侧优先级大幅压尾 |
| **均值时延** | 95.66 ms | **13.34 ms** | **-86%** | 824 笔热读在 2 μs + UB 传输内完成，极大拉低均值 |
| **有效逻辑吞吐** | 1.40 GB/s | **2.64 GB/s** | **+89%** | DRAM 池分流 + 4 路多路径释放了单盘与单路瓶颈 |
| **盘寿命（TLC）** | 1.82 年 | **3.03 年** | **+66%** | 30% 短期写被 DRAM 吸收，真实 MQSim 写页降至 `19,232` |
| **全链路功耗** | 26.2 W | **76.3 W** | **+191%** | 多 UB 端口 + DRAM 内存池静态刷新功耗显著抬高整机功耗 |
| **空间与介质成本** | 100.0 | **142.0** | **+42%** | 额外配建大容量 DRAM 池推高介质采购成本 |
| **MQSim 真实闪存读/写页** | `96,000 / 34,143` | **`43,264 / 19,232`** | **读 -55% / 写 -44%** | 824 笔热前缀读完全不打穿透至底层 `MQSim` |

---

## 6. 天梯榜评级与深刻启示
- **单独对比基线时**：Mooncake 以 **+42% 成本与 +191% 功耗** 换取了 **-76% P99 时延、-86% 均值时延与 +89% 吞吐**，属于典型的“用贵介质换极致性能”的高性能折衷点。
- **进入全量天梯榜后的自动判决**：当把 **范例 03（`cachegen_plus_mooncake`）** 同时纳入天梯榜后，脚本自动判定单开 `mooncake_fast25` 为 **`被支配（淘汰）`**——因为叠加 CacheGen 压缩后，在**全部 5 个维度（时延、吞吐、寿命、功耗、成本）上均严格碾压了不压缩的纯 Mooncake**！这正是 5 维帕累托天梯榜相比单点评测的最大工程价值。
