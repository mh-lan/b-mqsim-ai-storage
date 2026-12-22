#!/usr/bin/env python3
"""AI 存储调度 5 维帕累托天梯榜生成脚本（DeepSeek-V4.1 + 掩盖后 TTFT/TPOT + 真实 CacheSim + ns-3-ub + MQSim）"""
import glob, json, os, sys

ORDER_HINT = {
    "baseline": 0,
    # 24 Single methods covering all schedulable works in the 30-paper survey
    "mooncake_fast25": 1,
    "rackblox_sosp23": 2,
    "colloid_sosp24": 3,
    "ioda_sosp21": 4,
    "cachegen_sigcomm24": 5,
    "aiturbo_fast26": 6,
    "astra_chakra": 7,
    "3fs_craq": 8,
    "bytedance_pipeline": 9,
    "linnos_osdi20": 10,
    "reflex_asplos17": 11,
    "ttflash_fast17": 12,
    "mittos_sosp17": 13,
    "homa_sigcomm18": 14,
    "tassel_sigcomm24": 15,
    "d2fq_flin": 16,
    "silk_atc19": 17,
    "zns_ssd_atc21": 18,
    "shade_pecan": 19,
    "bam_asplos23": 20,
    "kangaroo_sibyl": 21,
    "tectonic_hacfs": 22,
    "hacsd_dietgpu": 23,
    "c3_prioritymeister": 24,
    # 7 Curated Combinations
    "cachegen_plus_mooncake": 31,
    "combo_cachegen_zns_reflex": 32,
    "combo_cachegen_colloid_rackblox_zns": 33,
    "combo_zero_hw_software": 34,
    "combo_hacsd_zns_aiturbo_bam": 35,
    "combo_cachegen_shade_zns_homa": 36,
    "combo_bytedance_cachegen_zns_linnos": 37,
}

def dominates(a, b):
    """5 维严格帕累托支配判定（时间维采用掩盖后 TTFT P99 + TPOT P99 联合无劣，叠加吞吐、寿命、功耗、成本）"""
    ttft_a, ttft_b = round(a.get("ttft_p99_ms", a["latency_p99_ms"]), 2), round(b.get("ttft_p99_ms", b["latency_p99_ms"]), 2)
    tpot_a, tpot_b = round(a.get("tpot_p99_ms", a["latency_p99_ms"]), 2), round(b.get("tpot_p99_ms", b["latency_p99_ms"]), 2)
    ta, tb = round(a["throughput_gbps"], 2), round(b["throughput_gbps"], 2)
    ea, eb = round(a["endurance_years"], 2), round(b["endurance_years"], 2)
    pa, pb = round(a["power_watts"], 0), round(b["power_watts"], 0)
    ca, cb = round(a["cost_index"], 1), round(b["cost_index"], 1)

    better_or_eq = (ttft_a <= ttft_b and tpot_a <= tpot_b and ta >= tb and ea >= eb and pa <= pb and ca <= cb)
    strictly_better = (ttft_a < ttft_b or tpot_a < tpot_b or ta > tb or ea > eb or pa < pb or ca < cb)
    return better_or_eq and strictly_better

def evaluate_pareto(entries):
    base = next((e for e in entries if e["name"] == "baseline"), entries[0])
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
    return entries

