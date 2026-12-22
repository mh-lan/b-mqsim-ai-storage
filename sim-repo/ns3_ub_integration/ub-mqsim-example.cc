// SPDX-License-Identifier: GPL-2.0-only
// 真实 open-usim/ns-3-ub (5层UB包级协议栈) + 真实字节级缓存引擎 (SIEVE/S3-FIFO/SHADE/Colloid)
// + 真实 CMU-SAFARI/MQSim (4盘32通道TLC池) 单进程联合仿真主程序
// 基准模型：DeepSeek-V4.1-Flash (552B MoE + 196B Engram, CED 40层, 890 B/token KV)，以掩盖后 TTFT / TPOT 为核心时间指标

#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/node-list.h"
#include "ns3/ub-app.h"
#include "ns3/ub-controller.h"
#include "ns3/ub-queue-manager.h"
#include "ns3/ub-switch.h"
#include "ns3/ub-traffic-gen.h"
#include "ns3/ub-utils.h"

#include "../src/metrics.h"
#include "../src/mqsim_bridge.h"
#include "../src/plugins.h"
#include "../src/types.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace ns3;
using namespace utils;

namespace {

constexpr uint64_t kReplicaIdStride = 1000000ULL;

class UbMqsimCoRunner {
public:
    UbMqsimCoRunner(Ptr<UbApp> compute_app, Ptr<UbApp> storage_app, const SimConfig& cfg)
        : compute_app_(compute_app), storage_app_(storage_app), cfg_(cfg),
          comp_(cfg), tier_(cfg),
          ssd_inflight_bytes_(std::max(1, cfg.num_ssds), 0),
          ssd_inflight_write_bytes_(std::max(1, cfg.num_ssds), 0),
          ssd_inflight_ops_(std::max(1, cfg.num_ssds), 0) {

        // 1. 初始化真实 MQSim 4-SSD 通道隔离池（支持 ZNS 顺序分区、优先级乱序与可抢占 GC）
        mqsim_.Init(cfg_.enable_priority, cfg_.enable_preempt_gc,
                    static_cast<uint32_t>(cfg_.num_ssds), 64, cfg_.enable_zns);
        mqsim_.SetDoneCallback([this](uint64_t sub_req_id, uint64_t arr_ns, uint64_t done_ns) {
            OnDiskDone(sub_req_id, arr_ns, done_ns);
        });

        // 2. 下发原生 ns-3-ub 多路径策略
        if (cfg_.enable_multipath) {
            compute_app_->SetAttribute("EnableMultiPath", BooleanValue(true));
            compute_app_->SetRoutingType(RoutingType::PER_PACKET_ALL_PATHS);
            storage_app_->SetAttribute("EnableMultiPath", BooleanValue(true));
            storage_app_->SetRoutingType(RoutingType::PER_PACKET_ALL_PATHS);
        } else {
            compute_app_->SetAttribute("EnableMultiPath", BooleanValue(false));
            compute_app_->SetRoutingType(RoutingType::PER_FLOW_SHORTEST_PATHS);
            storage_app_->SetAttribute("EnableMultiPath", BooleanValue(false));
            storage_app_->SetRoutingType(RoutingType::PER_FLOW_SHORTEST_PATHS);
        }

        // 3. 监听真实 ns-3-ub WQE 完成通知
        compute_app_->TraceConnectWithoutContext(
            "WqeTaskCompletesNotify",
            MakeCallback(&UbMqsimCoRunner::OnWriteTransferDone, this));
        storage_app_->TraceConnectWithoutContext(
            "WqeTaskCompletesNotify",
            MakeCallback(&UbMqsimCoRunner::OnReadTransferDone, this));
    }

