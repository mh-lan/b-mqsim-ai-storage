#pragma once
// 真实有状态字节级缓存仿真模块（借鉴 cacheMon/libCacheSim & PrefixSim 核心算法）
// 支持：LRU / SIEVE (NSDI'24) / S3-FIFO (SOSP'23) / SHADE 重要性加权 (FAST'23)
//      / COLLOID 延迟感知动态准入 (SOSP'24) / KANGAROO 一次访问过滤准入 (SOSP'21)
// 命中率由（物理字节容量、对象压缩后大小、访问局部性分布、替换/准入策略）真实演化产生，不再硬编码。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <list>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

enum class CachePolicy {
    LRU,
    SIEVE,         // libCacheSim NSDI'24: O(1) lazy eviction with hand pointer
    S3FIFO,        // libCacheSim SOSP'23: Small(10%) + Main(90%) + Ghost queue
    SHADE,         // FAST'23: Semantic importance-weighted eviction
    COLLOID,       // SOSP'24: SIEVE + SSD-backlog latency-aware admission
    KANGAROO_ADMIT // SOSP'21: Ghost-confirmed admission filter (blocks one-hit wonders)
};

inline CachePolicy parse_cache_policy(const std::string& s) {
    if (s == "lru" || s == "LRU") return CachePolicy::LRU;
    if (s == "s3fifo" || s == "S3FIFO" || s == "s3-fifo") return CachePolicy::S3FIFO;
    if (s == "shade" || s == "SHADE") return CachePolicy::SHADE;
    if (s == "colloid" || s == "COLLOID") return CachePolicy::COLLOID;
    if (s == "kangaroo" || s == "KANGAROO") return CachePolicy::KANGAROO_ADMIT;
    return CachePolicy::SIEVE;
}

inline std::string cache_policy_name(CachePolicy p) {
    switch (p) {
        case CachePolicy::LRU: return "LRU";
        case CachePolicy::SIEVE: return "SIEVE";
        case CachePolicy::S3FIFO: return "S3-FIFO";
        case CachePolicy::SHADE: return "SHADE";
        case CachePolicy::COLLOID: return "Colloid-SIEVE";
        case CachePolicy::KANGAROO_ADMIT: return "Kangaroo-Admit";
    }
    return "SIEVE";
}

class StatefulCacheSimulator {
public:
    StatefulCacheSimulator() = default;

    void Init(uint64_t capacity_bytes, CachePolicy policy) {
        cap_bytes_ = capacity_bytes;
        policy_ = policy;
        used_bytes_ = 0;
        accesses_ = hits_ = misses_ = admissions_ = rejections_ = evictions_ = 0;

        lru_list_.clear();
        lru_map_.clear();
        sieve_list_.clear();
        sieve_map_.clear();
        sieve_hand_ = sieve_list_.end();
        s3_small_.clear();
        s3_main_.clear();
        s3_map_.clear();
        s3_small_bytes_ = s3_main_bytes_ = 0;
        ghost_queue_.clear();
        ghost_set_.clear();
        shade_map_.clear();
    }

    // 预热访问（不计入正式统计，模拟稳态服务而非冷启动空池）
    void WarmupAccess(uint64_t key, uint64_t size_bytes, double importance = 1.0) {
        if (cap_bytes_ == 0 || size_bytes == 0) return;
        AccessInternal(key, size_bytes, importance, 0.0, false);
    }

    // 正式访问：返回 true=缓存命中，false=未命中（并按策略决定是否准入与淘汰）
    bool Access(uint64_t key, uint64_t size_bytes, double importance = 1.0, double ssd_backlog_mb = 0.0) {
        if (cap_bytes_ == 0 || size_bytes == 0) return false;
        return AccessInternal(key, size_bytes, importance, ssd_backlog_mb, true);
    }

    // 仅测试是否命中（不修改状态）
    bool Peek(uint64_t key) const {
        if (policy_ == CachePolicy::LRU) return lru_map_.count(key) > 0;
        if (policy_ == CachePolicy::S3FIFO) return s3_map_.count(key) > 0;
        if (policy_ == CachePolicy::SHADE) return shade_map_.count(key) > 0;
        return sieve_map_.count(key) > 0;
    }

