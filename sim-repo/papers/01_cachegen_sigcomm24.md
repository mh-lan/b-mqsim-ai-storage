# 天梯榜范例 01：CacheGen（分布感知 KV-Cache 压缩与带宽自适应流式传输）

## 1. 原始论文信息
- **论文标题**：*CacheGen: Fast Context Loading for Language Model Applications via KV Cache Streaming*（预印本标题：*CacheGen: KV Cache Compression and Streaming for Fast Large Language Model Serving*）
- **作者与机构**：Yuhan Liu, Hanchen Li, Yihua Cheng, Siddhant Ray, Yuyang Huang, Qizheng Zhang, Kuntai Du, Jiayi Yao, Shan Lu, Ganesh Ananthanarayanan, Michael Maire, Henry Hoffmann, Ari Holtzman, Junchen Jiang（University of Chicago, Microsoft, Stanford）
- **发表会议与年份**：ACM SIGCOMM 2024
- **论文链接**：[ACM DOI: 10.1145/3651890.3672274](https://doi.org/10.1145/3651890.3672274) ｜ [arXiv:2310.07240](https://arxiv.org/abs/2310.07240)

---

## 2. 核心改动思想
针对大模型长上下文推理与远端存储拉取 KV-Cache 时的**网络/存储带宽瓶颈与空间膨胀问题**：
1. **分布感知张量压缩**：利用 KV 张量跨层、跨通道、跨相邻 Token 数值局部性强的统计特性，通过分组量化 + 算术熵编码将 KV-Cache 体积压缩 **$3.5\times\text{–}4.3\times$**（远高于通用无损压缩，且保持极小精度损失）；
2. **GPU 并行高速编解码**：避免低吞吐高能耗的 CPU 软件压缩成为新木桶瓶颈，将熵编解码卸载到 GPU/专用加速单元以几十 GB/s 吞吐执行；
3. **带宽自适应档位切换（Adaptive Streaming）**：实时监测网络排队/可用带宽状态；当网络出现拥塞时自动切至更高压缩比档位以换取更小传输体量，空闲时维持标准高速档降低编解码时延。

---

## 3. 在本仿真平台中的具体改动体现

**底层零侵入原则**：`open-usim/ns-3-ub` 协议栈与 `CMU-SAFARI/MQSim` 盘侧内核 **0 行源码修改**，仅以插件形式接入：

| 改动维度 | 涉及文件与位置 | 具体改动内容 | 建模方式（包级仿真 vs 公式估算） |
| :--- | :--- | :--- | :--- |
| **端侧压缩与自适应切档** | `src/plugins.h` (`CacheGenPlugin::apply`) | 读 `ub_net.estimated_queue_us()` 感知网络拥塞；按吞吐模型注入编解码排队时延 `req.codec_us`，并将 `req.payload_bytes` 真实改写为压缩后字节数 | **延迟注入 + 真实改写包长** |
| **UB 网络传输与 MQSim 盘访问** | `src/main.cpp`、`src/mqsim_bridge.cpp` | 直接把缩减后的 `req.payload_bytes` 送入真实 `MQSim` NVMe 通道读写及 UB 传输队列 | **真实事件级/包级仿真**（捕获真实的队列变浅与闪存读写页数锐减） |
| **寿命、功耗与成本记账** | `src/metrics.h` | 寿命按 `MQSim` 实测闪存写页与落盘字节缩放；功耗累加 GPU 编解码动态能耗（90 pJ/B）+ 6 W 静态开销；空间成本按压缩比缩减并叠加算力折算成本 | **稳态公式线性记账** |
| **实验配置文件** | `configs/cachegen_sigcomm24.json` | 启用 `enable_cachegen: true` 并配置两档压缩与拥塞阈值参数 | 声明式 JSON 配置 |

---

## 4. 关键数值设置与依据

| 参数字段 | 设置值 | 取值依据与物理含义 |
| :--- | :---: | :--- |
| `cachegen_ratio` | `0.28` | 对应论文报告的 $3.57\times$ 典型 KV-Cache 压缩比（处于 $3.5\times\text{–}4.3\times$ 主流区间） |
| `cachegen_high_ratio` | `0.22` | 拥塞触发高压缩档（$4.55\times$ 压缩比），用于网络排队剧增时进一步减流 |
| `cachegen_gbps` / `high_gbps` | `60.0` / `35.0 GB/s` | GPU 并行算术编解码典型有效吞吐（远高于单核 CPU 软压 ~4 GB/s） |
| `cachegen_pj_per_byte` | `90.0 pJ/B` | 硬件/GPU 专用核编解码单位能耗（远低于 CPU 软压 ~1200 pJ/B） |
| `cachegen_congestion_us` | `120.0 us` | UB 路径估算排队超过 120 μs 时自动切高压缩档 |
| `cachegen_hw_cost_add` | `+5.0` | 占用少量 GPU/DPU 编解码算力折算的成本指数增量（相对基线 SSD 100） |

---

## 5. 真实 `MQSim` 实测效果对比（2000 笔混合 AI 请求）

| 评测指标 | Baseline 基线 | **CacheGen (SIGCOMM'24)** | 相对变化 ($\Delta$) | 物理归因 |
| :--- | :---: | :---: | :---: | :--- |
| **P99 端到端时延** | 565.31 ms | **375.67 ms** | **-34%** | 盘侧读写载荷缩减 72%，大幅缓解 MQSim 内部队列积压 |
| **均值时延** | 95.66 ms | **54.33 ms** | **-43%** | 编解码仅增加 ~8.5 μs，远小于省下的盘+网时间 |
| **有效逻辑吞吐** | 1.40 GB/s | **1.76 GB/s** | **+26%** | 有效逻辑带宽被压缩比放大，单盘瓶颈得到明显释放 |
| **盘寿命（TLC）** | 1.82 年 | **6.48 年** | **+256%** | 真实 MQSim 闪存写页从 `34,143` 降至 `18,000`，写入量剧降 |
| **全链路功耗** | 26.2 W | **32.2 W** | **+23%** | 新增 GPU 编解码静态与动态能耗（以功耗换空间/寿命/时延） |
| **空间与介质成本** | 100.0 | **33.0** | **-67%** | 闪存占位缩至 28%（含 +5 算力折算成本） |
| **MQSim 真实闪存读/写页** | `96,000 / 34,143` | **`27,000 / 18,000`** | **读 -72% / 写 -47%** | 由真实 `CMU-SAFARI/MQSim` FTL/NAND 引擎产出 |

---

## 6. 天梯榜评级与适用场景结论
- **帕累托评级**：**前沿折衷（按约束选）**（时延、吞吐、寿命、成本 4 维大优，仅功耗上升 +23%）。
- **最佳适用场景**：存储容量成本预算紧张、TLC/QLC 盘寿命要求严苛、或跨网/盘带宽受限但端侧有富余 GPU/硬件解压算力的 AI 推理与长上下文存储集群。
- **工程折衷边界**：必须确保解压吞吐足够高（若退化为 4 GB/s CPU 软压则会反拖慢时延与吞吐）；且压缩落盘需绑定顺序追加/整理路径，避免变长块随机覆盖写引入碎片写放大。
