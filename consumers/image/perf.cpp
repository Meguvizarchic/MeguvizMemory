// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/mgmem.h>
#include "image_common.hpp"
#include "trace_sha256.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <malloc.h>
#endif
#if defined(__linux__)
#include <sched.h>
#endif

namespace {
using u64 = uint64_t;
using mgmem_image_common::json_quote;
using mgmem_image_common::multiply;
using mgmem_image_common::number;
using mgmem_image_common::require;
using mgmem_image_common::token;
void check(mgmem_status status) {
    if (status != MGMEM_OK) throw std::runtime_error("Memory status " + std::to_string(status));
}
void select_cpu(int cpu) {
    if (cpu<0) return;
#if defined(__linux__)
    require(cpu<CPU_SETSIZE,"affinity_cpu_out_of_range");
    cpu_set_t mask; CPU_ZERO(&mask); CPU_SET(cpu,&mask);
    require(sched_setaffinity(0,sizeof(mask),&mask)==0,"affinity_set_failed");
    CPU_ZERO(&mask);
    require(sched_getaffinity(0,sizeof(mask),&mask)==0 && CPU_COUNT(&mask)==1 && CPU_ISSET(cpu,&mask),"affinity_not_exact");
#else
    throw std::runtime_error("affinity_unsupported");
#endif
}
int current_cpu() {
#if defined(__linux__)
    return sched_getcpu();
#else
    return -1;
#endif
}
struct Workspace {
    std::string provider;
    std::array<u64,3> sizes{};
    std::array<void *,3> pointers{};
    std::array<mgmem_handle_v1,3> owners{};
    std::array<mgmem_borrow_v1,3> leases{};
    mgmem_domain *domain=nullptr;
    mgmem_snapshot_v1 initial{}, before_cleanup{}, final{};
    u64 direct_allocations=0, direct_backing=0, peak=0;
    bool closed=false, cleanup_ok=true;
    ~Workspace() { if(!closed) { try { finish(); } catch(...) {} } }
    void open(const std::string &kind,const std::array<u64,3> &lengths) {
        provider=kind; sizes=lengths;
        if(provider!="direct") {
            mgmem_domain_options_v1 options{sizeof(options),1,0,0,provider=="arena"?MGMEM_ARENA:MGMEM_SYSTEM,0,
                                             64ull*1024*1024,65536,nullptr};
            check(mgmem_domain_create_v1(&options,&domain));
        }
        for(size_t i=0;i<3;++i) {
            if(domain) check(mgmem_allocate_v1(domain,sizes[i],64,&owners[i]));
            else {
#if defined(_WIN32)
                pointers[i]=_aligned_malloc(static_cast<size_t>(sizes[i]),64);
#else
                void *p=nullptr; if(posix_memalign(&p,64,static_cast<size_t>(sizes[i]))!=0) p=nullptr;
                pointers[i]=p;
#endif
                require(pointers[i]!=nullptr,"direct System allocation failed");
                direct_backing+=sizes[i]; ++direct_allocations;
            }
        }
        if(domain) { check(mgmem_domain_snapshot_v1(domain,&initial,sizeof(initial))); peak=initial.peak_backing_bytes; }
        else peak=direct_backing;
    }
    void acquire() {
        if(!domain) return;
        for(size_t i=0;i<3;++i) {
            check(mgmem_borrow_acquire_v1(domain,owners[i],0,sizes[i],MGMEM_WRITE,&leases[i]));
            pointers[i]=leases[i].data;
        }
    }
    void release_leases() {
        if(!domain) return;
        for(auto &lease:leases) if(lease.lease.id) { check(mgmem_borrow_release_v1(domain,lease.lease)); lease={}; }
        pointers={};
    }
    void finish() {
        if(closed) return;
        if(domain) {
            release_leases();
            check(mgmem_domain_snapshot_v1(domain,&before_cleanup,sizeof(before_cleanup)));
            for(auto &owner:owners) if(owner.id) { check(mgmem_release_v1(domain,owner)); owner={}; }
            check(mgmem_domain_begin_close_v1(domain)); check(mgmem_domain_collect_v1(domain));
            check(mgmem_domain_drain_v1(domain,0)); check(mgmem_domain_snapshot_v1(domain,&final,sizeof(final)));
            require(final.state==MGMEM_CLOSED && final.backing_bytes==0 && final.reserved_bytes==0 &&
                    final.active_allocations==0 && final.active_leases==0,"final_resources_not_zero");
            check(mgmem_domain_destroy_v1(domain)); domain=nullptr;
        } else {
            for(auto &p:pointers) if(p) {
#if defined(_WIN32)
                _aligned_free(p);
#else
                std::free(p);
#endif
                p=nullptr;
            }
            direct_backing=0;
        }
        closed=true;
    }
};
void gray_row(const uint8_t *rgb,uint8_t *temporary,u64 row,u64 width,u64 &converted) {
    for(u64 x=0;x<width;++x) {
        const u64 at=3*(row*width+x);
        temporary[x]=static_cast<uint8_t>((77u*rgb[at]+150u*rgb[at+1]+29u*rgb[at+2])>>8);
        ++converted;
    }
}
struct Output { u64 sum=0, hash=UINT64_C(14695981039346656037); };
Output process(const uint8_t *rgb,uint8_t *temporary,uint8_t *output,u64 width,u64 height,bool ring,u64 &converted) {
    const u64 rows=std::min<u64>(height,3);
    if(!ring) for(u64 y=0;y<height;++y) gray_row(rgb,temporary+y*width,y,width,converted);
    u64 next=0;
    Output result;
    for(u64 y=0;y<height;++y) {
        if(ring) while(next<=std::min(height-1,y+1)) { gray_row(rgb,temporary+(next%rows)*width,next,width,converted); ++next; }
        for(u64 x=0;x<width;++x) {
            unsigned sum=0;
            for(int dy=-1;dy<=1;++dy) {
                const u64 yy=dy<0?(y?y-1:0):(dy>0?std::min(y+1,height-1):y);
                const uint8_t *line=temporary+(ring?yy%rows:yy)*width;
                for(int dx=-1;dx<=1;++dx) {
                    const u64 xx=dx<0?(x?x-1:0):(dx>0?std::min(x+1,width-1):x);
                    sum+=line[xx];
                }
            }
            const uint8_t pixel=static_cast<uint8_t>(sum/9);
            output[y*width+x]=pixel;
            result.sum+=pixel; result.hash=(result.hash^pixel)*UINT64_C(1099511628211);
        }
    }
    return result;
}
std::string variant(const std::string &provider,const std::string &layout) {
    return std::string("I-")+(provider=="direct"?"D":provider=="system"?"S":"A")+(layout=="full"?"F":"R");
}
} // namespace

