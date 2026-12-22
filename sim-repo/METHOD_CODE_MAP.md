# 仿真代码方法定位总索引（Agent & 人工快速检索）

> 本文件由 `python3 sim-repo/scripts/gen_code_map.py` 自动扫描 C++ 源码中的 `// [METHOD:<key> | <Layer> | <说明>]` 标记生成，保证文件与行号与当前代码 100% 同步。
>
> **Agent 一键定位任意方法**：在仓库根目录执行 `grep -rn "METHOD:<方案名>" sim-repo/src sim-repo/ns3_ub_integration` 即可直达该方法在仿真器中的全部修改落点。

## 一、24 项单项方法代码定位表

| 方法标识 | 对应配置文件 | 仿真代码精确落点（`文件:行号`） | 核心仿真体现 |
| :--- | :--- | :--- | :--- |
| **3fs_craq** | `configs/3fs_craq.json` | `src/metrics.h:L159` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L56` (L2)<br>`ns3_ub_integration/ub-mqsim-example.cc:L225` (L4)<br>`ns3_ub_integration/ub-mqsim-example.cc:L389` (L5) | 2副本链式复制空间成本翻倍(replica_count=2)；开启4路UB多路径条带；CRAQ多副本读请求选择双副本中最闲SSD读取；写请求真实拆发至replica_count=2块不同MQSim SSD并等待双盘全部落盘 |
| **aiturbo_fast26** | `configs/aiturbo_fast26.json` | `src/plugins.h:L132` (L1)<br>`src/metrics.h:L94` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L148` (L2) | AI语义分组主机写缓冲合并(本地吸收25%冗余写)；语义大块写合并降稳态WAF×0.85；按语义分组自动将前台推理读送入VL1 |
| **astra_chakra** | `configs/astra_chakra.json` | `src/types.h:L348` (L1)<br>`src/types.h:L361` (L1) | Chakra计算图算存重叠掩盖(1.35x)；Decode层间计算掩盖窗×1.35 |
| **bam_asplos23** | `configs/bam_asplos23.json` | `src/types.h:L338` (L1)<br>`src/metrics.h:L125` (L6) | GPU直连绕过主机CPU协议栈；省去主机CPU轮询协议栈功耗(-6W) |
| **bytedance_pipeline** | `configs/bytedance_pipeline.json` | `src/types.h:L349` (L1)<br>`src/types.h:L362` (L1)<br>`src/metrics.h:L132` (L6) | 异步深度预取流水扩大掩盖窗(1.75x)；Decode异步预取掩盖窗×1.75；计入32GB主机预取缓冲静态功耗(+12W)与成本(+5) |
| **c3_prioritymeister** | `configs/c3_prioritymeister.json` | `src/metrics.h:L158` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L98` (L1)<br>`ns3_ub_integration/ub-mqsim-example.cc:L180` (L4) | 多副本/校验空间成本(1.25x)；PriorityMeister端到端后台写限流(150us)；C3平方队列深度×预测耗时自适应副本打分选盘 |
| **cachegen_sigcomm24** | `configs/cachegen_sigcomm24.json` | `src/plugins.h:L17` (L1+L2)<br>`src/metrics.h:L130` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L120` (L2) | GPU分布感知熵压缩(0.28x) + VOQ队列拥塞切档(0.22x)；计入GPU编解码静态(+18W)与90pJ/B动态能耗；实时读取ns-3-ub交换机VOQ缓冲深度反馈给端侧切压缩档 |
| **colloid_sosp24** | `configs/colloid_sosp24.json` | `src/cache_sim.h:L170` (L3)<br>`src/plugins.h:L152` (L3)<br>`src/metrics.h:L128` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L149` (L2) | 256GB延迟感知动态准入(盘积压>4MB放宽)；轻量热层吸收18%短期写；计入256GB轻量DRAM静态功耗(+65W)；单路开启VL1/VL7高优保护前台读 |
| **d2fq_flin** | `configs/d2fq_flin.json` | `src/mqsim_bridge.cpp:L196` (L5)<br>`ns3_ub_integration/ub-mqsim-example.cc:L96` (L1) | 开启MQSim原生NVMe优先级乱序调度(URGENT/HIGH队列)；多流公平写限流(160us)防止后台写饿死前台读 |
| **hacsd_dietgpu** | `configs/hacsd_dietgpu.json` | `src/plugins.h:L35` (L1+L5)<br>`src/metrics.h:L131` (L6) | DietGPU端侧无损网传(0.65x) + CSD盘内ASIC硬件压缩(0.38x)；计入CSD ASIC静态(+8W)与18pJ/B极低动态能耗 |
| **homa_sigcomm18** | `configs/homa_sigcomm18.json` | `src/metrics.h:L135` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L57` (L2)<br>`ns3_ub_integration/ub-mqsim-example.cc:L99` (L1)<br>`ns3_ub_integration/ub-mqsim-example.cc:L142` (L2) | 计入4路UB端口与接收端限速功耗(+2W)；开启4路UB多路径配合短块SRPT；接收端大块写信用限速(160us)；接收端驱动SRPT: 256K/512K短块映射至最高优VL1, 2M写走VL7 |
| **ioda_sosp21** | `configs/ioda_sosp21.json` | `src/metrics.h:L155` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L235` (L4) | 4+1校验盘阵冗余空间成本(parity_cost_mult=1.25)；检测主盘存在在途写干扰时立即跨校验盘快切最闲盘 |
| **kangaroo_sibyl** | `configs/kangaroo_sibyl.json` | `src/cache_sim.h:L171` (L3)<br>`src/plugins.h:L141` (L5)<br>`src/metrics.h:L100` (L6) | 128GB Ghost二次访问过滤准入(拦截一次冷读)；闪存一次访问写准入过滤(屏蔽20%低复用写入)；闪存写准入过滤降稳态WAF×0.82 |
| **linnos_osdi20** | `configs/linnos_osdi20.json` | `src/metrics.h:L133` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L196` (L4) | 计入轻量延迟预测器微功耗(+3W)与4+1校验空间(1.25x)；亚微秒轻量预测单盘排队>400us即快切至预测最快盘 |
| **mittos_sosp17** | `configs/mittos_sosp17.json` | `src/metrics.h:L157` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L209` (L4) | 备用副本/校验空间成本(1.25x)；预测排队超850us SLO门限立即EAGAIN快速拒绝(+15us)切备盘 |
| **mooncake_fast25** | `configs/mooncake_fast25.json` | `src/cache_sim.h:L169` (L3)<br>`src/plugins.h:L151` (L3)<br>`src/metrics.h:L127` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L54` (L2) | 512GB SIEVE热内存池替换算法；热内存池吸收25%短期写缓冲；计入512GB DRAM静态功耗(+140W)与4路UB端口功耗；开启原生ns-3-ub 4路TPG多路径条带(PER_PACKET_ALL_PATHS) |
| **rackblox_sosp23** | `configs/rackblox_sosp23.json` | `src/metrics.h:L96` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L55` (L2)<br>`ns3_ub_integration/ub-mqsim-example.cc:L171` (L4) | 跨盘全局磨损均衡降稳态WAF×0.90；开启4路UB多路径条带与VL1/VL7仲裁；写加权在途负载(读+4x写)动态选最闲SSD替代静态取模 |
| **reflex_asplos17** | `configs/reflex_asplos17.json` | `src/mqsim_bridge.cpp:L197` (L5)<br>`ns3_ub_integration/ub-mqsim-example.cc:L95` (L1)<br>`ns3_ub_integration/ub-mqsim-example.cc:L147` (L2) | 盘侧NVMe优先级队列+可抢占GC；后台2MiB写220us令牌限速错开8卡突发；单路开启VL1/VL7优先级仲裁保护前台读 |
| **shade_pecan** | `configs/shade_pecan.json` | `src/types.h:L352` (L1+L3)<br>`src/cache_sim.h:L312` (L3)<br>`src/plugins.h:L153` (L3)<br>`src/metrics.h:L129` (L6) | 标注前缀语义重要性分；256GB语义重要性加权缓存替换(保留高价值KV/Engram)；语义热层吸收18%短期写；计入256GB语义DRAM静态功耗(+65W) |
| **silk_atc19** | `configs/silk_atc19.json` | `src/mqsim_bridge.cpp:L204` (L5)<br>`src/metrics.h:L98` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L100` (L1) | 开启可抢占后台GC允许前台高优读打断擦除；低负载间隙批量整理降稳态WAF×0.88；低负载轮间间隙机会主义推迟后台刷盘与整理 |
| **tassel_sigcomm24** | `configs/tassel_sigcomm24.json` | `src/metrics.h:L134` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L89` (L1) | 计入网卡PRC整形微功耗(+2W)；网卡出口45us高精度微突发PRC限速整形 |
| **tectonic_hacfs** | `configs/tectonic_hacfs.json` | `src/metrics.h:L154` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L97` (L1) | 冷热双纠删码压缩空间成本(ec_cost_mult=0.84)；多租户后台写并发限流(180us) |
| **ttflash_fast17** | `configs/ttflash_fast17.json` | `src/metrics.h:L156` (L6)<br>`ns3_ub_integration/ub-mqsim-example.cc:L268` (L4) | 4+1奇偶校验盘阵成本(1.25x)；高优读遇主盘重度写阻塞(>3MB且备盘更闲)时跨2空闲校验盘并行条带重构 |
| **zns_ssd_atc21** | `configs/zns_ssd_atc21.json` | `src/mqsim_bridge.cpp:L201` (L5)<br>`src/mqsim_bridge.cpp:L324` (L5)<br>`src/metrics.h:L91` (L6)<br>`src/metrics.h:L153` (L6) | ZNS分区命名空间将OP预留从7%压至1%并放宽随机GC门限；每盘独立单调递增Zone顺序追加写指针，消除随机覆写写放大；ZNS顺序分区稳态WAF压降至1.05；ZNS省去7%盘内OP空间税(op_factor=0.93) |

