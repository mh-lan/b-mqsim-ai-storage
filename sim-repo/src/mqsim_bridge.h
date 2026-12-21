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

    // 初始化真实 MQSim SSD_Device + NVMe Host 接口
    // 默认 blocks_per_plane=128 对应 32GB 缩容盘（保留 8通道×4片×2Die×2Plane=128并行面），单盘内存 <300MB
    bool Init(bool enable_priority_ooo, bool enable_preempt_gc, uint32_t blocks_per_plane = 128);

    void SetDoneCallback(MqsimDoneCallback cb);

    // 外部（ns-3-ub 回调或主循环）向真实 MQSim 提交一次读/写请求
    // priority: 0=高优前台读(NVMe HIGH 队列), 1/2=低优写(NVMe LOW 队列)
    void SubmitIO(uint64_t req_id, bool is_read, int priority,
                  uint64_t lba_sector, uint64_t bytes, uint64_t arrival_ns);

    // 由外部主时钟（ns-3::Simulator 或主驱动）将 MQSim 事件树步进到 target_ns
    void StepUntil(uint64_t target_ns);
    bool HasPendingEvents() const;
    uint64_t NextEventTimeNs() const;

    MqsimStats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
