#!/usr/bin/env bash
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [ ! -f "third_party/MQSim/build/libmqsim.a" ]; then
  echo "[1/3] 未检测到 libmqsim.a，自动执行依赖拉取与编译..."
  bash scripts/fetch_deps.sh
fi

echo "[2/3] 编译 ai_storage_sim（链接真实 CMU-SAFARI/MQSim 静态库）..."
MQ="third_party/MQSim/src"
mkdir -p build results
CXX="${CXX:-clang++}"
$CXX -std=c++17 -O2 -Isrc -I$MQ -I$MQ/exec -I$MQ/host -I$MQ/nvm_chip \
  -I$MQ/nvm_chip/flash_memory -I$MQ/sim -I$MQ/ssd -I$MQ/utils \
  -c src/mqsim_bridge.cpp -o build/mqsim_bridge.o
$CXX -std=c++17 -O2 -Isrc -c src/main.cpp -o build/main.o
$CXX -std=c++17 -O2 build/main.o build/mqsim_bridge.o third_party/MQSim/build/libmqsim.a -o build/ai_storage_sim

echo "[3/3] 依次运行全部天梯榜配置并生成帕累托榜单..."
rm -f results/*.json
for cfg in configs/*.json; do
  name="$(basename "$cfg" .json)"
  echo "  -> running $name"
  ./build/ai_storage_sim "$cfg" "results/${name}.json" > /dev/null
done

python3 scripts/update_leaderboard.py results results/leaderboard.md
echo "完成：已更新 $ROOT/results/leaderboard.md"
