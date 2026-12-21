#pragma once
#include <cstdint>
#include <functional>
#include <memory>

// 纯接口头：严禁包含任何 MQSim 头文件，彻底隔离 MQSim 的 `#define Simulator` 宏与 ns-3::Simulator 冲突。
struct MqsimStats {
    uint64_t flash_reads = 0;
    uint64_t flash_writes = 0;
    uint64_t flash_erases = 0;
    uint64_t gc_executions = 0;
    uint64_t gc_page_moves = 0;
    uint64_t host_read_bytes = 0;
    uint64_t host_write_bytes = 0;
};

using MqsimDoneCallback = std::function<void(uint64_t req_id, uint64_t arrival_ns, uint64_t done_ns)>;

class MqsimBridge {
public:
    MqsimBridge();
    ~MqsimBridge();

    // 初始化真实 MQSim 多盘池：通过不重叠通道分区模拟 num_ssds 块独立 8 通道企业级 TLC NVMe SSD
    // 默认 num_ssds=4 -> 32 通道 × 2 片 × 2 Die × 2 Plane = 256 并行面，64 blocks/plane (32GB 缩容，RSS < 220MB)
    bool Init(bool enable_priority_ooo, bool enable_preempt_gc,
              uint32_t num_ssds = 4, uint32_t blocks_per_plane = 64);

    void SetDoneCallback(MqsimDoneCallback cb);

    // 向指定逻辑 SSD (ssd_id) 提交一次真实 NVMe 读/写请求
    // priority: 0=高优前台 KV 读 (NVMe URGENT), 1/2=低优后台写/冷读 (NVMe HIGH)
    void SubmitIO(uint64_t req_id, bool is_read, int priority, uint32_t ssd_id,
                  uint64_t lba_sector, uint64_t bytes, uint64_t arrival_ns);

    // 由外部主时钟（真实 ns-3::Simulator 或主驱动）将 MQSim 事件树步进到 target_ns
    void StepUntil(uint64_t target_ns);
    bool HasPendingEvents() const;
    uint64_t NextEventTimeNs() const;

    MqsimStats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
