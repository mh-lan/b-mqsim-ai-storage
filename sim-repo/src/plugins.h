#pragma once
#include "types.h"
#include <algorithm>

// 压缩插件示例（Tier 混合模型：算力用排队延迟模拟，真实改写 payload_bytes 后打入 UB 与 MQSim）
class CompressionPlugin {
public:
    explicit CompressionPlugin(const SimConfig& cfg) : cfg_(cfg) {}

    // 写前压缩或读后解压：注入编解码排队耗时，并修改实际载荷字节
    void apply(Request& req, double start_us) {
        if (!cfg_.enable_compression) {
            req.payload_bytes = req.orig_bytes;
            return;
        }

        double svc_us = static_cast<double>(req.orig_bytes) / (cfg_.codec_gbps * 1000.0);
        double begin = std::max(start_us, codec_free_us_);
        codec_free_us_ = begin + svc_us;

        req.codec_us = codec_free_us_ - start_us;
        req.payload_bytes = static_cast<uint64_t>(req.orig_bytes * cfg_.compress_ratio);
        total_codec_orig_bytes_ += req.orig_bytes;
    }

    uint64_t total_codec_orig_bytes() const { return total_codec_orig_bytes_; }

private:
    SimConfig cfg_;
    double codec_free_us_ = 0.0;
    uint64_t total_codec_orig_bytes_ = 0;
};
