#include "mqsim_bridge.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

// 仅在本独立编译单元内包含 MQSim 头文件，安全隔离 `#define Simulator` 宏与 ns-3::Simulator
#include "exec/Device_Parameter_Set.h"
#include "exec/Host_Parameter_Set.h"
#include "exec/IO_Flow_Parameter_Set.h"
#include "exec/SSD_Device.h"
#include "host/Host_IO_Request.h"
#include "host/IO_Flow_Base.h"
#include "host/PCIe_Link.h"
#include "host/PCIe_Root_Complex.h"
#include "host/PCIe_Switch.h"
#include "sim/Engine.h"
#include "ssd/Host_Interface_NVMe.h"
#include "ssd/Stats.h"
#include "utils/Logical_Address_Partitioning_Unit.h"

namespace {

class IO_Flow_External : public Host_Components::IO_Flow_Base {
public:
    using SubDoneFn = std::function<void(uint64_t parent_req_id, uint64_t done_ns)>;

    IO_Flow_External(const sim_object_id_type& name, uint16_t flow_id,
                     LHA_type start_lsa, LHA_type end_lsa, uint16_t io_queue_id,
                     uint16_t sq_size, uint16_t cq_size,
                     IO_Flow_Priority_Class::Priority prio,
                     Host_Components::PCIe_Root_Complex* rc,
                     SubDoneFn sub_done_fn)
        : IO_Flow_Base(name, flow_id, start_lsa, end_lsa, io_queue_id, sq_size, cq_size,
                       prio, 0, 0.0, 1000000000U, HostInterface_Types::NVME, rc, nullptr,
                       false, 1000000000ULL, ""),
          sub_done_fn_(std::move(sub_done_fn)) {
        next_progress_step = 200;
    }

    Host_Components::Host_IO_Request* Generate_next_request() override { return nullptr; }
    void Validate_simulation_config() override {}
    void Start_simulation() override { IO_Flow_Base::Start_simulation(); }

    void Get_statistics(Utils::Workload_Statistics& stats,
                        LPA_type (*)(LHA_type),
                        page_status_type (*)(LHA_type)) override {
        stats.Type = Utils::Workload_Type::SYNTHETIC;
        stats.Stream_id = flow_id;
        stats.Min_LHA = start_lsa_on_device;
        stats.Max_LHA = end_lsa_on_device;
    }

    void EnqueueExternalSubIO(uint64_t parent_req_id, bool is_read,
                              uint64_t lba_sector, uint32_t sector_count, uint64_t arrival_ns) {
        auto* req = new Host_Components::Host_IO_Request();
        req->Arrival_time = arrival_ns;
        req->Type = is_read ? Host_Components::Host_IO_Request_Type::READ
                            : Host_Components::Host_IO_Request_Type::WRITE;
        uint64_t span = (end_lsa_on_device > start_lsa_on_device + sector_count)
                            ? (end_lsa_on_device - start_lsa_on_device - sector_count)
                            : 1;
        req->Start_LBA = start_lsa_on_device + (lba_sector % span);
        req->LBA_count = sector_count;
        ptr_to_parent_[req] = parent_req_id;

        sim_time_type fire_time = std::max<sim_time_type>(arrival_ns, Simulator->Time());
        Simulator->Register_sim_event(fire_time, this, req, 0);
    }

    void Execute_simulator_event(MQSimEngine::Sim_Event* ev) override {
        auto* req = static_cast<Host_Components::Host_IO_Request*>(ev->Parameters);
        if (!req) return;
        STAT_generated_request_count++;
        if (req->Type == Host_Components::Host_IO_Request_Type::READ) STAT_generated_read_request_count++;
        else STAT_generated_write_request_count++;
        Submit_io_request(req);
    }

