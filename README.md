# AI 存储存算网联合仿真与帕累托天梯榜（`ns-3-ub` + `MQSim`）

面向 AI 大模型训练与推理存储场景的**极简插件式联合仿真初始化仓库与 5 维帕累托天梯榜**，结合：
- **网络协议底座**：[`open-usim/ns-3-ub`](https://gitcode.com/open-usim/ns-3-ub)（UnifiedBus 5 层协议栈、多路径与包喷洒）
- **盘侧介质引擎**：[`CMU-SAFARI/MQSim`](https://github.com/CMU-SAFARI/MQSim)（真实 NVMe 多队列、通道并行、FTL、优先级乱序与 GC）

---

## 一、项目核心意义：为什么建这个平台？

面对层出不穷的 AI 存储新技术（新介质、压缩、多路径、近存计算、大模型记忆），研发团队常面临**“跨产线口径割裂、把牺牲功耗/成本/寿命的伪增益当突破、多技术叠加组合爆炸”**三大难题。

本平台的本质价值在于为 AI 存储架构选型建立一套**统一、可复现的 5 维量化试金石（时延、吞吐、盘寿命、功耗、成本）**：
1. **用真实底层仿真说话**：直接链接真实 `CMU-SAFARI/MQSim` 与 `open-usim/ns-3-ub`（均零修改底层算法源码），实测单轮 2000 笔混合请求仅耗时 **0.17 s**、峰值内存 **145 MB**，在普通桌面 CPU + 32 GB 内存机器上即可流畅跑榜；
2. **用 5 维帕累托天梯榜打破“单点盲区”**：以已入榜的两篇顶会工作实测为例——单开 `Mooncake`（FAST'25）虽把 P99 降了 76%，但功耗飙升 +191%、成本大涨 +42%；单开 `CacheGen`（SIGCOMM'24）成本大降 67%，但时延降幅有限；当两者在乐高框架下叠加为 `CacheGen + Mooncake` 时，天梯榜立即定量证明**双融合方案在全部 5 个维度上严格碾压单开 Mooncake**（P99 再降 54%、成本直降 66%、功耗反降 24%）；
3. **人机协同提效**：人类聚焦技术原理拆解（1 篇论文 = 1 份独立说明卡）与冲突裁决；繁重的组合实验、消融对比与刷新榜单交由自动化脚本/Agent 几秒钟跑完。

> **团队交流 / 领导汇报直接打开离线评审页**：[spec/leadership_briefing.html](spec/leadership_briefing.html)（工程评审白皮书风格、100% 单文件离线可用，内含全链路架构图、代码归属与仿真/公式边界标注、Baseline 参数图及 CacheGen / Mooncake / 双融合逐方案改动流程图）。

### 关于 `MQSim` 与 `ns-3-ub` 的接入边界说明
- 为保持仓库轻量化，`.gitignore` 排除了约 150 MB 的第三方源码目录 `sim-repo/third_party/`，由 `sim-repo/scripts/fetch_deps.sh` 自动拉取（无外网环境可手动将 `MQSim` 与 `ns-3-ub` 拷贝至 `sim-repo/third_party/`）；
- **盘侧 `MQSim` 已 100% 真实编译并链接实跑**：`run_all.sh` 直接链接真实 `libmqsim.a`（仅对 `Engine.h/.cpp` 打 25 行步进补丁，FTL/TSU/NAND 零改动），下表闪存读写页数为真实 MQSim 产出；
- **网络侧 `ns-3-ub` 已基于真实 `UbApp` API 写好单进程联编入口**（`ns3_ub_integration/ub-mqsim-example.cc`）：在带 CMake 的环境与 `ns-3-ub` 联编即启用真实 5 层 UB 包级协议；在无 CMake 环境直接运行 `run_all.sh` 时，网络侧暂由轻量多路径适配层 `src/ub_net_adapter.h` 替跑，便于快速验证盘侧与插件逻辑。

---

## 二、仓库结构（严格双目录：规范与汇报 + 可运行代码仓）

```text
b-mqsim-ai-storage/
├── README.md                                  # 项目总览、核心意义、实测天梯榜与一键复现指引
├── spec/                                      # 【目录 1：细化执行规范、天梯榜规则与离线汇报页】
│   ├── leadership_briefing.html               # 离线自包含交互式汇报页（同步最新真实 MQSim 跑榜结果）
│   ├── DESIGN_AND_LEADERBOARD.md              # 32G桌面机实测评估、5指标口径、天梯榜规则与30篇研究排序
│   └── ADD_NEW_TECH.md                        # 新论文/新技术接入规范（包级仿真 vs 公式估算折衷准则）
└── sim-repo/                                  # 【目录 2：精简可运行的初始化仿真代码仓】
    ├── CMakeLists.txt                         # 编译真实 MQSim 静态库 + 宏隔离桥接层
    ├── patches/mqsim_step_engine.patch        # 对 MQSim Engine 的 25 行最小纳秒步进补丁
    ├── src/
    │   ├── types.h                            # 请求、配置与 5 维指标数据结构
    │   ├── mqsim_bridge.h / .cpp              # 真实 MQSim 桥接层（隔离 #define Simulator 宏冲突）
    │   ├── ub_net_adapter.h                   # 无 CMake 环境下的轻量 UB 多路径适配层
    │   ├── plugins.h                          # 标杆插件：CacheGen (SIGCOMM'24) + Mooncake (FAST'25)
    │   ├── metrics.h                          # 5 维指标（时延/吞吐/寿命/功耗/成本）统一记账
    │   └── main.cpp                           # 独立可运行主程序（直接链接真实 libmqsim.a）
    ├── ns3_ub_integration/ub-mqsim-example.cc # 基于真实 UbApp / RuntimeTask 的 ns-3-ub 单进程联合入口
    ├── configs/                               # 4 组天梯榜范例 JSON 配置
    ├── papers/                                # 1 项技术 = 1 份详尽说明文档（论文/思想/改动/数值/对比）
    │   ├── 01_cachegen_sigcomm24.md
    │   ├── 02_mooncake_fast25.md
    │   └── 03_cachegen_plus_mooncake.md
    ├── results/leaderboard.md                 # 实测自动生成的 5 维帕累托天梯榜
    └── scripts/
        ├── fetch_deps.sh                      # 自动拉取 ns-3-ub & MQSim、打补丁并编译 libmqsim.a
        ├── run_all.sh                         # 一键编译、跑完所有配置并刷新天梯榜
        └── update_leaderboard.py              # 5 维帕累托非支配判定与榜单生成脚本
```

---

## 三、天梯榜实测范例（真实 `MQSim` 驱动，一键可复现）

以下结果为 `bash sim-repo/scripts/run_all.sh` 在真实 `CMU-SAFARI/MQSim`（8 通道×4 片×2 Die×2 Plane = 128 并行面 TLC 盘）+ UB 100 Gbps 混合 AI 负载（2000 笔请求：75% 前台 512 KB 读 + 25% 后台 1 MB 写）上的**真实跑榜快照**（完整榜单见 [sim-repo/results/leaderboard.md](sim-repo/results/leaderboard.md)）：

| 方案名称 | 帕累托评级 | P99 时延 (ms) | 均值时延 (ms) | 有效吞吐 (GB/s) | 盘寿命 (年) | 功耗 (W) | 成本指数 | MQSim 实测闪存读/写页 | 技术说明 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| **baseline** | 基线锚点 | 565.31 (+0%) | 95.66 | 1.40 (+0%) | 1.82 (+0%) | 26.2 (+0%) | 100.0 (+0%) | 96,000 / 34,143 | [基线配置](sim-repo/configs/baseline.json) |
| **cachegen_sigcomm24** | 前沿折衷（低功耗/低成本） | 375.67 (-34%) | 54.33 | 1.76 (+26%) | 6.48 (+256%) | 32.2 (+23%) | **33.0 (-67%)** | 27,000 / 18,000 | [论文与改动说明](sim-repo/papers/01_cachegen_sigcomm24.md) |
| **mooncake_fast25** | 被支配（淘汰） | 135.55 (-76%) | 13.34 | 2.64 (+89%) | 3.03 (+66%) | 76.3 (+191%) | 142.0 (+42%) | 43,264 / 19,232 | [论文与改动说明](sim-repo/papers/02_mooncake_fast25.md) |
| **cachegen_plus_mooncake** | 前沿折衷（全能极致性能） | **61.75 (-89%)** | **4.47** | **3.10 (+121%)** | **10.80 (+493%)** | 57.7 (+120%) | 47.7 (-52%) | **12,168 / 10,800** | [双技术融合说明](sim-repo/papers/03_cachegen_plus_mooncake.md) |

---

## 四、快速上手与内网联编

### 1. 一键复现天梯榜（无需 CMake，只需 `clang++`/`g++` 和 `python3`）
```bash
git clone https://github.com/mh-lan/b-mqsim-ai-storage.git
cd b-mqsim-ai-storage/sim-repo
bash scripts/run_all.sh
```
> 若拉取至无外网的内网环境，只需将 `MQSim` 与 `ns-3-ub` 源码拷贝至 `sim-repo/third_party/` 下后直接运行 `bash scripts/run_all.sh`。

### 2. 对接完整 `open-usim/ns-3-ub` 编译（需要 CMake >= 3.16）
1. 运行 `bash sim-repo/scripts/fetch_deps.sh` 生成 `third_party/MQSim/build/libmqsim.a`；
2. 将 `sim-repo/ns3_ub_integration/ub-mqsim-example.cc` 放入 `third_party/ns-3-ub/scratch/` 并在其 `CMakeLists.txt` 中链接 `mqsim_bridge` 与 `libmqsim.a`；
3. 在 `third_party/ns-3-ub/` 执行 `./ns3 configure && ./ns3 build` 即可运行单进程 `ns-3-ub + MQSim` 全包级联合仿真。

### 3. 核心文档快速入口
- 离线交互汇报演示页：[spec/leadership_briefing.html](spec/leadership_briefing.html)
- 平台规范、32G 可行性实测与 30 篇相关研究排序：[spec/DESIGN_AND_LEADERBOARD.md](spec/DESIGN_AND_LEADERBOARD.md)
- 新论文/新技术接入规范：[spec/ADD_NEW_TECH.md](spec/ADD_NEW_TECH.md)