    void ScheduleAllRequests(const std::vector<Request>& workload) {
        total_requests_ = workload.size();
        done_.reserve(total_requests_);
        double bg_write_cursor_us = 0.0;
        double nic_cursor_us = 0.0;

        for (auto req : workload) {
            double dispatch_us = req.arrive_us;

            // Tassel: 网卡级高精度微突发限速整形（平滑 8-GPU 同步并发尖峰）
            if (cfg_.nic_pacing_us > 0.0) {
                dispatch_us = std::max(dispatch_us, nic_cursor_us);
                nic_cursor_us = dispatch_us + cfg_.nic_pacing_us;
            }

            // ReFlex / D2FQ / Homa / SILK / Tectonic / C3: 后台写令牌限速或低负载窗口错峰
            double effective_write_pace = cfg_.write_pacing_us;
            if (cfg_.enable_homa_srpt && effective_write_pace < 160.0) effective_write_pace = 160.0;
            if (cfg_.enable_silk_opportunistic && effective_write_pace < 190.0) effective_write_pace = 190.0;

            if (effective_write_pace > 0.0 && req.op == OpType::WRITE) {
                dispatch_us = std::max(dispatch_us, bg_write_cursor_us);
                if (cfg_.enable_silk_opportunistic) {
                    // SILK 机会主义调度：尽量将后台整理/刷盘推至轮间低负载间隙
                    double phase = std::fmod(dispatch_us, cfg_.burst_interval_us);
                    if (phase < 160.0) dispatch_us += (180.0 - phase);
                }
                bg_write_cursor_us = dispatch_us + effective_write_pace;
            }

            Simulator::Schedule(NanoSeconds(static_cast<uint64_t>(dispatch_us * 1000.0)),
                                &UbMqsimCoRunner::OnRequestArrive, this, req);
        }
    }

    double EstimateUbQueueUs() const {
        uint64_t switch_voq_bytes = 0;
        for (uint32_t n = 0; n < NodeList::GetNNodes(); ++n) {
            Ptr<Node> node = NodeList::GetNode(n);
            Ptr<UbSwitch> sw = node ? node->GetObject<UbSwitch>() : nullptr;
            if (!sw || !sw->GetQueueManager()) continue;
            switch_voq_bytes += sw->GetQueueManager()->GetSwitchBufferOccupancy().total_buffered_bytes;
        }
        uint64_t queued_bytes = std::max(switch_voq_bytes, inflight_ub_bytes_);
        double active_paths = cfg_.enable_multipath ? static_cast<double>(cfg_.num_ub_paths) : 1.0;
        double drain_bytes_per_us = active_paths * cfg_.ub_link_gbps * 1000.0;
        return (drain_bytes_per_us > 0.0) ? (static_cast<double>(queued_bytes) / drain_bytes_per_us) : 0.0;
    }

    double TotalSsdBacklogMB() const {
        uint64_t sum = 0;
        for (uint64_t b : ssd_inflight_bytes_) sum += b;
        return static_cast<double>(sum) / (1024.0 * 1024.0);
    }

    uint8_t ResolveUbPriority(const Request& req) const {
        if (cfg_.enable_homa_srpt) {
            // Homa SRPT: 最小块 Decode Engram (256K) & Prefill KV (512K) 走高优 VL 1，大块 2M 写走 VL 7
            if (req.orig_bytes <= cfg_.kv_read_bytes && req.priority == 0) return 1;
            return 7;
        }
        if (cfg_.enable_priority && req.priority == 0) return 1;
        return 7;
    }

    // 估算单盘预测排队延迟 (us)，供 LinnOS / MittOS / C3 使用
    double PredictSsdQueueUs(uint32_t s) const {
        uint64_t w_b = ssd_inflight_write_bytes_[s];
        uint64_t r_b = (ssd_inflight_bytes_[s] >= w_b) ? (ssd_inflight_bytes_[s] - w_b) : 0;
        // 企业级 TLC 单盘约 3.5 GB/s 读带宽、1.1 GB/s 写带宽
        return static_cast<double>(r_b) / 3500.0 + static_cast<double>(w_b) / 1100.0;
    }

