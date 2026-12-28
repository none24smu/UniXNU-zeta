// SPDX-License-Identifier: MIT
// The GPU's own memory (NativeAdrenoMemory::adoptPool): the production allocator against a page map.
#include "XnuMemoryFixture.h"
#include "NativeAdrenoMemory.h"
#include <cassert>
#include <cstdio>
#include <memory>
#include <random>
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *s){*s={};return 0;}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation){return 0;}
IOReturn NativeAdrenoMaintainPhysicalSpans(const NativeAdrenoPhysicalSpan *,size_t,size_t,size_t,NativeAdrenoCacheOperation){return 0;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation){return 0;}
static unsigned attribute_changes=0;
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool){++attribute_changes;return 0;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *reset){++attribute_changes;*reset=0;return 0;}
static constexpr uint64_t kBase=0x260000000;
static constexpr size_t kBytes=size_t(24)<<20,kPage=4096;
static unsigned char *memory;
extern "C" {
uint64_t gPhysBase=0x100000000,gPhysSize=0x160000000;
uintptr_t ml_io_map_wcomb(uintptr_t physical,uintptr_t bytes) {
    assert(physical==kBase && bytes==kBytes && !memory);
    memory=static_cast<unsigned char *>(std::aligned_alloc(65536,bytes));std::memset(memory,0xa5,bytes);
    return reinterpret_cast<uintptr_t>(memory);
}
extern volatile uint32_t native_adreno_pool_stats[8];
}
struct Bo {NativeAdrenoMemory memory;unsigned char mark=0;};
int main() {
    assert(NativeAdrenoMemory::adoptPool(kBase-65536,kBytes)==kIOReturnBadArgument);   /* the kernel's last pages */
    assert(NativeAdrenoMemory::adoptPool(kBase+4096,kBytes)==kIOReturnBadArgument);
    assert(!NativeAdrenoMemory::adoptPool(kBase,kBytes));
    assert(NativeAdrenoMemory::adoptPool(kBase,kBytes)==kIOReturnBusy);
    assert(NativeAdrenoMemory::poolBytes()==kBytes);
    std::mt19937 random(7);
    std::vector<unsigned char> owned(kBytes/kPage,0);
    std::vector<std::unique_ptr<Bo>> live;
    size_t from_pool=0,scattered=0;
    auto drop=[&](size_t i) {
        Bo &bo=*live[i];const auto &span=bo.memory.spans()[0];
        if(span.physical>=kBase && span.physical<kBase+kBytes)
            for(size_t page=0;page<span.bytes/kPage;++page) {
                const size_t at=(span.physical-kBase)/kPage+page;
                assert(owned[at]==1);owned[at]=0;
                assert(memory[at*kPage]==bo.mark && memory[at*kPage+kPage-1]==bo.mark);   /* nobody else wrote here */
            }
        assert(!bo.memory.release());
        live[i]=std::move(live.back());live.pop_back();
    };
    for(unsigned round=0;round<60000;++round) {
        if(live.size()>1200 || (!live.empty() && random()%100<48)) {drop(random()%live.size());continue;}
        static const size_t kSizes[]={16384,16384,16384,16384,32768,49152,65536,131072,671744,3391488};
        const size_t bytes=kSizes[random()%10];
        auto bo=std::make_unique<Bo>();
        fixture.next_physical=0x30000000;   /* the stand-in for the VM only counts up */
        assert(!bo->memory.allocate(bytes,40,true,bytes,true));
        assert(!bo->memory.makeDeviceOnly() && !bo->memory.combineForClient());
        const auto &span=bo->memory.spans()[0];
        if(bo->memory.spanCount()==1 && span.physical>=kBase && span.physical<kBase+kBytes) {
            ++from_pool;
            assert(span.bytes==bytes && !bo->memory.cached());
            assert(bytes<65536 || !(span.physical&65535));
            bo->mark=static_cast<unsigned char>(random());
            for(size_t page=0;page<bytes/kPage;++page) {
                const size_t at=(span.physical-kBase)/kPage+page;
                assert(at<owned.size() && !owned[at]);owned[at]=1;
                assert(!memory[at*kPage] && !memory[at*kPage+kPage-1]);   /* no other program's bytes */
            }
            std::memset(memory+(span.physical-kBase),bo->mark,bytes);
        } else ++scattered;
        live.push_back(std::move(bo));
    }
    assert(from_pool>1000 && scattered);   /* also ran full, and went to the VM then */
    while(!live.empty())drop(live.size()-1);
    assert(!native_adreno_pool_stats[3]);
    Bo whole;                               /* every stretch joined again */
    assert(!whole.memory.allocate(kBytes,40,true,kBytes,true));
    assert(whole.memory.spanCount()==1 && whole.memory.spans()[0].physical==kBase && whole.memory.spans()[0].bytes==kBytes);
    assert(!whole.memory.release());
    std::printf("PASS: GPU memory outside the kernel's: %zu buffers from it, %zu from the VM, one stretch again at the end\n",from_pool,scattered);
    std::free(memory);
}
