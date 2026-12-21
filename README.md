# AI 存储存算网联合仿真与 5 维帕累托天梯榜（`ns-3-ub` + `MQSim`）

面向 AI 大模型训练与推理存储选型的插件式联合仿真仓库与 5 维帕累托天梯榜，单进程纳秒时钟同步集成：
- **网络底座**：[`open-usim/ns-3-ub`](https://gitcode.com/open-usim/ns-3-ub)（Release 2.1.0，5 层 UB 协议栈、4 交换机 VOQ、CBFC 流控、TPG 多路径与 VL 优先级仲裁）
- **盘侧引擎**：[`CMU-SAFARI/MQSim`](https://github.com/CMU-SAFARI/MQSim)（NVMe 多队列、32 通道隔离 4 盘池、256 并行面、FTL、优先级乱序、可抢占 GC 与 ZNS 顺序分区）

---

## 一、离线演示页面入口

1. **方案与基线流程说明页**：[spec/leadership_briefing.html](spec/leadership_briefing.html)（含 Baseline 端到端时序图、方法改动定位图、5 维雷达图与架构/公式边界说明）
2. **完整 30 篇调研拆解 + 10 单项 / 3 组合天梯榜演示页**：[spec/leaderboard_demo.html](spec/leaderboard_demo.html)（含 14 组真实 `ns-3-ub + 4 盘 MQSim` 联跑结果、交互雷达图、多维性能图、**L1–L6 架构分层定义与端到端架构改动热力图**、参照说明页详度的**逐方法耗时/时序/6 模块三图详拆**，以及 30 篇全量拆解总表）

---

## 二、仓库结构

```text
b-mqsim-ai-storage/
├── README.md
├── spec/
│   ├── leadership_briefing.html               # 方案说明、Baseline 时序图与平台架构页
│   ├── leaderboard_demo.html                  # 独立天梯榜演示页（10 单项 + 3 组合实跑 + 30 篇拆解）
│   ├── DESIGN_AND_LEADERBOARD.md              # 32G 桌面机评估、5 维口径与 30 篇文献排序
│   └── ADD_NEW_TECH.md                        # 新论文/新技术接入规范
└── sim-repo/
    ├── patches/mqsim_step_engine.patch        # MQSim Engine 25 行纳秒步进补丁
    ├── configs/ub_topo_4rail/                 # 原生 ns-3-ub 4 交换机 4×100G 拓扑配置
    ├── configs/*.json                         # 14 组配置（1 基线 + 10 单项方法 + 3 组合方法）
    ├── src/                                   # types / plugins / mqsim_bridge / metrics / main
    ├── ns3_ub_integration/ub-mqsim-example.cc # 真实 ns-3-ub + 4 盘 MQSim 单进程主程序
    ├── papers/                                # 代表工作详细拆解卡
    ├── results/leaderboard.md                 # 自动生成的 14 组帕累托天梯榜
    └── scripts/                               # fetch_deps.sh / run_all.sh / update_leaderboard.py
```

---

## 三、实测天梯榜快照（`real_ns3_ub + real_MQSim(4-SSD)`，14 组全量 0 丢包）

基准场景：**Llama3-70B (TP=8) 8-GPU 节点 ↔ 4×100G UB 交换网络 ↔ 4×3.84 TB 企业级 TLC NVMe SSD 池**（70% 前台 640 KiB KV 读 + 20% 后台 2 MiB Checkpoint 写 + 10% 后台校验读；完整见 [sim-repo/results/leaderboard.md](sim-repo/results/leaderboard.md)）：

| 方案名称 | 类型 | 帕累托评级 | 前台 KV P99 (ms) | 总体 P99 (ms) | 有效吞吐 (GB/s) | 盘寿命 (年) | 功耗 (W) | 成本指数 | MQSim 闪存读/写页 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **baseline** | 基线 | 基线 | 12.86 | 207.74 | 2.78 | 1.65 | 63.6 | 100.0 | 35,830 / 19,120 |
| **cachegen_sigcomm24** | 单项 | 前沿折衷 | 1.11 | 65.85 | 6.61 | 5.88 | 82.0 | 31.5 | 13,713 / 8,156 |
| **mooncake_fast25** | 单项 | 被支配 | 1.19 | 133.02 | 3.87 | 2.34 | 228.6 | 155.0 | 21,264 / 13,551 |
| **rackblox_sosp23** | 单项 | 被支配 | 5.30 | 209.52 | 2.74 | 1.83 | 88.5 | 100.0 | 37,040 / 19,418 |
| **colloid_sosp24** | 单项 | 被支配 | 1.07 | 154.66 | 3.46 | 2.06 | 128.6 | 126.0 | 23,869 / 15,277 |
| **ioda_sosp21** | 单项 | 前沿折衷 | 3.91 | 211.26 | 2.75 | 1.65 | 63.5 | 125.0 | 36,855 / 19,410 |
| **aiturbo_fast26** | 单项 | 前沿外推 | 5.64 | 163.98 | 3.29 | 2.58 | 63.5 | 100.0 | 36,792 / 14,257 |
| **3fs_craq** | 单项 | 被支配 | 7.83 | 497.48 | 1.27 | 0.82 | 88.4 | 200.0 | 39,835 / 48,885 |
| **zns_ssd_atc21** | 单项 | 前沿折衷 | 15.46 | 82.60 | 5.72 | 2.90 | 63.8 | 93.0 | 36,645 / 7,898 |
| **reflex_asplos17** | 单项 | 被支配 | 5.64 | 212.25 | 2.73 | 1.65 | 63.5 | 100.0 | 36,794 / 19,187 |
| **hacsd_dietgpu** | 单项 | 前沿折衷 | 1.44 | 108.56 | 4.65 | 4.33 | 71.5 | 46.0 | 19,962 / 12,024 |
| **cachegen_plus_mooncake** | 组合 | 被支配 | 0.96 | 36.99 | 9.28 | 8.36 | 156.2 | 51.2 | 8,369 / 5,779 |
| **combo_cachegen_zns_reflex** | 组合 | 前沿折衷 | 0.87 | 5.25 | 16.61 | 10.35 | 83.2 | **29.8** | 14,298 / 1,959 |
| **combo_cachegen_colloid_rackblox_zns** | 组合 | 前沿折衷 | **0.80** | **0.82** | **18.06** | **12.99** | 131.0 | 39.1 | **9,861 / 1,284** |

---

## 四、一键复现

```bash
git clone https://github.com/mh-lan/b-mqsim-ai-storage.git
cd b-mqsim-ai-storage/sim-repo
bash scripts/run_all.sh
```
- 机器装有 `cmake` 时，`run_all.sh` 自动构建 `third_party/ns-3-ub`（`unified-bus` 模块）并联合 `libmqsim.a` 编译运行全部 14 组配置（实测总耗时约 34 秒，单次峰值内存约 191 MB）。
- 无外网内网环境可将 `MQSim` 与 `ns-3-ub` 源码拷贝至 `sim-repo/third_party/` 后离线运行；无 CMake 时脚本自动回退至轻量网络适配层（仍链接真实 4 盘 `MQSim`）。
