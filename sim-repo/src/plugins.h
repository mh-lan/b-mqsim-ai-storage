#pragma once
#include "cache_sim.h"
#include "types.h"
#include <algorithm>
#include <cmath>

// 插件 1：CacheGen (SIGCOMM'24) 分布感知熵压缩 + UB 队列感知切档
// 以及插件 10：HA-CSD + DietGPU 盘内硬件压缩卸载
class CompressionPlugin {
public:
    explicit CompressionPlugin(const SimConfig& cfg) : cfg_(cfg) {}

    void apply(Request& req, double start_us, double net_queue_us) {
        req.wire_bytes = req.orig_bytes;
        req.disk_bytes = req.orig_bytes;

        // [METHOD:cachegen_sigcomm24 | L1+L2 | GPU分布感知熵压缩(0.28x) + VOQ队列拥塞切档(0.22x)]
        if (cfg_.enable_cachegen) {
            bool congested = (net_queue_us > cfg_.cachegen_congestion_us);
            double ratio = congested ? cfg_.cachegen_high_ratio : cfg_.cachegen_ratio;
            double gbps  = congested ? cfg_.cachegen_high_gbps  : cfg_.cachegen_gbps;
            if (congested) high_tier_switches_++;

            double svc_us = static_cast<double>(req.orig_bytes) / (gbps * 1000.0);
            double begin = std::max(start_us, gpu_codec_free_us_);
            gpu_codec_free_us_ = begin + svc_us;
            req.codec_us += (gpu_codec_free_us_ - start_us);

            uint64_t comp = std::max<uint64_t>(4096ULL, static_cast<uint64_t>(req.orig_bytes * ratio));
            req.wire_bytes = comp;
            req.disk_bytes = comp;
            gpu_codec_orig_bytes_ += req.orig_bytes;
            total_disk_out_bytes_ += comp;
            total_orig_bytes_ += req.orig_bytes;
        // [METHOD:hacsd_dietgpu | L1+L5 | DietGPU端侧无损网传(0.65x) + CSD盘内ASIC硬件压缩(0.38x)]
        } else if (cfg_.enable_csd_compress) {
            double svc_us = static_cast<double>(req.orig_bytes) / (cfg_.csd_gbps * 1000.0);
            double begin = std::max(start_us, csd_codec_free_us_);
            csd_codec_free_us_ = begin + svc_us;
            req.codec_us += (csd_codec_free_us_ - start_us);

            req.wire_bytes = std::max<uint64_t>(4096ULL, static_cast<uint64_t>(req.orig_bytes * cfg_.csd_wire_ratio));
            req.disk_bytes = std::max<uint64_t>(4096ULL, static_cast<uint64_t>(req.orig_bytes * cfg_.csd_disk_ratio));
            csd_codec_orig_bytes_ += req.orig_bytes;
            total_disk_out_bytes_ += req.disk_bytes;
            total_orig_bytes_ += req.orig_bytes;
        } else {
            total_disk_out_bytes_ += req.orig_bytes;
            total_orig_bytes_ += req.orig_bytes;
        }
        req.payload_bytes = req.wire_bytes;
    }

    uint64_t gpu_codec_orig_bytes() const { return gpu_codec_orig_bytes_; }
    uint64_t csd_codec_orig_bytes() const { return csd_codec_orig_bytes_; }
    double avg_disk_ratio() const {
        return total_orig_bytes_ > 0
            ? static_cast<double>(total_disk_out_bytes_) / static_cast<double>(total_orig_bytes_)
            : 1.0;
    }
    uint64_t high_tier_switches() const { return high_tier_switches_; }

private:
    SimConfig cfg_;
    double gpu_codec_free_us_ = 0.0;
    double csd_codec_free_us_ = 0.0;
    uint64_t gpu_codec_orig_bytes_ = 0;
    uint64_t csd_codec_orig_bytes_ = 0;
    uint64_t total_orig_bytes_ = 0;
    uint64_t total_disk_out_bytes_ = 0;
    uint64_t high_tier_switches_ = 0;
};

using CacheGenPlugin = CompressionPlugin;