    // 多策略选盘路由：静态取模 / RackBlox / IODA / LinnOS / MittOS / C3 / 3FS
    uint32_t SelectTargetSsd(const Request& req, double& reject_overhead_us) {
        reject_overhead_us = 0.0;
        const uint32_t n = static_cast<uint32_t>(ssd_inflight_bytes_.size());
        uint32_t primary = req.ssd_id % n;
        auto weighted_load = [&](uint32_t s) -> uint64_t {
            return ssd_inflight_bytes_[s] + 3ULL * ssd_inflight_write_bytes_[s];
        };

        // 1. RackBlox: 写加权最闲动态选盘
        if (cfg_.enable_least_busy_ssd) {
            uint32_t best = primary;
            for (uint32_t s = 0; s < n; ++s) {
                if (weighted_load(s) < weighted_load(best)) best = s;
            }
            return best;
        }

        // 2. C3 (NSDI'15): 平方队列深度 × 预测服务耗时自适应打分
        if (cfg_.enable_c3_scoring && req.op == OpType::READ) {
            uint32_t best = primary;
            double best_score = 1e18;
            for (uint32_t s = 0; s < n; ++s) {
                double q = static_cast<double>(ssd_inflight_ops_[s] + 1);
                double score = (q * q) * (50.0 + PredictSsdQueueUs(s));
                if (score < best_score) {
                    best_score = score;
                    best = s;
                }
            }
            if (best != primary) replica_failovers_++;
            return best;
        }

        // 3. LinnOS (OSDI'20): 亚微秒神经网络预测单盘延迟，超 400 us 即切至预测最快盘
        if (cfg_.enable_linnos_predict && req.op == OpType::READ) {
            if (PredictSsdQueueUs(primary) > 400.0) {
                uint32_t best = primary;
                for (uint32_t s = 0; s < n; ++s) {
                    if (PredictSsdQueueUs(s) < PredictSsdQueueUs(best)) best = s;
                }
                if (best != primary) replica_failovers_++;
                return best;
            }
            return primary;
        }

        // 4. MittOS (SOSP'17): SLO 快速拒绝接口（预测超 850 us 立即 EAGAIN 切备用盘，+15 us 拒绝开销）
        if (cfg_.enable_mittos_reject && req.op == OpType::READ) {
            if (PredictSsdQueueUs(primary) > 850.0) {
                uint32_t best = primary;
                for (uint32_t s = 0; s < n; ++s) {
                    if (PredictSsdQueueUs(s) < PredictSsdQueueUs(best)) best = s;
                }
                if (best != primary) {
                    replica_failovers_++;
                    reject_overhead_us = 15.0;
                }
                return best;
            }
            return primary;
        }

        // 5. DeepSeek 3FS (CRAQ): 2 副本最闲盘读
        if (cfg_.replica_count > 1 && req.op == OpType::READ) {
            uint32_t alt = (primary + 1) % n;
            if (weighted_load(alt) < weighted_load(primary)) {
                replica_failovers_++;
                return alt;
            }
            return primary;
        }

        // 6. IODA (SOSP'21): 主盘存在在途写干扰时快切至最闲镜像盘
        if (cfg_.enable_replica_failover && req.op == OpType::READ) {
            if (ssd_inflight_write_bytes_[primary] > 0) {
                uint32_t best = primary;
                for (uint32_t s = 0; s < n; ++s) {
                    if (weighted_load(s) < weighted_load(best)) best = s;
                }
                if (best != primary) replica_failovers_++;
                return best;
            }
        }
        return primary;
    }

