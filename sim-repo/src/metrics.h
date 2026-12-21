#pragma once
#include "types.h"
#include <algorithm>
#include <cmath>
#include <vector>

// 五维极简记账计算器：时延、吞吐、盘寿命、功耗、成本
inline Metrics5D compute_metrics(
    const SimConfig& cfg,
    const std::vector<Request>& done,
    double sim_duration_s,
    uint64_t net_bytes,
    uint64_t disk_read_bytes,
    uint64_t disk_write_bytes,
    uint64_t codec_orig_bytes,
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

    // 1. 时延与 GPU 空转占比
    m.latency_mean_ms = (sum_lat / done.size()) / 1000.0;
    m.latency_p99_ms  = lats[p99_idx] / 1000.0;
    m.gpu_stall_pct   = (sum_mask > 0.0) ? (100.0 * sum_stall / sum_mask) : 0.0;

    // 2. 有效逻辑吞吐 (GB/s)
    m.throughput_gbps = (static_cast<double>(total_logic_bytes) / 1e9) / sim_duration_s;

    // 3. 盘寿命估算 (年)：按相同业务写强度下（含 10% 周期性 Checkpoint 占空比）的物理写入量 * WAF 换算
    // 注：盘容量仿真缩容仅影响 MQSim 内存，寿命按标准单盘 3.84TB 真实介质换算
    double real_flash_bytes = cfg.num_disks * 3.84e12;
    double write_duty_cycle = 0.10;
    double write_bytes_per_year = (static_cast<double>(disk_write_bytes) / sim_duration_s)
                                  * write_duty_cycle * 3.1536e7;
    if (write_bytes_per_year > 0.0) {
        m.endurance_years = (real_flash_bytes * cfg.disk_pe_cycles) / (waf * write_bytes_per_year);
        m.endurance_years = std::min(m.endurance_years, 15.0);
    } else {
        m.endurance_years = 15.0;
    }

    // 4. 全链路功耗 (Watts)：静态功耗 + 事件动态能耗线性相加
    double static_w = cfg.num_ub_paths * 18.0 + cfg.num_disks * 12.0 +
                      (cfg.enable_compression ? (cfg.codec_hw_cost_add > 0 ? 4.0 : 15.0) : 0.0);
    double dyn_j = (static_cast<double>(net_bytes) * 35e-12) +
                   (static_cast<double>(disk_read_bytes) * 60e-12) +
                   (static_cast<double>(disk_write_bytes) * waf * 180e-12) +
                   (static_cast<double>(codec_orig_bytes) * cfg.codec_pj_per_byte * 1e-12);
    m.power_watts = static_w + (dyn_j / sim_duration_s);

    // 5. 有效空间与介质成本指数（基线=100）
    double space_factor = cfg.enable_compression ? cfg.compress_ratio : 1.0;
    double slc_saving = cfg.enable_slc_bypass ? 0.90 : 1.0;
    m.cost_index = 100.0 * space_factor * slc_saving + cfg.codec_hw_cost_add;

    // 自动定位主要耗时瓶颈
    if (sum_codec >= sum_net && sum_codec >= sum_disk) m.bottleneck = "codec";
    else if (sum_net >= sum_disk) m.bottleneck = "ub_network";
    else m.bottleneck = "mqsim_disk";

    return m;
}
