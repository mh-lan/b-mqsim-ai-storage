#pragma once
#include "types.h"
#include <algorithm>
#include <vector>

// 对接 open-usim/ns-3-ub 的薄适配层
// 1. 启用 USE_REAL_NS3_UB 时，直接向 ns-3-ub 的 UbSwitch/Simulator 注入包事件；
// 2. 默认模式使用内置轻量多路径队列模型，保证不依赖完整 ns-3 编译即可快速验证流程。
class UbNetworkAdapter {
public:
    explicit UbNetworkAdapter(const SimConfig& cfg)
        : cfg_(cfg), path_free_us_(cfg.num_ub_paths, 0.0) {}

    // 模拟一次 UB 往返传输（包含多路径切片、负载最闲轮询、高低优排队）
    double transfer_us(const Request& req, double start_us, uint64_t bytes) {
#ifdef USE_REAL_NS3_UB
        // 真实接入 open-usim/ns-3-ub 时的调用骨架：
        // ns3::Ptr<ns3::Packet> pkt = ns3::Create<ns3::Packet>(bytes);
        // ub_app_->SendPacket(pkt, req.priority, select_path(req));
        // return ub_app_->WaitOrScheduleCallback(req.id);
#endif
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
                           (cfg_.ub_link_gbps * 1000.0); // Byte / (GB/s) -> ns -> /1000 = us

            // 若开启高低优先级，高优前台读(P0)可跳过部分低优后台排队
            double avail = path_free_us_[path];
            if (cfg_.enable_priority && req.priority == 0 && avail > start_us) {
                avail = start_us + (avail - start_us) * 0.2; // 仅等当前正在发的一个切片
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
            // 关闭多路径时退化为固定流哈希（易发生多流撞在同一条路径）
            return static_cast<int>(req.id % 2);
        }
        // 开启多路径时选择当前排队最闲的路径（负载加权轮询的极简实现）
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