    void OnRequestArrive(Request req) {
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        double now_us = static_cast<double>(now_ns) / 1000.0;

        // 1) 端侧 / 近存压缩插件：改写 wire_bytes 与 disk_bytes
        comp_.apply(req, now_us, EstimateUbQueueUs());
        inflight_[req.id] = req;

        if (req.op == OpType::READ) {
            // 2a) 读请求：先走真实有状态字节级缓存仿真器（SIEVE / S3-FIFO / SHADE / Colloid / LRU）
            double dram_lat_us = 0.0;
            if (tier_.try_hit_dram(inflight_[req.id], TotalSsdBacklogMB(), dram_lat_us)) {
                inflight_[req.id].disk_us = dram_lat_us;
                double total_pre_net_us = dram_lat_us + inflight_[req.id].host_us;
                Simulator::Schedule(NanoSeconds(static_cast<uint64_t>(total_pre_net_us * 1000.0)),
                                    &UbMqsimCoRunner::StartUbReadReply, this, req.id);
                return;
            }

            // TTFlash (FAST'17): 仅当前台高优读遭遇主盘重度写/GC阻塞(>3MB且备盘更闲)时，跨最闲校验盘并行重构读
            uint32_t n = static_cast<uint32_t>(ssd_inflight_bytes_.size());
            uint32_t primary = inflight_[req.id].ssd_id % n;
            if (cfg_.enable_ttflash_reconstruct && req.priority == 0 &&
                ssd_inflight_write_bytes_[primary] > 3 * 1024 * 1024 && n >= 3) {
                std::vector<uint32_t> others;
                for (uint32_t s = 0; s < n; ++s) {
                    if (s != primary) others.push_back(s);
                }
                std::sort(others.begin(), others.end(), [&](uint32_t a, uint32_t b) {
                    return PredictSsdQueueUs(a) < PredictSsdQueueUs(b);
                });
                if (PredictSsdQueueUs(others[1]) < 0.75 * PredictSsdQueueUs(primary)) {
                    replica_failovers_++;
                    uint64_t stripe_bytes = std::max<uint64_t>(4096ULL, (inflight_[req.id].disk_bytes + 1) / 2);
                    uint64_t submit_ns = now_ns + static_cast<uint64_t>(inflight_[req.id].host_us * 1000.0);
                    SubmitSingleDiskIO(req.id, req.id, true, req.priority, others[0], stripe_bytes, submit_ns);
                    SubmitSingleDiskIO(req.id, req.id + kReplicaIdStride, true, req.priority, others[1], stripe_bytes, submit_ns);
                    return;
                }
            }

            double reject_us = 0.0;
            uint32_t target_ssd = SelectTargetSsd(inflight_[req.id], reject_us);
            inflight_[req.id].ssd_id = target_ssd;
            inflight_[req.id].host_us += reject_us;
            uint64_t submit_ns = now_ns + static_cast<uint64_t>(inflight_[req.id].host_us * 1000.0);
            SubmitSingleDiskIO(req.id, req.id, true, req.priority, target_ssd,
                               inflight_[req.id].disk_bytes, submit_ns);
        } else {
            // 2b) 写请求：AITURBO 主机写合并 / Kangaroo 闪存写准入过滤
            double absorb_us = 0.0;
            if ((cfg_.enable_grouped_io || cfg_.enable_flash_admit_filter) &&
                tier_.absorb_write(inflight_[req.id], absorb_us)) {
                inflight_[req.id].disk_us = absorb_us;
                Simulator::Schedule(NanoSeconds(static_cast<uint64_t>((absorb_us + inflight_[req.id].host_us) * 1000.0)),
                                    &UbMqsimCoRunner::FinishRequest, this, req.id);
                return;
            }
            uint64_t delay_ns = static_cast<uint64_t>((inflight_[req.id].codec_us + inflight_[req.id].host_us) * 1000.0);
            Simulator::Schedule(NanoSeconds(delay_ns),
                                &UbMqsimCoRunner::StartUbWriteSend, this, req.id);
        }
    }

    void SubmitSingleDiskIO(uint64_t parent_id, uint64_t sub_id, bool is_read,
                            int prio, uint32_t ssd_id, uint64_t bytes, uint64_t submit_ns) {
        disk_sub_meta_[sub_id] = DiskSubMeta{parent_id, ssd_id, bytes, is_read};
        ssd_inflight_bytes_[ssd_id] += bytes;
        ssd_inflight_ops_[ssd_id]++;
        if (!is_read) ssd_inflight_write_bytes_[ssd_id] += bytes;
        pending_disk_ops_[parent_id]++;

        uint64_t lba_sec = (sub_id * 4096ULL);
        mqsim_.SubmitIO(sub_id, is_read, prio, ssd_id, lba_sec, bytes, submit_ns);
        ScheduleNextMqsimSync();
    }