int main(int argc,char **argv) {
    Workspace workspace;
    std::vector<uint8_t> source, verification;
    std::string provider="direct",layout="ring",output_path,failure,source_hash;
    u64 frames=3,width=0,height=0,pixels=0,rgb_bytes=0,converted=0,completed=0,sum=0;
    u64 hash=UINT64_C(14695981039346656037),file_bytes=0,capacity=0,payload=0,total_ns=0,initial_calls=0;
    int cpu=-1,cpu_before=-1,cpu_after=-1;
    bool started=false,fault=false,source_released=false;
    std::chrono::steady_clock::time_point start{};
    try {
        require(argc>=2,"usage: mgmem_image_perf input.ppm --provider direct|system|arena --layout full|ring --frames 1..32 [--cpu N] [--verify-output file.pgm] [--fault-worker]");
        for(int i=2;i<argc;++i) {
            const std::string option=argv[i];
            if(option=="--fault-worker") fault=true;
            else {
                require(i+1<argc,"missing option value"); const std::string value=argv[++i];
                if(option=="--provider") provider=value;
                else if(option=="--layout") layout=value;
                else if(option=="--frames") frames=number(value);
                else if(option=="--cpu") { const u64 selected=number(value); require(selected<=65535,"cpu out of range"); cpu=static_cast<int>(selected); }
                else if(option=="--verify-output") output_path=value;
                else throw std::runtime_error("unknown option");
            }
        }
        require(provider=="direct" || provider=="system" || provider=="arena","invalid provider");
        require(layout=="full" || layout=="ring","invalid layout");
        require(frames>=1 && frames<=32,"frames outside bounded batch");
        select_cpu(cpu);
        std::ifstream file(argv[1],std::ios::binary|std::ios::ate);
        require(file.is_open(),"cannot open input"); const auto length=file.tellg();
        require(length>0 && static_cast<u64>(length)<=3ull*8*1024*1024+4096,"input outside bounded size");
        file_bytes=static_cast<u64>(length); source.resize(static_cast<size_t>(file_bytes));
        file.seekg(0); file.read(reinterpret_cast<char *>(source.data()), static_cast<std::streamsize>(length));
        require(static_cast<u64>(file.gcount())==file_bytes,"truncated file read"); file.close();
        size_t offset=0;
        require(token(source,offset)=="P6","expected P6 PPM"); width=number(token(source,offset)); height=number(token(source,offset));
        require(width && height && number(token(source,offset))==255,"expected nonempty RGB8");
        pixels=multiply(width,height); rgb_bytes=multiply(pixels,3);
        require(pixels<=8*1024*1024 && offset<=source.size() && source.size()-offset==rgb_bytes,"truncated input or trailing bytes");
        capacity=source.capacity(); source_hash=image_trace::sha256_hex(source.data(), source.size());
        const std::array<u64,3> sizes{rgb_bytes,layout=="ring"?multiply(std::min<u64>(height,3),width):pixels,pixels};
        payload=sizes[0]+sizes[1]+sizes[2];
        cpu_before=current_cpu(); start=std::chrono::steady_clock::now(); started=true;
        workspace.open(provider,sizes); initial_calls=workspace.domain?workspace.initial.provider_allocation_count:workspace.direct_allocations;
        for(u64 frame=0;frame<frames;++frame) {
            workspace.acquire();
            std::packaged_task<Output()> operation([&] {
                try {
                    std::memcpy(workspace.pointers[0],source.data()+offset,static_cast<size_t>(rgb_bytes));
                    if(fault) throw std::runtime_error("injected worker exception");
                    u64 count=0;
                    Output result=process(static_cast<const uint8_t *>(workspace.pointers[0]),static_cast<uint8_t *>(workspace.pointers[1]),
                                          static_cast<uint8_t *>(workspace.pointers[2]),width,height,layout=="ring",count);
                    require(count==pixels,"gray conversion count differs"); converted+=count;
                    if(!output_path.empty() && frame+1==frames) {
                        const auto *first=static_cast<const uint8_t *>(workspace.pointers[2]);
                        verification.assign(first,first+static_cast<size_t>(pixels));
                    }
                    workspace.release_leases(); return result;
                } catch(...) { workspace.release_leases(); throw; }
            });
            auto future=operation.get_future(); std::thread worker(std::move(operation)); worker.join();
            const Output result=future.get(); sum+=result.sum;
            // Mix each frame's complete-output digest, preserving batch order.
            for(unsigned byte=0;byte<8;++byte) hash=(hash^((result.hash>>(8*byte))&255))*UINT64_C(1099511628211);
            ++completed;
        }
        workspace.finish(); std::vector<uint8_t>().swap(source); source_released=true;
        total_ns=static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count());
        cpu_after=current_cpu();
        if(!output_path.empty()) {
            std::ofstream output(output_path,std::ios::binary); require(output.is_open(),"cannot open verification output");
            output<<"P5\n"<<width<<' '<<height<<"\n255\n";
            output.write(reinterpret_cast<const char *>(verification.data()),static_cast<std::streamsize>(verification.size()));
            output.close(); require(output.good(),"verification output write failed");
        }
    } catch(const std::exception &error) {
        failure=error.what();
        try { workspace.finish(); } catch(const std::exception &cleanup) { workspace.cleanup_ok=false; failure+="; cleanup: "; failure+=cleanup.what(); }
        std::vector<uint8_t>().swap(source); source_released=true;
        if(started) total_ns=static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count());
        cpu_after=current_cpu();
    }
    const bool success=failure.empty(), diagnostic=fault || !output_path.empty();
    const u64 calls=provider=="direct"?workspace.direct_allocations:workspace.before_cleanup.provider_allocation_count;
    std::cout<<"{\"schema_version\":2,\"workload\":\"image_workspace_complete_owner_v2\",\"case\":\""<<(fault?"worker-failure":"normal")
        <<"\",\"success\":"<<(success?"true":"false")<<",\"variant\":"<<json_quote(variant(provider,layout))
        <<",\"provider\":"<<json_quote(provider)<<",\"layout\":"<<json_quote(layout)<<",\"diagnostic\":"<<(diagnostic?"true":"false")
        <<",\"phases\":null,\"source_sha256\":"<<json_quote(source_hash)<<",\"input_bytes\":"<<file_bytes
        <<",\"width\":"<<width<<",\"height\":"<<height<<",\"frames\":"<<frames<<",\"completed_frames\":"<<completed
        <<",\"result_checksum\":"<<sum<<",\"output_hash_fnv64\":"<<hash<<",\"gray_conversions\":"<<converted<<",\"total_ns\":"<<total_ns
        <<",\"logical_requested_bytes\":"<<payload<<",\"unique_owned_backing_peak_bytes\":"<<workspace.peak
        <<",\"external_source_capacity_bytes\":"<<capacity<<",\"provider_allocation_count\":"<<calls
        <<",\"initial_provider_allocation_count\":"<<initial_calls<<",\"steady_state_provider_allocations\":";
    if(workspace.closed && calls>=initial_calls) std::cout<<calls-initial_calls; else std::cout<<"null";
    std::cout<<",\"retained_before_collect_bytes\":"<<workspace.before_cleanup.retained_bytes
        <<",\"arena_chunk_bytes\":"<<(provider=="arena"?65536:0)<<",\"reserved_final_bytes\":"<<workspace.final.reserved_bytes
        <<",\"arena_used_bytes\":null,\"input_backing_padding_bytes\":null,\"memory_metadata_bytes\":null,\"rss_pss_bytes\":null,\"energy\":null"
        <<",\"source_final_released\":"<<(source_released?"true":"false")<<",\"lease_final_correct\":"<<(workspace.closed && workspace.cleanup_ok?"true":"false")
        <<",\"closed_backing_bytes\":"<<(workspace.domain?workspace.final.backing_bytes:workspace.direct_backing)
        <<",\"final_resource_state\":"<<json_quote(workspace.closed && workspace.cleanup_ok?"CLOSED_ZERO":"UNKNOWN")
        <<",\"cpu_requested\":"<<cpu<<",\"cpu_before\":"<<cpu_before<<",\"cpu_after\":"<<cpu_after<<",\"failure_reason\":"<<json_quote(failure)<<"}\n";
    return success?0:1;
}
