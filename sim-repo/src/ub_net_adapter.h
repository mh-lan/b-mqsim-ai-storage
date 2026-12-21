#pragma once
#include "types.h"
#include <algorithm>
#include <vector>

// 对接 open-usim/ns-3-ub 的薄适配层（完整 ns-3-ub 联编入口见 ns3_ub_integration/ub-mqsim-example.cc）
class UbNetworkAdapter {
public:
    explicit UbNetworkAdapter(const SimConfig& cfg)
        : cfg_(cfg), path_free_us_(cfg.num_ub_paths, 0.0) {}

    // 查询当前网络估算排队时长（供 CacheGen 等带宽自适应插件做实时感知）
    double estimated_queue_us(double now_us) const {
        int paths = cfg_.enable_multipath ? cfg_.num_ub_paths : 1;
        double sum_q = 0.0;
        for (int p = 0; p < paths; ++p) {
            if (path_free_us_[p] > now_us) sum_q += (path_free_us_[p] - now_us);
        }
        return sum_q / static_cast<double>(paths);
    }

    // 模拟一次 UB 往返传输（支持 16KB/64KB 切片跨多路负载最闲轮询 + 高低优抢占）
    double transfer_us(const Request& req, double start_us, uint64_t bytes) {
        const double header_ratio = 1.05; // UB 协议封装开销约 5%
        uint64_t chunks = 1;
        uint64_t chunk_sz = bytes;

        if (cfg_.enable_multipath && bytes > cfg_.chunk_bytes) {
            chunks = (bytes + cfg_.chunk_bytes - 1) / cfg_.chunk_bytes;
            chunk_sz = cfg_.chunk_bytes;
        }

        double max_finish_us = start_us;
        for (uint64_t c = 0; c < chunks; ++c) {
            int path = select_path(req, c);
            double tx_us = (static_cast<double>(chunk_sz) * header_ratio) /
                           (cfg_.ub_link_gbps * 1000.0);

            double avail = path_free_us_[path];
            // 开启高低优先级时，高优前台读(P0)在网卡侧仅等待当前正在发的一个切片
            if (cfg_.enable_priority && req.priority == 0 && avail > start_us) {
                double one_slice_us = (static_cast<double>(cfg_.chunk_bytes) * header_ratio) /
                                      (cfg_.ub_link_gbps * 1000.0);
                avail = std::min(avail, start_us + one_slice_us);
            }

            double begin = std::max(start_us, avail);
            double finish = begin + tx_us;
            path_free_us_[path] = finish;
            max_finish_us = std::max(max_finish_us, finish);
        }

        total_net_bytes_ += bytes;
        return (max_finish_us - start_us) + cfg_.ub_rtt_us;
    }

    uint64_t total_net_bytes() const { return total_net_bytes_; }

private:
    int select_path(const Request& req, uint64_t chunk_idx) const {
        if (!cfg_.enable_multipath) {
            return 0; // 基线单路径 UB
        }
        int best = static_cast<int>(chunk_idx % cfg_.num_ub_paths);
        for (int p = 0; p < cfg_.num_ub_paths; ++p) {
            if (path_free_us_[p] < path_free_us_[best]) best = p;
        }
        return best;
    }

    SimConfig cfg_;
    std::vector<double> path_free_us_;
    uint64_t total_net_bytes_ = 0;
};