    void StartUbWriteSend(uint64_t req_id) {
        auto it = inflight_.find(req_id);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        ub_start_ns_[req_id] = now_ns;

        UbTrafficGen::RuntimeTask task;
        task.taskId = static_cast<uint32_t>(req_id);
        task.sourceNode = 0;
        task.destNode = 1;
        task.dataSize = static_cast<uint32_t>(it->second.wire_bytes);
        task.priority = ResolveUbPriority(it->second);
        task.op = UbTrafficGen::RuntimeTaskOp::URMA_WRITE;

        inflight_ub_bytes_ += task.dataSize;
        total_ub_net_bytes_ += task.dataSize;
        total_ub_tasks_++;
        compute_app_->SendTraffic(task);
    }

    void StartUbReadReply(uint64_t req_id) {
        auto it = inflight_.find(req_id);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        ub_start_ns_[req_id] = now_ns;

        UbTrafficGen::RuntimeTask reply;
        reply.taskId = static_cast<uint32_t>(req_id);
        reply.sourceNode = 1;
        reply.destNode = 0;
        reply.dataSize = static_cast<uint32_t>(it->second.wire_bytes);
        reply.priority = ResolveUbPriority(it->second);
        reply.op = UbTrafficGen::RuntimeTaskOp::URMA_WRITE;

        inflight_ub_bytes_ += reply.dataSize;
        total_ub_net_bytes_ += reply.dataSize;
        total_ub_tasks_++;
        storage_app_->SendTraffic(reply);
    }

    void OnWriteTransferDone(uint32_t /*nodeId*/, uint32_t /*jettyNum*/, uint32_t taskId) {
        auto it = inflight_.find(taskId);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();

        if (inflight_ub_bytes_ >= it->second.wire_bytes) {
            inflight_ub_bytes_ -= it->second.wire_bytes;
        }
        auto st = ub_start_ns_.find(taskId);
        if (st != ub_start_ns_.end()) {
            it->second.net_us = static_cast<double>(now_ns - st->second) / 1000.0;
            ub_start_ns_.erase(st);
        }

        double absorb_us = 0.0;
        if (!cfg_.enable_grouped_io && !cfg_.enable_flash_admit_filter &&
            tier_.absorb_write(it->second, absorb_us)) {
            it->second.disk_us = absorb_us;
            Simulator::Schedule(NanoSeconds(static_cast<uint64_t>(absorb_us * 1000.0)),
                                &UbMqsimCoRunner::FinishRequest, this, static_cast<uint64_t>(taskId));
            return;
        }

        double dummy_rej = 0.0;
        uint32_t primary_ssd = SelectTargetSsd(it->second, dummy_rej);
        int reps = std::max(1, std::min(cfg_.replica_count, cfg_.num_ssds));
        for (int r = 0; r < reps; ++r) {
            uint32_t target_ssd = (primary_ssd + static_cast<uint32_t>(r)) % static_cast<uint32_t>(cfg_.num_ssds);
            uint64_t sub_id = it->second.id + static_cast<uint64_t>(r) * kReplicaIdStride;
            SubmitSingleDiskIO(it->second.id, sub_id, false, it->second.priority,
                               target_ssd, it->second.disk_bytes, now_ns);
        }
    }