    void ResetStats() {
        accesses_ = hits_ = misses_ = admissions_ = rejections_ = evictions_ = 0;
    }

    uint64_t capacity_bytes() const { return cap_bytes_; }
    uint64_t used_bytes() const { return used_bytes_; }
    uint64_t accesses() const { return accesses_; }
    uint64_t hits() const { return hits_; }
    uint64_t misses() const { return misses_; }
    uint64_t rejections() const { return rejections_; }
    uint64_t evictions() const { return evictions_; }
    double hit_ratio() const {
        return accesses_ > 0 ? static_cast<double>(hits_) / static_cast<double>(accesses_) : 0.0;
    }
    CachePolicy policy() const { return policy_; }

private:
    struct LruNode { uint64_t key; uint64_t size; };
    struct SieveNode { uint64_t key; uint64_t size; bool visited; double importance; };
    struct S3Node { uint64_t key; uint64_t size; int freq; bool in_main; };
    struct ShadeEntry { uint64_t size; double score; uint64_t last_tick; };

    bool AccessInternal(uint64_t key, uint64_t size_bytes, double importance,
                        double ssd_backlog_mb, bool record_stats) {
        if (record_stats) accesses_++;
        tick_++;

        switch (policy_) {
            case CachePolicy::LRU:
                return AccessLRU(key, size_bytes, record_stats);
            case CachePolicy::S3FIFO:
                return AccessS3FIFO(key, size_bytes, record_stats);
            case CachePolicy::SHADE:
                return AccessSHADE(key, size_bytes, importance, record_stats);
            case CachePolicy::COLLOID:
                return AccessSIEVE(key, size_bytes, importance, ssd_backlog_mb, true, false, record_stats);
            case CachePolicy::KANGAROO_ADMIT:
                return AccessSIEVE(key, size_bytes, importance, ssd_backlog_mb, false, true, record_stats);
            case CachePolicy::SIEVE:
            default:
                return AccessSIEVE(key, size_bytes, importance, ssd_backlog_mb, false, false, record_stats);
        }
    }

    void PushGhost(uint64_t key) {
        if (ghost_set_.count(key)) return;
        ghost_queue_.push_back(key);
        ghost_set_.insert(key);
        if (ghost_queue_.size() > kMaxGhostKeys) {
            ghost_set_.erase(ghost_queue_.front());
            ghost_queue_.pop_front();
        }
    }

    // 1. Classic LRU
    bool AccessLRU(uint64_t key, uint64_t size_bytes, bool record) {
        auto it = lru_map_.find(key);
        if (it != lru_map_.end()) {
            lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
            if (record) hits_++;
            return true;
        }
        if (record) misses_++;
        if (size_bytes > cap_bytes_) return false;
        while (used_bytes_ + size_bytes > cap_bytes_ && !lru_list_.empty()) {
            auto& back = lru_list_.back();
            used_bytes_ -= back.size;
            lru_map_.erase(back.key);
            lru_list_.pop_back();
            if (record) evictions_++;
        }
        lru_list_.push_front(LruNode{key, size_bytes});
        lru_map_[key] = lru_list_.begin();
        used_bytes_ += size_bytes;
        if (record) admissions_++;
        return false;
    }

