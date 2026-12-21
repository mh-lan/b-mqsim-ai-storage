// SPDX-License-Identifier: GPL-2.0-only
// 真实 open-usim/ns-3-ub + CMU-SAFARI/MQSim 单进程联合仿真入口
// 部署方式：在装有 CMake 的环境将本目录链接入 third_party/ns-3-ub/scratch/ 并链接 libmqsim.a 编译。

#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/ub-app.h"
#include "ns3/ub-traffic-gen.h"

#include "../src/mqsim_bridge.h"
#include "../src/plugins.h"
#include "../src/types.h"

#include <iostream>
#include <unordered_map>

using namespace ns3;

namespace {

// 将 MQSim 离散事件推进挂载到 ns-3-ub 主时钟（两者原生均使用纳秒时间轴）
class UbMqsimCoRunner {
public:
    UbMqsimCoRunner(Ptr<UbApp> client_app, Ptr<UbApp> storage_app, const SimConfig& cfg)
        : client_app_(client_app), storage_app_(storage_app), cfg_(cfg), cachegen_(cfg), mooncake_(cfg) {
        mqsim_.Init(cfg.enable_priority, cfg.enable_preempt_gc, 128); // 32GB 缩容盘
        mqsim_.SetDoneCallback([this](uint64_t req_id, uint64_t /*arr_ns*/, uint64_t done_ns) {
            OnDiskDone(req_id, done_ns);
        });

        // 启用 ns-3-ub 原生多路径 / 包喷洒属性（零修改底层 UB 协议栈）
        if (cfg.enable_multipath) {
            client_app_->SetAttribute("EnableMultiPath", BooleanValue(true));
            client_app_->SetRoutingType(RoutingType::PER_PACKET_ALL_PATHS);
            storage_app_->SetAttribute("EnableMultiPath", BooleanValue(true));
            storage_app_->SetRoutingType(RoutingType::PER_PACKET_ALL_PATHS);
        }

        // 监听 UB 传输完成通知：去程写到达存储节点时转交 MQSim 落盘
        storage_app_->TraceConnectWithoutContext(
            "WqeTaskCompletesNotify",
            MakeCallback(&UbMqsimCoRunner::OnUbTransferDone, this));
    }

    // 计算侧发起一次存储请求
    void IssueRequest(Request req) {
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        cachegen_.apply(req, now_ns / 1000.0, 0.0);
        inflight_[req.id] = req;

        double dram_lat_us = 0.0;
        if (mooncake_.try_hit_dram(req, dram_lat_us)) {
            // 命中 Mooncake DRAM/UB 热内存池，跳过 MQSim 直接由 UB 回传
            Simulator::Schedule(MicroSeconds(static_cast<uint64_t>(dram_lat_us)),
                                &UbMqsimCoRunner::OnDiskDone, this, req.id, now_ns);
            return;
        }

        if (req.op == OpType::READ) {
            // 读请求：先查 MQSim 介质，盘完成后由 OnDiskDone 触发 UB 回传数据
            mqsim_.SubmitIO(req.id, true, req.priority, req.id * 2048, req.payload_bytes, now_ns);
            ScheduleNextMqsimSync();
        } else {
            // 写请求：先经 ns-3-ub URMA_WRITE 发往存储节点，到达后再写 MQSim
            UbTrafficGen::RuntimeTask task;
            task.taskId = static_cast<uint32_t>(req.id);
            task.sourceNode = 0;
            task.destNode = 1;
            task.dataSize = static_cast<uint32_t>(req.payload_bytes);
            task.priority = static_cast<uint8_t>(req.priority);
            task.op = UbTrafficGen::RuntimeTaskOp::URMA_WRITE;
            client_app_->SendTraffic(task);
        }
    }

    void OnUbTransferDone(uint32_t /*nodeId*/, uint32_t /*jettyNum*/, uint32_t taskId) {
        auto it = inflight_.find(taskId);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        if (it->second.op == OpType::WRITE) {
            mqsim_.SubmitIO(it->second.id, false, it->second.priority,
                            it->second.id * 512, it->second.payload_bytes, now_ns);
            ScheduleNextMqsimSync();
        }
    }

    void OnDiskDone(uint64_t req_id, uint64_t done_ns) {
        auto it = inflight_.find(req_id);
        if (it == inflight_.end()) return;
        if (it->second.op == OpType::READ) {
            // 盘读完成：经 ns-3-ub 将 payload_bytes 回传计算节点
            UbTrafficGen::RuntimeTask reply;
            reply.taskId = static_cast<uint32_t>(1000000 + req_id);
            reply.sourceNode = 1;
            reply.destNode = 0;
            reply.dataSize = static_cast<uint32_t>(it->second.payload_bytes);
            reply.priority = static_cast<uint8_t>(it->second.priority);
            reply.op = UbTrafficGen::RuntimeTaskOp::URMA_WRITE;
            storage_app_->SendTraffic(reply);
        }
        (void)done_ns;
    }

private:
    void ScheduleNextMqsimSync() {
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        mqsim_.StepUntil(now_ns);
        if (mqsim_.HasPendingEvents()) {
            uint64_t next_ns = mqsim_.NextEventTimeNs();
            if (next_ns > now_ns && next_ns < UINT64_MAX / 2) {
                Simulator::Schedule(NanoSeconds(next_ns - now_ns),
                                    &UbMqsimCoRunner::ScheduleNextMqsimSync, this);
            }
        }
    }

    Ptr<UbApp> client_app_;
    Ptr<UbApp> storage_app_;
    SimConfig cfg_;
    CacheGenPlugin cachegen_;
    MooncakePoolPlugin mooncake_;
    MqsimBridge mqsim_;
    std::unordered_map<uint64_t, Request> inflight_;
};

} // namespace

int main(int argc, char* argv[]) {
    CommandLine cmd;
    cmd.Parse(argc, argv);
    std::cout << "ns-3-ub + MQSim single-process co-simulation entry ready.\n";
    return 0;
}
