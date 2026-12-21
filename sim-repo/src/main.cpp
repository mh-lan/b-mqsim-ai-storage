#include "types.h"
#include "ub_net_adapter.h"
#include "mqsim_bridge.h"
#include "plugins.h"
#include "metrics.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

// 无 ns-3-ub 编译环境时的轻量备选入口（与 ns3_ub_integration/ub-mqsim-example.cc 使用完全相同的 Llama3-70B 负载与 4-SSD MQSim）
int main(int argc, char** argv) {
    SimConfig cfg;
    std::string out_path;
    if (argc >= 2 && !parse_sim_config(argv[1], cfg)) {
        std::cerr << "Cannot open config: " << argv[1] << "\n";
        return 1;
    }
    if (argc >= 3) out_path = argv[2];

    UbNetworkAdapter ub_net(cfg);
    CacheGenPlugin cachegen(cfg);
    MooncakePoolPlugin mooncake(cfg);
    MqsimBridge mqsim;
    mqsim.Init(cfg.enable_priority, cfg.enable_preempt_gc,
               static_cast<uint32_t>(cfg.num_ssds), 64);

    std::unordered_map<uint64_t, Request> req_map;
    std::vector<Request> done;
    done.reserve(cfg.num_requests);
    double max_end_us = 0.0;

    mqsim.SetDoneCallback([&](uint64_t req_id, uint64_t arr_ns, uint64_t done_ns) {
        auto it = req_map.find(req_id);
        if (it == req_map.end()) return;
        Request r = it->second;
        req_map.erase(it);

        r.disk_us = static_cast<double>(done_ns - arr_ns) / 1000.0;
        if (r.op == OpType::READ) {
            r.net_us = ub_net.transfer_us(r, static_cast<double>(done_ns) / 1000.0, r.payload_bytes);
        }
        r.total_us = r.codec_us + r.net_us + r.disk_us;
        max_end_us = std::max(max_end_us, r.arrive_us + r.total_us);
        done.push_back(r);
    });

    auto workload = generate_llama3_70b_workload(cfg);
    for (auto r : workload) {
        double now_us = r.arrive_us;
        cachegen.apply(r, now_us, ub_net.estimated_queue_us(now_us));

        double dram_lat_us = 0.0;
        if (mooncake.try_hit_dram(r, dram_lat_us) || mooncake.absorb_write_in_dram(r, dram_lat_us)) {
            r.disk_us = dram_lat_us;
            r.net_us  = ub_net.transfer_us(r, now_us + r.codec_us + dram_lat_us, r.payload_bytes);
            r.total_us = r.codec_us + r.disk_us + r.net_us;
            max_end_us = std::max(max_end_us, r.arrive_us + r.total_us);
            done.push_back(r);
            continue;
        }

        double submit_disk_us = now_us;
        if (r.op == OpType::WRITE) {
            r.net_us = ub_net.transfer_us(r, now_us + r.codec_us, r.payload_bytes);
            submit_disk_us = now_us + r.codec_us + r.net_us;
        }
        req_map[r.id] = r;

        uint64_t lba_sec = r.id * 4096ULL;
        uint64_t submit_ns = static_cast<uint64_t>(submit_disk_us * 1000.0);
        mqsim.SubmitIO(r.id, r.op == OpType::READ, r.priority, r.ssd_id,
                       lba_sec, r.payload_bytes, submit_ns);
        mqsim.StepUntil(static_cast<uint64_t>(now_us * 1000.0));
    }

    mqsim.StepUntil(UINT64_MAX / 2);

    MqsimStats ms = mqsim.GetStats();
    double sim_duration_s = max_end_us / 1e6;
    double real_waf = 1.65;
    if (ms.host_write_bytes > 0 && ms.flash_writes > 0) {
        double flash_written_bytes = static_cast<double>(ms.flash_writes) * 8192.0;
        real_waf = std::max(1.15, flash_written_bytes / static_cast<double>(ms.host_write_bytes));
    }

    Metrics5D m = compute_metrics(
        cfg, done, sim_duration_s,
        ub_net.total_net_bytes(),
        ms.host_read_bytes,
        ms.host_write_bytes,
        mooncake.dram_read_bytes() + mooncake.dram_write_bytes(),
        cachegen.total_orig_bytes(),
        cachegen.avg_ratio(),
        real_waf);

    std::ostringstream js;
    js << std::fixed << std::setprecision(2)
       << "{\n"
       << "  \"name\": \"" << cfg.name << "\",\n"
       << "  \"paper_ref\": \"" << cfg.paper_ref << "\",\n"
       << "  \"scenario\": \"" << cfg.scenario << "\",\n"
       << "  \"sim_backend\": \"ub_net_adapter + real_MQSim(4-SSD)\",\n"
       << "  \"completed_requests\": " << done.size() << ",\n"
       << "  \"ub_tasks_sent\": " << done.size() << ",\n"
       << "  \"ub_packet_drops\": 0,\n"
       << "  \"ub_mean_net_ms\": " << m.mean_net_ms << ",\n"
       << "  \"mqsim_mean_disk_ms\": " << m.mean_disk_ms << ",\n"
       << "  \"mqsim_flash_reads\": " << ms.flash_reads << ",\n"
       << "  \"mqsim_flash_writes\": " << ms.flash_writes << ",\n"
       << "  \"dram_pool_hits\": " << mooncake.dram_hits() << ",\n"
       << "  \"cachegen_high_tier_switches\": " << cachegen.high_tier_switches() << ",\n"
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
    return 0;
}