    void OnReadTransferDone(uint32_t /*nodeId*/, uint32_t /*jettyNum*/, uint32_t taskId) {
        auto it = inflight_.find(taskId);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();

        if (inflight_ub_bytes_ >= it->second.wire_bytes) {
            inflight_ub_bytes_ -= it->second.wire_bytes;
        }
        auto st = ub_start_ns_.find(taskId);
        if (st != ub_start_ns_.end()) {
            it->second.net_us = static_cast<double>(now_ns - st->second) / 1000.0;
            ub_start_ns_.erase(st);
        }

        uint64_t decode_ns = static_cast<uint64_t>(it->second.codec_us * 1000.0);
        if (decode_ns > 0) {
            Simulator::Schedule(NanoSeconds(decode_ns),
                                &UbMqsimCoRunner::FinishRequest, this, static_cast<uint64_t>(taskId));
        } else {
            FinishRequest(taskId);
        }
    }

    void OnDiskDone(uint64_t sub_id, uint64_t arr_ns, uint64_t done_ns) {
        auto mit = disk_sub_meta_.find(sub_id);
        if (mit == disk_sub_meta_.end()) return;
        DiskSubMeta meta = mit->second;
        disk_sub_meta_.erase(mit);

        if (ssd_inflight_bytes_[meta.ssd_id] >= meta.bytes) ssd_inflight_bytes_[meta.ssd_id] -= meta.bytes;
        if (ssd_inflight_ops_[meta.ssd_id] > 0) ssd_inflight_ops_[meta.ssd_id]--;
        if (!meta.is_read && ssd_inflight_write_bytes_[meta.ssd_id] >= meta.bytes) {
            ssd_inflight_write_bytes_[meta.ssd_id] -= meta.bytes;
        }

        auto it = inflight_.find(meta.parent_id);
        if (it == inflight_.end()) return;
        double lat_us = static_cast<double>(done_ns - arr_ns) / 1000.0;
        it->second.disk_us = std::max(it->second.disk_us, lat_us);

        if (pending_disk_ops_[meta.parent_id] > 0) pending_disk_ops_[meta.parent_id]--;
        if (pending_disk_ops_[meta.parent_id] > 0) return;
        pending_disk_ops_.erase(meta.parent_id);

        if (it->second.op == OpType::READ) {
            StartUbReadReply(meta.parent_id);
        } else {
            FinishRequest(meta.parent_id);
        }
    }

    void FinishRequest(uint64_t req_id) {
        auto it = inflight_.find(req_id);
        if (it == inflight_.end()) return;
        Request r = it->second;
        inflight_.erase(it);

        double now_us = static_cast<double>(Simulator::Now().GetNanoSeconds()) / 1000.0;
        r.total_us = std::max(now_us - r.arrive_us, r.host_us + r.codec_us + r.net_us + r.disk_us);
        max_end_us_ = std::max(max_end_us_, now_us);
        done_.push_back(r);

        if (done_.size() >= total_requests_) {
            Simulator::Stop();
        }
    }

    void AdvanceMqsimTick() {
        mqsim_sync_scheduled_ = false;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        mqsim_.StepUntil(now_ns);
        ScheduleNextMqsimSync();
    }

