// SPDX-License-Identifier: GPL-2.0-only
// 真实 open-usim/ns-3-ub (5层UB包级协议栈) + 真实 CMU-SAFARI/MQSim (4盘32通道TLC池) 单进程联合仿真主程序
// 基准场景：Llama3-70B (TP=8) 8-GPU 节点（Mooncake FAST'25 KV 读 + MLPerf Storage v2.0 Checkpoint 写/冷校验读）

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

class UbMqsimCoRunner {
public:
    UbMqsimCoRunner(Ptr<UbApp> compute_app, Ptr<UbApp> storage_app, const SimConfig& cfg)
        : compute_app_(compute_app), storage_app_(storage_app), cfg_(cfg),
          cachegen_(cfg), mooncake_(cfg) {

        // 1. 初始化真实 MQSim 4-SSD 通道隔离池（32 通道 / 256 并行面，64 blocks/plane = 32GB 缩容）
        mqsim_.Init(cfg_.enable_priority, cfg_.enable_preempt_gc,
                    static_cast<uint32_t>(cfg_.num_ssds), 64);
        mqsim_.SetDoneCallback([this](uint64_t req_id, uint64_t arr_ns, uint64_t done_ns) {
            OnDiskDone(req_id, arr_ns, done_ns);
        });

        // 2. 将多路径/包喷洒策略直接下发给原生 ns-3-ub UbApp（零修改底层 UB 协议栈）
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

        // 3. 绑定原生 ns-3-ub WQE 传输完成通知：
        //    - compute_app_ 完成通知 = 写请求从 8-GPU 节点经 UB 抵达存储节点
        //    - storage_app_ 完成通知 = 读请求数据从存储节点经 UB 回传至 8-GPU 节点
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
        for (const auto& req : workload) {
            Simulator::Schedule(NanoSeconds(static_cast<uint64_t>(req.arrive_us * 1000.0)),
                                &UbMqsimCoRunner::OnRequestArrive, this, req);
        }
    }

    // 实时读取 ns-3-ub 交换机 VOQ 缓存 + 端侧在途字节，折算当前 UB 排队时长供 CacheGen 动态切档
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

    uint8_t ResolveUbPriority(const Request& req) const {
        // 开启高低优时：前台 KV-Cache 读走 VL 1（UB 交换机 SP 严格高优），后台 Checkpoint 写/冷校验走 VL 7
        // 基线关闭优先级时：所有流量共用 VL 7（与真实 UB 交换机单队列竞争一致）
        if (cfg_.enable_priority && req.priority == 0) return 1;
        return 7;
    }

    void OnRequestArrive(Request req) {
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        double now_us = static_cast<double>(now_ns) / 1000.0;

        // 1) CacheGen 插件：读取实时 ns-3-ub 队列深度，自适应压缩并改写 payload_bytes
        cachegen_.apply(req, now_us, EstimateUbQueueUs());
        inflight_[req.id] = req;

        if (req.op == OpType::READ) {
            // 2a) 读请求：先查 Mooncake 512GB DRAM/UB 热内存池（仅命中前台热 KV 前缀）
            double dram_lat_us = 0.0;
            if (mooncake_.try_hit_dram(inflight_[req.id], dram_lat_us)) {
                inflight_[req.id].disk_us = dram_lat_us;
                Simulator::Schedule(NanoSeconds(static_cast<uint64_t>(dram_lat_us * 1000.0)),
                                    &UbMqsimCoRunner::StartUbReadReply, this, req.id);
                return;
            }
            // 未命中内存池：进入真实 4-SSD MQSim 盘池
            uint64_t lba_sec = req.id * 4096ULL;
            mqsim_.SubmitIO(req.id, true, req.priority, req.ssd_id,
                            lba_sec, inflight_[req.id].payload_bytes, now_ns);
            ScheduleNextMqsimSync();
        } else {
            // 2b) 写请求：先经 GPU 编码延迟（若启用 CacheGen），再由 Node 0 发起真实 ns-3-ub URMA_WRITE
            uint64_t delay_ns = static_cast<uint64_t>(inflight_[req.id].codec_us * 1000.0);
            Simulator::Schedule(NanoSeconds(delay_ns),
                                &UbMqsimCoRunner::StartUbWriteSend, this, req.id);
        }
    }

    void StartUbWriteSend(uint64_t req_id) {
        auto it = inflight_.find(req_id);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();
        ub_start_ns_[req_id] = now_ns;

        UbTrafficGen::RuntimeTask task;
        task.taskId = static_cast<uint32_t>(req_id);
        task.sourceNode = 0; // 8-GPU Compute
        task.destNode = 1;   // 4-SSD Storage Pool
        task.dataSize = static_cast<uint32_t>(it->second.payload_bytes);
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
        reply.sourceNode = 1; // 4-SSD Storage Pool
        reply.destNode = 0;   // 8-GPU Compute
        reply.dataSize = static_cast<uint32_t>(it->second.payload_bytes);
        reply.priority = ResolveUbPriority(it->second);
        reply.op = UbTrafficGen::RuntimeTaskOp::URMA_WRITE;

        inflight_ub_bytes_ += reply.dataSize;
        total_ub_net_bytes_ += reply.dataSize;
        total_ub_tasks_++;
        storage_app_->SendTraffic(reply);
    }

