#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

enum class OpType { READ, WRITE };

enum class ReqClass {
    PREFILL_KV,     // DeepSeek-V4.1 前台 Prefill 前缀 KV 读（影响掩盖后 TTFT）
    DECODE_ENGRAM,  // DeepSeek-V4.1 前台 Decode Engram/CSA2 稀疏读（影响掩盖后 TPOT）
    BG_CKPT_WRITE,  // 后台异步 Checkpoint / KV 持久化写
    BG_VERIFY_READ  // 后台冷校验读
};

// 贯穿 计算(8-GPU DeepSeek-V4.1) -> 端侧插件 -> 网络(真实 ns-3-ub) -> 真实缓存仿真 -> 盘(真实 4-SSD MQSim)
struct Request {
    uint64_t id = 0;
    OpType   op = OpType::READ;
    ReqClass req_class = ReqClass::PREFILL_KV;
    int      priority = 0;          // 0=前台推理读 (Prefill KV / Decode Engram), 2=后台写/校验读
    uint32_t ssd_id = 0;            // 路由到的逻辑 NVMe SSD 编号 (0..num_ssds-1)
    uint64_t cache_key = 0;         // Zipf + 多轮共享前缀对象 Key（供真实缓存引擎查表/替换）
    double   importance = 1.0;      // SHADE 语义重要性分（系统前缀/热点 Engram 分更高）
    uint64_t orig_bytes = 0;        // 原始逻辑大小 (Byte)
    uint64_t wire_bytes = 0;        // 经过端侧插件改写后的 UB 网络传输字节数 (Byte)
    uint64_t disk_bytes = 0;        // 经过近存/盘内插件改写后的 SSD 实际读写字节数 (Byte)
    uint64_t payload_bytes = 0;     // 兼容字段（等于 wire_bytes）
    double   arrive_us = 0.0;       // 发起时刻 (us)
    double   compute_mask_us = 0.0; // GPU 计算掩盖窗口 (us)，超过即暴露为 TTFT / TPOT 额外停顿
    bool     hit_dram_pool = false; // 是否在真实缓存仿真中命中上层 DRAM/UB 内存层
    bool     coalesced_skip = false;// 是否被写合并/去重或准入过滤吸收

    // 各段实测耗时统计 (us)
    double   host_us = 0.0;         // 主机 CPU/OS 提交栈开销（BaM GPU 直连可消除）
    double   codec_us = 0.0;
    double   net_us = 0.0;
    double   disk_us = 0.0;
    double   total_us = 0.0;
};

// 行业对齐基准配置：DeepSeek-V4.1-Flash (552B MoE + 196B Engram, CED 40层, 8B Prefill / 16B Decode, 890B/tok KV)
// 8-GPU 节点 + 4×100G UB 交换网络 + 真实字节级缓存仿真 + 4×3.84TB TLC NVMe SSD 池
struct SimConfig {
    std::string name = "baseline";
    std::string paper_ref = "";
    std::string category = "baseline";
    std::string scenario = "DeepSeek-V4.1_8GPU_4SSD_4x100G_UB";
    std::string ub_topo_dir = "configs/ub_topo_4rail";

    // 负载与模型计算掩盖参数（DeepSeek-V4.1-Flash 混合推理 + 异步检查点）
    int      num_requests = 800;        // 100 轮 8-GPU 同步突发 × 8 GPU
    int      gpu_count = 8;             // 8×H100 / 910B 级节点
    double   burst_interval_us = 480.0; // 每轮 8-GPU 突发间隔 (us)
    double   arrival_step_us = 15.0;    // 突发内跨 GPU 错峰 (us)
    uint64_t kv_read_bytes = 524288;    // 512 KiB = DeepSeek-V4.1 Prefill 前缀 KV 块（890B/tok 压缩态）
    uint64_t decode_read_bytes = 262144;// 256 KiB = DeepSeek-V4.1 Decode 层 1/14 Engram & CSA2 稀疏块
    uint64_t ckpt_write_bytes = 2097152;// 2 MiB = 异步 Checkpoint / 持久化 KV 条带

    // DeepSeek-V4.1 模型计算基准与层间掩盖窗口
    double   base_ttft_compute_ms = 18.0; // 8B 激活 Prefill 基础计算耗时 (ms)
    double   base_tpot_compute_ms = 8.5;  // 16B 激活 Decode 单步基础计算耗时 (ms/token)
    double   prefill_mask_us = 1500.0;    // 20 层因果编码器流水掩盖窗口 (1.5 ms)
    double   decode_mask_us  = 950.0;     // Decode 层 1/14 Engram 预取掩盖窗口 (0.95 ms)
    double   compute_mask_mult = 1.0;     // ASTRA-sim / ByteDance 异步预取流水扩大的掩盖倍率
    double   host_stack_us = 120.0;       // 传统主机 CPU/OS 协议栈提交开销（BaM GPU 直连可压至 ~10 us）