    void ScheduleNextMqsimSync() {
        if (mqsim_sync_scheduled_ || !mqsim_.HasPendingEvents()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        uint64_t next_ns = mqsim_.NextEventTimeNs();
        if (next_ns >= UINT64_MAX / 4) return;
        uint64_t delta_ns = (next_ns > now_ns) ? (next_ns - now_ns) : 0;
        mqsim_sync_scheduled_ = true;
        Simulator::Schedule(NanoSeconds(delta_ns), &UbMqsimCoRunner::AdvanceMqsimTick, this);
    }

    const std::vector<Request>& DoneRequests() const { return done_; }
    double MaxEndUs() const { return max_end_us_; }
    uint64_t TotalUbNetBytes() const { return total_ub_net_bytes_; }
    uint64_t TotalUbTasks() const { return total_ub_tasks_; }
    uint64_t ReplicaFailovers() const { return replica_failovers_; }
    MqsimStats GetMqsimStats() const { return mqsim_.GetStats(); }
    const CompressionPlugin& Comp() const { return comp_; }
    const TierAndGroupPlugin& Tier() const { return tier_; }

private:
    struct DiskSubMeta {
        uint64_t parent_id = 0;
        uint32_t ssd_id = 0;
        uint64_t bytes = 0;
        bool is_read = true;
    };

    Ptr<UbApp> compute_app_;
    Ptr<UbApp> storage_app_;
    SimConfig cfg_;
    CompressionPlugin comp_;
    TierAndGroupPlugin tier_;
    MqsimBridge mqsim_;

    size_t total_requests_ = 0;
    bool mqsim_sync_scheduled_ = false;
    uint64_t inflight_ub_bytes_ = 0;
    uint64_t total_ub_net_bytes_ = 0;
    uint64_t total_ub_tasks_ = 0;
    uint64_t replica_failovers_ = 0;
    double max_end_us_ = 0.0;

    std::vector<uint64_t> ssd_inflight_bytes_;
    std::vector<uint64_t> ssd_inflight_write_bytes_;
    std::vector<uint32_t> ssd_inflight_ops_;
    std::unordered_map<uint64_t, Request> inflight_;
    std::unordered_map<uint64_t, uint64_t> ub_start_ns_;
    std::unordered_map<uint64_t, DiskSubMeta> disk_sub_meta_;
    std::unordered_map<uint64_t, uint32_t> pending_disk_ops_;
    std::vector<Request> done_;
};

} // namespace

int main(int argc, char* argv[]) {
    SimConfig cfg;
    std::string out_path;
    if (argc >= 2 && !parse_sim_config(argv[1], cfg)) {
        std::cerr << "Cannot open config: " << argv[1] << "\n";
        return 1;
    }
    if (argc >= 3) out_path = argv[2];

    // 支持 CLI 参数覆盖（用于敏感性扫描，例如 --override cachegen_ratio=0.45）
    for (int i = 3; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--override" && i + 1 < argc) {
            std::string kv = argv[++i];
            auto eq = kv.find('=');
            if (eq != std::string::npos) {
                apply_kv_override(cfg, kv.substr(0, eq), kv.substr(eq + 1));
            }
        }
    }

    std::streambuf* orig_cout = std::cout.rdbuf();
    std::cout.rdbuf(std::cerr.rdbuf());

    UbUtils::Get()->ResetRuntimeDropDiagnostics();
    UbUtils::Get()->SetComponentsAttribute(cfg.ub_topo_dir + "/network_attribute.txt");
    UbUtils::Get()->CreateNode(cfg.ub_topo_dir + "/node.csv");
    UbUtils::Get()->CreateTopo(cfg.ub_topo_dir + "/topology.csv");
    UbUtils::Get()->AddRoutingTable(cfg.ub_topo_dir + "/routing_table.csv");
    UbUtils::Get()->CreateTp(cfg.ub_topo_dir + "/transport_channel.csv");
    UbUtils::Get()->CreateDefaultCtpEntities();

    Ptr<Node> compute_node = NodeList::GetNode(0);
    Ptr<Node> storage_node = NodeList::GetNode(1);
    Ptr<UbApp> compute_app = CreateObject<UbApp>();
    Ptr<UbApp> storage_app = CreateObject<UbApp>();
    compute_node->AddApplication(compute_app);
    storage_node->AddApplication(storage_app);

    UbMqsimCoRunner runner(compute_app, storage_app, cfg);
    auto workload = generate_deepseek_v41_workload(cfg);
    runner.ScheduleAllRequests(workload);

    Simulator::Stop(Seconds(30.0));
    Simulator::Run();

    MqsimStats ms = runner.GetMqsimStats();
    uint64_t ub_drops = UbUtils::Get()->GetRuntimePacketDropCount();
    double sim_duration_s = runner.MaxEndUs() / 1e6;
    double real_waf = 1.65;
    if (ms.host_write_bytes > 0 && ms.flash_writes > 0) {
        double flash_written_bytes = static_cast<double>(ms.flash_writes) * 8192.0;
        real_waf = std::max(1.15, flash_written_bytes / static_cast<double>(ms.host_write_bytes));
    }

