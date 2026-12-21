#pragma once
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

enum class OpType { READ, WRITE };

// 贯穿 计算(8-GPU Llama3-70B) -> 插件 -> 网络(真实 ns-3-ub) -> 盘(真实 4-SSD MQSim) 的请求结构
struct Request {
    uint64_t id = 0;
    OpType   op = OpType::READ;
    int      priority = 0;          // 0=前台 KV-Cache 读, 2=后台 Checkpoint 写 / 冷校验读
    uint32_t ssd_id = 0;            // 路由到的逻辑 NVMe SSD 编号 (0..num_ssds-1)
    uint64_t orig_bytes = 0;        // 原始逻辑大小 (Byte)
    uint64_t wire_bytes = 0;        // 经过端侧插件改写后的 UB 网络传输字节数 (Byte)
    uint64_t disk_bytes = 0;        // 经过近存/盘内插件改写后的 SSD 实际读写字节数 (Byte)
    uint64_t payload_bytes = 0;     // 兼容字段（等于 wire_bytes）
    double   arrive_us = 0.0;       // 发起时刻 (us)
    double   compute_mask_us = 0.0; // GPU 计算掩盖窗口 (us)，超过即产生 GPU 等数据空转
    bool     hit_dram_pool = false; // 是否命中上层 DRAM/UB 内存层（旁路 SSD）
    bool     coalesced_skip = false;// 是否被写合并/去重直接吸收

    // 各段实测耗时统计 (us)
    double   codec_us = 0.0;
    double   net_us = 0.0;
    double   disk_us = 0.0;
    double   total_us = 0.0;
};

// 行业对齐基准配置：Llama3-70B (TP=8) 8-GPU 节点 + 4×100G UB + 4×3.84TB TLC NVMe SSD 池
struct SimConfig {
    std::string name = "baseline";
    std::string paper_ref = "";
    std::string category = "baseline";
    std::string scenario = "Llama3-70B_8GPU_4SSD_4x100G_UB";
    std::string ub_topo_dir = "configs/ub_topo_4rail";

    // 负载参数（对齐 Mooncake FAST'25 KV 读 + MLPerf Storage v2.0 Llama3-70B Checkpoint）
    int      num_requests = 640;        // 80 轮 TP=8 突发 × 8 GPU
    int      gpu_count = 8;             // 8×H100 / 910B 级单节点
    double   burst_interval_us = 480.0; // 每轮 8-GPU 同步突发间隔 (us)
    double   arrival_step_us = 15.0;    // 同轮突发内跨 GPU 错峰间隔 (us)
    uint64_t kv_read_bytes = 655360;    // 640 KiB = Llama3-70B TP=8 单卡 16-token KV 块
    uint64_t ckpt_write_bytes = 2097152;// 2 MiB = MLPerf Storage v2.0 Checkpoint 条带
    double   compute_mask_us = 2500.0;  // 2.5 ms 前台 Prefill 计算掩盖窗

    // UB 网络配置（对应 ub_topo_4rail 真实 4 交换机 4×100Gbps 拓扑）
    int    num_ub_paths = 4;
    double ub_link_gbps = 12.5;         // 单路 100 Gbps = 12.5 GB/s
    double ub_rtt_us = 2.0;             // 仅轻量替跑入口使用

    // 盘侧配置（真实 MQSim 通道隔离 4 盘池：4 × 8 通道 = 32 通道 / 256 面）
    int    num_ssds = 4;                // 4 块 3.84 TB 企业级 TLC NVMe SSD（总 15.36 TB）
    double ssd_real_tb = 3.84;
    double disk_pe_cycles = 3000.0;

    // 通用网络与盘侧调度开关（直接映射到 ns-3-ub 与 MQSim 原生参数）
    bool     enable_multipath = false;  // ns-3-ub: EnableMultiPath + PER_PACKET_ALL_PATHS
    uint64_t chunk_bytes = 65536;
    bool     enable_priority = false;   // ns-3-ub: VL1 vs VL7 严格仲裁 + MQSim: URGENT vs HIGH
    bool     enable_preempt_gc = false; // MQSim: Preemptible_GC_Enabled

    // 方法 1：CacheGen (SIGCOMM'24) 分布感知压缩 + UB 队列感知切档
    bool   enable_cachegen = false;
    double cachegen_ratio = 0.28;
    double cachegen_high_ratio = 0.22;
    double cachegen_gbps = 120.0;
    double cachegen_high_gbps = 70.0;
    double cachegen_pj_per_byte = 90.0;
    double cachegen_congestion_us = 80.0;
    double cachegen_hw_cost_add = 4.0;

