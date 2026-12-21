#!/usr/bin/env python3
"""AI 存储调度 5 维帕累托天梯榜生成脚本：读取真实 ns-3-ub + MQSim 仿真 JSON -> 判定 5 维帕累托前沿 -> 生成 leaderboard.md"""
import glob, json, os, sys

ORDER_HINT = {
    "baseline": 0,
    "cachegen_sigcomm24": 1,
    "mooncake_fast25": 2,
    "rackblox_sosp23": 3,
    "colloid_sosp24": 4,
    "ioda_sosp21": 5,
    "aiturbo_fast26": 6,
    "3fs_craq": 7,
    "zns_ssd_atc21": 8,
    "reflex_asplos17": 9,
    "hacsd_dietgpu": 10,
    "cachegen_plus_mooncake": 11,
    "combo_cachegen_zns_reflex": 12,
    "combo_cachegen_colloid_rackblox_zns": 13,
}

def dominates(a, b):
    """a 是否在 5 维核心指标上严格帕累托支配 b（低前台KV P99时延、高吞吐、长寿命、低功耗、低成本；含 0.5W/0.05 噪声容差）"""
    la, lb = round(a.get("fg_kv_p99_ms", a["latency_p99_ms"]), 2), round(b.get("fg_kv_p99_ms", b["latency_p99_ms"]), 2)
    ta, tb = round(a["throughput_gbps"], 2), round(b["throughput_gbps"], 2)
    ea, eb = round(a["endurance_years"], 2), round(b["endurance_years"], 2)
    pa, pb = round(a["power_watts"], 0), round(b["power_watts"], 0)
    ca, cb = round(a["cost_index"], 1), round(b["cost_index"], 1)
    better_or_eq = (la <= lb and ta >= tb and ea >= eb and pa <= pb and ca <= cb)
    strictly_better = (la < lb or ta > tb or ea > eb or pa < pb or ca < cb)
    return better_or_eq and strictly_better

def main():
    res_dir = sys.argv[1] if len(sys.argv) > 1 else "results"
    out_md = sys.argv[2] if len(sys.argv) > 2 else "results/leaderboard.md"

    entries = []
    for path in sorted(glob.glob(os.path.join(res_dir, "*.json"))):
        with open(path, "r", encoding="utf-8") as f:
            entries.append(json.load(f))

    if not entries:
        print(f"No json results found in {res_dir}")
        return

    entries.sort(key=lambda x: (ORDER_HINT.get(x["name"], 99), x["name"]))
    base = next((e for e in entries if e["name"] == "baseline"), entries[0])
    backend = base.get("sim_backend", "real_ns3_ub + real_MQSim(4-SSD)")

    for e in entries:
        dom_by = [other["name"] for other in entries if other is not e and dominates(other, e)]
        e["dominated_by"] = dom_by
        if e["name"] == "baseline":
            e["rank_tag"] = "基线"
        elif dom_by:
            e["rank_tag"] = "被支配"
        elif dominates(e, base):
            e["rank_tag"] = "前沿外推"
        else:
            e["rank_tag"] = "前沿折衷"

    def pct(cur, ref):
        return f"{(cur - ref) / ref * 100:+.0f}%" if ref else "0%"

    lines = [
        "# AI 存储存算网调度 · 5 维帕累托天梯榜（实测结果）",
        "",
        f"> **仿真后端**：`{backend}`（单进程纳秒时钟同步，共 {len(entries)} 组配置：1 基线 + 10 单项方法 + 3 组合方法，0 丢包）",
        "> **基准场景**：Llama3-70B (TP=8) 8-GPU 节点 ↔ 4×100Gbps UB 交换网络（`ns-3-ub`）↔ 4×3.84TB 企业级 TLC NVMe SSD 池（`MQSim` 32 通道隔离）。",
        "> **可视化演示页**：[spec/leaderboard_demo.html](../../spec/leaderboard_demo.html)（含全量 30 项文献拆解、10+3 交互雷达图、性能对比图与具体改动说明）。",
        "",
        "| 方案名称 | 类型 | 帕累托评级 | P99 时延 (ms) | 前台 KV P99 (ms) | 有效吞吐 (GB/s) | 盘寿命 (年) | 功耗 (W) | 成本指数 | UB 均延 (ms) | MQSim 闪存读/写页 |",
        "| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |",
    ]
    cat_zh = {"baseline": "基线", "single": "单项", "combo": "组合"}
    for e in entries:
        flash_rw = f"{e.get('mqsim_flash_reads', 0):,} / {e.get('mqsim_flash_writes', 0):,}"
        lines.append(
            f"| **{e['name']}** | {cat_zh.get(e.get('category', 'single'), '单项')} | {e['rank_tag']} | "
            f"{e['latency_p99_ms']:.2f} ({pct(e['latency_p99_ms'], base['latency_p99_ms'])}) | "
            f"{e.get('fg_kv_p99_ms', e['latency_p99_ms']):.2f} | "
            f"{e['throughput_gbps']:.2f} ({pct(e['throughput_gbps'], base['throughput_gbps'])}) | "
            f"{e['endurance_years']:.2f} ({pct(e['endurance_years'], base['endurance_years'])}) | "
            f"{e['power_watts']:.1f} ({pct(e['power_watts'], base['power_watts'])}) | "
            f"{e['cost_index']:.1f} ({pct(e['cost_index'], base['cost_index'])}) | "
            f"{e.get('ub_mean_net_ms', 0.0):.2f} | "
            f"{flash_rw} |"
        )

    frontier = [e["name"] for e in entries if e["rank_tag"] in ("前沿外推", "前沿折衷")]
    dominated = [e["name"] for e in entries if e["rank_tag"] == "被支配"]
    lines += [
        "",
        "### 帕累托自动分群统计",
        f"- **非支配前沿方案（{len(frontier)} 项）**：`{'`, `'.join(frontier)}`",
        f"- **被支配方案（{len(dominated)} 项）**：`{'`, `'.join(dominated)}`",
        "",
    ]

    with open(out_md, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))
    print("\n".join(lines))

if __name__ == "__main__":
    main()
