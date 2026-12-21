#pragma once
#include <cstdint>
#include <string>

enum class OpType { READ, WRITE };

// 贯穿 计算 -> 网络(UB) -> 盘(MQSim) 的最简请求结构
struct Request {
    uint64_t id = 0;
    OpType   op = OpType::READ;
    int      priority = 1;        // 0=高优前台读(救GPU), 1=普通前台, 2=低优后台/Checkpoint写
    uint64_t orig_bytes = 0;      // 原始逻辑大小 (Byte)
    uint64_t payload_bytes = 0;   // 经压缩/近存改写后的实际传输与落盘大小 (Byte)
    double   arrive_us = 0.0;     // 发起时刻 (us)
    double   compute_mask_us = 0; // 计算掩盖窗口 (us)，超过即 GPU 空转

    // 各段仿真耗时统计 (us)
    double   codec_us = 0.0;
    double   net_us = 0.0;
    double   disk_us = 0.0;
    double   total_us = 0.0;
};

// 一次仿真的核心配置参数（全部保持直观工程口径）
struct SimConfig {
    std::string name = "baseline";
    int    num_requests = 2000;
    int    num_ub_paths = 4;          // UB 多路径数量
    double ub_link_gbps = 12.5;       // 单路 UB 有效带宽 (GB/s, 对应 100Gbps)
    double ub_rtt_us = 10.0;          // UB 基础往返时延 (us)

    // 盘侧 (MQSim 缩容配置，确保 32GB 桌面机内存可控)
    int    num_disks = 4;
    double disk_sim_cap_gb = 32.0;    // 单盘仿真缩容容量 (16~64GB)
    double disk_initial_occ = 0.80;   // 预填充比例 (直接进入稳态 GC)
    double disk_read_gbps = 6.0;      // 单盘读带宽 (GB/s)
    double disk_write_gbps = 3.2;     // 单盘写带宽 (GB/s)
    double disk_pe_cycles = 3000.0;   // TLC 擦写寿命

    // 可选调度与技术开关
    bool   enable_multipath = false;  // 多路径切片轮询（关=单路径静态哈希）
    uint64_t chunk_bytes = 65536;     // 切片大小 (64KB)
    bool   enable_priority = false;   // 高低优先级队列（关=FIFO）
    bool   enable_stagger_gc = false; // 跨盘错峰 GC（关=被动随机 GC 阻塞）
    bool   enable_slc_bypass = false; // 后台顺序大块写旁路 SLC，降低写放大

    bool   enable_compression = false;
    double compress_ratio = 0.45;         // 压缩比 (压缩后/压缩前)
    double codec_gbps = 4.0;              // 编解码吞吐 (CPU软压=4, 硬件卸载=80)
    double codec_pj_per_byte = 1200.0;    // 编解码能耗 (CPU软压=1200, 硬件卸载=80)
    double codec_hw_cost_add = 0.0;       // 硬件加速卡折算成本增量 (相对基线百分比)
};

// 天梯榜输出的 5 个核心指标
struct Metrics5D {
    double latency_mean_ms = 0.0;
    double latency_p99_ms = 0.0;
    double gpu_stall_pct = 0.0;
    double throughput_gbps = 0.0;
    double endurance_years = 0.0;
    double power_watts = 0.0;
    double cost_index = 100.0;
    std::string bottleneck = "disk";
};
