#!/usr/bin/env python3
"""
自动扫描 sim-repo C++ 源码中的 `// [METHOD:<key> | <Layer> | <summary>]` 定位注释，
生成 sim-repo/METHOD_CODE_MAP.md（方便人或 Agent 瞬间定位任意方法在仿真中的具体代码体现）。
"""
import glob, json, os, re

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SRC_FILES = [
    "src/types.h",
    "src/cache_sim.h",
    "src/plugins.h",
    "src/mqsim_bridge.cpp",
    "src/metrics.h",
    "ns3_ub_integration/ub-mqsim-example.cc",
]

COMBO_COMPONENTS = {
    "cachegen_plus_mooncake": ["cachegen_sigcomm24", "mooncake_fast25"],
    "combo_cachegen_zns_reflex": ["cachegen_sigcomm24", "zns_ssd_atc21", "reflex_asplos17"],
    "combo_cachegen_colloid_rackblox_zns": ["cachegen_sigcomm24", "colloid_sosp24", "rackblox_sosp23", "zns_ssd_atc21"],
    "combo_zero_hw_software": ["aiturbo_fast26", "silk_atc19", "tassel_sigcomm24", "astra_chakra"],
    "combo_hacsd_zns_aiturbo_bam": ["hacsd_dietgpu", "zns_ssd_atc21", "aiturbo_fast26", "bam_asplos23"],
    "combo_cachegen_shade_zns_homa": ["cachegen_sigcomm24", "shade_pecan", "zns_ssd_atc21", "homa_sigcomm18"],
    "combo_bytedance_cachegen_zns_linnos": ["bytedance_pipeline", "cachegen_sigcomm24", "zns_ssd_atc21", "linnos_osdi20", "aiturbo_fast26"],
}

TAG_RE = re.compile(r"//\s*\[METHOD:([a-z0-9_]+)\s*\|\s*([^|\]]+?)\s*\|\s*([^\]]+)\]\s*(.*)")

def scan_tags():
    found = {}
    for rel in SRC_FILES:
        path = os.path.join(ROOT, rel)
        with open(path, encoding="utf-8") as f:
            for idx, line in enumerate(f, 1):
                m = TAG_RE.search(line)
                if m:
                    key, layer, summary, detail = m.group(1), m.group(2).strip(), m.group(3).strip(), m.group(4).strip()
                    found.setdefault(key, []).append({
                        "file": rel,
                        "line": idx,
                        "layer": layer,
                        "summary": summary,
                        "detail": detail,
                    })
    return found

def main():
    tags = scan_tags()
    cfgs = {}
    for p in sorted(glob.glob(os.path.join(ROOT, "configs/*.json"))):
        d = json.load(open(p, encoding="utf-8"))
        cfgs[d["name"]] = d

    singles = sorted([k for k, c in cfgs.items() if c.get("category") == "single"])
    missing = [k for k in singles if k not in tags]
    assert not missing, f"Missing [METHOD:...] tags in C++ source for: {missing}"

    lines = [
        "# 仿真代码方法定位总索引（Agent & 人工快速检索）",
        "",
        "> 本文件由 `python3 sim-repo/scripts/gen_code_map.py` 自动扫描 C++ 源码中的 `// [METHOD:<key> | <Layer> | <说明>]` 标记生成，保证文件与行号与当前代码 100% 同步。",
        ">",
        "> **Agent 一键定位任意方法**：在仓库根目录执行 `grep -rn \"METHOD:<方案名>\" sim-repo/src sim-repo/ns3_ub_integration` 即可直达该方法在仿真器中的全部修改落点。",
        "",
        "## 一、24 项单项方法代码定位表",
        "",
        "| 方法标识 | 对应配置文件 | 仿真代码精确落点（`文件:行号`） | 核心仿真体现 |",
        "| :--- | :--- | :--- | :--- |",
    ]
    for k in singles:
        entries = tags[k]
        locs = "<br>".join(f"`{e['file']}:L{e['line']}` ({e['layer']})" for e in entries)
        descs = "；".join(e["summary"] for e in entries)
        lines.append(f"| **{k}** | `configs/{k}.json` | {locs} | {descs} |")

    lines += [
        "",
        "## 二、7 项组合方案代码映射（乐高开关叠加）",
        "",
        "组合方案无需新写 C++ 分支，仅通过在 `configs/<combo>.json` 中同时打开多个单项开关，即可在单进程中按真实事件顺序自动耦合执行：",
        "",
        "| 组合方案标识 | 对应配置文件 | 组合叠加的单项代码模块（点击/grep 对应 METHOD 标记） |",
        "| :--- | :--- | :--- |",
    ]
    for ck, comps in COMBO_COMPONENTS.items():
        comp_str = " + ".join(f"`METHOD:{c}`" for c in comps)
        lines.append(f"| **{ck}** | `configs/{ck}.json` | {comp_str} |")

    out_path = os.path.join(ROOT, "METHOD_CODE_MAP.md")
    with open(out_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print(f"Generated {out_path}: {len(singles)} single methods ({sum(len(v) for v in tags.values())} code anchors) + {len(COMBO_COMPONENTS)} combos.")

if __name__ == "__main__":
    main()
