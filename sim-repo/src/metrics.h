#pragma once
#include "types.h"
#include <algorithm>
#include <vector>

// 五维统一记账计算器：时延、吞吐、盘寿命、功耗、成本（锚定 8-GPU 节点 + 4×3.84TB TLC 池 + 4×100G UB）
inline Metrics5D compute_metrics(
    const SimConfig& cfg,
    const std::vector<Request>& done,
    double sim_duration_s,
    uint64_t net_bytes,
    uint64_t disk_read_bytes,
    uint64_t disk_write_bytes,
    uint64_t dram_bytes,
    uint64_t gpu_codec_orig_bytes,
    uint64_t csd_codec_orig_bytes,
    double effective_disk_ratio,
    double measured_waf) {

    Metrics5D m;
    if (done.empty() || sim_duration_s <= 0.0) return m;

    std::vector<double> lats, fg_lats;
    lats.reserve(done.size());
    fg_lats.reserve(done.size());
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
            fg_lats.push_back(r.total_us);
            double stall = std::max(0.0, r.total_us - r.compute_mask_us);
            sum_stall += stall;
            sum_mask += r.compute_mask_us + stall;
        }
    }

    std::sort(lats.begin(), lats.end());
    size_t p99_idx = std::min(lats.size() - 1, static_cast<size_t>(lats.size() * 0.99));

    if (!fg_lats.empty()) {
        std::sort(fg_lats.begin(), fg_lats.end());
        size_t fg_idx = std::min(fg_lats.size() - 1, static_cast<size_t>(fg_lats.size() * 0.99));
        m.fg_kv_p99_ms = fg_lats[fg_idx] / 1000.0;
    }

    // 1. 时延与前台 GPU 空转占比
    m.latency_mean_ms = (sum_lat / done.size()) / 1000.0;
    m.latency_p99_ms  = lats[p99_idx] / 1000.0;
    m.mean_net_ms     = (sum_net / done.size()) / 1000.0;
    m.mean_disk_ms    = (sum_disk / done.size()) / 1000.0;
    m.gpu_stall_pct   = (sum_mask > 0.0) ? (100.0 * sum_stall / sum_mask) : 0.0;

    // 2. 有效逻辑吞吐量 (GB/s，按原始未压缩逻辑字节计)
    m.throughput_gbps = (static_cast<double>(total_logic_bytes) / 1e9) / sim_duration_s;

    // 3. 稳态 WAF 修正：常规 TLC 盘在长期混合随机写稳态下典型 WAF 基线为 1.85；
    //    ZNS 顺序分区消除随机覆写 GC（WAF≈1.05），AITURBO 写合并与 RackBlox 全局磨损均衡可降低稳态 WAF
    double eff_waf = std::max(1.85, measured_waf);
    if (cfg.enable_zns) {
        eff_waf = 1.05;
    } else {
        if (cfg.enable_grouped_io) eff_waf *= 0.85;
        if (cfg.enable_least_busy_ssd) eff_waf *= 0.90;
        eff_waf = std::max(1.20, eff_waf);
    }

    // 4. 盘寿命估算 (年)：4 × 3.84 TB = 15.36 TB 企业级 TLC 池 (PE=3000)
    //    按固定 8-GPU 长期写强度（4 盘聚合 1.2 GB/s @ 40% 占空比）结合实测物理写比例（含多副本）与 WAF 折算
    uint64_t total_logic_write_bytes = 0;
    for (const auto& r : done) {
        if (r.op == OpType::WRITE) total_logic_write_bytes += r.orig_bytes;
    }
    double phys_to_logic_write = (total_logic_write_bytes > 0)
        ? static_cast<double>(disk_write_bytes) / static_cast<double>(total_logic_write_bytes)
        : 1.0;
    double pool_ssd_bytes = static_cast<double>(cfg.num_ssds) * cfg.ssd_real_tb * 1e12;
    double ref_logic_write_bps = 1.2e9 * 0.40;
    double write_bytes_per_year = ref_logic_write_bps * phys_to_logic_write * eff_waf * 3.1536e7;
    if (write_bytes_per_year > 0.0) {
        m.endurance_years = (pool_ssd_bytes * cfg.disk_pe_cycles) / write_bytes_per_year;
        m.endurance_years = std::min(m.endurance_years, 20.0);
    } else {
        m.endurance_years = 20.0;
    }

    // 5. 全链路功耗 (Watts)：静态功耗 + 事件动态能耗线性累加
    double dram_scale = cfg.enable_cachegen ? std::max(0.35, effective_disk_ratio) : 1.0;
    double static_w = (cfg.enable_multipath ? cfg.num_ub_paths * 10.0 : 15.0)
                    + (cfg.num_ssds * 12.0)
                    + (cfg.enable_mooncake_pool ? cfg.dram_static_power_w * dram_scale : 0.0)
                    + (cfg.enable_cachegen ? 18.0 : 0.0)
                    + (cfg.enable_csd_compress ? cfg.csd_static_power_w : 0.0);

    double dyn_j = (static_cast<double>(net_bytes) * 35e-12)
                 + (static_cast<double>(disk_read_bytes) * 60e-12)
                 + (static_cast<double>(disk_write_bytes) * eff_waf * 180e-12)
                 + (static_cast<double>(dram_bytes) * 16e-12)
                 + (static_cast<double>(gpu_codec_orig_bytes) * cfg.cachegen_pj_per_byte * 1e-12)
                 + (static_cast<double>(csd_codec_orig_bytes) * cfg.csd_pj_per_byte * 1e-12);
    m.power_watts = static_w + (dyn_j / sim_duration_s);

    // 6. 有效空间与介质成本指数（4 × 3.84 TB TLC 池基线 = 100）
    double op_factor = cfg.enable_zns ? 0.93 : 1.0; // ZNS 省去传统 7% OP 空间开销
    double redundancy_mult = std::max<double>(static_cast<double>(cfg.replica_count), cfg.parity_cost_mult);
    double ssd_cost  = 100.0 * effective_disk_ratio * redundancy_mult * op_factor;
    double dram_cost = cfg.enable_mooncake_pool ? (cfg.dram_cost_add * dram_scale) : 0.0;
    double hw_cost   = (cfg.enable_cachegen ? cfg.cachegen_hw_cost_add : 0.0)
                     + (cfg.enable_csd_compress ? cfg.csd_cost_add : 0.0);
    m.cost_index = ssd_cost + dram_cost + hw_cost;

    if (sum_codec >= sum_net && sum_codec >= sum_disk) m.bottleneck = "codec";
    else if (sum_net >= sum_disk) m.bottleneck = "ub_network";
    else m.bottleneck = "mqsim_disk";

    return m;
}
