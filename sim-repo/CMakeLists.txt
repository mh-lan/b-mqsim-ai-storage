cmake_minimum_required(VERSION 3.16)
project(ub_mqsim_ai_storage LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(MQSIM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/MQSim")

# 1. 编译真实 MQSim 为静态库（剥离 main.cpp，隔离 #define Simulator 宏）
file(GLOB_RECURSE MQSIM_SOURCES
    "${MQSIM_DIR}/src/exec/*.cpp"
    "${MQSIM_DIR}/src/host/*.cpp"
    "${MQSIM_DIR}/src/nvm_chip/*.cpp"
    "${MQSIM_DIR}/src/sim/*.cpp"
    "${MQSIM_DIR}/src/ssd/*.cpp"
    "${MQSIM_DIR}/src/utils/*.cpp"
)
add_library(mqsim_core STATIC ${MQSIM_SOURCES})
target_include_directories(mqsim_core PUBLIC
    "${MQSIM_DIR}/src"
    "${MQSIM_DIR}/src/exec"
    "${MQSIM_DIR}/src/host"
    "${MQSIM_DIR}/src/nvm_chip"
    "${MQSIM_DIR}/src/nvm_chip/flash_memory"
    "${MQSIM_DIR}/src/sim"
    "${MQSIM_DIR}/src/ssd"
    "${MQSIM_DIR}/src/utils"
)

# 2. 独立桥接编译单元（唯一引用 MQSim 头文件处，对外暴露无宏冲突接口 mqsim_bridge.h）
add_library(mqsim_bridge STATIC src/mqsim_bridge.cpp)
target_include_directories(mqsim_bridge PUBLIC src)
target_link_libraries(mqsim_bridge PUBLIC mqsim_core)

# 3. 独立可执行程序（真实 MQSim + 轻量 UB 网络适配，无需编译完整 ns-3 即可本地快速验证）
add_executable(ai_storage_sim src/main.cpp)
target_link_libraries(ai_storage_sim PRIVATE mqsim_bridge)

# 说明：与真实 open-usim/ns-3-ub 全量联编时，参见 ns3_ub_integration/ub-mqsim-example.cc，
# 将 mqsim_bridge 与 mqsim_core 两个静态库链接进 ns-3-ub/scratch/ 即可。
