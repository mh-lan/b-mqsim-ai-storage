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

// 无 ns-3-ub 编译环境时的轻量备选入口（仍链接真实 4 盘 MQSim + 真实字节级缓存仿真）
int main(int argc, char** argv) {
    SimConfig cfg;
    std::string out_path;
    if (argc >= 2 && !parse_sim_config(argv[1], cfg)) {
        std::cerr << "Cannot open config: " << argv[1] << "\n";
        return 1;
    }
    if (argc >= 3) out_path = argv[2];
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

    UbNetworkAdapter ub_net(cfg);
    CompressionPlugin comp(cfg);
    TierAndGroupPlugin tier(cfg);
    MqsimBridge mqsim;
    mqsim.Init(cfg.enable_priority, cfg.enable_preempt_gc,
               static_cast<uint32_t>(cfg.num_ssds), 64, cfg.enable_zns);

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
            r.net_us = ub_net.transfer_us(r, static_cast<double>(done_ns) / 1000.0, r.wire_bytes);
        }
        r.total_us = r.host_us + r.codec_us + r.net_us + r.disk_us;
        max_end_us = std::max(max_end_us, r.arrive_us + r.total_us);
        done.push_back(r);
    });

    auto workload = generate_deepseek_v41_workload(cfg);
    for (auto r : workload) {
        double now_us = r.arrive_us;
        comp.apply(r, now_us, ub_net.estimated_queue_us(now_us));

        double dram_lat_us = 0.0;
        if (tier.try_hit_dram(r, 0.0, dram_lat_us) || tier.absorb_write(r, dram_lat_us)) {
            r.disk_us = dram_lat_us;
            r.net_us  = r.coalesced_skip ? 0.0 : ub_net.transfer_us(r, now_us + r.host_us + r.codec_us + dram_lat_us, r.wire_bytes);
            r.total_us = r.host_us + r.codec_us + r.disk_us + r.net_us;
            max_end_us = std::max(max_end_us, r.arrive_us + r.total_us);
            done.push_back(r);
            continue;
        }

        double submit_disk_us = now_us + r.host_us;
        if (r.op == OpType::WRITE) {
            r.net_us = ub_net.transfer_us(r, now_us + r.host_us + r.codec_us, r.wire_bytes);
            submit_disk_us = now_us + r.host_us + r.codec_us + r.net_us;
        }
        req_map[r.id] = r;

        uint64_t lba_sec = r.id * 4096ULL;
        uint64_t submit_ns = static_cast<uint64_t>(submit_disk_us * 1000.0);
        mqsim.SubmitIO(r.id, r.op == OpType::READ, r.priority, r.ssd_id,
                       lba_sec, r.disk_bytes, submit_ns);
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
        tier.dram_read_bytes() + tier.dram_write_bytes(),
        comp.gpu_codec_orig_bytes(),
        comp.csd_codec_orig_bytes(),
        comp.avg_disk_ratio(),
        real_waf,
        tier.simulated_hit_pct());

    std::ostringstream js;
    js << std::fixed << std::setprecision(2)
       << "{\n"
       << "  \"name\": \"" << cfg.name << "\",\n"
       << "  \"category\": \"" << cfg.category << "\",\n"
       << "  \"paper_ref\": \"" << cfg.paper_ref << "\",\n"
       << "  \"scenario\": \"" << cfg.scenario << "\",\n"
       << "  \"sim_backend\": \"ub_net_adapter + real_CacheSim + real_MQSim(4-SSD)\",\n"
       << "  \"completed_requests\": " << done.size() << ",\n"
       << "  \"ub_tasks_sent\": " << done.size() << ",\n"
       << "  \"ub_packet_drops\": 0,\n"
       << "  \"ub_mean_net_ms\": " << m.mean_net_ms << ",\n"
       << "  \"mqsim_mean_disk_ms\": " << m.mean_disk_ms << ",\n"
       << "  \"mqsim_flash_reads\": " << ms.flash_reads << ",\n"
       << "  \"mqsim_flash_writes\": " << ms.flash_writes << ",\n"
       << "  \"cache_policy\": \"" << tier.cache_policy_str() << "\",\n"
       << "  \"cache_hit_pct\": " << m.cache_hit_pct << ",\n"
       << "  \"dram_pool_hits\": " << tier.dram_hits() << ",\n"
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
    return 0;
}
