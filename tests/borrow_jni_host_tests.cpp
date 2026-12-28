// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/android_borrow_jni.h>
#include "../adapters/android/native/jni_handle_map.hpp"
#include <jni.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr,"failure at line %d: %s\n",__LINE__,#x); std::abort(); } } while (false)
#define JNI_NAME(method) Java_io_github_jichuo1_meguviz_memory_android_NativeMemoryLease_##method
extern "C" jlong JNICALL JNI_NAME(nativeClaim)(JNIEnv *,jclass,jlong);
extern "C" jint JNICALL JNI_NAME(nativeCopy)(JNIEnv *,jclass,jlong,jlong,jbyteArray,jint,jint,jboolean);
extern "C" jint JNICALL JNI_NAME(nativeClose)(JNIEnv *,jclass,jlong);
extern "C" jint JNICALL JNI_NAME(nativeTransfer)(JNIEnv *,jclass,jlong,jlong,jlong,jlong,jint);
extern "C" jobject JNICALL JNI_NAME(nativeDirectBuffer)(JNIEnv *,jclass,jlong,jlong,jlong);
extern "C" void mgmem_borrow_test_fail_staging_allocation();

namespace {
struct Array { std::vector<jbyte> data; };
thread_local bool pending = false;
std::atomic<int> fail_at{0}, calls_after_exception{0};
std::atomic<bool> fail_direct_buffer{false};
std::atomic<void *> last_direct_address{nullptr};
std::atomic<jlong> last_direct_capacity{-1};
jobject direct_sentinel = reinterpret_cast<jobject>(static_cast<uintptr_t>(0x1234));
std::mutex gate_mutex;
std::condition_variable gate_changed;
bool block_read=false, entered=false, release_read=false;
bool block_write=false, release_write=false;
unsigned writes_entered=0;

jobject JNICALL new_direct_buffer(JNIEnv *,void *address,jlong capacity) {
    if (pending) ++calls_after_exception;
    if (fail_direct_buffer.exchange(false)) return nullptr;
    last_direct_address.store(address, std::memory_order_relaxed);
    last_direct_capacity.store(capacity, std::memory_order_relaxed);
    return direct_sentinel;
}
jsize JNICALL length(JNIEnv *,jarray value) {
    if (pending) ++calls_after_exception;
    if (fail_at == 1) {pending=true; return 0;}
    return static_cast<jsize>(reinterpret_cast<Array *>(value)->data.size());
}
jboolean JNICALL exception(JNIEnv *) {return pending ? JNI_TRUE : JNI_FALSE;}
void JNICALL get_region(JNIEnv *,jbyteArray value,jsize start,jsize count,jbyte *out) {
    if (pending) ++calls_after_exception;
    if (fail_at == 2) {if(count) out[0]=42;pending=true; return;}
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        if (block_write) {++writes_entered;gate_changed.notify_all();gate_changed.wait(lock,[]{return release_write;});}
    }
    auto *array=reinterpret_cast<Array *>(value);
    std::memcpy(out,array->data.data()+start,static_cast<size_t>(count));
}
void JNICALL set_region(JNIEnv *,jbyteArray value,jsize start,jsize count,const jbyte *in) {
    if (pending) ++calls_after_exception;
    if (fail_at == 3) {pending=true; return;}
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        if (block_read) {entered=true;gate_changed.notify_all();gate_changed.wait(lock,[]{return release_read;});}
    }
    auto *array=reinterpret_cast<Array *>(value);
    std::memcpy(array->data.data()+start,in,static_cast<size_t>(count));
}
struct Env {
    JNINativeInterface_ table{};
    JNIEnv_ env{};
    Env() {table.GetArrayLength=&length;table.ExceptionCheck=&exception;
        table.GetByteArrayRegion=&get_region;table.SetByteArrayRegion=&set_region;
        table.NewDirectByteBuffer=&new_direct_buffer;env.functions=&table;}
};
struct Owner {
    std::atomic<int> pins{1};
    static void retain(void *p) {++static_cast<Owner *>(p)->pins;}
    static void release(void *p) {--static_cast<Owner *>(p)->pins;}
};
struct Fixture {
    mgmem_domain *domain=nullptr;
    mgmem_handle_v1 owner{};
    Owner lifetime;
    mgmem_domain_lifetime_v1 callbacks{sizeof(callbacks),1,&lifetime,&Owner::retain,&Owner::release};
    Fixture() {
        mgmem_domain_options_v1 opts{sizeof(opts),MGMEM_ABI_MAJOR,MGMEM_ABI_MINOR,0,MGMEM_SYSTEM,0,8192,0,nullptr};
        REQUIRE(mgmem_domain_create_v1(&opts,&domain)==MGMEM_OK);
        REQUIRE(mgmem_allocate_v1(domain,128,64,&owner)==MGMEM_OK);
        mgmem_borrow_v1 initial{};
        REQUIRE(mgmem_borrow_acquire_v1(domain,owner,0,128,MGMEM_WRITE,&initial)==MGMEM_OK);
        std::memset(initial.data,0x5a,128);
        REQUIRE(mgmem_borrow_release_v1(domain,initial.lease)==MGMEM_OK);
    }
    void finish() {
        REQUIRE(lifetime.pins==1);
        REQUIRE(mgmem_domain_collect_v1(domain)==MGMEM_OK);
        REQUIRE(mgmem_domain_drain_v1(domain,0)==MGMEM_OK);
        REQUIRE(mgmem_domain_destroy_v1(domain)==MGMEM_OK);
        domain=nullptr;
    }
};
jbyteArray as_array(Array &a) {return reinterpret_cast<jbyteArray>(&a);}
std::atomic<int> failing_releases{0};
mgmem_status external_retain(void *) {return MGMEM_OK;}
void external_release(void *) {++failing_releases;throw 7;}
void throw_retain(void *) {throw 11;}
void throw_life_release(void *) {++failing_releases;throw 13;}