    // [METHOD:mooncake_fast25 | L3 | 512GB SIEVE热内存池替换算法]
    // [METHOD:colloid_sosp24 | L3 | 256GB延迟感知动态准入(盘积压>4MB放宽)]
    // [METHOD:kangaroo_sibyl | L3 | 128GB Ghost二次访问过滤准入(拦截一次冷读)]
    // 2. SIEVE (NSDI'24 libCacheSim), optionally extended with Colloid latency-aware or Kangaroo ghost admission
    bool AccessSIEVE(uint64_t key, uint64_t size_bytes, double importance,
                     double ssd_backlog_mb, bool colloid_mode, bool kangaroo_mode, bool record) {
        auto it = sieve_map_.find(key);
        if (it != sieve_map_.end()) {
            it->second->visited = true;
            it->second->importance = std::max(it->second->importance, importance);
            if (record) hits_++;
            return true;
        }
        if (record) misses_++;
        if (size_bytes > cap_bytes_) return false;

        // Kangaroo / Colloid selective admission: reject cold one-hit wonders when cache is full
        bool seen_before = ghost_set_.count(key) > 0;
        if (kangaroo_mode && used_bytes_ + size_bytes > cap_bytes_ && !seen_before && importance < 1.35) {
            PushGhost(key);
            if (record) rejections_++;
            return false;
        }
        if (colloid_mode && used_bytes_ + size_bytes > cap_bytes_) {
            // Colloid 延迟感知：盘空时只准入二次访问或高价值热点，盘积压时积极接纳分担盘延迟
            bool disk_busy = (ssd_backlog_mb > 4.0);
            if (!disk_busy && !seen_before && importance < 1.15) {
                PushGhost(key);
                if (record) rejections_++;
                return false;
            }
        }

        // SIEVE eviction: scan from hand toward head (older objects at back)
        while (used_bytes_ + size_bytes > cap_bytes_ && !sieve_list_.empty()) {
            if (sieve_hand_ == sieve_list_.end()) {
                sieve_hand_ = std::prev(sieve_list_.end());
            }
            while (sieve_hand_->visited) {
                sieve_hand_->visited = false;
                if (sieve_hand_ == sieve_list_.begin()) {
                    sieve_hand_ = std::prev(sieve_list_.end());
                } else {
                    --sieve_hand_;
                }
            }
            auto victim = sieve_hand_;
            auto next_hand = (victim == sieve_list_.begin()) ? sieve_list_.end() : std::prev(victim);
            used_bytes_ -= victim->size;
            PushGhost(victim->key);
            sieve_map_.erase(victim->key);
            sieve_list_.erase(victim);
            sieve_hand_ = next_hand;
            if (record) evictions_++;
        }

        sieve_list_.push_front(SieveNode{key, size_bytes, false, importance});
        sieve_map_[key] = sieve_list_.begin();
        used_bytes_ += size_bytes;
        if (record) admissions_++;
        return false;
    }

    // 3. S3-FIFO (SOSP'23 libCacheSim): 10% Small FIFO + 90% Main FIFO + Ghost filter
    bool AccessS3FIFO(uint64_t key, uint64_t size_bytes, bool record) {
        auto it = s3_map_.find(key);
        if (it != s3_map_.end()) {
            it->second->freq = std::min(3, it->second->freq + 1);
            if (record) hits_++;
            return true;
        }
        if (record) misses_++;
        if (size_bytes > cap_bytes_) return false;

        uint64_t small_cap = std::max<uint64_t>(size_bytes, cap_bytes_ / 10);
        auto evict_main = [&]() {
            while (!s3_main_.empty()) {
                S3Node n = s3_main_.back();
                s3_main_.pop_back();
                s3_main_bytes_ -= n.size;
                if (n.freq > 0) {
                    n.freq--;
                    s3_main_.push_front(n);
                    s3_main_bytes_ += n.size;
                    s3_map_[n.key] = s3_main_.begin();
                } else {
                    s3_map_.erase(n.key);
                    used_bytes_ -= n.size;
                    if (record) evictions_++;
                    return;
                }
            }
        };
        auto evict_small = [&]() {
            while (!s3_small_.empty()) {
                S3Node n = s3_small_.back();
                s3_small_.pop_back();
                s3_small_bytes_ -= n.size;
                if (n.freq > 0) {
                    // Promote hot item to Main FIFO
                    n.in_main = true;
                    n.freq = 0;
                    s3_main_.push_front(n);
                    s3_main_bytes_ += n.size;
                    s3_map_[n.key] = s3_main_.begin();
                    if (used_bytes_ > cap_bytes_) evict_main();
                } else {
                    s3_map_.erase(n.key);
                    used_bytes_ -= n.size;
                    PushGhost(n.key);
                    if (record) evictions_++;
                    return;
                }
            }
        };

        bool in_ghost = ghost_set_.count(key) > 0;
        while (used_bytes_ + size_bytes > cap_bytes_) {
            if (s3_small_bytes_ >= small_cap && !s3_small_.empty()) {
                evict_small();
            } else if (!s3_main_.empty()) {
                evict_main();
            } else if (!s3_small_.empty()) {
                evict_small();
            } else {
                break;
            }
        }

        if (in_ghost) {
            s3_main_.push_front(S3Node{key, size_bytes, 0, true});
            s3_main_bytes_ += size_bytes;
            s3_map_[key] = s3_main_.begin();
        } else {
            s3_small_.push_front(S3Node{key, size_bytes, 0, false});
            s3_small_bytes_ += size_bytes;
            s3_map_[key] = s3_small_.begin();
        }
        used_bytes_ += size_bytes;
        if (record) admissions_++;
        return false;
    }

