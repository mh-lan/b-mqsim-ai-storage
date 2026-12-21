#pragma once
#include "types.h"
#include <algorithm>

// 插件 1：CacheGen (SIGCOMM'24) 分布感知熵压缩 + UB 队列感知切档
// 以及插件 10：HA-CSD + DietGPU 盘内硬件压缩卸载
class CompressionPlugin {
public:
    explicit CompressionPlugin(const SimConfig& cfg) : cfg_(cfg) {}

    void apply(Request& req, double start_us, double net_queue_us) {
        req.wire_bytes = req.orig_bytes;
        req.disk_bytes = req.orig_bytes;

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
        } else if (cfg_.enable_csd_compress) {
            // DietGPU 轻量无损网传压缩 (0.65x) + CSD 盘内硬件 ASIC 压缩落盘 (0.38x)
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

// 兼容别名
using CacheGenPlugin = CompressionPlugin;

// 插件 2 & 4：Mooncake (FAST'25) 热内存池 + Colloid (SOSP'24) 延迟感知分层准入
// 以及插件 6：AITURBO (FAST'26) 语义分组写合并
class TierAndGroupPlugin {
public:
    explicit TierAndGroupPlugin(const SimConfig& cfg) : cfg_(cfg) {}

    // 前台 KV 读判定是否由上层 DRAM/UB 内存层直接返回（旁路 SSD）
    // 当启用 Colloid 时，按当前盘侧负载动态调节准入（仅在盘忙或命中高收益热块时走快层）
    bool try_hit_dram(Request& req, double ssd_backlog_mb, double& dram_lat_us) {
        if (!cfg_.enable_mooncake_pool || req.op != OpType::READ || req.priority != 0) {
            return false;
        }
        double effective_hit = cfg_.dram_hit_ratio;
        if (cfg_.enable_colloid_adaptive && ssd_backlog_mb > 6.0) {
            // 盘侧队列堆积时适当放宽延迟感知热层分流比例以平衡双层访问延迟
            effective_hit = std::min(0.48, cfg_.dram_hit_ratio + 0.08);
        }
        uint64_t bucket = (req.id * 2654435761ULL) % 1000ULL;
        if (bucket < static_cast<uint64_t>(effective_hit * 1000.0)) {
            req.hit_dram_pool = true;
            dram_lat_us = cfg_.dram_access_us;
            dram_hits_++;
            dram_read_bytes_ += req.disk_bytes;
            return true;
        }
        return false;
    }

    // 写请求吸收：Mooncake 短期 KV 写缓冲吸收 / AITURBO 分组写合并消除中间冗余检查点写
    bool absorb_write(Request& req, double& lat_us) {
        if (req.op != OpType::WRITE) return false;
        uint64_t bucket = (req.id * 11400714819323198485ULL >> 32) % 1000ULL;

        if (cfg_.enable_grouped_io &&
            bucket < static_cast<uint64_t>(cfg_.grouped_write_reduce * 1000.0)) {
            req.coalesced_skip = true;
            lat_us = 15.0; // 主机写缓冲合并耗时
            grouped_coalesced_++;
            return true;
        }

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
    uint64_t dram_read_bytes() const { return dram_read_bytes_; }
    uint64_t dram_write_bytes() const { return dram_write_bytes_; }

private:
    SimConfig cfg_;
    uint64_t dram_hits_ = 0;
    uint64_t dram_write_absorbed_ = 0;
    uint64_t grouped_coalesced_ = 0;
    uint64_t dram_read_bytes_ = 0;
    uint64_t dram_write_bytes_ = 0;
};

using MooncakePoolPlugin = TierAndGroupPlugin;