    void NVMe_consume_io_request(Completion_Queue_Entry* cqe) override {
        uint64_t parent_id = 0;
        bool found = false;
        auto it = nvme_software_request_queue.find(cqe->Command_Identifier);
        if (it != nvme_software_request_queue.end() && it->second != nullptr) {
            auto pit = ptr_to_parent_.find(it->second);
            if (pit != ptr_to_parent_.end()) {
                parent_id = pit->second;
                ptr_to_parent_.erase(pit);
                found = true;
            }
        }
        uint64_t done_ns = Simulator->Time();
        IO_Flow_Base::NVMe_consume_io_request(cqe);
        IO_Flow_Base::NVMe_update_and_submit_completion_queue_tail();
        if (found && sub_done_fn_) {
            sub_done_fn_(parent_id, done_ns);
        }
    }

private:
    std::unordered_map<Host_Components::Host_IO_Request*, uint64_t> ptr_to_parent_;
    SubDoneFn sub_done_fn_;
};

static IO_Flow_Parameter_Set_Synthetic* make_ssd_flow_param(
    IO_Flow_Priority_Class::Priority prio,
    unsigned int ch_start, unsigned int ch_count,
    unsigned int chip_no, unsigned int die_no, unsigned int plane_no) {
    auto* p = new IO_Flow_Parameter_Set_Synthetic();
    p->Device_Level_Data_Caching_Mode = SSD_Components::Caching_Mode::WRITE_CACHE;
    p->Type = Flow_Type::SYNTHETIC;
    p->Priority_Class = prio;
    p->Channel_No = ch_count;
    p->Channel_IDs = new flash_channel_ID_type[ch_count];
    for (unsigned int i = 0; i < ch_count; ++i) p->Channel_IDs[i] = ch_start + i;
    p->Chip_No = chip_no;
    p->Chip_IDs = new flash_chip_ID_type[chip_no];
    for (unsigned int i = 0; i < chip_no; ++i) p->Chip_IDs[i] = i;
    p->Die_No = die_no;
    p->Die_IDs = new flash_die_ID_type[die_no];
    for (unsigned int i = 0; i < die_no; ++i) p->Die_IDs[i] = i;
    p->Plane_No = plane_no;
    p->Plane_IDs = new flash_plane_ID_type[plane_no];
    for (unsigned int i = 0; i < plane_no; ++i) p->Plane_IDs[i] = i;
    p->Initial_Occupancy_Percentage = 70;
    p->Working_Set_Percentage = 85;
    return p;
}

} // namespace

struct MqsimBridge::Impl {
    Device_Parameter_Set dev_params;
    std::vector<IO_Flow_Parameter_Set*> flow_defs;
    SSD_Device* ssd = nullptr;
    Host_Components::PCIe_Link* pcie_link = nullptr;
    Host_Components::PCIe_Root_Complex* pcie_rc = nullptr;
    Host_Components::PCIe_Switch* pcie_sw = nullptr;
    std::vector<Host_Components::IO_Flow_Base*> flows;
    std::vector<IO_Flow_External*> high_flows;
    std::vector<IO_Flow_External*> low_flows;
    std::vector<uint64_t> zns_write_ptr; // ZNS 顺序 Zone 写指针（每盘独立）
    uint32_t num_ssds = 4;
    bool enable_zns = false;

    struct PendingParent {
        uint64_t arrival_ns = 0;
        uint32_t remaining = 0;
    };
    std::unordered_map<uint64_t, PendingParent> pending_parents;
    MqsimDoneCallback done_cb;

    uint64_t host_read_bytes = 0;
    uint64_t host_write_bytes = 0;

    ~Impl() {
        Simulator->Reset();
        for (auto* f : high_flows) delete f;
        for (auto* f : low_flows) delete f;
        delete pcie_sw;
        delete pcie_rc;
        delete pcie_link;
        for (auto* d : flow_defs) delete d;
    }
};

MqsimBridge::MqsimBridge() : impl_(new Impl()) {}
MqsimBridge::~MqsimBridge() = default;

