#pragma once
#include "types.h"
#include <algorithm>

// 工作一：CacheGen (ACM SIGCOMM 2024)
// 思想：分布感知 KV-Cache 熵编码压缩 + 依据网络排队状态自适应切换压缩档位
class CacheGenPlugin {
public:
    explicit CacheGenPlugin(const SimConfig& cfg) : cfg_(cfg) {}

    void apply(Request& req, double start_us, double net_queue_us) {
        if (!cfg_.enable_cachegen) {
            req.payload_bytes = req.orig_bytes;
            return;
        }

        // 网络排队越过阈值时切换高压缩档，缓解传输拥塞
        bool congested = (net_queue_us > cfg_.cachegen_congestion_us);
        double ratio = congested ? cfg_.cachegen_high_ratio : cfg_.cachegen_ratio;
        double gbps  = congested ? cfg_.cachegen_high_gbps  : cfg_.cachegen_gbps;
        if (congested) high_tier_switches_++;

        double svc_us = static_cast<double>(req.orig_bytes) / (gbps * 1000.0);
        double begin = std::max(start_us, codec_free_us_);
        codec_free_us_ = begin + svc_us;

        req.codec_us = codec_free_us_ - start_us;
        req.payload_bytes = std::max<uint64_t>(4096ULL,
            static_cast<uint64_t>(req.orig_bytes * ratio));
        total_orig_bytes_ += req.orig_bytes;
        total_out_bytes_  += req.payload_bytes;
    }

    uint64_t total_orig_bytes() const { return total_orig_bytes_; }
    double avg_ratio() const {
        return total_orig_bytes_ > 0
            ? static_cast<double>(total_out_bytes_) / static_cast<double>(total_orig_bytes_)
            : 1.0;
    }
    uint64_t high_tier_switches() const { return high_tier_switches_; }

private:
    SimConfig cfg_;
    double codec_free_us_ = 0.0;
    uint64_t total_orig_bytes_ = 0;
    uint64_t total_out_bytes_ = 0;
    uint64_t high_tier_switches_ = 0;
};

// 工作二：Mooncake (USENIX FAST 2025 Best Paper)
// 思想：前缀哈希热点命中 DRAM/UB 内存池旁路 SSD + 配合 16KB 多路径切片传输引擎
class MooncakePoolPlugin {
public:
    explicit MooncakePoolPlugin(const SimConfig& cfg) : cfg_(cfg) {}

    // 判定读请求是否命中上层 DRAM/UB 热内存池（确定性哈希分布，便于复现实验）
    bool try_hit_dram(Request& req, double& dram_lat_us) {
        if (!cfg_.enable_mooncake_pool || req.op != OpType::READ) return false;

        // 确定性哈希映射热前缀比例（等价 Zipf 热点前缀命中）
        uint64_t bucket = (req.id * 2654435761ULL) % 1000ULL;
        if (bucket < static_cast<uint64_t>(cfg_.dram_hit_ratio * 1000.0)) {
            req.hit_dram_pool = true;
            dram_lat_us = cfg_.dram_access_us;
            dram_hits_++;
            dram_read_bytes_ += req.payload_bytes;
            return true;
        }
        return false;
    }

    // 写请求中仅温冷/需持久化部分写 SSD，高频短期草稿先在 DRAM 缓冲吸收一部分写入
    bool absorb_write_in_dram(Request& req, double& dram_lat_us) {
        if (!cfg_.enable_mooncake_pool || req.op != OpType::WRITE) return false;
        // 约 30% 短生命周期临时 KV 仅驻留 DRAM 池、无需穿透落盘 SSD
        if ((req.id % 10) < 3) {
            req.hit_dram_pool = true;
            dram_lat_us = cfg_.dram_access_us;
            dram_write_absorbed_++;
            dram_write_bytes_ += req.payload_bytes;
            return true;
        }
        return false;
    }

    uint64_t dram_hits() const { return dram_hits_; }
    uint64_t dram_read_bytes() const { return dram_read_bytes_; }
    uint64_t dram_write_bytes() const { return dram_write_bytes_; }

private:
    SimConfig cfg_;
    uint64_t dram_hits_ = 0;
    uint64_t dram_write_absorbed_ = 0;
    uint64_t dram_read_bytes_ = 0;
    uint64_t dram_write_bytes_ = 0;
};