struct MapReentrantPayload {
    mgmem_jni_detail::ShardedHandleMap<std::shared_ptr<MapReentrantPayload>, 16> *map = nullptr;
    uint64_t probe_id = 0;
    std::atomic<int> *dtor_count = nullptr;
    ~MapReentrantPayload() noexcept {
        if (dtor_count) dtor_count->fetch_add(1, std::memory_order_acq_rel);
        if (map && probe_id != 0) {
            auto found = map->find(probe_id);
            (void)found;
        }
    }
};

template<size_t Shards>
void test_sharded_map_basic_and_oracle() {
    using mgmem_jni_detail::InsertStatus;
    using mgmem_jni_detail::ShardedHandleMap;
    ShardedHandleMap<std::shared_ptr<int>, Shards> map(256);
    REQUIRE(map.count() == 0 && map.heap_slot_bytes() == 0);

    // Reject null shared_ptr before reserving capacity or advancing monotonic ID.
    uint64_t null_id = 77;
    std::shared_ptr<int> null_ptr;
    REQUIRE(map.insert_next(null_ptr, null_id) == InsertStatus::InvalidValue && null_id == 0);
    REQUIRE(map.insert_exact(5, null_ptr) == InsertStatus::InvalidValue);
    REQUIRE(map.count() == 0 && map.heap_slot_bytes() == 0);

    // Single element uses inline slot (zero heap).
    uint64_t id1 = 0;
    auto v1 = std::make_shared<int>(42);
    REQUIRE(map.insert_next(v1, id1) == InsertStatus::Ok && id1 == 1);
    REQUIRE(map.count() == 1 && map.heap_slot_bytes() == 0);
    REQUIRE(map.find(id1) == v1 && map.find(0) == nullptr && map.find(999) == nullptr);
    REQUIRE(!map.erase_matching(id1, std::make_shared<int>(99)));
    REQUIRE(map.erase_matching(id1, v1) && map.count() == 0 && map.heap_slot_bytes() == 0);
    REQUIRE(!map.erase_matching(id1, v1) && !map.erase(id1) && !map.erase(0) && map.count() == 0);

    // Deterministic randomized oracle comparing backward-shift open addressing to std::map.
    std::map<uint64_t, std::shared_ptr<int>> oracle;
    uint64_t rng = 0x9E3779B97F4A7C15ull ^ static_cast<uint64_t>(Shards);
    auto next_u64 = [&]() -> uint64_t {
        rng += 0x9E3779B97F4A7C15ull;
        uint64_t z = rng;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    std::vector<uint64_t> live_ids;
    for (int step = 0; step < 6000; ++step) {
        const uint64_t r = next_u64() % 100;
        if (r < 55) {
            uint64_t id = 0;
            auto val = std::make_shared<int>(step);
            const auto st = map.insert_next(val, id);
            if (oracle.size() >= 256) {
                REQUIRE(st == InsertStatus::AtCapacity && id == 0);
            } else {
                REQUIRE(st == InsertStatus::Ok && id != 0);
                REQUIRE(oracle.emplace(id, val).second);
                live_ids.push_back(id);
            }
        } else if (r < 85 && !live_ids.empty()) {
            const size_t idx = static_cast<size_t>(next_u64() % live_ids.size());
            const uint64_t id = live_ids[idx];
            REQUIRE(map.erase_matching(id, oracle[id]));
            REQUIRE(!map.erase(id));
            oracle.erase(id);
            live_ids[idx] = live_ids.back();
            live_ids.pop_back();
        } else if (!live_ids.empty()) {
            const uint64_t id = live_ids[static_cast<size_t>(next_u64() % live_ids.size())];
            REQUIRE(map.find(id) == oracle[id]);
        }
        REQUIRE(map.count() == oracle.size());
    }
    size_t visited = 0;
    map.for_each_locked([&](uint64_t id, const std::shared_ptr<int> &val) noexcept {
        if (id != 0 && val) ++visited;
    });
    REQUIRE(visited == oracle.size());
    for (const auto &kv : oracle) {
        REQUIRE(map.find(kv.first) == kv.second);
        REQUIRE(map.erase_matching(kv.first, kv.second));
    }
    REQUIRE(map.count() == 0 && map.heap_slot_bytes() == 0);
}

void test_sharded_handle_map() {
    using mgmem_jni_detail::InsertStatus;
    using mgmem_jni_detail::ShardedHandleMap;
    test_sharded_map_basic_and_oracle<1>();
    test_sharded_map_basic_and_oracle<8>();
    test_sharded_map_basic_and_oracle<16>();
    test_sharded_map_basic_and_oracle<32>();

    // Exact priority: AtCapacity before IdOverflow near INT64_MAX; no wraparound at UINT64_MAX.
    {
        constexpr uint64_t max_i64 = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
        ShardedHandleMap<std::shared_ptr<int>, 16> map(2, max_i64, max_i64 - 1);
        auto a = std::make_shared<int>(1), b = std::make_shared<int>(2), c = std::make_shared<int>(3);
        uint64_t ia = 0, ib = 0, ic = 99;
        REQUIRE(map.insert_next(a, ia) == InsertStatus::Ok && ia == max_i64 - 1);
        REQUIRE(map.insert_next(b, ib) == InsertStatus::Ok && ib == max_i64);
        REQUIRE(map.insert_next(c, ic) == InsertStatus::AtCapacity && ic == 0 && map.count() == 2);
        REQUIRE(map.erase_matching(ia, a) && map.count() == 1);
        REQUIRE(map.insert_next(c, ic) == InsertStatus::IdOverflow && ic == 0 && map.count() == 1);
        REQUIRE(map.erase_matching(ib, b) && map.count() == 0 && map.heap_slot_bytes() == 0);

        constexpr uint64_t max_u64 = (std::numeric_limits<uint64_t>::max)();
        ShardedHandleMap<std::shared_ptr<int>, 4> umap(4, max_u64, max_u64);
        uint64_t iu = 0;
        REQUIRE(umap.insert_next(a, iu) == InsertStatus::Ok && iu == max_u64);
        REQUIRE(umap.insert_next(b, iu) == InsertStatus::IdOverflow && iu == 0 && umap.count() == 1);
        REQUIRE(umap.erase_matching(max_u64, a) && umap.count() == 0 && umap.heap_slot_bytes() == 0);
    }

    // Synthetic IDs via insert_exact + DuplicateKey + id==0 rejection.
    {
        ShardedHandleMap<std::shared_ptr<int>, 16> map(100);
        auto v = std::make_shared<int>(100);
        REQUIRE(map.insert_exact(0, v) == InsertStatus::IdOverflow);
        REQUIRE(map.insert_exact(100, v) == InsertStatus::Ok);
        REQUIRE(map.insert_exact(100, v) == InsertStatus::DuplicateKey && map.count() == 1);
        for (uint64_t id = 900; id <= 980; ++id)
            REQUIRE(map.insert_exact(id, std::make_shared<int>(static_cast<int>(id))) == InsertStatus::Ok);
        REQUIRE(map.count() == 82);
        for (uint64_t id = 900; id <= 980; ++id) {
            auto got = map.find(id);
            REQUIRE(got && *got == static_cast<int>(id));
            REQUIRE(map.erase(id));
        }
        REQUIRE(map.erase(100) && map.count() == 0 && map.heap_slot_bytes() == 0);
    }

    // Lock-outside destruction: ~MapReentrantPayload re-enters same shard without deadlock.
    {
        ShardedHandleMap<std::shared_ptr<MapReentrantPayload>, 16> map(32);
        std::atomic<int> dtors{0};
        uint64_t id = 0;
        {
            auto p = std::make_shared<MapReentrantPayload>();
            p->map = &map; p->dtor_count = &dtors;
            REQUIRE(map.insert_next(p, id) == InsertStatus::Ok);
            p->probe_id = id;
        }
        REQUIRE(dtors.load() == 0);
        REQUIRE(map.erase(id) && dtors.load() == 1 && map.count() == 0 && map.heap_slot_bytes() == 0);
    }

    // 8-thread concurrent insert_next / find / erase_matching / for_each_locked stress.
    {
        ShardedHandleMap<std::shared_ptr<int>, 32> map(256);
        std::atomic<bool> stop{false};
        std::thread sampler([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                size_t seen = 0;
                map.for_each_locked([&](uint64_t, const std::shared_ptr<int> &v) noexcept {
                    if (v) ++seen;
                });
                (void)seen;
            }
        });
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&, t]() {
                std::vector<std::pair<uint64_t, std::shared_ptr<int>>> live;
                for (int i = 0; i < 600; ++i) {
                    uint64_t id = 0;
                    auto v = std::make_shared<int>(t * 10000 + i);
                    const auto st = map.insert_next(v, id);
                    if (st == InsertStatus::Ok) {
                        REQUIRE(map.find(id) == v);
                        live.emplace_back(id, std::move(v));
                    } else {
                        REQUIRE(st == InsertStatus::AtCapacity);
                    }
                    if (live.size() >= 8) {
                        const size_t idx = static_cast<size_t>(i) % live.size();
                        REQUIRE(map.erase_matching(live[idx].first, live[idx].second));
                        live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
                    }
                }
                for (const auto &kv : live) REQUIRE(map.erase_matching(kv.first, kv.second));
            });
        }
        for (auto &w : workers) w.join();
        stop.store(true, std::memory_order_release);
        sampler.join();
        REQUIRE(map.count() == 0 && map.heap_slot_bytes() == 0);
    }
}