bool MqsimBridge::Init(bool enable_priority_ooo, bool enable_preempt_gc,
                       uint32_t num_ssds, uint32_t blocks_per_plane, bool enable_zns) {
    Simulator->Reset();
    impl_->num_ssds = std::max<uint32_t>(1, num_ssds);
    impl_->enable_zns = enable_zns;
    impl_->zns_write_ptr.assign(impl_->num_ssds, 0);

    const unsigned int ch_per_ssd = 8;
    const unsigned int total_channels = impl_->num_ssds * ch_per_ssd;
    const unsigned int chips_per_ch = 2;
    const unsigned int dies_per_chip = 2;
    const unsigned int planes_per_die = 2;

    Device_Parameter_Set::Seed = 321;
    Device_Parameter_Set::Enabled_Preconditioning = false;
    Device_Parameter_Set::Memory_Type = NVM::NVM_Type::FLASH;
    Device_Parameter_Set::HostInterface_Type = HostInterface_Types::NVME;
    Device_Parameter_Set::IO_Queue_Depth = 4096;
    Device_Parameter_Set::Queue_Fetch_Size = 512;
    Device_Parameter_Set::Caching_Mechanism = SSD_Components::Caching_Mechanism::SIMPLE;
    Device_Parameter_Set::Data_Cache_Sharing_Mode = SSD_Components::Cache_Sharing_Mode::SHARED;
    Device_Parameter_Set::Data_Cache_Capacity = impl_->num_ssds * 64ULL * 1024ULL * 1024ULL;
    Device_Parameter_Set::Address_Mapping = SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL;
    Device_Parameter_Set::Ideal_Mapping_Table = true;
    Device_Parameter_Set::Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP;
    // [METHOD:d2fq_flin | L5 | 开启MQSim原生NVMe优先级乱序调度(URGENT/HIGH队列)]
    // [METHOD:reflex_asplos17 | L5 | 盘侧NVMe优先级队列+可抢占GC]
    Device_Parameter_Set::Transaction_Scheduling_Policy =
        enable_priority_ooo ? SSD_Components::Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER
                            : SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER;
    // [METHOD:zns_ssd_atc21 | L5 | ZNS分区命名空间将OP预留从7%压至1%并放宽随机GC门限]
    Device_Parameter_Set::Overprovisioning_Ratio = enable_zns ? 0.01 : 0.07;
    Device_Parameter_Set::GC_Exec_Threshold = enable_zns ? 0.01 : 0.05;
    // [METHOD:silk_atc19 | L5 | 开启可抢占后台GC允许前台高优读打断擦除]
    Device_Parameter_Set::Preemptible_GC_Enabled = (enable_preempt_gc || enable_zns);
    Device_Parameter_Set::GC_Hard_Threshold = 0.005;
    Device_Parameter_Set::Dynamic_Wearleveling_Enabled = true;
    Device_Parameter_Set::Static_Wearleveling_Enabled = false;
    Device_Parameter_Set::Flash_Channel_Count = total_channels;
    Device_Parameter_Set::Flash_Channel_Width = 1;
    Device_Parameter_Set::Channel_Transfer_Rate = 800;
    Device_Parameter_Set::Chip_No_Per_Channel = chips_per_ch;
    Device_Parameter_Set::Flash_Comm_Protocol = SSD_Components::ONFI_Protocol::NVDDR2;

    Flash_Parameter_Set::Flash_Technology = Flash_Technology_Type::TLC;
    Flash_Parameter_Set::CMD_Suspension_Support = NVM::FlashMemory::Command_Suspension_Mode::ERASE;
    Flash_Parameter_Set::Page_Read_Latency_LSB = 50000;
    Flash_Parameter_Set::Page_Read_Latency_CSB = 65000;
    Flash_Parameter_Set::Page_Read_Latency_MSB = 80000;
    // ZNS 顺序写条带充分打满多平面并行编程，减少跨块映射等待
    Flash_Parameter_Set::Page_Program_Latency_LSB = enable_zns ? 420000 : 500000;
    Flash_Parameter_Set::Page_Program_Latency_CSB = enable_zns ? 550000 : 650000;
    Flash_Parameter_Set::Page_Program_Latency_MSB = enable_zns ? 680000 : 800000;
    Flash_Parameter_Set::Block_Erase_Latency = 3800000;
    Flash_Parameter_Set::Block_PE_Cycles_Limit = 3000;
    Flash_Parameter_Set::Die_No_Per_Chip = dies_per_chip;
    Flash_Parameter_Set::Plane_No_Per_Die = planes_per_die;
    Flash_Parameter_Set::Block_No_Per_Plane = blocks_per_plane;
    Flash_Parameter_Set::Page_No_Per_Block = 256;
    Flash_Parameter_Set::Page_Capacity = 8192;
    Flash_Parameter_Set::Page_Metadat_Capacity = 448;

    for (uint32_t s = 0; s < impl_->num_ssds; ++s) {
        unsigned int ch_start = s * ch_per_ssd;
        impl_->flow_defs.push_back(make_ssd_flow_param(
            IO_Flow_Priority_Class::URGENT, ch_start, ch_per_ssd, chips_per_ch, dies_per_chip, planes_per_die));
        impl_->flow_defs.push_back(make_ssd_flow_param(
            IO_Flow_Priority_Class::HIGH, ch_start, ch_per_ssd, chips_per_ch, dies_per_chip, planes_per_die));
    }

    impl_->ssd = new SSD_Device(&impl_->dev_params, &impl_->flow_defs);
    auto* nvme_hi = static_cast<SSD_Components::Host_Interface_NVMe*>(impl_->ssd->Host_interface);

    unsigned int pcie_lanes = std::min<unsigned int>(32, impl_->num_ssds * 4);
    impl_->pcie_link = new Host_Components::PCIe_Link("Host.PCIeLink", nullptr, nullptr, 2.0, pcie_lanes);
    impl_->pcie_rc = new Host_Components::PCIe_Root_Complex(impl_->pcie_link, HostInterface_Types::NVME, nullptr, nullptr);
    impl_->pcie_link->Set_root_complex(impl_->pcie_rc);
    impl_->pcie_sw = new Host_Components::PCIe_Switch(impl_->pcie_link, impl_->ssd->Host_interface);
    impl_->pcie_link->Set_pcie_switch(impl_->pcie_sw);
    Simulator->AddObject(impl_->pcie_link);

    auto on_sub_done = [this](uint64_t parent_id, uint64_t done_ns) {
        auto it = impl_->pending_parents.find(parent_id);
        if (it == impl_->pending_parents.end()) return;
        if (it->second.remaining > 0) it->second.remaining--;
        if (it->second.remaining == 0) {
            uint64_t arr = it->second.arrival_ns;
            impl_->pending_parents.erase(it);
            if (impl_->done_cb) impl_->done_cb(parent_id, arr, done_ns);
        }
    };

    uint16_t sq = nvme_hi->Get_submission_queue_depth();
    uint16_t cq = nvme_hi->Get_completion_queue_depth();

    for (uint32_t s = 0; s < impl_->num_ssds; ++s) {
        uint16_t fid_hi = static_cast<uint16_t>(s * 2);
        uint16_t fid_lo = static_cast<uint16_t>(s * 2 + 1);

        auto* hf = new IO_Flow_External(
            "Host.SSD" + std::to_string(s) + ".High", fid_hi,
            Utils::Logical_Address_Partitioning_Unit::Start_lha_available_to_flow(fid_hi),
            Utils::Logical_Address_Partitioning_Unit::End_lha_available_to_flow(fid_hi),
            FLOW_ID_TO_Q_ID(fid_hi), sq, cq, IO_Flow_Priority_Class::URGENT, impl_->pcie_rc, on_sub_done);

        auto* lf = new IO_Flow_External(
            "Host.SSD" + std::to_string(s) + ".Low", fid_lo,
            Utils::Logical_Address_Partitioning_Unit::Start_lha_available_to_flow(fid_lo),
            Utils::Logical_Address_Partitioning_Unit::End_lha_available_to_flow(fid_lo),
            FLOW_ID_TO_Q_ID(fid_lo), sq, cq, IO_Flow_Priority_Class::HIGH, impl_->pcie_rc, on_sub_done);

        impl_->high_flows.push_back(hf);
        impl_->low_flows.push_back(lf);
        impl_->flows.push_back(hf);
        impl_->flows.push_back(lf);
        Simulator->AddObject(hf);
        Simulator->AddObject(lf);
    }

    impl_->pcie_rc->Set_io_flows(&impl_->flows);
    impl_->ssd->Attach_to_host(impl_->pcie_sw);
    impl_->pcie_sw->Attach_ssd_device(impl_->ssd->Host_interface);

    for (auto* f : impl_->flows) {
        nvme_hi->Create_new_stream(
            f->Priority_class(),
            f->Get_start_lsa_on_device(), f->Get_end_lsa_address_on_device(),
            f->Get_nvme_queue_pair_info()->Submission_queue_memory_base_address,
            f->Get_nvme_queue_pair_info()->Completion_queue_memory_base_address);
    }

    Simulator->Prepare_simulation();
    return true;
}