    // 真实缓存仿真参数（Zipf 多轮前缀工作集 + 字节级有状态缓存替换引擎）
    int         working_set_keys = 180;      // 活跃前缀 KV + Engram 块工作集规模（缩比映射 1.5 TB 集群热集）
    double      zipf_alpha = 1.05;           // 访问局部性 Zipf 指数（敏感性扫描可扫 0.80 / 1.05 / 1.25）
    int         cache_warmup_ops = 480;      // 正式计时前稳态预热访问次数
    std::string cache_policy = "sieve";      // lru / sieve / s3fifo / shade / colloid / kangaroo
    double      cache_cap_mb = 28.0;         // 缩比物理 DRAM 缓存字节容量（28 MB ≈ 33% 工作集，映射 512 GB DRAM）
    double      cache_cap_scale = 1.0;       // 敏感性扫描容量倍率

    // UB 网络配置（对应 ub_topo_4rail 真实 4 交换机 4×100Gbps 拓扑）
    int    num_ub_paths = 4;
    double ub_link_gbps = 12.5;
    double ub_rtt_us = 2.0;

    // 盘侧配置（真实 MQSim 通道隔离 4 盘池：4 × 8 通道 = 32 通道 / 256 面）
    int    num_ssds = 4;
    double ssd_real_tb = 3.84;
    double disk_pe_cycles = 3000.0;
    double baseline_waf = 1.85;              // 常规 TLC 稳态写放大基线（敏感性扫描可扫 1.40 / 1.85 / 2.50）

    // 通用网络与盘侧调度开关
    bool     enable_multipath = false;
    uint64_t chunk_bytes = 65536;
    bool     enable_priority = false;
    bool     enable_preempt_gc = false;

    // 1. CacheGen (SIGCOMM'24) 分布感知压缩 + UB 队列感知切档
    bool   enable_cachegen = false;
    double cachegen_ratio = 0.28;            // 默认 0.28（敏感性扫描可扫 0.20 / 0.28 / 0.40 / 0.55）
    double cachegen_high_ratio = 0.22;
    double cachegen_gbps = 120.0;
    double cachegen_high_gbps = 70.0;
    double cachegen_pj_per_byte = 90.0;
    double cachegen_congestion_us = 80.0;
    double cachegen_hw_cost_add = 4.0;

    // 2/4/24/26. 热内存池与真实缓存替换（Mooncake / Colloid / SHADE / Kangaroo）
    bool   enable_mooncake_pool = false;
    bool   enable_colloid_adaptive = false;
    double dram_write_absorb_ratio = 0.25;
    double dram_access_us = 2.0;
    double dram_static_power_w = 140.0;      // 敏感性扫描可扫 70 / 110 / 140 / 200 W
    double dram_cost_add = 55.0;

    // 3. RackBlox (SOSP'23) 写加权动态最闲选盘
    bool   enable_least_busy_ssd = false;

    // 5/13/17/18/29. 选盘快切与尾延迟隔离（IODA / LinnOS / TTFlash / MittOS / C3）
    bool   enable_replica_failover = false;  // IODA 主盘写忙跨盘快切
    bool   enable_linnos_predict = false;    // LinnOS 轻量化神经网络延迟预测快切
    bool   enable_ttflash_reconstruct = false;// TTFlash 奇偶校验即时重构避开 GC 盘
    bool   enable_mittos_reject = false;     // MittOS SLO 快速拒绝切换备用盘
    bool   enable_c3_scoring = false;        // C3 平方队列×延迟自适应副本打分
    double parity_cost_mult = 1.0;           // 4+1 校验冗余倍率（如 1.25）
    double ec_cost_mult = 1.0;               // Tectonic/HACFS 冷热双 EC 空间折减（如 0.84）

    // 6. AITURBO (FAST'26) 语义分组写合并
    bool   enable_grouped_io = false;
    double grouped_write_reduce = 0.25;

    // 7. DeepSeek 3FS (CRAQ) 多副本全盘均衡读 + 链式多副本写
    int    replica_count = 1;

    // 8. ZNS SSD (ATC'21) 分区顺序追加写
    bool   enable_zns = false;