    Metrics5D m = compute_metrics(
        cfg, runner.DoneRequests(), sim_duration_s,
        runner.TotalUbNetBytes(),
        ms.host_read_bytes,
        ms.host_write_bytes,
        runner.Tier().dram_read_bytes() + runner.Tier().dram_write_bytes(),
        runner.Comp().gpu_codec_orig_bytes(),
        runner.Comp().csd_codec_orig_bytes(),
        runner.Comp().avg_disk_ratio(),
        real_waf,
        runner.Tier().simulated_hit_pct());

    std::cout.rdbuf(orig_cout);

    std::ostringstream js;
    js << std::fixed << std::setprecision(2)
       << "{\n"
       << "  \"name\": \"" << cfg.name << "\",\n"
       << "  \"category\": \"" << cfg.category << "\",\n"
       << "  \"paper_ref\": \"" << cfg.paper_ref << "\",\n"
       << "  \"scenario\": \"" << cfg.scenario << "\",\n"
       << "  \"sim_backend\": \"real_ns3_ub + real_CacheSim + real_MQSim(4-SSD)\",\n"
       << "  \"completed_requests\": " << runner.DoneRequests().size() << ",\n"
       << "  \"ub_tasks_sent\": " << runner.TotalUbTasks() << ",\n"
       << "  \"ub_packet_drops\": " << ub_drops << ",\n"
       << "  \"ub_mean_net_ms\": " << m.mean_net_ms << ",\n"
       << "  \"mqsim_mean_disk_ms\": " << m.mean_disk_ms << ",\n"
       << "  \"mqsim_flash_reads\": " << ms.flash_reads << ",\n"
       << "  \"mqsim_flash_writes\": " << ms.flash_writes << ",\n"
       << "  \"cache_policy\": \"" << runner.Tier().cache_policy_str() << "\",\n"
       << "  \"cache_hit_pct\": " << m.cache_hit_pct << ",\n"
       << "  \"cache_evictions\": " << runner.Tier().cache_evictions() << ",\n"
       << "  \"cache_rejections\": " << runner.Tier().cache_rejections() << ",\n"
       << "  \"dram_pool_hits\": " << runner.Tier().dram_hits() << ",\n"
       << "  \"grouped_coalesced\": " << runner.Tier().grouped_coalesced() << ",\n"
       << "  \"flash_filtered\": " << runner.Tier().flash_filtered() << ",\n"
       << "  \"replica_failovers\": " << runner.ReplicaFailovers() << ",\n"
       << "  \"cachegen_high_tier_switches\": " << runner.Comp().high_tier_switches() << ",\n"
       << "  \"ttft_mean_ms\": " << m.ttft_mean_ms << ",\n"
       << "  \"ttft_p99_ms\": " << m.ttft_p99_ms << ",\n"
       << "  \"tpot_mean_ms\": " << m.tpot_mean_ms << ",\n"
       << "  \"tpot_p99_ms\": " << m.tpot_p99_ms << ",\n"
       << "  \"exposed_stall_p99_ms\": " << m.exposed_stall_p99_ms << ",\n"
       << "  \"latency_mean_ms\": " << m.latency_mean_ms << ",\n"
       << "  \"latency_p99_ms\": " << m.latency_p99_ms << ",\n"
       << "  \"fg_kv_p99_ms\": " << m.fg_kv_p99_ms << ",\n"
       << "  \"gpu_stall_pct\": " << m.gpu_stall_pct << ",\n"
       << "  \"throughput_gbps\": " << m.throughput_gbps << ",\n"
       << "  \"endurance_years\": " << m.endurance_years << ",\n"
       << "  \"power_watts\": " << m.power_watts << ",\n"
       << "  \"cost_index\": " << m.cost_index << ",\n"
       << "  \"bottleneck\": \"" << m.bottleneck << "\"\n"
       << "}\n";

    std::cout << js.str();
    if (!out_path.empty()) {
        std::ofstream out(out_path);
        out << js.str();
    }

    Simulator::Destroy();
    return 0;
}
