# 技术接入说明：自适应高速压缩（CPU 软压 vs 硬件卸载）

- **对应代码位置**：`src/plugins.h`（`CompressionPlugin`）
- **参考来源**：DietGPU / CacheGen (SIGCOMM'24) / 硬件卸载压缩（QAT/GPU/CSD）
- **对 UB / MQSim 源码的改动**：0 修改（通过改写 `Request.payload_bytes` 自然传递到网络和盘侧）

## 1. 接入拆解（什么进包级仿真，什么走公式估算）
- **进包级/事件仿真**：压缩后变小的 `payload_bytes = orig_bytes * compress_ratio` 真实送入 `ns-3-ub` 网络发包队列与 `MQSim` 盘通道，真实反映拥塞与读写耗时变化；编解码算力排队通过 `codec_gbps` 注入时延。
- **走稳态公式估算**：顺序写入减少的物理字节量通过盘侧水表 × WAF 折算寿命提升；编解码能耗按 `orig_bytes * codec_pj_per_byte` 线性累加；硬件加速卡折算成本计入 `codec_hw_cost_add`。

## 2. 冲突与顺序约束
- 必须在**切片与多路径发包之前**执行，且每个独立压缩块与多路径切片对齐，防止跨路径乱序解压卡死；
- 必须位于加密之前；落盘须绑定顺序追加或后台整理路径，避免变长原地覆盖导致写放大恶化。