    // 真实 ns-3-ub 回调：写请求抵达存储节点 -> 判定 DRAM 写缓冲吸收或提交真实 MQSim 4-SSD 落盘
    void OnWriteTransferDone(uint32_t /*nodeId*/, uint32_t /*jettyNum*/, uint32_t taskId) {
        auto it = inflight_.find(taskId);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();

        if (inflight_ub_bytes_ >= it->second.payload_bytes) {
            inflight_ub_bytes_ -= it->second.payload_bytes;
        }
        auto st = ub_start_ns_.find(taskId);
        if (st != ub_start_ns_.end()) {
            it->second.net_us = static_cast<double>(now_ns - st->second) / 1000.0;
            ub_start_ns_.erase(st);
        }

        double dram_lat_us = 0.0;
        if (mooncake_.absorb_write_in_dram(it->second, dram_lat_us)) {
            it->second.disk_us = dram_lat_us;
            Simulator::Schedule(NanoSeconds(static_cast<uint64_t>(dram_lat_us * 1000.0)),
                                &UbMqsimCoRunner::FinishRequest, this, static_cast<uint64_t>(taskId));
            return;
        }

        uint64_t lba_sec = it->second.id * 4096ULL;
        mqsim_.SubmitIO(it->second.id, false, it->second.priority, it->second.ssd_id,
                        lba_sec, it->second.payload_bytes, now_ns);
        ScheduleNextMqsimSync();
    }

    // 真实 ns-3-ub 回调：读请求数据经 UB 回传至 8-GPU 节点 -> 加上 GPU 解码延迟后完工
    void OnReadTransferDone(uint32_t /*nodeId*/, uint32_t /*jettyNum*/, uint32_t taskId) {
        auto it = inflight_.find(taskId);
        if (it == inflight_.end()) return;
        uint64_t now_ns = Simulator::Now().GetNanoSeconds();

        if (inflight_ub_bytes_ >= it->second.payload_bytes) {
            inflight_ub_bytes_ -= it->second.payload_bytes;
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

    // 真实 MQSim 回调：NAND 闪存读/写完成
    void OnDiskDone(uint64_t req_id, uint64_t arr_ns, uint64_t done_ns) {
        auto it = inflight_.find(req_id);
        if (it == inflight_.end()) return;
        it->second.disk_us = static_cast<double>(done_ns - arr_ns) / 1000.0;

        if (it->second.op == OpType::READ) {
            StartUbReadReply(req_id);
        } else {
            FinishRequest(req_id);
        }
    }

    void FinishRequest(uint64_t req_id) {
        auto it = inflight_.find(req_id);
        if (it == inflight_.end()) return;
        Request r = it->second;
        inflight_.erase(it);

        double now_us = static_cast<double>(Simulator::Now().GetNanoSeconds()) / 1000.0;
        r.total_us = std::max(now_us - r.arrive_us, r.codec_us + r.net_us + r.disk_us);
        max_end_us_ = std::max(max_end_us_, now_us);
        done_.push_back(r);

        if (done_.size() >= total_requests_) {
            // 所有业务请求已完工，停止 ns-3 主循环（避免交换机死锁检测定时器无限空转）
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
    MqsimStats GetMqsimStats() const { return mqsim_.GetStats(); }
    const CacheGenPlugin& CacheGen() const { return cachegen_; }
    const MooncakePoolPlugin& Mooncake() const { return mooncake_; }

private:
    Ptr<UbApp> compute_app_;
    Ptr<UbApp> storage_app_;
    SimConfig cfg_;
    CacheGenPlugin cachegen_;
    MooncakePoolPlugin mooncake_;
    MqsimBridge mqsim_;

    size_t total_requests_ = 0;
    bool mqsim_sync_scheduled_ = false;
    uint64_t inflight_ub_bytes_ = 0;
    uint64_t total_ub_net_bytes_ = 0;
    uint64_t total_ub_tasks_ = 0;
    double max_end_us_ = 0.0;

    std::unordered_map<uint64_t, Request> inflight_;
    std::unordered_map<uint64_t, uint64_t> ub_start_ns_;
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

    // 静默标准输出中的 UB setup 进度行，保持 JSON 输出干净（重定向至 stderr）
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
    auto workload = generate_llama3_70b_workload(cfg);
    runner.ScheduleAllRequests(workload);

    // 运行真实 ns-3-ub + MQSim 联合离散事件仿真（保护上限 30s 仿真时间）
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
        runner.Mooncake().dram_read_bytes() + runner.Mooncake().dram_write_bytes(),
        runner.CacheGen().total_orig_bytes(),
        runner.CacheGen().avg_ratio(),
        real_waf);

    std::cout.rdbuf(orig_cout);

    std::ostringstream js;
    js << std::fixed << std::setprecision(2)
       << "{\n"
       << "  \"name\": \"" << cfg.name << "\",\n"
       << "  \"paper_ref\": \"" << cfg.paper_ref << "\",\n"
       << "  \"scenario\": \"" << cfg.scenario << "\",\n"
       << "  \"sim_backend\": \"real_ns3_ub + real_MQSim(4-SSD)\",\n"
       << "  \"completed_requests\": " << runner.DoneRequests().size() << ",\n"
       << "  \"ub_tasks_sent\": " << runner.TotalUbTasks() << ",\n"
       << "  \"ub_packet_drops\": " << ub_drops << ",\n"
       << "  \"ub_mean_net_ms\": " << m.mean_net_ms << ",\n"
       << "  \"mqsim_mean_disk_ms\": " << m.mean_disk_ms << ",\n"
       << "  \"mqsim_flash_reads\": " << ms.flash_reads << ",\n"
       << "  \"mqsim_flash_writes\": " << ms.flash_writes << ",\n"
       << "  \"dram_pool_hits\": " << runner.Mooncake().dram_hits() << ",\n"
       << "  \"cachegen_high_tier_switches\": " << runner.CacheGen().high_tier_switches() << ",\n"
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
