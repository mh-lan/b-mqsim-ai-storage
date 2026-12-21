# AI 存储存算网联合仿真与帕累托天梯榜（`ns-3-ub` + `MQSim`）

本仓库由**两个独立顶层目录**构成，保持最小必要文件数，去除了所有非必要术语与冗余封装：

```text
ub-mqsim-ai-storage/
├── spec/                           # 【规范与天梯榜规则】细化执行规范、可行性评估与技术接入指南
│   ├── DESIGN_AND_LEADERBOARD.md   # 核心流程、5指标定义、32G桌面机实测评估、帕累托天梯榜规则、相关研究清单
│   └── ADD_NEW_TECH.md             # 新论文/新技术接入规范（什么进包级仿真，什么走公式估算）
└── sim-repo/                       # 【可运行初始化代码仓】结合 open-usim/ns-3-ub 与 CMU-SAFARI/MQSim
    ├── CMakeLists.txt              # CMake 构建（编译真实 MQSim 静态库 + 隔离桥接层 + 仿真入口）
    ├── patches/
    │   └── mqsim_step_engine.patch # 对 MQSim Engine.h/cpp 的 25 行最小步进补丁
    ├── src/
    │   ├── types.h                 # 请求、配置与 5 维指标数据结构
    │   ├── mqsim_bridge.h/.cpp     # 真实 MQSim 桥接层（隔离 #define Simulator 宏冲突）
    │   ├── ub_net_adapter.h        # 无 CMake 环境下的轻量 UB 多路径适配层
    │   ├── plugins.h               # 最小示例插件（压缩）
    │   ├── metrics.h               # 5 维指标（时延/吞吐/寿命/功耗/成本）计算
    │   └── main.cpp                # 独立可运行主程序（直接链接真实 libmqsim.a）
    ├── ns3_ub_integration/
    │   └── ub-mqsim-example.cc     # 基于真实 UbApp / RuntimeTask / WqeTaskCompletesNotify 的 ns-3-ub 联合入口
    ├── configs/                    # 基线、CPU软压、硬件卸载压缩、多路径优先级示例配置
    ├── papers/
    │   └── adaptive_compression.md # 示范：1 项新技术对应 1 个清晰文件
    └── scripts/
        ├── fetch_deps.sh           # 一键拉取 ns-3-ub 与 MQSim、打补丁并构建 libmqsim.a
        └── update_leaderboard.py   # 读取仿真 JSON，自动计算 5 维帕累托前沿并生成天梯榜
```

## 快速运行（无需 CMake，直接链接真实 MQSim 跑通闭环）

```bash
cd sim-repo
# 1. 拉取依赖并生成真实 libmqsim.a（如 third_party 已存在可跳过克隆）
bash scripts/fetch_deps.sh

# 2. 编译并跑 4 组示例配置
MQ="third_party/MQSim/src"
clang++ -std=c++17 -O2 -Isrc -I$MQ -I$MQ/exec -I$MQ/host -I$MQ/nvm_chip \
  -I$MQ/nvm_chip/flash_memory -I$MQ/sim -I$MQ/ssd -I$MQ/utils \
  -c src/mqsim_bridge.cpp -o /tmp/mqsim_bridge.o
clang++ -std=c++17 -O2 -Isrc -c src/main.cpp -o /tmp/main.o
clang++ -std=c++17 -O2 /tmp/main.o /tmp/mqsim_bridge.o third_party/MQSim/build/libmqsim.a -o ai_storage_sim

mkdir -p results
./ai_storage_sim configs/baseline.json results/baseline.json
./ai_storage_sim configs/compression_cpu.json results/compression_cpu.json
./ai_storage_sim configs/compression_hw.json results/compression_hw.json
./ai_storage_sim configs/multipath_prio_gc.json results/multipath_prio_gc.json

# 3. 生成 5 维帕累托天梯榜
python3 scripts/update_leaderboard.py results results/leaderboard.md
```

## 与完整 `open-usim/ns-3-ub` 联合编译（需要 CMake >= 3.16）

在内网 Linux/开发机上，将 `sim-repo/ns3_ub_integration/ub-mqsim-example.cc` 放入 `third_party/ns-3-ub/scratch/`，并在其 `CMakeLists.txt` 中链接 `mqsim_bridge` 与 `libmqsim.a`，即可用 `./ns3 configure && ./ns3 build` 编译出单进程 `ns-3-ub + MQSim` 联合可执行文件。