    // 9/19/20/21/22. 写限速、SRPT、微突发整形、公平调度与机会主义整理
    double write_pacing_us = 0.0;            // ReFlex / D2FQ / C3 / Tectonic 后台写限速
    double nic_pacing_us = 0.0;              // Tassel 网卡微突发精细限速整形
    bool   enable_homa_srpt = false;         // Homa 接收端驱动短任务 SRPT 优先
    bool   enable_silk_opportunistic = false;// SILK 低负载间隙整理与 WAF 优化

    // 10. HA-CSD + DietGPU 盘内硬件压缩卸载
    bool   enable_csd_compress = false;
    double csd_wire_ratio = 0.65;
    double csd_disk_ratio = 0.38;
    double csd_gbps = 32.0;
    double csd_pj_per_byte = 18.0;
    double csd_static_power_w = 8.0;
    double csd_cost_add = 8.0;

    // 25. BaM (ASPLOS'23) GPU 直连存储消除主机栈开销
    bool   enable_bam_direct = false;

    // 26. Kangaroo / Sibyl 闪存写准入过滤
    bool   enable_flash_admit_filter = false;
    double flash_write_filter_ratio = 0.20;

    // 额外软件/硬件微调记账（如 ByteDance 预取主机缓冲、LinnOS 预测器微功耗）
    double extra_static_power_w = 0.0;
    double extra_cost_add = 0.0;
    double extra_waf_mult = 1.0;
};

struct Metrics5D {
    // 掩盖后推理服务时延指标（核心时间口径）
    double ttft_mean_ms = 0.0;
    double ttft_p99_ms  = 0.0;
    double tpot_mean_ms = 0.0;
    double tpot_p99_ms  = 0.0;
    double exposed_stall_p99_ms = 0.0;

    // 原始存储 I/O 时延诊断
    double latency_mean_ms = 0.0;
    double latency_p99_ms  = 0.0;
    double fg_kv_p99_ms    = 0.0;
    double mean_net_ms     = 0.0;
    double mean_disk_ms    = 0.0;
    double gpu_stall_pct   = 0.0;

    // 其余 4 维指标
    double throughput_gbps = 0.0;
    double endurance_years = 0.0;
    double power_watts     = 0.0;
    double cost_index      = 100.0;

    // 真实缓存仿真产出指标
    double cache_hit_pct   = 0.0;
    std::string bottleneck = "mqsim_disk";
};