## 二、7 项组合方案代码映射（乐高开关叠加）

组合方案无需新写 C++ 分支，仅通过在 `configs/<combo>.json` 中同时打开多个单项开关，即可在单进程中按真实事件顺序自动耦合执行：

| 组合方案标识 | 对应配置文件 | 组合叠加的单项代码模块（点击/grep 对应 METHOD 标记） |
| :--- | :--- | :--- |
| **cachegen_plus_mooncake** | `configs/cachegen_plus_mooncake.json` | `METHOD:cachegen_sigcomm24` + `METHOD:mooncake_fast25` |
| **combo_cachegen_zns_reflex** | `configs/combo_cachegen_zns_reflex.json` | `METHOD:cachegen_sigcomm24` + `METHOD:zns_ssd_atc21` + `METHOD:reflex_asplos17` |
| **combo_cachegen_colloid_rackblox_zns** | `configs/combo_cachegen_colloid_rackblox_zns.json` | `METHOD:cachegen_sigcomm24` + `METHOD:colloid_sosp24` + `METHOD:rackblox_sosp23` + `METHOD:zns_ssd_atc21` |
| **combo_zero_hw_software** | `configs/combo_zero_hw_software.json` | `METHOD:aiturbo_fast26` + `METHOD:silk_atc19` + `METHOD:tassel_sigcomm24` + `METHOD:astra_chakra` |
| **combo_hacsd_zns_aiturbo_bam** | `configs/combo_hacsd_zns_aiturbo_bam.json` | `METHOD:hacsd_dietgpu` + `METHOD:zns_ssd_atc21` + `METHOD:aiturbo_fast26` + `METHOD:bam_asplos23` |
| **combo_cachegen_shade_zns_homa** | `configs/combo_cachegen_shade_zns_homa.json` | `METHOD:cachegen_sigcomm24` + `METHOD:shade_pecan` + `METHOD:zns_ssd_atc21` + `METHOD:homa_sigcomm18` |
| **combo_bytedance_cachegen_zns_linnos** | `configs/combo_bytedance_cachegen_zns_linnos.json` | `METHOD:bytedance_pipeline` + `METHOD:cachegen_sigcomm24` + `METHOD:zns_ssd_atc21` + `METHOD:linnos_osdi20` + `METHOD:aiturbo_fast26` |