    // [METHOD:shade_pecan | L3 | 256GB语义重要性加权缓存替换(保留高价值KV/Engram)]
    // 4. SHADE (FAST'23): Semantic importance-weighted eviction (retains high-value KV prefixes & Engram entries)
    bool AccessSHADE(uint64_t key, uint64_t size_bytes, double importance, bool record) {
        auto it = shade_map_.find(key);
        if (it != shade_map_.end()) {
            it->second.score = it->second.score * 0.85 + importance * 1.5;
            it->second.last_tick = tick_;
            if (record) hits_++;
            return true;
        }
        if (record) misses_++;
        if (size_bytes > cap_bytes_) return false;

        // Admission check when full: skip low-importance cold scans
        if (used_bytes_ + size_bytes > cap_bytes_ && importance < 0.75 && ghost_set_.count(key) == 0) {
            PushGhost(key);
            if (record) rejections_++;
            return false;
        }

        while (used_bytes_ + size_bytes > cap_bytes_ && !shade_map_.empty()) {
            // Evict entry with lowest (importance_score / recency_age)
            auto victim = shade_map_.begin();
            double best_val = 1e18;
            for (auto iter = shade_map_.begin(); iter != shade_map_.end(); ++iter) {
                double age = static_cast<double>(std::max<uint64_t>(1, tick_ - iter->second.last_tick));
                double utility = iter->second.score / std::sqrt(age);
                if (utility < best_val) {
                    best_val = utility;
                    victim = iter;
                }
            }
            used_bytes_ -= victim->second.size;
            PushGhost(victim->first);
            shade_map_.erase(victim);
            if (record) evictions_++;
        }

        shade_map_[key] = ShadeEntry{size_bytes, importance, tick_};
        used_bytes_ += size_bytes;
        if (record) admissions_++;
        return false;
    }

    static constexpr size_t kMaxGhostKeys = 4096;
    uint64_t cap_bytes_ = 0;
    uint64_t used_bytes_ = 0;
    CachePolicy policy_ = CachePolicy::SIEVE;
    uint64_t tick_ = 0;

    uint64_t accesses_ = 0;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
    uint64_t admissions_ = 0;
    uint64_t rejections_ = 0;
    uint64_t evictions_ = 0;

    std::list<LruNode> lru_list_;
    std::unordered_map<uint64_t, std::list<LruNode>::iterator> lru_map_;

    std::list<SieveNode> sieve_list_;
    std::unordered_map<uint64_t, std::list<SieveNode>::iterator> sieve_map_;
    std::list<SieveNode>::iterator sieve_hand_;

    std::list<S3Node> s3_small_;
    std::list<S3Node> s3_main_;
    std::unordered_map<uint64_t, std::list<S3Node>::iterator> s3_map_;
    uint64_t s3_small_bytes_ = 0;
    uint64_t s3_main_bytes_ = 0;

    std::deque<uint64_t> ghost_queue_;
    std::unordered_set<uint64_t> ghost_set_;

    std::unordered_map<uint64_t, ShadeEntry> shade_map_;
};