void test_multithreaded_borrow_jni(JNIEnv *env) {
    constexpr int kThreads = 8;
    constexpr int kIters = 250;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([env, t]() {
            mgmem_domain *dom = nullptr;
            mgmem_domain_options_v1 opts{sizeof(opts), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0,
                MGMEM_SYSTEM, 0, 131072, 0, nullptr};
            REQUIRE(mgmem_domain_create_v1(&opts, &dom) == MGMEM_OK);
            mgmem_handle_v1 src_o{}, dst_o{};
            REQUIRE(mgmem_allocate_v1(dom, 128, 64, &src_o) == MGMEM_OK);
            REQUIRE(mgmem_allocate_v1(dom, 128, 64, &dst_o) == MGMEM_OK);
            for (auto h : {src_o, dst_o}) {
                mgmem_borrow_v1 init{};
                REQUIRE(mgmem_borrow_acquire_v1(dom, h, 0, 128, MGMEM_WRITE, &init) == MGMEM_OK);
                std::memset(init.data, static_cast<int>(0x20 + t), 128);
                REQUIRE(mgmem_borrow_release_v1(dom, init.lease) == MGMEM_OK);
            }
            Owner life;
            mgmem_domain_lifetime_v1 cb{sizeof(cb), 1, &life, &Owner::retain, &Owner::release};
            Array write_buf{std::vector<jbyte>(64, 0)};
            Array read_buf{std::vector<jbyte>(64, 0)};
            for (int i = 0; i < kIters; ++i) {
                const jbyte tag = static_cast<jbyte>((t * 17 + i) & 0x7f);
                std::fill(write_buf.data.begin(), write_buf.data.end(), tag);
                uint64_t tok_src = 0, tok_dst = 0, tok_cancel = 0;
                REQUIRE(mgmem_android_borrow_register_v1(dom, &cb, src_o, 0, 64,
                        MGMEM_WRITE, MGMEM_ANDROID_BORROW_INITIALIZED, &tok_src) == MGMEM_OK);
                REQUIRE(mgmem_android_borrow_register_v1(dom, &cb, dst_o, 0, 64,
                        MGMEM_WRITE, MGMEM_ANDROID_BORROW_INITIALIZED, &tok_dst) == MGMEM_OK);
                REQUIRE(JNI_NAME(nativeClaim)(env, nullptr, static_cast<jlong>(tok_src)) == -64);
                REQUIRE(JNI_NAME(nativeClaim)(env, nullptr, static_cast<jlong>(tok_dst)) == -64);
                REQUIRE(JNI_NAME(nativeCopy)(env, nullptr, static_cast<jlong>(tok_src), 0,
                        as_array(write_buf), 0, 64, JNI_TRUE) == MGMEM_OK);
                REQUIRE(JNI_NAME(nativeTransfer)(nullptr, nullptr, static_cast<jlong>(tok_src), 0,
                        static_cast<jlong>(tok_dst), 0, 64) == MGMEM_OK);
                REQUIRE(JNI_NAME(nativeCopy)(env, nullptr, static_cast<jlong>(tok_dst), 0,
                        as_array(read_buf), 0, 64, JNI_FALSE) == MGMEM_OK);
                REQUIRE(read_buf.data.front() == tag && read_buf.data.back() == tag);
                REQUIRE(JNI_NAME(nativeDirectBuffer)(env, nullptr, static_cast<jlong>(tok_dst), 0, 64) == direct_sentinel);
                REQUIRE(JNI_NAME(nativeClose)(env, nullptr, static_cast<jlong>(tok_src)) == MGMEM_OK);
                REQUIRE(JNI_NAME(nativeClose)(env, nullptr, static_cast<jlong>(tok_dst)) == MGMEM_OK);
                if ((i & 7) == 0) {
                    REQUIRE(mgmem_android_borrow_register_v1(dom, &cb, src_o, 0, 32,
                            MGMEM_READ, MGMEM_ANDROID_BORROW_INITIALIZED, &tok_cancel) == MGMEM_OK);
                    REQUIRE(mgmem_android_borrow_cancel_v1(tok_cancel) == MGMEM_OK);
                }
            }
            REQUIRE(life.pins == 1);
            REQUIRE(mgmem_release_v1(dom, src_o) == MGMEM_OK);
            REQUIRE(mgmem_release_v1(dom, dst_o) == MGMEM_OK);
            REQUIRE(mgmem_domain_begin_close_v1(dom) == MGMEM_OK);
            REQUIRE(mgmem_domain_collect_v1(dom) == MGMEM_OK);
            REQUIRE(mgmem_domain_drain_v1(dom, 0) == MGMEM_OK);
            REQUIRE(mgmem_domain_destroy_v1(dom) == MGMEM_OK);
        });
    }
    for (auto &w : workers) w.join();
}
}

