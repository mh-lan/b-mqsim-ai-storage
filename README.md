# AI 存储存算网联合仿真与帕累托天梯榜（`ns-3-ub` + `MQSim`）

面向 AI 大模型训练与推理存储场景的**极简插件式联合仿真仓库与 5 维帕累托天梯榜**，单进程纳秒时钟同步结合：
- **网络协议底座**：[`open-usim/ns-3-ub`](https://gitcode.com/open-usim/ns-3-ub)（Release 2.1.0，真实 5 层 UB 协议栈、4 交换机 VOQ、CBFC 无损流控、TPG 多路径与 VL 优先级仲裁）
- **盘侧介质引擎**：[`CMU-SAFARI/MQSim`](https://github.com/CMU-SAFARI/MQSim)（真实 NVMe 多队列、32 通道隔离 4 盘池、256 并行面、FTL、优先级乱序与可抢占 GC）

---

## 一、项目核心意义：为什么建这个平台？

面对层出不穷的 AI 存储新技术（热内存池、压缩、多路径、近存计算、大模型记忆），研发团队常面临**“跨产线口径割裂、把牺牲功耗/成本/寿命的伪增益当突破、多技术叠加组合爆炸”**三大难题。

本平台为 AI 存储架构选型建立一套**统一、可复现的 5 维量化试金石（时延、吞吐、盘寿命、功耗、成本）**：
1. **真实双引擎单进程联跑**：零修改 `ns-3-ub` 协议栈与 `MQSim` 核心算法，单进程纳秒同步跑通 4 交换机 UB 逐包转发 + 4 盘 MQSim 闪存事件；普通笔记本 CPU 实测单次仅需 **2.28 s**、峰值内存 **191 MB**、**0 丢包**；
2. **对齐业界标准场景**：锚定 **Llama3-70B（TP=8）8-GPU 节点 ↔ 4×100G UB ↔ 4×3.84 TB 企业级 TLC SSD 池**，混合负载对齐 **Mooncake (FAST'25)** KV 前缀读（640 KiB/块）与 **MLPerf Storage v2.0** Llama3-70B 异步 Checkpoint 写（2 MiB/条带）；
3. **用 5 维帕累托天梯榜打破“单点盲区”**：实测已直接证实——单开 `Mooncake` 虽能把前台 KV P99 压低 91%，但未压缩 DRAM 热池将功耗与成本大幅推高；叠加 `CacheGen` 后，双融合方案在全部 5 个维度上严格支配单开 `Mooncake`；
4. **人机协同提效**：人类聚焦技术原理拆解（1 篇论文 = 1 份独立说明卡）与冲突裁决；繁重的组合消融与刷榜交由脚本/Agent 十秒内跑完。

> **团队交流 / 领导汇报直接打开离线评审页**：[spec/leadership_briefing.html](spec/leadership_briefing.html)（去繁就简、少数字重趋势的清爽工程评审风格，100% 离线单文件，含 **5 维交互雷达图**、全链路边界图及逐方法红框改动流程图）。

---

## 二、仓库结构（严格双目录：规范与汇报 + 可运行代码仓）

```text
b-mqsim-ai-storage/
├── README.md                                  # 项目总览、实测天梯榜与一键复现指引
├── spec/                                      # 【目录 1：细化执行规范、天梯榜规则与离线汇报页】
│   ├── leadership_briefing.html               # 离线汇报页（含 5 维交互雷达图与逐方法改动流程图）
│   ├── DESIGN_AND_LEADERBOARD.md              # 32G桌面机实测评估、5指标口径、天梯榜规则与30篇研究排序
│   └── ADD_NEW_TECH.md                        # 新论文/新技术接入规范（包级仿真 vs 公式估算折衷准则）
└── sim-repo/                                  # 【目录 2：精简可运行的联合仿真代码仓】
    ├── CMakeLists.txt                         # 构建真实 MQSim 静态库 + 宏隔离桥接层
    ├── patches/mqsim_step_engine.patch        # 对 MQSim Engine 的 25 行最小纳秒步进补丁
    ├── configs/
    │   ├── ub_topo_4rail/                     # 原生 ns-3-ub 4 交换机 4×100Gbps UB 拓扑与 TP 配置
    │   └── *.json                             # 4 组行业对齐天梯榜范例 JSON 配置
    ├── src/
    │   ├── types.h                            # Llama3-70B 8-GPU 负载生成器、配置与 5 维数据结构
    │   ├── mqsim_bridge.h / .cpp              # 4 盘通道隔离 MQSim 桥接层（隔离 #define Simulator 宏）
    │   ├── plugins.h                          # 标杆插件：CacheGen (SIGCOMM'24) + Mooncake (FAST'25)
    │   ├── metrics.h                          # 5 维指标（时延/吞吐/寿命/功耗/成本）统一记账
    │   ├── ub_net_adapter.h / main.cpp        # 无 CMake 环境时的轻量网络备选入口
    ├── ns3_ub_integration/ub-mqsim-example.cc # 真实 ns-3-ub + 4 盘 MQSim 单进程主仿真程序
    ├── papers/                                # 1 项技术 = 1 份详尽说明文档（论文/思想/改动/数值/对比）
    │   ├── 01_cachegen_sigcomm24.md
    │   ├── 02_mooncake_fast25.md
    │   └── 03_cachegen_plus_mooncake.md
    ├── results/leaderboard.md                 # 真实双引擎实测自动生成的 5 维帕累托天梯榜
    └── scripts/
        ├── fetch_deps.sh                      # 自动拉取 ns-3-ub & MQSim、打补丁并编译 libmqsim.a
        ├── run_all.sh                         # 一键联编真实 ns-3-ub + MQSim、全量跑榜并刷新天梯榜
        └── update_leaderboard.py              # 5 维帕累托非支配判定与榜单生成脚本
```

---

## 三、天梯榜实测范例（真实 `ns-3-ub` + 真实 4 盘 `MQSim`）

以下结果为 `bash sim-repo/scripts/run_all.sh` 在 **`real_ns3_ub + real_MQSim(4-SSD)`** 上实测输出（Llama3-70B 8-GPU 节点、640 笔混合突发请求、0 丢包，完整榜单见 [sim-repo/results/leaderboard.md](sim-repo/results/leaderboard.md)）：

| 方案名称 | 帕累托评级 | P99 时延 (ms) | 前台 KV P99 (ms) | 有效吞吐 (GB/s) | 盘寿命 (年) | 功耗 (W) | 成本指数 | UB 均延 (ms) | MQSim 闪存读/写页 | 说明 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| **baseline** | 基线锚点 | 207.74 (+0%) | 12.86 | 2.78 (+0%) | 2.65 (+0%) | 63.4 (+0%) | 100.0 (+0%) | 0.11 | 35,830 / 19,120 | [基线配置](sim-repo/configs/baseline.json) |
| **cachegen_sigcomm24** | 前沿折衷（省钱省电） | 65.85 (-68%) | 1.11 | 6.61 (+138%) | 9.45 (+257%) | 81.9 (+29%) | **31.5 (-69%)** | 0.03 | 13,713 / 8,156 | [论文说明](sim-repo/papers/01_cachegen_sigcomm24.md) |
| **mooncake_fast25** | 被支配（淘汰） | 133.02 (-36%) | 1.19 | 3.87 (+39%) | 3.76 (+42%) | 228.5 (+260%) | 155.0 (+55%) | 0.03 | 21,264 / 13,551 | [论文说明](sim-repo/papers/02_mooncake_fast25.md) |
| **cachegen_plus_mooncake** | 前沿折衷（综合最强） | **36.99 (-82%)** | **0.96** | **9.28 (+234%)** | **13.45 (+408%)** | 156.2 (+146%) | 51.2 (-49%) | **0.01** | **8,369 / 5,779** | [融合说明](sim-repo/papers/03_cachegen_plus_mooncake.md) |

---

## 四、一键复现（自动联合编译真实 `ns-3-ub` + `MQSim`）

```bash
git clone https://github.com/mh-lan/b-mqsim-ai-storage.git
cd b-mqsim-ai-storage/sim-repo
bash scripts/run_all.sh
```
- **有 `cmake`（推荐）**：`run_all.sh` 自动构建 `third_party/ns-3-ub`（仅编 `unified-bus` 最小模块，约 45 秒），直接将 `ns3_ub_integration/ub-mqsim-example.cc` 与 `libns3.44-unified-bus` + `libmqsim.a` 联合编译为单进程 `build/ub_mqsim_sim` 并完成 4 组方案跑榜；
- **无外网内网环境**：手动将 `MQSim` 与 `ns-3-ub` 源码放到 `sim-repo/third_party/` 下即可离线运行 `bash scripts/run_all.sh`；若目标机无 CMake，脚本会自动回退至轻量网络适配层（仍链接真实 4 盘 `MQSim`）。

### 核心文档快速入口
- 离线交互汇报演示页（含 5 维雷达图）：[spec/leadership_briefing.html](spec/leadership_briefing.html)
- 平台规范、32G 可行性实测与 30 篇相关研究排序：[spec/DESIGN_AND_LEADERBOARD.md](spec/DESIGN_AND_LEADERBOARD.md)
- 新论文/新技术接入规范：[spec/ADD_NEW_TECH.md](spec/ADD_NEW_TECH.md)
