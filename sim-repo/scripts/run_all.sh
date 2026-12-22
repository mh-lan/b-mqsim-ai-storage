#!/usr/bin/env bash
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

export PATH="$HOME/.local/bin:$PATH"

if [ ! -f "third_party/MQSim/build/libmqsim.a" ]; then
  echo "[1/3] 未检测到 libmqsim.a，自动执行依赖拉取与编译..."
  bash scripts/fetch_deps.sh
fi

MQ="third_party/MQSim/src"
NS3="third_party/ns-3-ub"
mkdir -p build results
CXX="${CXX:-clang++}"

# 始终先编译真实 MQSim 桥接对象（隔离 #define Simulator 宏）
$CXX -std=c++17 -O2 -Isrc -I$MQ -I$MQ/exec -I$MQ/host -I$MQ/nvm_chip \
  -I$MQ/nvm_chip/flash_memory -I$MQ/sim -I$MQ/ssd -I$MQ/utils \
  -c src/mqsim_bridge.cpp -o build/mqsim_bridge.o

# 检测真实 open-usim/ns-3-ub 动态库（macOS .dylib / Linux .so）；若尚未编译但装有 cmake，则自动构建 unified-bus
NS3_LIB_DIR="$NS3/build/lib"
NS3_INC_DIR="$NS3/build/include"
if [ -d "$NS3" ] && [ ! -d "$NS3_LIB_DIR" ] && command -v cmake >/dev/null 2>&1; then
  echo "[1.5/3] 检测到 cmake，正在自动构建真实 open-usim/ns-3-ub (unified-bus)..."
  (cd "$NS3" && python3 ./ns3 configure --enable-modules=unified-bus --disable-werror -d release && python3 ./ns3 build -j "$(sysctl -n hw.ncpu 2>/dev/null || nproc || echo 4)" ub-quick-example)
fi

RUNNER=""
if [ -d "$NS3_LIB_DIR" ] && (ls "$NS3_LIB_DIR"/libns3.*-unified-bus.* >/dev/null 2>&1); then
  echo "[2/3] 编译 ub_mqsim_sim（单进程联合链接真实 open-usim/ns-3-ub + 真实 4-SSD MQSim）..."
  $CXX -std=c++20 -O2 -Isrc -I"$NS3_INC_DIR" \
    -c ns3_ub_integration/ub-mqsim-example.cc -o build/ub_mqsim_example.o
  $CXX -std=c++20 -O2 build/ub_mqsim_example.o build/mqsim_bridge.o \
    third_party/MQSim/build/libmqsim.a \
    -L"$NS3_LIB_DIR" -Wl,-rpath,"$ROOT/$NS3_LIB_DIR" \
    -lns3.44-unified-bus -lns3.44-applications -lns3.44-internet \
    -lns3.44-point-to-point -lns3.44-config-store -lns3.44-network -lns3.44-core \
    -o build/ub_mqsim_sim
  RUNNER="./build/ub_mqsim_sim"
else
  echo "[2/3] 未检测到已编译的 ns-3-ub，回退编译轻量队列版 ai_storage_sim（仍链接真实 4-SSD MQSim）..."
  $CXX -std=c++17 -O2 -Isrc -c src/main.cpp -o build/main.o
  $CXX -std=c++17 -O2 build/main.o build/mqsim_bridge.o third_party/MQSim/build/libmqsim.a -o build/ai_storage_sim
  RUNNER="./build/ai_storage_sim"
fi

echo "[3/3] 依次运行全部 32 组配置（DeepSeek-V4.1 8-GPU + 4×100G UB + 真实缓存仿真 + 4×3.84TB SSD）..."
rm -f results/*.json
for cfg in configs/*.json; do
  name="$(basename "$cfg" .json)"
  echo "  -> running $name ($RUNNER)"
  "$RUNNER" "$cfg" "results/${name}.json" > /dev/null
done

python3 scripts/update_leaderboard.py results results/leaderboard.md
echo "完成：已更新 $ROOT/results/leaderboard.md"