// 插件 2 / 4 / 6 / 24 / 26：真实字节级缓存仿真（Mooncake / Colloid / SHADE / Kangaroo）+ AITURBO 分组写合并
class TierAndGroupPlugin {
public:
    explicit TierAndGroupPlugin(const SimConfig& cfg) : cfg_(cfg) {
        if (cfg_.enable_mooncake_pool) {
            uint64_t cap_bytes = static_cast<uint64_t>(
                std::max(1.0, cfg_.cache_cap_mb * cfg_.cache_cap_scale) * 1024.0 * 1024.0);
            CachePolicy pol = parse_cache_policy(cfg_.cache_policy);
            if (cfg_.enable_colloid_adaptive && cfg_.cache_policy == "sieve") {
                pol = CachePolicy::COLLOID;
            }
            cache_.Init(cap_bytes, pol);

            // 稳态预热：使用同源 Zipf 轨迹预热缓存，若启用压缩则按压缩后字节大小存入（真实体现压缩扩容增益！）
            double warmup_ratio = cfg_.enable_cachegen ? cfg_.cachegen_ratio
                                : (cfg_.enable_csd_compress ? cfg_.csd_wire_ratio : 1.0);
            const int n_keys = std::max(16, cfg_.working_set_keys);
            auto cdf_prefill = build_zipf_cdf(n_keys, cfg_.zipf_alpha);
            auto cdf_decode  = build_zipf_cdf(n_keys, cfg_.zipf_alpha + 0.12);
            for (int i = 0; i < cfg_.cache_warmup_ops; ++i) {
                bool is_decode = (i % 3 == 0);
                uint64_t key = sample_zipf_key(static_cast<uint64_t>(i + 77), n_keys,
                                               cfg_.zipf_alpha + (is_decode ? 0.12 : 0.0),
                                               is_decode ? cdf_decode : cdf_prefill);
                uint64_t raw_sz = is_decode ? cfg_.decode_read_bytes : cfg_.kv_read_bytes;
                uint64_t stored_sz = std::max<uint64_t>(4096ULL, static_cast<uint64_t>(raw_sz * warmup_ratio));
                double imp = (key <= static_cast<uint64_t>(n_keys / 6)) ? 2.2
                           : (key <= static_cast<uint64_t>(n_keys / 2) ? 1.2 : 0.6);
                cache_.WarmupAccess(key, stored_sz, imp);
            }
            cache_.ResetStats();
        }
    }

    // 前台 KV / Engram 读请求进入真实有状态缓存引擎查询（命中则 2 us 旁路 SSD 直接返回）
    bool try_hit_dram(Request& req, double ssd_backlog_mb, double& dram_lat_us) {
        if (!cfg_.enable_mooncake_pool || req.op != OpType::READ || req.priority != 0) {
            return false;
        }
        // 使用真实压缩后的 disk_bytes 占据物理缓存字节空间
        bool hit = cache_.Access(req.cache_key, req.disk_bytes, req.importance, ssd_backlog_mb);
        if (hit) {
            req.hit_dram_pool = true;
            dram_lat_us = cfg_.dram_access_us;
            dram_hits_++;
            dram_read_bytes_ += req.disk_bytes;
            return true;
        }
        return false;
    }

    // 写请求吸收：AITURBO 主机语义写合并 / Kangaroo 闪存写准入过滤 / Mooncake 短期写缓冲吸收
    bool absorb_write(Request& req, double& lat_us) {
        if (req.op != OpType::WRITE) return false;
        uint64_t bucket = (req.id * 11400714819323198485ULL >> 32) % 1000ULL;

        // [METHOD:aiturbo_fast26 | L1 | AI语义分组主机写缓冲合并(本地吸收25%冗余写)]
        if (cfg_.enable_grouped_io &&
            bucket < static_cast<uint64_t>(cfg_.grouped_write_reduce * 1000.0)) {
            req.coalesced_skip = true;
            lat_us = 15.0;
            grouped_coalesced_++;
            return true;
        }

        // [METHOD:kangaroo_sibyl | L5 | 闪存一次访问写准入过滤(屏蔽20%低复用写入)]
        if (cfg_.enable_flash_admit_filter &&
            bucket < static_cast<uint64_t>(cfg_.flash_write_filter_ratio * 1000.0)) {
            req.coalesced_skip = true;
            lat_us = cfg_.dram_access_us;
            flash_filtered_++;
            dram_write_bytes_ += req.disk_bytes;
            return true;
        }

        // [METHOD:mooncake_fast25 | L3 | 热内存池吸收25%短期写缓冲]
        // [METHOD:colloid_sosp24 | L3 | 轻量热层吸收18%短期写]
        // [METHOD:shade_pecan | L3 | 语义热层吸收18%短期写]
        if (cfg_.enable_mooncake_pool &&
            bucket < static_cast<uint64_t>(cfg_.dram_write_absorb_ratio * 1000.0)) {
            req.hit_dram_pool = true;
            lat_us = cfg_.dram_access_us;
            dram_write_absorbed_++;
            dram_write_bytes_ += req.disk_bytes;
            return true;
        }
        return false;
    }

    uint64_t dram_hits() const { return dram_hits_; }
    uint64_t dram_write_absorbed() const { return dram_write_absorbed_; }
    uint64_t grouped_coalesced() const { return grouped_coalesced_; }
    uint64_t flash_filtered() const { return flash_filtered_; }
    uint64_t dram_read_bytes() const { return dram_read_bytes_; }
    uint64_t dram_write_bytes() const { return dram_write_bytes_; }
    double   simulated_hit_pct() const { return cache_.hit_ratio() * 100.0; }
    uint64_t cache_evictions() const { return cache_.evictions(); }
    uint64_t cache_rejections() const { return cache_.rejections(); }
    std::string cache_policy_str() const {
        return cfg_.enable_mooncake_pool ? cache_policy_name(cache_.policy()) : "none";
    }

private:
    SimConfig cfg_;
    StatefulCacheSimulator cache_;
    uint64_t dram_hits_ = 0;
    uint64_t dram_write_absorbed_ = 0;
    uint64_t grouped_coalesced_ = 0;
    uint64_t flash_filtered_ = 0;
    uint64_t dram_read_bytes_ = 0;
    uint64_t dram_write_bytes_ = 0;
};

using MooncakePoolPlugin = TierAndGroupPlugin;
