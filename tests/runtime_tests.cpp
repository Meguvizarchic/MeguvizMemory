// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/mgmem.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
using Module = HMODULE;
Module open(const char *path) { return LoadLibraryA(path); }
void *symbol(Module m, const char *name) {
    return reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(GetProcAddress(m, name)));
}
void close(Module m) { FreeLibrary(m); }
#else
#include <dlfcn.h>
using Module = void *;
Module open(const char *path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
void *symbol(Module m, const char *name) { return dlsym(m, name); }
void close(Module m) { dlclose(m); }
#endif
#define CHECK(value) do { if (!(value)) { std::fprintf(stderr,"runtime check line %d\n",__LINE__); std::abort(); } } while(0)
struct Api {
    Module module;
    decltype(&mgmem_domain_create_v1) create;
    decltype(&mgmem_allocate_v1) allocate;
    decltype(&mgmem_release_v1) release;
    decltype(&mgmem_domain_begin_close_v1) begin;
    decltype(&mgmem_domain_collect_v1) collect;
    decltype(&mgmem_domain_destroy_v1) destroy;
    decltype(&mgmem_import_external_v1) import_external;
    decltype(&mgmem_import_external_checked_v1) import_checked;
    decltype(&mgmem_import_external_arena_v1) import_arena;
    decltype(&mgmem_import_external_arena_checked_v1) import_arena_checked;
    decltype(&mgmem_borrow_acquire_v1) borrow_acquire;
    decltype(&mgmem_borrow_release_v1) borrow_release;
    decltype(&mgmem_runtime_origin_v1) origin;
    explicit Api(const char *path) : module(open(path)) {
        CHECK(module);
#define LOAD(field, name) field = reinterpret_cast<decltype(field)>(symbol(module, name)); CHECK(field)
        LOAD(create,"mgmem_domain_create_v1"); LOAD(allocate,"mgmem_allocate_v1");
        LOAD(release,"mgmem_release_v1"); LOAD(begin,"mgmem_domain_begin_close_v1");
        LOAD(collect,"mgmem_domain_collect_v1"); LOAD(destroy,"mgmem_domain_destroy_v1");
        LOAD(import_external,"mgmem_import_external_v1");
        LOAD(import_checked,"mgmem_import_external_checked_v1");
        LOAD(import_arena,"mgmem_import_external_arena_v1");
        LOAD(import_arena_checked,"mgmem_import_external_arena_checked_v1");
        LOAD(borrow_acquire,"mgmem_borrow_acquire_v1");
        LOAD(borrow_release,"mgmem_borrow_release_v1");
        LOAD(origin,"mgmem_runtime_origin_v1");
#undef LOAD
    }
    ~Api() { close(module); }
};
int main(int argc, char **argv) {
    CHECK(argc == 3);
    Api a(argv[1]), b(argv[2]);
    CHECK(a.origin() != 0 && b.origin() != 0 && a.origin() != b.origin());
    mgmem_domain_options_v1 options{sizeof(options),1,MGMEM_ABI_MINOR,0,MGMEM_SYSTEM,0,4096,0,nullptr};
    mgmem_domain_options_v1 arena_options{sizeof(arena_options),1,MGMEM_ABI_MINOR,0,MGMEM_ARENA,0,4096,256,nullptr};
    mgmem_domain *da=nullptr,*db=nullptr,*aa=nullptr,*ab=nullptr;
    mgmem_handle_v1 ha{},hb{};
    CHECK(a.create(&options,&da)==MGMEM_OK && b.create(&options,&db)==MGMEM_OK);
    CHECK(a.create(&arena_options,&aa)==MGMEM_OK && b.create(&arena_options,&ab)==MGMEM_OK);
    CHECK(a.allocate(da,64,16,&ha)==MGMEM_OK && b.allocate(db,64,16,&hb)==MGMEM_OK);
    CHECK(ha.domain_id==hb.domain_id && ha.id==hb.id && ha.runtime_origin!=hb.runtime_origin);
    CHECK(a.release(da,hb)==MGMEM_STALE_HANDLE && b.release(db,ha)==MGMEM_STALE_HANDLE);
    mgmem_borrow_v1 ba{},rejected_borrow{};
    CHECK(a.borrow_acquire(da,ha,0,64,MGMEM_READ,&ba)==MGMEM_OK);
    CHECK(b.borrow_acquire(db,ha,0,1,MGMEM_READ,&rejected_borrow)==MGMEM_STALE_HANDLE && !rejected_borrow.data);
    CHECK(b.borrow_release(db,ba.lease)==MGMEM_STALE_HANDLE);
    CHECK(a.borrow_release(da,ba.lease)==MGMEM_OK);
    CHECK(a.release(da,ha)==MGMEM_OK && b.release(db,hb)==MGMEM_OK);
    alignas(64) unsigned char external[128]{};
    uint64_t callbacks[2]{};
    mgmem_external_buffer_v1 descriptor{};
    descriptor.struct_size=sizeof(descriptor);
    descriptor.abi_major=MGMEM_ABI_MAJOR; descriptor.abi_minor=MGMEM_ABI_MINOR;
    descriptor.data=external; descriptor.capacity_bytes=sizeof(external);
    descriptor.alignment=64; descriptor.external_id=1; descriptor.access=MGMEM_READ;
    descriptor.context=callbacks;
    descriptor.retain=[](void *context)->mgmem_status { ++static_cast<uint64_t*>(context)[0];return MGMEM_OK; };
    descriptor.release=[](void *context) { ++static_cast<uint64_t*>(context)[1]; };
    descriptor.managing_runtime_origin=a.origin();
    mgmem_external_buffer_checked_v1 checked_desc{};
    checked_desc.struct_size=sizeof(checked_desc);
    checked_desc.abi_major=MGMEM_ABI_MAJOR; checked_desc.abi_minor=MGMEM_ABI_MINOR;
    checked_desc.data=external; checked_desc.capacity_bytes=sizeof(external);
    checked_desc.alignment=64; checked_desc.external_id=2; checked_desc.access=MGMEM_READ;
    checked_desc.context=callbacks;
    checked_desc.retain=descriptor.retain;
    checked_desc.release_checked=[](void *context)->mgmem_status { ++static_cast<uint64_t*>(context)[1];return MGMEM_OK; };
    checked_desc.managing_runtime_origin=a.origin();
    mgmem_handle_v1 imported{},foreign{};
    CHECK(a.import_external(da,&descriptor,&imported)==MGMEM_OK);
    // The very same bound descriptor is rejected before retaining its owner in
    // another genuinely loaded runtime. Re-tagging its backing is unsupported.
    CHECK(b.import_external(db,&descriptor,&foreign)==MGMEM_STALE_HANDLE);
    CHECK(b.import_checked(db,&checked_desc,&foreign)==MGMEM_STALE_HANDLE);
    CHECK(b.import_arena(ab,&descriptor,&foreign)==MGMEM_STALE_HANDLE);
    CHECK(b.import_arena_checked(ab,&checked_desc,&foreign)==MGMEM_STALE_HANDLE);
    CHECK(foreign.id==0 && callbacks[0]==1 && callbacks[1]==0);
    CHECK(a.release(da,imported)==MGMEM_OK && callbacks[1]==1);
    CHECK(a.import_checked(da,&checked_desc,&imported)==MGMEM_OK);
    CHECK(a.release(da,imported)==MGMEM_OK && callbacks[0]==2 && callbacks[1]==2);
    CHECK(a.import_arena(aa,&descriptor,&imported)==MGMEM_OK);
    CHECK(a.release(aa,imported)==MGMEM_OK && callbacks[0]==3 && callbacks[1]==3);
    CHECK(a.import_arena_checked(aa,&checked_desc,&imported)==MGMEM_OK);
    CHECK(a.release(aa,imported)==MGMEM_OK && callbacks[0]==4 && callbacks[1]==4);
    for (auto *d : {da, aa}) { CHECK(a.begin(d)==MGMEM_OK && a.collect(d)==MGMEM_OK && a.destroy(d)==MGMEM_OK); }
    for (auto *d : {db, ab}) { CHECK(b.begin(d)==MGMEM_OK && b.collect(d)==MGMEM_OK && b.destroy(d)==MGMEM_OK); }
    std::puts("{\"separate_runtime_handles_rejected\":true,\"foreign_runtime_import_descriptor_rejected\":true}");
}