    // 方法 2 & 4：Mooncake (FAST'25) / Colloid (SOSP'24) 内存池分层
    bool   enable_mooncake_pool = false;
    bool   enable_colloid_adaptive = false; // Colloid 延迟感知分层准入
    double dram_hit_ratio = 0.55;
    double dram_write_absorb_ratio = 0.30;
    double dram_access_us = 2.0;
    double dram_static_power_w = 140.0;
    double dram_cost_add = 55.0;

    // 方法 3：RackBlox (SOSP'23) 网盘协同动态最闲选盘
    bool   enable_least_busy_ssd = false;

    // 方法 5：IODA (SOSP'21) 盘繁忙感知跨副本读快切
    bool   enable_replica_failover = false;
    double parity_cost_mult = 1.0;          // IODA 4+1 校验冗余开销 (=1.25)

    // 方法 6：AITURBO (FAST'26) 语义分组写合并
    bool   enable_grouped_io = false;
    double grouped_write_reduce = 0.25;     // 异步 Checkpoint 写合并消除 25% 冗余写

    // 方法 7：DeepSeek 3FS (CRAQ) 多副本全盘均衡读 + 链式多副本写
    int    replica_count = 1;               // 2 表示双副本写 + 读选最闲副本

    // 方法 8：ZNS SSD (ATC'21) 分区顺序追加写消除 FTL GC 写放大
    bool   enable_zns = false;

    // 方法 9：ReFlex (ASPLOS'17) 远端闪存后台写令牌限速（保护前台读 SLO）
    double write_pacing_us = 0.0;

    // 方法 10：HA-CSD + DietGPU 盘内硬件压缩卸载（低功耗 ASIC）
    bool   enable_csd_compress = false;
    double csd_wire_ratio = 0.65;           // DietGPU 轻量无损压缩网络占比
    double csd_disk_ratio = 0.38;           // CSD 盘内 ASIC 硬件压缩落盘占比
    double csd_gbps = 32.0;                 // 4 盘 CSD 聚合硬件压缩吞吐 (GB/s)
    double csd_pj_per_byte = 18.0;          // 专用 ASIC 极低能耗 (pJ/B)
    double csd_static_power_w = 8.0;        // 4 盘 CSD 压缩核静态功耗增量 (W)
    double csd_cost_add = 8.0;              // 4 盘 CSD 硬件 BOM 增量
};

struct Metrics5D {
    double latency_mean_ms = 0.0;
    double latency_p99_ms = 0.0;
    double fg_kv_p99_ms = 0.0;
    double mean_net_ms = 0.0;
    double mean_disk_ms = 0.0;
    double gpu_stall_pct = 0.0;
    double throughput_gbps = 0.0;
    double endurance_years = 0.0;
    double power_watts = 0.0;
    double cost_index = 100.0;
    std::string bottleneck = "mqsim_disk";
};

