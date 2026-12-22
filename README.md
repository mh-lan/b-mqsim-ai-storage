# AI 存储存算网联合仿真与 5 维帕累托天梯榜（DeepSeek-V4.1 · `ns-3-ub` + `CacheSim` + `MQSim`）

面向 AI 大模型训练与长上下文推理存储选型的插件式联合仿真仓库与 5 维帕累托天梯榜，单进程纳秒时钟同步集成三引擎：
- **网络底座**：[`open-usim/ns-3-ub`](https://gitcode.com/open-usim/ns-3-ub)（Release 2.1.0，5 层 UB 协议栈、4 交换机 VOQ、CBFC 流控、TPG 多路径与 VL 优先级仲裁）
- **缓存引擎**：`sim-repo/src/cache_sim.h`（借鉴 [`cacheMon/libCacheSim`](https://github.com/cacheMon/libCacheSim) 与 [`PrefixSim`](https://github.com/cacheMon/PrefixSim) 核心算法，真实字节级模拟 **LRU / SIEVE / S3-FIFO / SHADE / Colloid / Kangaroo** 替换与准入，无硬编码命中率）
- **盘侧引擎**：[`CMU-SAFARI/MQSim`](https://github.com/CMU-SAFARI/MQSim)（NVMe 多队列、32 通道隔离 4 盘池、256 并行面、FTL、优先级乱序、可抢占 GC 与 ZNS 顺序分区）

---

## 一、离线演示页面入口

1. **方案与基线流程说明页**：[spec/leadership_briefing.html](spec/leadership_briefing.html)（含 Baseline 端到端时序图、架构与公式边界说明、新方法改动定位示例与 5 维雷达图）
2. **全量 32 方案天梯榜与敏感性演示页**：[spec/leaderboard_demo.html](spec/leaderboard_demo.html)（含 **DeepSeek-V4.1** 场景 32 组真实联跑结果、掩盖后 **TTFT / TPOT** 指标、L1–L6 架构定义与 20 热点端到端热力图、**4 维 16 点参数敏感性翻转检验**、逐方法三图详拆，以及 30 篇调研 100% 映射总表）

---

## 二、基准模型与核心时间口径

- **基准模型**：**DeepSeek-V4.1-Flash**（552B MoE + 196B Engram 条件记忆、40 层 CED、8B Prefill / 16B Decode 激活、890 B/token 全局 KV），运行于 `8-GPU 节点 ↔ 4×100G UB ↔ 真实缓存引擎 ↔ 4×3.84TB TLC 池`。
- **混合负载（800 请求）**：50% 前台 Prefill 512 KiB 前缀 KV 读 + 25% 前台 Decode 256 KiB Engram/CSA2 稀疏读 + 20% 后台 2 MiB 异步 Checkpoint 写 + 5% 后台冷校验读（Zipf $\alpha = 1.05$ 多轮前缀偏斜）。
- **核心时间口径（考虑计算掩盖）**：
  - **TTFT P99**：`18.0 ms` 基础 Prefill 计算 + 超出 `1.5 ms` 编码器层间掩盖窗的暴露停顿；
  - **TPOT P99**：`8.5 ms` 基础 Decode 单步计算 + 超出 `0.95 ms` Engram 预取掩盖窗的暴露停顿。

---

## 三、仓库结构

```text
b-mqsim-ai-storage/
├── README.md
├── spec/
│   ├── leadership_briefing.html               # 方案说明、Baseline 时序图与平台架构页
│   ├── leaderboard_demo.html                  # 32 方案天梯榜 + 架构热力图 + 参数敏感性检验页
│   ├── DESIGN_AND_LEADERBOARD.md              # 32G 桌面机评估、5 维口径与 30 篇文献排序
│   └── ADD_NEW_TECH.md                        # 新论文/新技术接入规范
└── sim-repo/
    ├── patches/mqsim_step_engine.patch        # MQSim Engine 25 行纳秒步进补丁
    ├── configs/ub_topo_4rail/                 # 原生 ns-3-ub 4 交换机 4×100G 拓扑配置
    ├── configs/*.json                         # 32 组配置（1 基线 + 24 单项方法 + 7 组合方案）
    ├── src/                                   # types / cache_sim / plugins / mqsim_bridge / metrics / main
    ├── ns3_ub_integration/ub-mqsim-example.cc # 真实 ns-3-ub + CacheSim + MQSim 单进程主程序
    ├── METHOD_CODE_MAP.md                     # 24 单项 + 7 组合的精确源码文件:行号索引（支持 Agent grep）
    ├── results/leaderboard.md                 # 自动生成的 32 组帕累托天梯榜
    ├── results/sensitivity.json               # 4 维 16 网格点敏感性扫描与翻转结果
    └── scripts/                               # fetch_deps.sh / run_all.sh / update_leaderboard.py / sensitivity_sweep.py / gen_code_map.py
```

---

## 四、实测帕累托前沿快照（32 组全量 0 丢包）

完整 32 组实测见 [sim-repo/results/leaderboard.md](sim-repo/results/leaderboard.md)。其中 **11 项帕累托前沿方案**（3 项前沿外推 + 8 项前沿折衷）与基线对照如下：

| 方案名称 | 类型 | 帕累托评级 | TTFT P99 (ms) | TPOT P99 (ms) | 有效吞吐 (GB/s) | 盘寿命 (年) | 功耗 (W) | 成本指数 | 16 点敏感性 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **baseline** | 基线 | 基线 | 27.66 | 18.63 | 2.16 | 1.65 | 63.5 | 100.0 | 基准 |
| **aiturbo_fast26** | 单项 | 前沿外推 | 18.00 | 8.83 | 2.74 | 2.67 | 63.4 | 100.0 | **零翻转** |
| **tectonic_hacfs** | 单项 | 前沿外推 | 18.00 | 8.64 | 2.16 | 1.65 | 63.5 | 84.0 | **零翻转** |
| **combo_zero_hw_software** | 组合 | 前沿外推 | **18.00** | **8.50** | 2.72 | 3.03 | 63.4 | 100.0 | **零翻转** |
| **bam_asplos23** | 单项 | 前沿折衷 | 18.00 | 8.92 | 2.16 | 1.65 | **57.5** | 103.0 | **零翻转** |
| **zns_ssd_atc21** | 单项 | 前沿折衷 | 27.78 | 18.72 | 4.53 | 2.90 | 63.7 | 93.0 | **零翻转** |
| **hacsd_dietgpu** | 单项 | 前沿折衷 | 18.05 | 8.71 | 3.83 | 4.33 | 71.4 | 46.0 | **零翻转** |
| **cachegen_sigcomm24** | 单项 | 前沿折衷 | 18.00 | 8.59 | 5.33 | 5.88 | 81.8 | 32.0 | 0.58×翻转 |
| **combo_hacsd_zns_aiturbo_bam** | 组合 | 前沿折衷 | **18.00** | **8.50** | 12.53 | 10.52 | 65.9 | 46.3 | **零翻转** |
| **combo_cachegen_zns_reflex** | 组合 | 前沿折衷 | **18.00** | **8.50** | 13.83 | 10.35 | 82.9 | **30.0** | 0.58×翻转 |
| **combo_bytedance_cachegen_zns_linnos** | 组合 | 前沿折衷 | **18.00** | **8.50** | 14.09 | **14.28** | 97.8 | 41.5 | 0.58×翻转 |
| **combo_cachegen_colloid_rackblox_zns** | 组合 | 前沿折衷 | **18.00** | **8.50** | **14.17** | 12.74 | 172.8 | 56.0 | **零翻转** |

- **参数敏感性核心发现**：`Zipf α`（实测命中率 54%→96%）、`DRAM 静态功耗`（70W→200W）与 `Baseline WAF`（1.35×→3.20×）全区间 **0 评级翻转**；唯一翻转边界在 **DeepSeek-V4.1 二次压缩比退化至 `0.58×`** 时，3 项依赖 GPU 压缩的方案被低功耗盘内 ASIC 组合 `combo_hacsd_zns_aiturbo_bam` 反超。

---

## 五、一键复现

```bash
git clone https://github.com/mh-lan/b-mqsim-ai-storage.git
cd b-mqsim-ai-storage/sim-repo
bash scripts/run_all.sh                 # 全量 32 组真实联跑（约 80 秒）
python3 scripts/sensitivity_sweep.py    # 4 维 16 网格点敏感性扫描（约 88 秒）
```
