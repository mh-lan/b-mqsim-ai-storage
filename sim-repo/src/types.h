#pragma once
#include <cstdint>
#include <string>

enum class OpType { READ, WRITE };

// 贯穿 计算 -> 插件 -> 网络(UB) -> 盘(MQSim) 的最简请求结构
struct Request {
    uint64_t id = 0;
    OpType   op = OpType::READ;
    int      priority = 1;        // 0=高优前台读(KV/Tensor), 2=低优后台写(Checkpoint/落盘)
    uint64_t orig_bytes = 0;      // 原始逻辑大小 (Byte)
    uint64_t payload_bytes = 0;   // 经压缩改写后的实际网络传输与落盘大小 (Byte)
    double   arrive_us = 0.0;     // 发起时刻 (us)
    double   compute_mask_us = 0; // 计算掩盖窗口 (us)，超过即 GPU 空转
    bool     hit_dram_pool = false; // 是否命中上层 DRAM/UB 内存池（旁路 SSD）

    // 各段实测耗时统计 (us)
    double   codec_us = 0.0;
    double   net_us = 0.0;
    double   disk_us = 0.0;
    double   total_us = 0.0;
};

// 一次仿真的核心配置参数（全部保持直观工程口径）
struct SimConfig {
    std::string name = "baseline";
    std::string paper_ref = "";       // 关联 papers/ 说明文档路径
    int    num_requests = 2000;
    double arrival_step_us = 180.0;   // 请求到达间隔 (us)
    int    num_ub_paths = 4;          // UB 多路径数量
    double ub_link_gbps = 12.5;       // 单路 UB 有效带宽 (GB/s, 对应 100Gbps)
    double ub_rtt_us = 10.0;          // UB 基础往返时延 (us)

    // 盘侧 (真实 MQSim 缩容配置，32GB 桌面机峰值内存 ~145MB)
    double disk_pe_cycles = 3000.0;   // TLC 擦写寿命

    // 多路径、切片、优先级与 GC 开关（Mooncake Transfer Engine / 通用调度）
    bool     enable_multipath = false;
    uint64_t chunk_bytes = 65536;     // 切片粒度（Mooncake 论文使用 16384 = 16KB）
    bool     enable_priority = false;
    bool     enable_preempt_gc = false;

    // 工作一：CacheGen (SIGCOMM'24) 分布感知压缩 + 网络拥塞自适应切档
    bool   enable_cachegen = false;
    double cachegen_ratio = 0.28;           // 标准档压缩比 (~3.57x)
    double cachegen_high_ratio = 0.22;      // 拥塞时高压缩档 (~4.55x)
    double cachegen_gbps = 60.0;            // GPU 并行编解码吞吐 (GB/s)
    double cachegen_high_gbps = 35.0;       // 高压缩档编解码吞吐 (GB/s)
    double cachegen_pj_per_byte = 90.0;     // GPU 算术编码能耗 (pJ/Byte)
    double cachegen_congestion_us = 120.0;  // 触发高压缩档的网络排队阈值 (us)
    double cachegen_hw_cost_add = 5.0;      // 轻量算力占用折算成本指数

    // 工作二：Mooncake (FAST'25) KVCache 多级内存池（DRAM/UB 命中旁路 SSD）
    bool   enable_mooncake_pool = false;
    double dram_hit_ratio = 0.55;           // 热前缀命中 DRAM/UB 内存池比例
    double dram_access_us = 2.0;            // DRAM/UB 内存池读取耗时 (us)
    double dram_static_power_w = 38.0;      // DRAM 内存池静态刷新功耗增量 (W)
    double dram_cost_add = 42.0;            // DRAM 内存池介质成本增量（未压缩基准）
};

// 天梯榜输出的 5 个核心指标 + 真实 MQSim 底层统计
struct Metrics5D {
    double latency_mean_ms = 0.0;
    double latency_p99_ms = 0.0;
    double gpu_stall_pct = 0.0;
    double throughput_gbps = 0.0;
    double endurance_years = 0.0;
    double power_watts = 0.0;
    double cost_index = 100.0;
    std::string bottleneck = "mqsim_disk";
};