inline bool parse_sim_config(const std::string& path, SimConfig& cfg) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = line.substr(0, colon);
        std::string v = line.substr(colon + 1);
        auto trim = [](std::string s) {
            std::string out;
            for (char c : s) {
                if (c != ' ' && c != '\t' && c != '"' && c != ',' && c != '\r') out += c;
            }
            return out;
        };
        k = trim(k);
        v = trim(v);
        if (k == "name") cfg.name = v;
        else if (k == "paper_ref") cfg.paper_ref = v;
        else if (k == "category") cfg.category = v;
        else if (k == "scenario") cfg.scenario = v;
        else if (k == "ub_topo_dir") cfg.ub_topo_dir = v;
        else if (k == "num_requests") cfg.num_requests = std::stoi(v);
        else if (k == "gpu_count") cfg.gpu_count = std::stoi(v);
        else if (k == "burst_interval_us") cfg.burst_interval_us = std::stod(v);
        else if (k == "arrival_step_us") cfg.arrival_step_us = std::stod(v);
        else if (k == "kv_read_bytes") cfg.kv_read_bytes = std::stoull(v);
        else if (k == "ckpt_write_bytes") cfg.ckpt_write_bytes = std::stoull(v);
        else if (k == "compute_mask_us") cfg.compute_mask_us = std::stod(v);
        else if (k == "num_ub_paths") cfg.num_ub_paths = std::stoi(v);
        else if (k == "num_ssds") cfg.num_ssds = std::stoi(v);
        else if (k == "enable_multipath") cfg.enable_multipath = (v == "true");
        else if (k == "chunk_bytes") cfg.chunk_bytes = std::stoull(v);
        else if (k == "enable_priority") cfg.enable_priority = (v == "true");
        else if (k == "enable_preempt_gc") cfg.enable_preempt_gc = (v == "true");
        else if (k == "enable_cachegen") cfg.enable_cachegen = (v == "true");
        else if (k == "cachegen_ratio") cfg.cachegen_ratio = std::stod(v);
        else if (k == "cachegen_high_ratio") cfg.cachegen_high_ratio = std::stod(v);
        else if (k == "cachegen_gbps") cfg.cachegen_gbps = std::stod(v);
        else if (k == "cachegen_high_gbps") cfg.cachegen_high_gbps = std::stod(v);
        else if (k == "cachegen_pj_per_byte") cfg.cachegen_pj_per_byte = std::stod(v);
        else if (k == "cachegen_congestion_us") cfg.cachegen_congestion_us = std::stod(v);
        else if (k == "cachegen_hw_cost_add") cfg.cachegen_hw_cost_add = std::stod(v);
        else if (k == "enable_mooncake_pool") cfg.enable_mooncake_pool = (v == "true");
        else if (k == "enable_colloid_adaptive") cfg.enable_colloid_adaptive = (v == "true");
        else if (k == "dram_hit_ratio") cfg.dram_hit_ratio = std::stod(v);
        else if (k == "dram_write_absorb_ratio") cfg.dram_write_absorb_ratio = std::stod(v);
        else if (k == "dram_access_us") cfg.dram_access_us = std::stod(v);
        else if (k == "dram_static_power_w") cfg.dram_static_power_w = std::stod(v);
        else if (k == "dram_cost_add") cfg.dram_cost_add = std::stod(v);
        else if (k == "enable_least_busy_ssd") cfg.enable_least_busy_ssd = (v == "true");
        else if (k == "enable_replica_failover") cfg.enable_replica_failover = (v == "true");
        else if (k == "parity_cost_mult") cfg.parity_cost_mult = std::stod(v);
        else if (k == "enable_grouped_io") cfg.enable_grouped_io = (v == "true");
        else if (k == "grouped_write_reduce") cfg.grouped_write_reduce = std::stod(v);
        else if (k == "replica_count") cfg.replica_count = std::stoi(v);
        else if (k == "enable_zns") cfg.enable_zns = (v == "true");
        else if (k == "write_pacing_us") cfg.write_pacing_us = std::stod(v);
        else if (k == "enable_csd_compress") cfg.enable_csd_compress = (v == "true");
        else if (k == "csd_wire_ratio") cfg.csd_wire_ratio = std::stod(v);
        else if (k == "csd_disk_ratio") cfg.csd_disk_ratio = std::stod(v);
        else if (k == "csd_gbps") cfg.csd_gbps = std::stod(v);
        else if (k == "csd_pj_per_byte") cfg.csd_pj_per_byte = std::stod(v);
        else if (k == "csd_static_power_w") cfg.csd_static_power_w = std::stod(v);
        else if (k == "csd_cost_add") cfg.csd_cost_add = std::stod(v);
    }
    return true;
}

// 生成业界对齐基准负载：Llama3-70B (TP=8) 8-GPU 节点（70% 前台 KV 读 + 20% 后台 Checkpoint 写 + 10% 后台校验读）
inline std::vector<Request> generate_llama3_70b_workload(const SimConfig& cfg) {
    std::vector<Request> reqs;
    reqs.reserve(cfg.num_requests);
    const int gpus = std::max(1, cfg.gpu_count);
    const int ssds = std::max(1, cfg.num_ssds);

    for (int i = 0; i < cfg.num_requests; ++i) {
        Request r;
        r.id = static_cast<uint64_t>(i + 1);
        int step = i / gpus;
        int gpu_lane = i % gpus;
        r.arrive_us = static_cast<double>(step) * cfg.burst_interval_us
                    + static_cast<double>(gpu_lane) * cfg.arrival_step_us;
        r.ssd_id = static_cast<uint32_t>(i % ssds);
        r.compute_mask_us = cfg.compute_mask_us;

        int mod10 = i % 10;
        if (mod10 < 7) {
            r.op = OpType::READ;
            r.priority = 0;
            r.orig_bytes = cfg.kv_read_bytes;
        } else if (mod10 < 9) {
            r.op = OpType::WRITE;
            r.priority = 2;
            r.orig_bytes = cfg.ckpt_write_bytes;
        } else {
            r.op = OpType::READ;
            r.priority = 2;
            r.orig_bytes = cfg.ckpt_write_bytes;
        }
        r.wire_bytes = r.orig_bytes;
        r.disk_bytes = r.orig_bytes;
        r.payload_bytes = r.orig_bytes;
        reqs.push_back(r);
    }
    return reqs;
}
