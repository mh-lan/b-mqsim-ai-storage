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

static bool parse_config(const std::string& path, SimConfig& cfg) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = line.substr(0, colon);
        std::string v = line.substr(colon + 1);
        auto trim = [](std::string s) {
            std::string out;
            for (char c : s) {
                if (c != ' ' && c != '\t' && c != '"' && c != ',' && c != '\r') out += c;
            }
            return out;
        };
        k = trim(k); v = trim(v);
        if (k == "name") cfg.name = v;
        else if (k == "paper_ref") cfg.paper_ref = v;
        else if (k == "num_requests") cfg.num_requests = std::stoi(v);
        else if (k == "arrival_step_us") cfg.arrival_step_us = std::stod(v);
        else if (k == "num_ub_paths") cfg.num_ub_paths = std::stoi(v);
        else if (k == "enable_multipath") cfg.enable_multipath = (v == "true");
        else if (k == "chunk_bytes") cfg.chunk_bytes = std::stoull(v);
        else if (k == "enable_priority") cfg.enable_priority = (v == "true");
        else if (k == "enable_preempt_gc") cfg.enable_preempt_gc = (v == "true");
        else if (k == "enable_cachegen") cfg.enable_cachegen = (v == "true");
        else if (k == "cachegen_ratio") cfg.cachegen_ratio = std::stod(v);
        else if (k == "cachegen_high_ratio") cfg.cachegen_high_ratio = std::stod(v);
        else if (k == "cachegen_gbps") cfg.cachegen_gbps = std::stod(v);
        else if (k == "cachegen_high_gbps") cfg.cachegen_high_gbps = std::stod(v);
        else if (k == "cachegen_pj_per_byte") cfg.cachegen_pj_per_byte = std::stod(v);
        else if (k == "cachegen_congestion_us") cfg.cachegen_congestion_us = std::stod(v);
        else if (k == "cachegen_hw_cost_add") cfg.cachegen_hw_cost_add = std::stod(v);
        else if (k == "enable_mooncake_pool") cfg.enable_mooncake_pool = (v == "true");
        else if (k == "dram_hit_ratio") cfg.dram_hit_ratio = std::stod(v);
        else if (k == "dram_access_us") cfg.dram_access_us = std::stod(v);
        else if (k == "dram_static_power_w") cfg.dram_static_power_w = std::stod(v);
        else if (k == "dram_cost_add") cfg.dram_cost_add = std::stod(v);
    }
    return true;
}

int main(int argc, char** argv) {
    SimConfig cfg;
    std::string out_path;
    if (argc >= 2 && !parse_config(argv[1], cfg)) {
        std::cerr << "Cannot open config: " << argv[1] << "\n";
        return 1;
    }
    if (argc >= 3) out_path = argv[2];

    UbNetworkAdapter ub_net(cfg);
    CacheGenPlugin cachegen(cfg);
    MooncakePoolPlugin mooncake(cfg);
    MqsimBridge mqsim;

    // 真实 MQSim 初始化：32GB 缩容盘（128 blocks/plane，保留 8通道×4片×2Die×2Plane 全并行度）
    mqsim.Init(cfg.enable_priority, cfg.enable_preempt_gc, 128);

    std::unordered_map<uint64_t, Request> req_map;
    std::vector<Request> done;
    done.reserve(cfg.num_requests);
    double max_end_us = 0.0;

    // 真实 MQSim 盘完成回调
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

    // 统一 AI KV-Cache + 检查点混合负载：75% 前台 KV 读 (512KB) + 25% 后台写 (1MB)
    double now_us = 0.0;
    for (int i = 0; i < cfg.num_requests; ++i) {
        Request r;
        r.id = static_cast<uint64_t>(i + 1);
        bool is_bg_write = (i % 4 == 3);
        r.op = is_bg_write ? OpType::WRITE : OpType::READ;
        r.priority = is_bg_write ? 2 : 0;
        r.orig_bytes = is_bg_write ? (1ULL << 20) : (512ULL << 10);
        r.payload_bytes = r.orig_bytes;
        r.arrive_us = now_us;
        r.compute_mask_us = 1500.0; // 前台 GPU 掩盖窗口 1.5ms

        // 1) CacheGen 插件：感知当前网络排队，自适应压缩改写 payload_bytes
        cachegen.apply(r, now_us, ub_net.estimated_queue_us(now_us));

        // 2) Mooncake 热内存池判定：命中 DRAM/UB 池则直接服务，旁路底层 MQSim SSD
        double dram_lat_us = 0.0;
        if (mooncake.try_hit_dram(r, dram_lat_us) || mooncake.absorb_write_in_dram(r, dram_lat_us)) {
            r.disk_us = dram_lat_us;
            r.net_us  = ub_net.transfer_us(r, now_us + r.codec_us + dram_lat_us, r.payload_bytes);
            r.total_us = r.codec_us + r.disk_us + r.net_us;
            max_end_us = std::max(max_end_us, r.arrive_us + r.total_us);
            done.push_back(r);
            now_us += cfg.arrival_step_us;
            continue;
        }

        // 3) 未命中内存池的温冷请求进入真实 MQSim SSD
        double submit_disk_us = now_us;
        if (r.op == OpType::WRITE) {
            r.net_us = ub_net.transfer_us(r, now_us + r.codec_us, r.payload_bytes);
            submit_disk_us = now_us + r.codec_us + r.net_us;
        }
        req_map[r.id] = r;

        uint64_t lba_sec = (r.id * 2048ULL);
        uint64_t submit_ns = static_cast<uint64_t>(submit_disk_us * 1000.0);
        mqsim.SubmitIO(r.id, r.op == OpType::READ, r.priority, lba_sec, r.payload_bytes, submit_ns);
        mqsim.StepUntil(static_cast<uint64_t>(now_us * 1000.0));
        now_us += cfg.arrival_step_us;
    }

    // 推进剩余所有在途 MQSim 请求完成
    mqsim.StepUntil(UINT64_MAX / 2);

    MqsimStats ms = mqsim.GetStats();
    double sim_duration_s = max_end_us / 1e6;
    double real_waf = 1.65; // 基础稳态 WAF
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
       << "  \"sim_backend\": \"real_MQSim + ub_net\",\n"
       << "  \"completed_requests\": " << done.size() << ",\n"
       << "  \"mqsim_flash_reads\": " << ms.flash_reads << ",\n"
       << "  \"mqsim_flash_writes\": " << ms.flash_writes << ",\n"
       << "  \"dram_pool_hits\": " << mooncake.dram_hits() << ",\n"
       << "  \"cachegen_high_tier_switches\": " << cachegen.high_tier_switches() << ",\n"
       << "  \"latency_mean_ms\": " << m.latency_mean_ms << ",\n"
       << "  \"latency_p99_ms\": " << m.latency_p99_ms << ",\n"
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