int main() {
    Env environment; auto *env=&environment.env;
    {
        Fixture f; uint64_t id=9;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,16,MGMEM_READ,0,&id)==MGMEM_INVALID_ARGUMENT && id==0);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,nullptr)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_android_borrow_register_v1(nullptr,&f.callbacks,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,nullptr,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        auto bad_life=f.callbacks; bad_life.struct_size=sizeof(bad_life)-1;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&bad_life,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        bad_life=f.callbacks; bad_life.version=2;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&bad_life,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        bad_life=f.callbacks; bad_life.retain=nullptr;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&bad_life,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        bad_life=f.callbacks; bad_life.release=nullptr;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&bad_life,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,0,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,std::numeric_limits<uint64_t>::max(),MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,16,MGMEM_WRITE+1,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        auto wrong_origin=f.owner; wrong_origin.runtime_origin^=1;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,wrong_origin,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,std::numeric_limits<uint64_t>::max(),16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_android_borrow_cancel_v1(0)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(f.lifetime.pins==1);
        // Failed borrow_acquire (busy writer) must roll back lifetime.release cleanly.
        mgmem_borrow_v1 writer{};
        REQUIRE(mgmem_borrow_acquire_v1(f.domain,f.owner,0,16,MGMEM_WRITE,&writer)==MGMEM_OK);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_BUSY && id==0);
        REQUIRE(f.lifetime.pins==1);
        REQUIRE(mgmem_borrow_release_v1(f.domain,writer.lease)==MGMEM_OK);
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_OK);
        REQUIRE(f.lifetime.pins==2);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,static_cast<jlong>(id))==MGMEM_BUSY);
        REQUIRE(mgmem_android_borrow_cancel_v1(id)==MGMEM_OK && f.lifetime.pins==1);
        REQUIRE(mgmem_android_borrow_cancel_v1(id)==MGMEM_STALE_HANDLE);
        REQUIRE(mgmem_release_v1(f.domain,f.owner)==MGMEM_OK);
        REQUIRE(mgmem_domain_begin_close_v1(f.domain)==MGMEM_OK);f.finish();
    }
    {
        // Invalid tokens for nativeClaim / nativeClose / nativeDirectBuffer.
        for (const jlong bad_tok : {jlong{0}, jlong{-1}, std::numeric_limits<jlong>::min(), std::numeric_limits<jlong>::max()}) {
            REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,bad_tok)==0);
            REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,bad_tok,0,1)==nullptr);
            const auto st=JNI_NAME(nativeClose)(env,nullptr,bad_tok);
            REQUIRE(bad_tok<=0 ? st==MGMEM_INVALID_ARGUMENT : st==MGMEM_STALE_HANDLE);
        }
    }
    {
        Fixture f; uint64_t id=0;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,4,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,static_cast<jlong>(id),0,8)==nullptr); // unclaimed
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,id)==16);
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,id)==0);
        REQUIRE(mgmem_android_borrow_cancel_v1(id)==MGMEM_BUSY);
        REQUIRE(mgmem_release_v1(f.domain,f.owner)==MGMEM_OK);
        REQUIRE(mgmem_domain_begin_close_v1(f.domain)==MGMEM_OK);
        Array data{std::vector<jbyte>(20,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),2,16,JNI_FALSE)==MGMEM_OK);
        for(int i=2;i<18;++i) REQUIRE(data.data[i]==0x5a);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),0,1,JNI_TRUE)==MGMEM_UNSUPPORTED);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,15,as_array(data),0,2,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,16,as_array(data),20,0,JNI_FALSE)==MGMEM_OK);
        // Negative/overflow/null arguments to nativeCopy.
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,0,0,as_array(data),0,1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,-1,0,as_array(data),0,1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,-1,as_array(data),0,1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,std::numeric_limits<jlong>::min(),as_array(data),0,1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,nullptr,0,1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),-1,1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),0,-1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,std::numeric_limits<jlong>::max(),as_array(data),0,1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),std::numeric_limits<jint>::max(),1,JNI_FALSE)==MGMEM_INVALID_ARGUMENT);
        // nativeDirectBuffer boundary and success checks.
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,-1,1)==nullptr);
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,0,0)==nullptr);
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,0,-1)==nullptr);
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,0,static_cast<jlong>(std::numeric_limits<jint>::max())+1)==nullptr);
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,std::numeric_limits<jlong>::max(),1)==nullptr);
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,15,2)==nullptr);
        last_direct_address=nullptr; last_direct_capacity=-1;
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,4,8)==direct_sentinel);
        REQUIRE(last_direct_address!=nullptr && last_direct_capacity==8);
        fail_direct_buffer=true;
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,4,8)==nullptr);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,id)==MGMEM_OK && f.lifetime.pins==1);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,id)==MGMEM_STALE_HANDLE);
        REQUIRE(JNI_NAME(nativeDirectBuffer)(env,nullptr,id,0,1)==nullptr);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),0,1,JNI_FALSE)==MGMEM_STALE_HANDLE);
        f.finish();
    }
    {
        Fixture f;uint64_t id=0;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,8,MGMEM_WRITE,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_OK);
        Array data{std::vector<jbyte>{1,2,3,4}};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),0,1,JNI_TRUE)==MGMEM_IS_CLOSED); // unclaimed
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,id)==-8);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,2,as_array(data),0,4,JNI_TRUE)==MGMEM_OK);
        Array output{std::vector<jbyte>(4,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,2,as_array(output),0,4,JNI_FALSE)==MGMEM_OK && output.data==data.data);
        for (int stage=1;stage<=3;++stage) {
            Array before{std::vector<jbyte>(8,0)};
            REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(before),0,8,JNI_FALSE)==MGMEM_OK);
            fail_at=stage;pending=false;calls_after_exception=0;
            REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),0,1,stage==2?JNI_TRUE:JNI_FALSE)==MGMEM_PROVIDER_ERROR);
            REQUIRE(pending && calls_after_exception==0);pending=false;fail_at=0;
            Array after{std::vector<jbyte>(8,0)};
            REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(after),0,8,JNI_FALSE)==MGMEM_OK && before.data==after.data);
        }
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(data),0,
            MGMEM_ANDROID_BORROW_MAX_WRITE_BYTES+1,JNI_TRUE)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(mgmem_release_v1(f.domain,f.owner)==MGMEM_OK);
        REQUIRE(mgmem_domain_begin_close_v1(f.domain)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,id)==MGMEM_OK);f.finish();
    }
    {
        // Inline/heap staging boundaries (1024 vs 1025 bytes), heap staging JNI exception recovery,
        // and reads strictly larger than MAX_WRITE_BYTES.
        constexpr size_t large_len = MGMEM_ANDROID_BORROW_MAX_WRITE_BYTES + 1;
        mgmem_domain *domain=nullptr;
        mgmem_domain_options_v1 opts{sizeof(opts),MGMEM_ABI_MAJOR,MGMEM_ABI_MINOR,0,MGMEM_SYSTEM,0,2*1024*1024,0,nullptr};
        REQUIRE(mgmem_domain_create_v1(&opts,&domain)==MGMEM_OK);
        mgmem_handle_v1 owner{}; mgmem_borrow_v1 init{};
        REQUIRE(mgmem_allocate_v1(domain,large_len,64,&owner)==MGMEM_OK);
        REQUIRE(mgmem_borrow_acquire_v1(domain,owner,0,large_len,MGMEM_WRITE,&init)==MGMEM_OK);
        std::memset(init.data,0x33,large_len);
        REQUIRE(mgmem_borrow_release_v1(domain,init.lease)==MGMEM_OK);
        Owner life; mgmem_domain_lifetime_v1 cb{sizeof(cb),1,&life,&Owner::retain,&Owner::release};
        uint64_t id=0;
        REQUIRE(mgmem_android_borrow_register_v1(domain,&cb,owner,0,large_len,MGMEM_WRITE,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,id)==-static_cast<jlong>(large_len));
        Array read_all{std::vector<jbyte>(large_len,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(read_all),0,static_cast<jint>(large_len),JNI_FALSE)==MGMEM_OK);
        REQUIRE(read_all.data.front()==0x33 && read_all.data.back()==0x33);
        Array patch1024{std::vector<jbyte>(1024,0x44)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(patch1024),0,1024,JNI_TRUE)==MGMEM_OK);
        Array patch1025{std::vector<jbyte>(1025,0x55)};
        fail_at=2;pending=false;calls_after_exception=0;
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,1024,as_array(patch1025),0,1025,JNI_TRUE)==MGMEM_PROVIDER_ERROR);
        REQUIRE(pending && calls_after_exception==0);pending=false;fail_at=0;
        Array verify{std::vector<jbyte>(2049,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(verify),0,2049,JNI_FALSE)==MGMEM_OK);
        REQUIRE(verify.data[0]==0x44 && verify.data[1023]==0x44 && verify.data[1024]==0x33 && verify.data[2048]==0x33);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,1024,as_array(patch1025),0,1025,JNI_TRUE)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,id)==MGMEM_OK);
        REQUIRE(mgmem_release_v1(domain,owner)==MGMEM_OK && mgmem_domain_begin_close_v1(domain)==MGMEM_OK);
        REQUIRE(mgmem_domain_collect_v1(domain)==MGMEM_OK && mgmem_domain_drain_v1(domain,0)==MGMEM_OK && mgmem_domain_destroy_v1(domain)==MGMEM_OK);
    }
    {
        Fixture f;uint64_t id=0;
        REQUIRE(mgmem_android_borrow_register_v1(f.domain,&f.callbacks,f.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,id)==16);
        REQUIRE(mgmem_release_v1(f.domain,f.owner)==MGMEM_OK);
        REQUIRE(mgmem_domain_begin_close_v1(f.domain)==MGMEM_OK);
        Array output{std::vector<jbyte>(16,0)};block_read=true;entered=false;release_read=false;
        std::atomic<bool> closed{false};
        std::thread reader([&]{REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,id,0,as_array(output),0,16,JNI_FALSE)==MGMEM_OK);});
        {std::unique_lock<std::mutex> lock(gate_mutex);gate_changed.wait(lock,[]{return entered;});}
        std::thread closer([&]{REQUIRE(JNI_NAME(nativeClose)(env,nullptr,id)==MGMEM_OK);closed=true;});
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        REQUIRE(!closed && f.lifetime.pins==2);
        {std::lock_guard<std::mutex> lock(gate_mutex);release_read=true;gate_changed.notify_all();}
        reader.join();closer.join();block_read=false;
        REQUIRE(closed && f.lifetime.pins==1 && output.data[0]==0x5a);f.finish();
    }
    {
        // Hold all runtime staging permits inside concurrent JNI calls. A
        // seventeenth writer is rejected before mutating its native backing;
        // after release, quota is reusable and close waits for an active write.
        constexpr size_t chunk=MGMEM_ANDROID_BORROW_MAX_WRITE_BYTES;
        constexpr unsigned parallel=16;
        static_assert(parallel*chunk==MGMEM_ANDROID_BORROW_RUNTIME_STAGING_BYTES,"test expects 16 slots");
        mgmem_domain *domain=nullptr;
        mgmem_domain_options_v1 opts{sizeof(opts),MGMEM_ABI_MAJOR,MGMEM_ABI_MINOR,0,MGMEM_SYSTEM,0,24*1024*1024,0,nullptr};
        REQUIRE(mgmem_domain_create_v1(&opts,&domain)==MGMEM_OK);
        Owner owner;mgmem_domain_lifetime_v1 life{sizeof(life),1,&owner,&Owner::retain,&Owner::release};
        std::vector<uint64_t> ids(parallel+1);
        for (auto &id:ids) {
            mgmem_handle_v1 allocation{};mgmem_borrow_v1 init{};
            REQUIRE(mgmem_allocate_v1(domain,chunk,64,&allocation)==MGMEM_OK);
            REQUIRE(mgmem_borrow_acquire_v1(domain,allocation,0,chunk,MGMEM_WRITE,&init)==MGMEM_OK);
            std::memset(init.data,0x5a,chunk);
            REQUIRE(mgmem_borrow_release_v1(domain,init.lease)==MGMEM_OK);
            REQUIRE(mgmem_android_borrow_register_v1(domain,&life,allocation,0,chunk,MGMEM_WRITE,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_OK);
            REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,id)==-static_cast<jlong>(chunk));
            REQUIRE(mgmem_release_v1(domain,allocation)==MGMEM_OK);
        }
        REQUIRE(mgmem_domain_begin_close_v1(domain)==MGMEM_OK);
        Array data{std::vector<jbyte>(chunk,7)};
        {std::lock_guard<std::mutex> lock(gate_mutex);block_write=true;release_write=false;writes_entered=0;}
        std::vector<std::thread> writers;
        for(unsigned i=0;i<parallel;++i) writers.emplace_back([&,i] {
            REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,ids[i],0,as_array(data),0,static_cast<jint>(chunk),JNI_TRUE)==MGMEM_OK);
        });
        {
            std::unique_lock<std::mutex> lock(gate_mutex);
            REQUIRE(gate_changed.wait_for(lock,std::chrono::seconds(10),[]{return writes_entered==parallel;}));
        }
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,ids.back(),0,as_array(data),0,static_cast<jint>(chunk),JNI_TRUE)==MGMEM_OUT_OF_BUDGET);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,ids.back(),0,as_array(data),0,1,JNI_TRUE)==MGMEM_OUT_OF_BUDGET);
        Array untouched{std::vector<jbyte>(1,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,ids.back(),0,as_array(untouched),0,1,JNI_FALSE)==MGMEM_OK && untouched.data[0]==0x5a);
        std::atomic<bool> closed{false};
        std::thread closer([&] {REQUIRE(JNI_NAME(nativeClose)(env,nullptr,ids[0])==MGMEM_OK);closed=true;});
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        REQUIRE(!closed && owner.pins==static_cast<int>(parallel)+2);
        {std::lock_guard<std::mutex> lock(gate_mutex);release_write=true;block_write=false;gate_changed.notify_all();}
        for(auto &thread:writers) thread.join();
        closer.join();
        REQUIRE(closed && owner.pins==static_cast<int>(parallel)+1);
        mgmem_borrow_test_fail_staging_allocation();
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,ids.back(),0,as_array(data),0,static_cast<jint>(chunk),JNI_TRUE)==MGMEM_OUT_OF_MEMORY);
        Array after_oom{std::vector<jbyte>(chunk,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,ids.back(),0,as_array(after_oom),0,static_cast<jint>(chunk),JNI_FALSE)==MGMEM_OK);
        REQUIRE(after_oom.data==std::vector<jbyte>(chunk,0x5a));
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,ids.back(),0,as_array(data),0,static_cast<jint>(chunk),JNI_TRUE)==MGMEM_OK);
        for(unsigned i=1;i<ids.size();++i) REQUIRE(JNI_NAME(nativeClose)(env,nullptr,ids[i])==MGMEM_OK);
        REQUIRE(owner.pins==1 && mgmem_domain_collect_v1(domain)==MGMEM_OK &&
                mgmem_domain_drain_v1(domain,0)==MGMEM_OK && mgmem_domain_destroy_v1(domain)==MGMEM_OK);
    }
    {
        Fixture source, destination; uint64_t from=0, to=0;
        REQUIRE(mgmem_android_borrow_register_v1(source.domain,&source.callbacks,source.owner,0,32,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&from)==MGMEM_OK);
        REQUIRE(mgmem_android_borrow_register_v1(destination.domain,&destination.callbacks,destination.owner,0,32,MGMEM_WRITE,MGMEM_ANDROID_BORROW_INITIALIZED,&to)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,from)==32 && JNI_NAME(nativeClaim)(env,nullptr,to)==-32);
        REQUIRE(mgmem_release_v1(source.domain,source.owner)==MGMEM_OK && mgmem_domain_begin_close_v1(source.domain)==MGMEM_OK);
        REQUIRE(mgmem_release_v1(destination.domain,destination.owner)==MGMEM_OK && mgmem_domain_begin_close_v1(destination.domain)==MGMEM_OK);
        Array cleared{std::vector<jbyte>(32,0)}, output{std::vector<jbyte>(32,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,to,0,as_array(cleared),0,32,JNI_TRUE)==MGMEM_OK);
        // No array JNI function or staging allocation is needed for transfer.
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,4,to,8,16)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,to,0,as_array(output),0,32,JNI_FALSE)==MGMEM_OK);
        for (unsigned i=0;i<32;++i) REQUIRE(output.data[i]==(i>=8 && i<24 ? 0x5a : 0));
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,to,0,from,0,1)==MGMEM_UNSUPPORTED);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,31,to,0,2)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,0,to,32,1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,0,to,0,MGMEM_ANDROID_BORROW_MAX_WRITE_BYTES+1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,0,0,to,0,1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,0,-1,0,1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,-1,to,0,1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,0,to,-1,1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,0,to,0,-1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,std::numeric_limits<jlong>::max(),to,0,1)==MGMEM_INVALID_ARGUMENT);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,0,to,std::numeric_limits<jlong>::max(),1)==MGMEM_INVALID_ARGUMENT);
        Array unchanged{std::vector<jbyte>(32,0)};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,to,0,as_array(unchanged),0,32,JNI_FALSE)==MGMEM_OK && unchanged.data==output.data);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,32,to,32,0)==MGMEM_OK);
        Array pattern{std::vector<jbyte>{0,1,2,3,4,5,6,7}};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,to,0,as_array(pattern),0,8,JNI_TRUE)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,to,0,to,2,6)==MGMEM_OK);
        Array overlap{std::vector<jbyte>(8,0)}, expected{std::vector<jbyte>{0,1,0,1,2,3,4,5}};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,to,0,as_array(overlap),0,8,JNI_FALSE)==MGMEM_OK && overlap.data==expected.data);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,to,2,to,0,6)==MGMEM_OK);
        Array backward{std::vector<jbyte>(8,0)}, expected_back{std::vector<jbyte>{0,1,2,3,4,5,4,5}};
        REQUIRE(JNI_NAME(nativeCopy)(env,nullptr,to,0,as_array(backward),0,8,JNI_FALSE)==MGMEM_OK && backward.data==expected_back.data);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,from)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,from,0,to,0,1)==MGMEM_STALE_HANDLE);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,to)==MGMEM_OK);
        source.finish();destination.finish();
    }
    {
        // Opposite transfer directions share the same token lock order, and concurrent close never races unsafely.
        Fixture a,b; uint64_t x=0,y=0;
        REQUIRE(mgmem_android_borrow_register_v1(a.domain,&a.callbacks,a.owner,0,32,MGMEM_WRITE,MGMEM_ANDROID_BORROW_INITIALIZED,&x)==MGMEM_OK);
        REQUIRE(mgmem_android_borrow_register_v1(b.domain,&b.callbacks,b.owner,0,32,MGMEM_WRITE,MGMEM_ANDROID_BORROW_INITIALIZED,&y)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,x)==-32 && JNI_NAME(nativeClaim)(env,nullptr,y)==-32);
        std::thread forward([&] {for (unsigned i=0;i<1000;++i) REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,x,0,y,0,32)==MGMEM_OK);});
        std::thread reverse([&] {for (unsigned i=0;i<1000;++i) REQUIRE(JNI_NAME(nativeTransfer)(nullptr,nullptr,y,0,x,0,32)==MGMEM_OK);});
        forward.join();reverse.join();
        std::thread transferrer([&] {
            for (unsigned i=0;i<200;++i) {
                const auto st=JNI_NAME(nativeTransfer)(nullptr,nullptr,x,0,y,0,32);
                REQUIRE(st==MGMEM_OK || st==MGMEM_IS_CLOSED || st==MGMEM_STALE_HANDLE);
            }
        });
        std::thread closer([&] { REQUIRE(JNI_NAME(nativeClose)(env,nullptr,x)==MGMEM_OK); });
        transferrer.join();closer.join();
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,y)==MGMEM_OK);
        REQUIRE(mgmem_release_v1(a.domain,a.owner)==MGMEM_OK && mgmem_domain_begin_close_v1(a.domain)==MGMEM_OK);
        REQUIRE(mgmem_release_v1(b.domain,b.owner)==MGMEM_OK && mgmem_domain_begin_close_v1(b.domain)==MGMEM_OK);
        a.finish();b.finish();
    }
    {
        // A violating origin callback can consume a lease before returning an
        // error. The adapter must not release the owner pin or retry the lease.
        mgmem_domain *domain=nullptr;
        mgmem_domain_options_v1 opts{sizeof(opts),MGMEM_ABI_MAJOR,MGMEM_ABI_MINOR,0,MGMEM_SYSTEM,0,8192,0,nullptr};
        REQUIRE(mgmem_domain_create_v1(&opts,&domain)==MGMEM_OK);
        static unsigned char bytes[32]{};
        mgmem_external_buffer_v1 ext{sizeof(ext),MGMEM_ABI_MAJOR,MGMEM_ABI_MINOR,0,bytes,sizeof(bytes),1,
            923,MGMEM_READ,0,nullptr,&external_retain,&external_release,mgmem_runtime_origin_v1()};
        mgmem_handle_v1 allocation{};
        REQUIRE(mgmem_import_external_v1(domain,&ext,&allocation)==MGMEM_OK);
        Owner owner;mgmem_domain_lifetime_v1 life{sizeof(life),1,&owner,&Owner::retain,&Owner::release};
        uint64_t id=0;
        REQUIRE(mgmem_android_borrow_register_v1(domain,&life,allocation,0,32,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&id)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,id)==32);
        REQUIRE(mgmem_release_v1(domain,allocation)==MGMEM_OK);
        REQUIRE(mgmem_domain_begin_close_v1(domain)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,id)==MGMEM_PROVIDER_ERROR);
        REQUIRE(failing_releases==1 && owner.pins==2);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,id)==MGMEM_STALE_HANDLE && failing_releases==1 && owner.pins==2);
        // Throwing retain, throwing rollback release, and throwing close lifetime.release all quarantine safely.
        Fixture tf; uint64_t tid=9;
        mgmem_domain_lifetime_v1 tr_life{sizeof(tr_life),1,&tf,&throw_retain,&Owner::release};
        const int prev_fails=failing_releases.load();
        REQUIRE(mgmem_android_borrow_register_v1(tf.domain,&tr_life,tf.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&tid)==MGMEM_PROVIDER_ERROR && tid==0);
        REQUIRE(failing_releases==prev_fails);
        mgmem_borrow_v1 held_w{};
        REQUIRE(mgmem_borrow_acquire_v1(tf.domain,tf.owner,0,16,MGMEM_WRITE,&held_w)==MGMEM_OK);
        mgmem_domain_lifetime_v1 rb_life{sizeof(rb_life),1,&tf.lifetime,&Owner::retain,&throw_life_release};
        REQUIRE(mgmem_android_borrow_register_v1(tf.domain,&rb_life,tf.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&tid)==MGMEM_PROVIDER_ERROR && tid==0);
        REQUIRE(failing_releases==prev_fails+1);
        REQUIRE(mgmem_borrow_release_v1(tf.domain,held_w.lease)==MGMEM_OK);
        REQUIRE(mgmem_android_borrow_register_v1(tf.domain,&rb_life,tf.owner,0,16,MGMEM_READ,MGMEM_ANDROID_BORROW_INITIALIZED,&tid)==MGMEM_OK);
        REQUIRE(JNI_NAME(nativeClaim)(env,nullptr,tid)==16);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,tid)==MGMEM_PROVIDER_ERROR && failing_releases==prev_fails+2);
        REQUIRE(JNI_NAME(nativeClose)(env,nullptr,tid)==MGMEM_STALE_HANDLE && failing_releases==prev_fails+2);
        // Quarantined domain/entries intentionally remain intact until process exit.
    }
    test_sharded_handle_map();
    test_multithreaded_borrow_jni(env);
    std::puts("borrow_jni_host: PASS");
}