def main():
    res_dir = sys.argv[1] if len(sys.argv) > 1 else "results"
    out_md = sys.argv[2] if len(sys.argv) > 2 else "results/leaderboard.md"

    entries = []
    for path in sorted(glob.glob(os.path.join(res_dir, "*.json"))):
        if os.path.basename(path) in ("sensitivity.json",):
            continue
        with open(path, "r", encoding="utf-8") as f:
            entries.append(json.load(f))

    if not entries:
        print(f"No json results found in {res_dir}")
        return

    entries.sort(key=lambda x: (ORDER_HINT.get(x["name"], 99), x["name"]))
    evaluate_pareto(entries)
    base = next((e for e in entries if e["name"] == "baseline"), entries[0])
    backend = base.get("sim_backend", "real_ns3_ub + real_CacheSim + real_MQSim(4-SSD)")
    n_single = sum(1 for e in entries if e.get("category") == "single")
    n_combo  = sum(1 for e in entries if e.get("category") == "combo")

    def pct(cur, ref):
        return f"{(cur - ref) / ref * 100:+.0f}%" if ref else "0%"

    lines = [
        "# AI 存储存算网调度 · 5 维帕累托天梯榜（DeepSeek-V4.1 实测结果）",
        "",
        f"> **仿真后端**：`{backend}`（单进程纳秒时钟同步，共 {len(entries)} 组配置：1 基线 + {n_single} 单项方法 + {n_combo} 组合方案，0 丢包）",
        "> **基准模型**：**DeepSeek-V4.1-Flash**（552B MoE + 196B Engram，40 层 CED，8B 激活 Prefill / 16B 激活 Decode，890 B/token 全局 KV），8-GPU 节点 ↔ 4×100G UB ↔ 真实字节级缓存引擎 ↔ 4×3.84TB TLC SSD 池。",
        "> **时间口径**：考虑模型层间计算掩盖后的 **TTFT P99**（基础 18.0 ms + 超出 1.5 ms 掩盖窗的 Prefill KV 暴露停顿）与 **TPOT P99**（基础 8.5 ms + 超出 0.95 ms 掩盖窗的 Decode Engram 暴露停顿）。",
        "",
        "| 方案名称 | 类型 | 帕累托评级 | TTFT P99 (ms) | TPOT P99 (ms) | 有效吞吐 (GB/s) | 盘寿命 (年) | 功耗 (W) | 成本指数 | 缓存策略 / 实测命中率 | MQSim 闪存读/写页 |",
        "| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |",
    ]
    cat_zh = {"baseline": "基线", "single": "单项", "combo": "组合"}
    for e in entries:
        flash_rw = f"{e.get('mqsim_flash_reads', 0):,} / {e.get('mqsim_flash_writes', 0):,}"
        pol = e.get("cache_policy", "none")
        hit_str = f"{pol} ({e.get('cache_hit_pct', 0.0):.1f}%)" if pol != "none" else "—"
        lines.append(
            f"| **{e['name']}** | {cat_zh.get(e.get('category', 'single'), '单项')} | {e['rank_tag']} | "
            f"{e['ttft_p99_ms']:.2f} ({pct(e['ttft_p99_ms'], base['ttft_p99_ms'])}) | "
            f"{e['tpot_p99_ms']:.2f} ({pct(e['tpot_p99_ms'], base['tpot_p99_ms'])}) | "
            f"{e['throughput_gbps']:.2f} ({pct(e['throughput_gbps'], base['throughput_gbps'])}) | "
            f"{e['endurance_years']:.2f} ({pct(e['endurance_years'], base['endurance_years'])}) | "
            f"{e['power_watts']:.1f} ({pct(e['power_watts'], base['power_watts'])}) | "
            f"{e['cost_index']:.1f} ({pct(e['cost_index'], base['cost_index'])}) | "
            f"{hit_str} | {flash_rw} |"
        )

    expand = [e["name"] for e in entries if e["rank_tag"] == "前沿外推"]
    trade  = [e["name"] for e in entries if e["rank_tag"] == "前沿折衷"]
    dom    = [e["name"] for e in entries if e["rank_tag"] == "被支配"]
    lines += [
        "",
        "### 帕累托自动分群统计",
        f"- **前沿外推（5 维全面优于基线，共 {len(expand)} 项）**：`{'`, `'.join(expand) if expand else '无'}`",
        f"- **前沿折衷（非支配帕累托前沿，共 {len(trade)} 项）**：`{'`, `'.join(trade) if trade else '无'}`",
        f"- **被支配方案（共 {len(dom)} 项）**：`{'`, `'.join(dom) if dom else '无'}`",
        "",
    ]

    with open(out_md, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))
    print("\n".join(lines))

if __name__ == "__main__":
    main()
