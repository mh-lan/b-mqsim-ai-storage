#pragma once
#include "types.h"
#include <algorithm>
#include <vector>

// 五维统一指标核算器（DeepSeek-V4.1-Flash 8-GPU 节点 + 4×100G UB + 4×3.84TB TLC 池）
// 核心时间口径：考虑模型计算掩盖后的 TTFT (Prefill) 与 TPOT (Decode)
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
    double measured_waf,
    double simulated_cache_hit_pct = 0.0) {

    Metrics5D m;
    if (done.empty() || sim_duration_s <= 0.0) return m;

    std::vector<double> lats, fg_lats, ttft_list, tpot_list, stall_list;
    lats.reserve(done.size());
    fg_lats.reserve(done.size());
    ttft_list.reserve(done.size());
    tpot_list.reserve(done.size());
    stall_list.reserve(done.size());

    double sum_lat = 0.0, sum_stall = 0.0, sum_mask = 0.0;
    double sum_ttft = 0.0, sum_tpot = 0.0;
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
            double exposed_us = std::max(0.0, r.total_us - r.compute_mask_us);
            stall_list.push_back(exposed_us);
            sum_stall += exposed_us;
            sum_mask += r.compute_mask_us + exposed_us;

            if (r.req_class == ReqClass::PREFILL_KV) {
                double ttft_ms = cfg.base_ttft_compute_ms + exposed_us / 1000.0;
                ttft_list.push_back(ttft_ms);
                sum_ttft += ttft_ms;
            } else if (r.req_class == ReqClass::DECODE_ENGRAM) {
                double tpot_ms = cfg.base_tpot_compute_ms + exposed_us / 1000.0;
                tpot_list.push_back(tpot_ms);
                sum_tpot += tpot_ms;
            }
        }
    }

    auto p99_of = [](std::vector<double>& v) -> double {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        size_t idx = std::min(v.size() - 1, static_cast<size_t>(v.size() * 0.99));
        return v[idx];
    };

    // 1. 掩盖后推理服务时延（TTFT / TPOT）与原始 I/O 时延
    m.latency_mean_ms = (sum_lat / done.size()) / 1000.0;
    m.latency_p99_ms  = p99_of(lats) / 1000.0;
    m.fg_kv_p99_ms    = p99_of(fg_lats) / 1000.0;
    m.exposed_stall_p99_ms = p99_of(stall_list) / 1000.0;
    m.ttft_mean_ms    = ttft_list.empty() ? cfg.base_ttft_compute_ms : (sum_ttft / ttft_list.size());
    m.ttft_p99_ms     = ttft_list.empty() ? cfg.base_ttft_compute_ms : p99_of(ttft_list);
    m.tpot_mean_ms    = tpot_list.empty() ? cfg.base_tpot_compute_ms : (sum_tpot / tpot_list.size());
    m.tpot_p99_ms     = tpot_list.empty() ? cfg.base_tpot_compute_ms : p99_of(tpot_list);
    m.mean_net_ms     = (sum_net / done.size()) / 1000.0;
    m.mean_disk_ms    = (sum_disk / done.size()) / 1000.0;
    m.gpu_stall_pct   = (sum_mask > 0.0) ? (100.0 * sum_stall / sum_mask) : 0.0;
    m.cache_hit_pct   = simulated_cache_hit_pct;

    // 2. 有效逻辑吞吐量 (GB/s，按原始未压缩逻辑字节计)
    m.throughput_gbps = (static_cast<double>(total_logic_bytes) / 1e9) / sim_duration_s;

    // 3. 稳态 WAF 修正：基于可配置基线 baseline_waf（默认 1.85），叠加 ZNS / 合并 / 均衡 / SILK / Kangaroo 效果
    double eff_waf = std::max(cfg.baseline_waf, measured_waf);
    if (cfg.enable_zns) {
        // [METHOD:zns_ssd_atc21 | L6 | ZNS顺序分区稳态WAF压降至1.05]
        eff_waf = 1.05;
    } else {
        // [METHOD:aiturbo_fast26 | L6 | 语义大块写合并降稳态WAF×0.85]
        if (cfg.enable_grouped_io) eff_waf *= 0.85;
        // [METHOD:rackblox_sosp23 | L6 | 跨盘全局磨损均衡降稳态WAF×0.90]
        if (cfg.enable_least_busy_ssd) eff_waf *= 0.90;
        // [METHOD:silk_atc19 | L6 | 低负载间隙批量整理降稳态WAF×0.88]
        if (cfg.enable_silk_opportunistic) eff_waf *= 0.88;
        // [METHOD:kangaroo_sibyl | L6 | 闪存写准入过滤降稳态WAF×0.82]
        if (cfg.enable_flash_admit_filter) eff_waf *= 0.82;
        eff_waf *= cfg.extra_waf_mult;
        eff_waf = std::max(1.15, eff_waf);
    }

    // 4. 盘寿命估算 (年)：4 × 3.84 TB = 15.36 TB 企业级 TLC 池 (PE=3000)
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
        m.endurance_years = std::min(m.endurance_years, 25.0);
    } else {
        m.endurance_years = 25.0;
    }

    // 5. 全链路功耗 (Watts)：物理硬件静态功耗（不再人为缩放已安装的 DRAM 功耗）+ 事件动态能耗
    // [METHOD:bam_asplos23 | L6 | 省去主机CPU轮询协议栈功耗(-6W)]
    double bam_power_delta = cfg.enable_bam_direct ? -6.0 : 0.0;
    // [METHOD:mooncake_fast25 | L6 | 计入512GB DRAM静态功耗(+140W)与4路UB端口功耗]
    // [METHOD:colloid_sosp24 | L6 | 计入256GB轻量DRAM静态功耗(+65W)]
    // [METHOD:shade_pecan | L6 | 计入256GB语义DRAM静态功耗(+65W)]
    // [METHOD:cachegen_sigcomm24 | L6 | 计入GPU编解码静态(+18W)与90pJ/B动态能耗]
    // [METHOD:hacsd_dietgpu | L6 | 计入CSD ASIC静态(+8W)与18pJ/B极低动态能耗]
    // [METHOD:bytedance_pipeline | L6 | 计入32GB主机预取缓冲静态功耗(+12W)与成本(+5)]
    // [METHOD:linnos_osdi20 | L6 | 计入轻量延迟预测器微功耗(+3W)与4+1校验空间(1.25x)]
    // [METHOD:tassel_sigcomm24 | L6 | 计入网卡PRC整形微功耗(+2W)]
    // [METHOD:homa_sigcomm18 | L6 | 计入4路UB端口与接收端限速功耗(+2W)]
    double static_w = (cfg.enable_multipath ? cfg.num_ub_paths * 10.0 : 15.0)
                    + (cfg.num_ssds * 12.0)
                    + (cfg.enable_mooncake_pool ? cfg.dram_static_power_w * cfg.cache_cap_scale : 0.0)
                    + (cfg.enable_cachegen ? 18.0 : 0.0)
                    + (cfg.enable_csd_compress ? cfg.csd_static_power_w : 0.0)
                    + bam_power_delta
                    + cfg.extra_static_power_w;

    double dyn_j = (static_cast<double>(net_bytes) * 35e-12)
                 + (static_cast<double>(disk_read_bytes) * 60e-12)
                 + (static_cast<double>(disk_write_bytes) * eff_waf * 180e-12)
                 + (static_cast<double>(dram_bytes) * 16e-12)
                 + (static_cast<double>(gpu_codec_orig_bytes) * cfg.cachegen_pj_per_byte * 1e-12)
                 + (static_cast<double>(csd_codec_orig_bytes) * cfg.csd_pj_per_byte * 1e-12);
    m.power_watts = std::max(20.0, static_w + (dyn_j / sim_duration_s));

    // 6. 有效空间与介质成本指数（4 × 3.84 TB TLC 池基线 = 100）
    // [METHOD:zns_ssd_atc21 | L6 | ZNS省去7%盘内OP空间税(op_factor=0.93)]
    // [METHOD:tectonic_hacfs | L6 | 冷热双纠删码压缩空间成本(ec_cost_mult=0.84)]
    // [METHOD:ioda_sosp21 | L6 | 4+1校验盘阵冗余空间成本(parity_cost_mult=1.25)]
    // [METHOD:ttflash_fast17 | L6 | 4+1奇偶校验盘阵成本(1.25x)]
    // [METHOD:mittos_sosp17 | L6 | 备用副本/校验空间成本(1.25x)]
    // [METHOD:c3_prioritymeister | L6 | 多副本/校验空间成本(1.25x)]
    // [METHOD:3fs_craq | L6 | 2副本链式复制空间成本翻倍(replica_count=2)]
    double op_factor = cfg.enable_zns ? 0.93 : 1.0;
    double redundancy_mult = std::max<double>(static_cast<double>(cfg.replica_count), cfg.parity_cost_mult);
    double ssd_cost  = 100.0 * effective_disk_ratio * redundancy_mult * op_factor * cfg.ec_cost_mult;
    double dram_cost = cfg.enable_mooncake_pool ? (cfg.dram_cost_add * cfg.cache_cap_scale) : 0.0;
    double hw_cost   = (cfg.enable_cachegen ? cfg.cachegen_hw_cost_add : 0.0)
                     + (cfg.enable_csd_compress ? cfg.csd_cost_add : 0.0)
                     + (cfg.enable_bam_direct ? 3.0 : 0.0)
                     + cfg.extra_cost_add;
    m.cost_index = ssd_cost + dram_cost + hw_cost;

    if (sum_codec >= sum_net && sum_codec >= sum_disk) m.bottleneck = "codec";
    else if (sum_net >= sum_disk) m.bottleneck = "ub_network";
    else m.bottleneck = "mqsim_disk";

    return m;
}
