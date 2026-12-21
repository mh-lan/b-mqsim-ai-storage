#pragma once
#include "types.h"
#include <algorithm>
#include <vector>

// 五维极简记账计算器：时延、吞吐、盘寿命、功耗、成本
inline Metrics5D compute_metrics(
    const SimConfig& cfg,
    const std::vector<Request>& done,
    double sim_duration_s,
    uint64_t net_bytes,
    uint64_t disk_read_bytes,
    uint64_t disk_write_bytes,
    uint64_t dram_bytes,
    uint64_t codec_orig_bytes,
    double effective_ratio,
    double waf) {

    Metrics5D m;
    if (done.empty() || sim_duration_s <= 0.0) return m;

    std::vector<double> lats;
    lats.reserve(done.size());
    double sum_lat = 0.0, sum_stall = 0.0, sum_mask = 0.0;
    double sum_codec = 0.0, sum_net = 0.0, sum_disk = 0.0;
    uint64_t total_logic_bytes = 0;

    for (const auto& r : done) {
        lats.push_back(r.total_us);
        sum_lat += r.total_us;
        sum_codec += r.codec_us;
        sum_net += r.net_us;
        sum_disk += r.disk_us;
        total_logic_bytes += r.orig_bytes;

        if (r.priority == 0) {
            double stall = std::max(0.0, r.total_us - r.compute_mask_us);
            sum_stall += stall;
            sum_mask += r.compute_mask_us + stall;
        }
    }

    std::sort(lats.begin(), lats.end());
    size_t p99_idx = std::min(lats.size() - 1, static_cast<size_t>(lats.size() * 0.99));

    // 1. 时延与前台 GPU 空转占比
    m.latency_mean_ms = (sum_lat / done.size()) / 1000.0;
    m.latency_p99_ms  = lats[p99_idx] / 1000.0;
    m.gpu_stall_pct   = (sum_mask > 0.0) ? (100.0 * sum_stall / sum_mask) : 0.0;

    // 2. 有效逻辑吞吐量 (GB/s，按原始逻辑字节计)
    m.throughput_gbps = (static_cast<double>(total_logic_bytes) / 1e9) / sim_duration_s;

    // 3. 盘寿命估算 (年)：统一按同等业务逻辑写强度（标准 1.0 GB/s 逻辑写流、35% 持续占空比、1.92TB TLC PE=3000）
    //    结合实测物理落盘缩减比 (disk_write_bytes / logic_write_bytes) 与真实 MQSim WAF 换算，避免快系统因提前跑完被误惩罚
    uint64_t total_logic_write_bytes = 0;
    for (const auto& r : done) {
        if (r.op == OpType::WRITE) total_logic_write_bytes += r.orig_bytes;
    }
    double phys_to_logic_write = (total_logic_write_bytes > 0)
        ? static_cast<double>(disk_write_bytes) / static_cast<double>(total_logic_write_bytes)
        : 1.0;
    double real_ssd_bytes = 1.92e12;
    double ref_logic_write_bps = 0.25e9 * 0.35; // 固定参考业务写强度：单盘 250 MB/s @ 35% 占空比
    double write_bytes_per_year = ref_logic_write_bps * phys_to_logic_write * waf * 3.1536e7;
    if (write_bytes_per_year > 0.0) {
        m.endurance_years = (real_ssd_bytes * cfg.disk_pe_cycles) / write_bytes_per_year;
        m.endurance_years = std::min(m.endurance_years, 15.0);
    } else {
        m.endurance_years = 15.0;
    }

    // 4. 全链路功耗 (Watts)：静态功耗 + 事件动态能耗线性累加
    // 注：CacheGen + Mooncake 融合时，DRAM 池存储体积同比例压缩，静态功耗随压缩比缩减！
    double dram_scale = cfg.enable_cachegen ? std::max(0.35, effective_ratio) : 1.0;
    double static_w = (cfg.enable_multipath ? cfg.num_ub_paths * 6.0 : 12.0) // UB 端口静态功耗
                    + 14.0                                                    // 单块 NVMe SSD 静态功耗
                    + (cfg.enable_mooncake_pool ? cfg.dram_static_power_w * dram_scale : 0.0)
                    + (cfg.enable_cachegen ? 6.0 : 0.0);

    double dyn_j = (static_cast<double>(net_bytes) * 35e-12)
                 + (static_cast<double>(disk_read_bytes) * 60e-12)
                 + (static_cast<double>(disk_write_bytes) * waf * 180e-12)
                 + (static_cast<double>(dram_bytes) * 16e-12)
                 + (static_cast<double>(codec_orig_bytes) * cfg.cachegen_pj_per_byte * 1e-12);
    m.power_watts = static_w + (dyn_j / sim_duration_s);

    // 5. 有效空间与介质成本指数（基线 SSD = 100）
    double ssd_cost  = 100.0 * effective_ratio;
    double dram_cost = cfg.enable_mooncake_pool ? (cfg.dram_cost_add * dram_scale) : 0.0;
    double hw_cost   = cfg.enable_cachegen ? cfg.cachegen_hw_cost_add : 0.0;
    m.cost_index = ssd_cost + dram_cost + hw_cost;

    if (sum_codec >= sum_net && sum_codec >= sum_disk) m.bottleneck = "codec";
    else if (sum_net >= sum_disk) m.bottleneck = "ub_network";
    else m.bottleneck = "mqsim_disk";

    return m;
}