inline bool apply_kv_override(SimConfig& cfg, const std::string& k, const std::string& v) {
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
    else if (k == "decode_read_bytes") cfg.decode_read_bytes = std::stoull(v);
    else if (k == "ckpt_write_bytes") cfg.ckpt_write_bytes = std::stoull(v);
    else if (k == "base_ttft_compute_ms") cfg.base_ttft_compute_ms = std::stod(v);
    else if (k == "base_tpot_compute_ms") cfg.base_tpot_compute_ms = std::stod(v);
    else if (k == "prefill_mask_us") cfg.prefill_mask_us = std::stod(v);
    else if (k == "decode_mask_us") cfg.decode_mask_us = std::stod(v);
    else if (k == "compute_mask_us") cfg.prefill_mask_us = std::stod(v);
    else if (k == "compute_mask_mult") cfg.compute_mask_mult = std::stod(v);
    else if (k == "host_stack_us") cfg.host_stack_us = std::stod(v);
    else if (k == "working_set_keys") cfg.working_set_keys = std::stoi(v);
    else if (k == "zipf_alpha") cfg.zipf_alpha = std::stod(v);
    else if (k == "cache_warmup_ops") cfg.cache_warmup_ops = std::stoi(v);
    else if (k == "cache_policy") cfg.cache_policy = v;
    else if (k == "cache_cap_mb") cfg.cache_cap_mb = std::stod(v);
    else if (k == "cache_cap_scale") cfg.cache_cap_scale = std::stod(v);
    else if (k == "num_ub_paths") cfg.num_ub_paths = std::stoi(v);
    else if (k == "num_ssds") cfg.num_ssds = std::stoi(v);
    else if (k == "baseline_waf") cfg.baseline_waf = std::stod(v);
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
    else if (k == "dram_write_absorb_ratio") cfg.dram_write_absorb_ratio = std::stod(v);
    else if (k == "dram_access_us") cfg.dram_access_us = std::stod(v);
    else if (k == "dram_static_power_w") cfg.dram_static_power_w = std::stod(v);
    else if (k == "dram_cost_add") cfg.dram_cost_add = std::stod(v);
    else if (k == "enable_least_busy_ssd") cfg.enable_least_busy_ssd = (v == "true");
    else if (k == "enable_replica_failover") cfg.enable_replica_failover = (v == "true");
    else if (k == "enable_linnos_predict") cfg.enable_linnos_predict = (v == "true");
    else if (k == "enable_ttflash_reconstruct") cfg.enable_ttflash_reconstruct = (v == "true");
    else if (k == "enable_mittos_reject") cfg.enable_mittos_reject = (v == "true");
    else if (k == "enable_c3_scoring") cfg.enable_c3_scoring = (v == "true");
    else if (k == "parity_cost_mult") cfg.parity_cost_mult = std::stod(v);
    else if (k == "ec_cost_mult") cfg.ec_cost_mult = std::stod(v);
    else if (k == "enable_grouped_io") cfg.enable_grouped_io = (v == "true");
    else if (k == "grouped_write_reduce") cfg.grouped_write_reduce = std::stod(v);
    else if (k == "replica_count") cfg.replica_count = std::stoi(v);
    else if (k == "enable_zns") cfg.enable_zns = (v == "true");
    else if (k == "write_pacing_us") cfg.write_pacing_us = std::stod(v);
    else if (k == "nic_pacing_us") cfg.nic_pacing_us = std::stod(v);
    else if (k == "enable_homa_srpt") cfg.enable_homa_srpt = (v == "true");
    else if (k == "enable_silk_opportunistic") cfg.enable_silk_opportunistic = (v == "true");
    else if (k == "enable_csd_compress") cfg.enable_csd_compress = (v == "true");
    else if (k == "csd_wire_ratio") cfg.csd_wire_ratio = std::stod(v);
    else if (k == "csd_disk_ratio") cfg.csd_disk_ratio = std::stod(v);
    else if (k == "csd_gbps") cfg.csd_gbps = std::stod(v);
    else if (k == "csd_pj_per_byte") cfg.csd_pj_per_byte = std::stod(v);
    else if (k == "csd_static_power_w") cfg.csd_static_power_w = std::stod(v);
    else if (k == "csd_cost_add") cfg.csd_cost_add = std::stod(v);
    else if (k == "enable_bam_direct") cfg.enable_bam_direct = (v == "true");
    else if (k == "enable_flash_admit_filter") cfg.enable_flash_admit_filter = (v == "true");
    else if (k == "flash_write_filter_ratio") cfg.flash_write_filter_ratio = std::stod(v);
    else if (k == "extra_static_power_w") cfg.extra_static_power_w = std::stod(v);
    else if (k == "extra_cost_add") cfg.extra_cost_add = std::stod(v);
    else if (k == "extra_waf_mult") cfg.extra_waf_mult = std::stod(v);
    else return false;
    return true;
}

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
        apply_kv_override(cfg, trim(k), trim(v));
    }
    return true;
}

// 确定性 Zipf 采样器（用于生成可复现的 DeepSeek-V4.1 多轮前缀共享 & Engram 访问轨迹）
inline uint64_t sample_zipf_key(uint64_t seq_idx, int n_keys, double alpha,
                                const std::vector<double>& cdf) {
    // SplitMix64 确定性均匀随机数 u in (0, 1)
    uint64_t z = seq_idx * 0x9e3779b97f4a7c15ULL + 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    z = z ^ (z >> 31);
    double u = static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0);
    auto it = std::lower_bound(cdf.begin(), cdf.end(), u);
    size_t rank = static_cast<size_t>(std::distance(cdf.begin(), it));
    if (rank >= static_cast<size_t>(n_keys)) rank = static_cast<size_t>(n_keys - 1);
    return static_cast<uint64_t>(rank + 1);
}

inline std::vector<double> build_zipf_cdf(int n_keys, double alpha) {
    std::vector<double> cdf(static_cast<size_t>(std::max(1, n_keys)), 0.0);
    double sum = 0.0;
    for (int i = 0; i < n_keys; ++i) {
        sum += 1.0 / std::pow(static_cast<double>(i + 1), alpha);
        cdf[static_cast<size_t>(i)] = sum;
    }
    for (double& v : cdf) v /= sum;
    cdf.back() = 1.0;
    return cdf;
}