void MqsimBridge::SetDoneCallback(MqsimDoneCallback cb) {
    impl_->done_cb = std::move(cb);
}

void MqsimBridge::SubmitIO(uint64_t req_id, bool is_read, int priority, uint32_t ssd_id,
                           uint64_t lba_sector, uint64_t bytes, uint64_t arrival_ns) {
    if (is_read) impl_->host_read_bytes += bytes;
    else impl_->host_write_bytes += bytes;

    const uint64_t sub_bytes = 128ULL * 1024ULL;
    uint32_t num_subs = static_cast<uint32_t>((bytes + sub_bytes - 1) / sub_bytes);
    if (num_subs == 0) num_subs = 1;

    impl_->pending_parents[req_id] = Impl::PendingParent{arrival_ns, num_subs};
    uint32_t s = ssd_id % impl_->num_ssds;
    IO_Flow_External* target_flow = (priority == 0) ? impl_->high_flows[s] : impl_->low_flows[s];

    uint64_t base_lba = lba_sector;
    // [METHOD:zns_ssd_atc21 | L5 | 每盘独立单调递增Zone顺序追加写指针，消除随机覆写写放大]
    if (impl_->enable_zns && !is_read) {
        base_lba = impl_->zns_write_ptr[s];
        impl_->zns_write_ptr[s] += (bytes + 511) / 512;
    }

    uint64_t offset_sec = 0;
    uint64_t rem_bytes = bytes;
    for (uint32_t i = 0; i < num_subs; ++i) {
        uint64_t cur = std::min(sub_bytes, rem_bytes);
        uint32_t sectors = static_cast<uint32_t>((cur + 511) / 512);
        if (sectors == 0) sectors = 8;
        target_flow->EnqueueExternalSubIO(req_id, is_read, base_lba + offset_sec, sectors, arrival_ns);
        offset_sec += sectors;
        rem_bytes = (rem_bytes > cur) ? (rem_bytes - cur) : 0;
    }
}

