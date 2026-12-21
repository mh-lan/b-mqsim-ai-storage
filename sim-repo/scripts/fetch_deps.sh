#!/usr/bin/env bash
set -e

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
TP_DIR="$ROOT_DIR/third_party"
mkdir -p "$TP_DIR"

if [ ! -d "$TP_DIR/MQSim" ]; then
  git clone --depth 1 https://github.com/CMU-SAFARI/MQSim.git "$TP_DIR/MQSim"
fi

if [ ! -d "$TP_DIR/ns-3-ub" ]; then
  git clone --depth 1 https://gitcode.com/open-usim/ns-3-ub.git "$TP_DIR/ns-3-ub"
fi

# 应用最小 25 行步进补丁（若尚未应用）
cd "$TP_DIR/MQSim"
if ! grep -q "Step_until" src/sim/Engine.h; then
  git apply "$ROOT_DIR/patches/mqsim_step_engine.patch"
fi

make -j4
rm -f build/libmqsim.a
find build -name "*.o" ! -name "main.o" -exec ar rcs build/libmqsim.a {} +
echo "Ready: $TP_DIR/MQSim/build/libmqsim.a"
