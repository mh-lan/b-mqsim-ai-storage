#!/usr/bin/env python3
"""极简天梯榜生成脚本：读取仿真输出 JSON -> 计算 5 维帕累托前沿 -> 生成 leaderboard.md"""
import glob, json, os, sys

def dominates(a, b):
    """a 是否在 5 维上严格帕累托支配 b（低时延、高吞吐、长寿命、低功耗、低成本）"""
    better_or_eq = (
        a["latency_p99_ms"] <= b["latency_p99_ms"]
        and a["throughput_gbps"] >= b["throughput_gbps"]
        and a["endurance_years"] >= b["endurance_years"]
        and a["power_watts"] <= b["power_watts"]
        and a["cost_index"] <= b["cost_index"]
    )
    strictly_better = (
        a["latency_p99_ms"] < b["latency_p99_ms"]
        or a["throughput_gbps"] > b["throughput_gbps"]
        or a["endurance_years"] > b["endurance_years"]
        or a["power_watts"] < b["power_watts"]
        or a["cost_index"] < b["cost_index"]
    )
    return better_or_eq and strictly_better

def main():
    res_dir = sys.argv[1] if len(sys.argv) > 1 else "results"
    out_md = sys.argv[2] if len(sys.argv) > 2 else "leaderboard.md"

    entries = []
    for path in sorted(glob.glob(os.path.join(res_dir, "*.json"))):
        with open(path, "r", encoding="utf-8") as f:
            entries.append(json.load(f))

    if not entries:
        print(f"No json results found in {res_dir}")
        return

    base = next((e for e in entries if e["name"] == "baseline"), entries[0])

    # 判定帕累托前沿
    for e in entries:
        is_dom = any(dominates(other, e) for other in entries if other is not e)
        if e["name"] == "baseline":
            e["rank_tag"] = "基线"
        elif is_dom:
            e["rank_tag"] = "被支配(淘汰)"
        elif dominates(e, base):
            e["rank_tag"] = "前沿外推(推荐)"
        else:
            e["rank_tag"] = "前沿折衷(按约束选)"

    def pct(cur, ref):
        return f"{(cur - ref) / ref * 100:+.0f}%" if ref else "0%"

    lines = [
        "# AI 存储调度 5 维帕累托天梯榜（自动生成）\n",
        "| 方案名称 | 评级 | P99 时延 (ms) | GPU 空转 (%) | 有效吞吐 (GB/s) | 盘寿命 (年) | 功耗 (W) | 成本指数 | 当前瓶颈 |",
        "| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |",
    ]
    for e in entries:
        lines.append(
            f"| **{e['name']}** | {e['rank_tag']} | "
            f"{e['latency_p99_ms']:.2f} ({pct(e['latency_p99_ms'], base['latency_p99_ms'])}) | "
            f"{e['gpu_stall_pct']:.1f}% | "
            f"{e['throughput_gbps']:.2f} ({pct(e['throughput_gbps'], base['throughput_gbps'])}) | "
            f"{e['endurance_years']:.2f} ({pct(e['endurance_years'], base['endurance_years'])}) | "
            f"{e['power_watts']:.1f} ({pct(e['power_watts'], base['power_watts'])}) | "
            f"{e['cost_index']:.1f} ({pct(e['cost_index'], base['cost_index'])}) | "
            f"`{e['bottleneck']}` |"
        )

    with open(out_md, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))

if __name__ == "__main__":
    main()
