#!/usr/bin/env python3
"""
关键硬编码参数敏感性扫描与帕累托评级稳健性检验脚本
对结论影响最大的 4 组关键参数做小范围网格扫描，真实调用 ub_mqsim_sim 重跑受影响配置，
并在完整 32 方案天梯榜上重新计算严格 5 维帕累托支配关系，检验哪些方案评级发生翻转（Flip）。
"""
import concurrent.futures
import glob
import json
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from update_leaderboard import evaluate_pareto

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
BIN  = os.path.join(ROOT, "build", "ub_mqsim_sim")
CFG_DIR = os.path.join(ROOT, "configs")
RES_DIR = os.path.join(ROOT, "results")

def load_all_configs():
    cfgs = {}
    for p in sorted(glob.glob(os.path.join(CFG_DIR, "*.json"))):
        d = json.load(open(p, encoding="utf-8"))
        cfgs[d["name"]] = (p, d)
    return cfgs

def load_nominal_results():
    res = {}
    for p in sorted(glob.glob(os.path.join(RES_DIR, "*.json"))):
        if os.path.basename(p) == "sensitivity.json":
            continue
        d = json.load(open(p, encoding="utf-8"))
        res[d["name"]] = d
    return res

def run_one(cfg_path, overrides):
    with tempfile.NamedTemporaryFile(suffix=".json", delete=False) as tf:
        out_path = tf.name
    cmd = [BIN, cfg_path, out_path]
    for k, v in overrides.items():
        cmd += ["--override", f"{k}={v}"]
    try:
        subprocess.run(cmd, cwd=ROOT, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(out_path, encoding="utf-8") as f:
            return json.load(f)
    finally:
        if os.path.exists(out_path):
            os.unlink(out_path)

def run_sweep_dim(dim_id, title, unit, param_desc, grid_points, cfgs, nominal_res, nominal_ranks):
    """
    grid_points: list of (label, value, affected_fn, overrides_fn)
    """
    print(f"\n[Sweep] {title} ({len(grid_points)} grid points)...")
    points_out = []
    ever_flipped = {}

    for label, val, affected_fn, overrides_fn in grid_points:
        tasks = {}
        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
            for name, (cpath, cdata) in cfgs.items():
                if affected_fn(cdata):
                    ovs = overrides_fn(cdata, val)
                    if ovs:
                        tasks[name] = ex.submit(run_one, cpath, ovs)

        # Merge freshly simulated results with unchanged nominal results
        merged = []
        for name, base_r in nominal_res.items():
            if name in tasks:
                merged.append(tasks[name].result())
            else:
                merged.append(dict(base_r))

        evaluate_pareto(merged)
        by_name = {e["name"]: e for e in merged}

        flips = []
        for name, e in by_name.items():
            old_r = nominal_ranks[name]
            new_r = e["rank_tag"]
            if old_r != new_r:
                flips.append({
                    "name": name,
                    "from": old_r,
                    "to": new_r,
                    "dominated_by": e["dominated_by"][:2],
                })
                ever_flipped[name] = True

        # Snapshot key diagnostic metrics across representative methods
        diag = {}
        for k in ("cachegen_sigcomm24", "mooncake_fast25", "colloid_sosp24", "shade_pecan",
                  "zns_ssd_atc21", "hacsd_dietgpu", "aiturbo_fast26",
                  "cachegen_plus_mooncake", "combo_cachegen_zns_reflex",
                  "combo_cachegen_colloid_rackblox_zns", "combo_hacsd_zns_aiturbo_bam",
                  "combo_cachegen_shade_zns_homa"):
            if k in by_name:
                e = by_name[k]
                diag[k] = {
                    "rank": e["rank_tag"],
                    "ttft": round(e["ttft_p99_ms"], 2),
                    "tpot": round(e["tpot_p99_ms"], 2),
                    "thr": round(e["throughput_gbps"], 2),
                    "end": round(e["endurance_years"], 2),
                    "pwr": round(e["power_watts"], 1),
                    "cost": round(e["cost_index"], 1),
                    "hit": round(e.get("cache_hit_pct", 0.0), 1),
                }

        frontier = [e["name"] for e in merged if e["rank_tag"] in ("前沿外推", "前沿折衷")]
        print(f"  {label:14s}: frontier={len(frontier):2d} | flips={len(flips)} -> {[f['name']+':'+f['from']+'->'+f['to'] for f in flips]}")
        points_out.append({
            "label": label,
            "value": val,
            "is_nominal": False,
            "frontier_count": len(frontier),
            "frontier": frontier,
            "flips": flips,
            "diag": diag,
        })

    return {
        "id": dim_id,
        "title": title,
        "unit": unit,
        "desc": param_desc,
        "flipped_methods": sorted(ever_flipped.keys()),
        "points": points_out,
    }

def main():
    cfgs = load_all_configs()
    nominal_res = load_nominal_results()
    nominal_list = [dict(v) for v in nominal_res.values()]
    evaluate_pareto(nominal_list)
    nominal_ranks = {e["name"]: e["rank_tag"] for e in nominal_list}
    nominal_frontier = sorted([e["name"] for e in nominal_list if e["rank_tag"] in ("前沿外推", "前沿折衷")])

    sweeps = []

    # 1. 缓存局部性 Zipf α（决定真实缓存引擎实测命中率，范围约 25% ~ 90%）
    sweeps.append(run_sweep_dim(
        "zipf_alpha",
        "缓存工作集局部性（Zipf α → 实测缓存命中率）",
        "α",
        "扫描多轮前缀共享偏斜度 α ∈ {0.80, 1.05(默认), 1.25, 1.45}，由真实字节级缓存引擎自动演化命中率，检验热内存方案评级是否随命中率翻转。",
        [
            ("α=0.80 (弱局部性)", 0.80, lambda c: c.get("enable_mooncake_pool", False), lambda c, v: {"zipf_alpha": v}),
            ("α=1.05 (默认)",     1.05, lambda c: False, lambda c, v: {}),
            ("α=1.25 (强局部性)", 1.25, lambda c: c.get("enable_mooncake_pool", False), lambda c, v: {"zipf_alpha": v}),
            ("α=1.45 (极高共享)", 1.45, lambda c: c.get("enable_mooncake_pool", False), lambda c, v: {"zipf_alpha": v}),
        ],
        cfgs, nominal_res, nominal_ranks
    ))
    sweeps[-1]["points"][1]["is_nominal"] = True

    # 2. 端侧压缩比（检验 DeepSeek-V4.1 已用 FP4/CSA2 后若压缩比退化至 0.42x/0.58x，CacheGen 路线是否翻盘）
    sweeps.append(run_sweep_dim(
        "cachegen_ratio",
        "端侧 KV 压缩比（CacheGen ratio）",
        "×",
        "DeepSeek-V4.1 已采用 CSA2+FP4 压缩 KV，扫描二次压缩比 ∈ {0.20×, 0.28×(默认), 0.42×, 0.58×}，观察压缩路线与 HA-CSD / ZNS 的前沿消长。",
        [
            ("0.20× (激进)",   0.20, lambda c: c.get("enable_cachegen", False), lambda c, v: {"cachegen_ratio": v, "cachegen_high_ratio": 0.16}),
            ("0.28× (默认)",   0.28, lambda c: False, lambda c, v: {}),
            ("0.42× (保守)",   0.42, lambda c: c.get("enable_cachegen", False), lambda c, v: {"cachegen_ratio": v, "cachegen_high_ratio": 0.35}),
            ("0.58× (难压缩)", 0.58, lambda c: c.get("enable_cachegen", False), lambda c, v: {"cachegen_ratio": v, "cachegen_high_ratio": 0.50}),
        ],
        cfgs, nominal_res, nominal_ranks
    ))
    sweeps[-1]["points"][1]["is_nominal"] = True

    # 3. DRAM 热池静态功耗（512GB 基准 70W LPDDR5X / 110W / 140W DDR5默认 / 200W 高功耗）
    sweeps.append(run_sweep_dim(
        "dram_power",
        "热内存池静态功耗（按 512GB 基准等比缩放）",
        "W",
        "扫描 512GB DRAM 静态功耗 ∈ {70 W (LPDDR5X), 110 W, 140 W (DDR5默认), 200 W}（256GB/128GB 等比缩放），检验低功耗内存是否让热池方案翻上前沿。",
        [
            ("70W (0.50×)",  0.50, lambda c: c.get("enable_mooncake_pool", False), lambda c, v: {"dram_static_power_w": round(c.get("dram_static_power_w", 140.0) * v, 1)}),
            ("110W (0.79×)", 0.79, lambda c: c.get("enable_mooncake_pool", False), lambda c, v: {"dram_static_power_w": round(c.get("dram_static_power_w", 140.0) * v, 1)}),
            ("140W (默认)",  1.00, lambda c: False, lambda c, v: {}),
            ("200W (1.43×)", 1.43, lambda c: c.get("enable_mooncake_pool", False), lambda c, v: {"dram_static_power_w": round(c.get("dram_static_power_w", 140.0) * v, 1)}),
        ],
        cfgs, nominal_res, nominal_ranks
    ))
    sweeps[-1]["points"][2]["is_nominal"] = True

    # 4. 常规 TLC 稳态写放大基线（检验不同碎片程度下 ZNS 与写削减策略的寿命与评级稳健性）
    sweeps.append(run_sweep_dim(
        "baseline_waf",
        "常规 TLC 盘稳态写放大基线（Baseline WAF）",
        "×",
        "扫描常规 SSD 长期混合写稳态 WAF ∈ {1.35×(顺序友好), 1.85×(SNIA默认), 2.50×(重度碎片), 3.20×(极端随机)}，检验 ZNS 与软件写优化的评级稳定性。",
        [
            ("WAF 1.35×",      1.35, lambda c: not c.get("enable_zns", False), lambda c, v: {"baseline_waf": v}),
            ("WAF 1.85×(默认)", 1.85, lambda c: False, lambda c, v: {}),
            ("WAF 2.50×",      2.50, lambda c: not c.get("enable_zns", False), lambda c, v: {"baseline_waf": v}),
            ("WAF 3.20×",      3.20, lambda c: not c.get("enable_zns", False), lambda c, v: {"baseline_waf": v}),
        ],
        cfgs, nominal_res, nominal_ranks
    ))
    sweeps[-1]["points"][1]["is_nominal"] = True

    # Summarize invariant vs sensitive methods across ALL 16 grid points
    all_flipped = set()
    for s in sweeps:
        all_flipped.update(s["flipped_methods"])

    invariant_frontier = [n for n in nominal_frontier if n not in all_flipped]
    sensitive_methods = sorted(all_flipped)

    out = {
        "nominal_frontier": nominal_frontier,
        "invariant_frontier": invariant_frontier,
        "sensitive_methods": sensitive_methods,
        "sweeps": sweeps,
    }
    out_path = os.path.join(RES_DIR, "sensitivity.json")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(out, f, ensure_ascii=False, indent=2)

    print("\n================ 敏感性扫描总结 ================")
    print(f"默认帕累托前沿 ({len(nominal_frontier)} 项): {nominal_frontier}")
    print(f"全程零翻转稳健前沿 ({len(invariant_frontier)} 项): {invariant_frontier}")
    print(f"存在边界翻转的方法 ({len(sensitive_methods)} 项): {sensitive_methods}")
    print(f"已保存至 {out_path}")

if __name__ == "__main__":
    main()