void MqsimBridge::StepUntil(uint64_t target_ns) {
    Simulator->Step_until(target_ns);
}

bool MqsimBridge::HasPendingEvents() const {
    return Simulator->Has_next_event();
}

uint64_t MqsimBridge::NextEventTimeNs() const {
    return Simulator->Next_event_time();
}

MqsimStats MqsimBridge::GetStats() const {
    MqsimStats s;
    s.flash_reads = SSD_Components::Stats::IssuedReadCMD +
                    SSD_Components::Stats::IssuedMultiplaneReadCMD +
                    SSD_Components::Stats::IssuedInterleaveReadCMD;
    s.flash_writes = SSD_Components::Stats::IssuedProgramCMD +
                     SSD_Components::Stats::IssuedMultiplaneProgramCMD +
                     SSD_Components::Stats::IssuedInterleaveProgramCMD;
    s.flash_erases = SSD_Components::Stats::IssuedEraseCMD +
                     SSD_Components::Stats::IssuedMultiplaneEraseCMD;
    s.gc_executions = SSD_Components::Stats::Total_gc_executions;
    s.gc_page_moves = SSD_Components::Stats::Total_page_movements_for_gc;
    s.host_read_bytes = impl_->host_read_bytes;
    s.host_write_bytes = impl_->host_write_bytes;
    return s;
}