// 生成 DeepSeek-V4.1-Flash 混合推理与异步检查点负载：
// 50% 前台 Prefill 512 KiB KV 前缀读 + 25% 前台 Decode 256 KiB Engram/CSA2 稀疏读
// + 20% 后台 2 MiB Checkpoint 写 + 5% 后台 2 MiB 校验读
inline std::vector<Request> generate_deepseek_v41_workload(const SimConfig& cfg) {
    std::vector<Request> reqs;
    reqs.reserve(cfg.num_requests);
    const int gpus = std::max(1, cfg.gpu_count);
    const int ssds = std::max(1, cfg.num_ssds);
    const int n_keys = std::max(16, cfg.working_set_keys);
    auto cdf_prefill = build_zipf_cdf(n_keys, cfg.zipf_alpha);
    auto cdf_decode  = build_zipf_cdf(n_keys, cfg.zipf_alpha + 0.12);

    for (int i = 0; i < cfg.num_requests; ++i) {
        Request r;
        r.id = static_cast<uint64_t>(i + 1);
        int step = i / gpus;
        int gpu_lane = i % gpus;
        r.arrive_us = static_cast<double>(step) * cfg.burst_interval_us
                    + static_cast<double>(gpu_lane) * cfg.arrival_step_us;
        r.ssd_id = static_cast<uint32_t>(i % ssds);
        // [METHOD:bam_asplos23 | L1 | GPU直连绕过主机CPU协议栈] 传统主机提交栈 120us，BaM 启用 GPU 直连压至 10us
        r.host_us = cfg.enable_bam_direct ? 10.0 : cfg.host_stack_us;

        int mod20 = i % 20;
        if (mod20 < 10) {
            // 50% Prefill KV prefix read (affects masked TTFT)
            r.op = OpType::READ;
            r.req_class = ReqClass::PREFILL_KV;
            r.priority = 0;
            r.orig_bytes = cfg.kv_read_bytes;
            // [METHOD:astra_chakra | L1 | Chakra计算图算存重叠掩盖(1.35x)]
            // [METHOD:bytedance_pipeline | L1 | 异步深度预取流水扩大掩盖窗(1.75x)]
            r.compute_mask_us = cfg.prefill_mask_us * cfg.compute_mask_mult;
            r.cache_key = sample_zipf_key(static_cast<uint64_t>(i + 1001), n_keys, cfg.zipf_alpha, cdf_prefill);
            // [METHOD:shade_pecan | L1+L3 | 标注前缀语义重要性分] 前 15% 共享系统前缀赋予 2.2 高重要性分
            r.importance = (r.cache_key <= static_cast<uint64_t>(n_keys / 6)) ? 2.2
                         : (r.cache_key <= static_cast<uint64_t>(n_keys / 2) ? 1.2 : 0.6);
        } else if (mod20 < 15) {
            // 25% Decode Engram / CSA2 sparse read (affects masked TPOT)
            r.op = OpType::READ;
            r.req_class = ReqClass::DECODE_ENGRAM;
            r.priority = 0;
            r.orig_bytes = cfg.decode_read_bytes;
            // [METHOD:astra_chakra | L1 | Decode层间计算掩盖窗×1.35]
            // [METHOD:bytedance_pipeline | L1 | Decode异步预取掩盖窗×1.75]
            r.compute_mask_us = cfg.decode_mask_us * cfg.compute_mask_mult;
            // Engram N-gram 查表天然具有高 Zipf 偏斜
            r.cache_key = sample_zipf_key(static_cast<uint64_t>(i + 5003), n_keys, cfg.zipf_alpha + 0.12, cdf_decode);
            r.importance = (r.cache_key <= static_cast<uint64_t>(n_keys / 5)) ? 2.5
                         : (r.cache_key <= static_cast<uint64_t>(n_keys / 2) ? 1.3 : 0.7);
        } else if (mod20 < 19) {
            // 20% Background async Checkpoint / persistent KV write
            r.op = OpType::WRITE;
            r.req_class = ReqClass::BG_CKPT_WRITE;
            r.priority = 2;
            r.orig_bytes = cfg.ckpt_write_bytes;
            r.compute_mask_us = 0.0;
            r.cache_key = static_cast<uint64_t>(100000 + i); // 唯一检查点块（不复用）
            r.importance = 0.3;
        } else {
            // 5% Background cold verify read (one-hit scan)
            r.op = OpType::READ;
            r.req_class = ReqClass::BG_VERIFY_READ;
            r.priority = 2;
            r.orig_bytes = cfg.ckpt_write_bytes;
            r.compute_mask_us = 0.0;
            r.cache_key = static_cast<uint64_t>(200000 + i);
            r.importance = 0.2;
        }
        r.wire_bytes = r.orig_bytes;
        r.disk_bytes = r.orig_bytes;
        r.payload_bytes = r.orig_bytes;
        reqs.push_back(r);
    }
    return reqs;
}

// 兼容别名
inline std::vector<Request> generate_llama3_70b_workload(const SimConfig& cfg) {
    return generate_deepseek_v41_workload(cfg);
}
