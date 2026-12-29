/*******************************************************************************
    Copyright (c) 2016-2025 NVIDIA Corporation

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to
    deal in the Software without restriction, including without limitation the
    rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
    sell copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

        The above copyright notice and this permission notice shall be
        included in all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
    THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
    DEALINGS IN THE SOFTWARE.

*******************************************************************************/

#include "uvm_common.h"
#include "uvm_linux.h"
#include "uvm_forward_decl.h"
#include "uvm_lock.h"
#include "uvm_mmu.h"
#include "uvm_api.h"
#include "uvm_global.h"
#include "uvm_gpu.h"
#include "uvm_push.h"
#include "uvm_va_space.h"
#include "uvm_va_range.h"
#include "uvm_tracker.h"
#include "uvm_hal.h"
#include "uvm_hal_types.h"
#include "uvm_map_external.h"
#include "uvm_pte_batch.h"
#include "uvm_tlb_batch.h"
#include "nv_uvm_interface.h"
#include "nv_uvm_types.h"
#include "nv_uvm_user_types.h"

#include "uvm_pushbuffer.h"

// Assume almost all of the push space can be used for PTEs leaving 1K of margin.
#define MAX_COPY_SIZE_PER_PUSH ((size_t)(UVM_MAX_PUSH_SIZE - 1024))

typedef struct
{
    // The VA range the buffer is for
    uvm_va_range_t *va_range;

    // The GPU that's mapping the VA range
    uvm_gpu_t *gpu;

    // Mapping info used for querying PTEs from RM
    UvmGpuExternalMappingInfo mapping_info;

    // Size of the buffer
    size_t buffer_size;

    // Page size in bytes
    NvU64 page_size;

    // Size of a single PTE in bytes
    NvU32 pte_size;

    // Max PTE offset covered by the VA range.
    //
    // Notably the mapping might not start at offset 0 and max PTE offset can be
    // larger than number of PTEs covering the VA range.
    size_t max_pte_offset;

    // Number of PTEs currently in the buffer
    size_t num_ptes;

    // PTE offset at which the currently buffered PTEs start.
    size_t pte_offset;
} uvm_pte_buffer_t;

// Max PTE buffer size is the size of the buffer used for querying PTEs from RM.
// It has to be big enough to amortize the cost of calling into RM, but small
// enough to fit in CPU caches as it's written and read multiple times on the
// CPU before it ends up in the pushbuffer.
// 96K seems to be a sweet spot at least on a Xeon W5580 system. This could use
// some benchmarking on more systems though.
#define MAX_PTE_BUFFER_SIZE ((size_t)96 * 1024)

//
// dynamic BAR1 P2P tier-2 (RMDynBar1DemandWindow).
//
// When RM declines a BAR1 window for a peer vidmem allocation that exceeds
// the window policy cap, it installs marker (all-invalid) PTEs instead of
// real ones (law v4 containment). UVM detects such a mapping by observing
// that every PTE RM returned for it at map time is zero, and remembers what
// is needed to re-query PTEs page-by-page later. The first GR fault fetches
// PTEs through RM's demand path, which materializes a single window for the
// mapping (fault-anchored [fault, fault+cap], sliding by evict-and-recommit
// as touches move); faults
// inside that window are then
// served without remapping. A refused demand (budget or window outside the
// touched range) fails the duplicated allocation's demand state closed
// permanently, including across mapping splits: its PTEs stay invalid and
// later faults take the pre-existing contained-fatal path, identical to a
// demand-disabled boot.
//
typedef struct uvm_ext_map_dynbar1_struct {
    NvU64 map_offset;               // offset of base.node.start in the alloc
    NvU64 alloc_size;               // logical allocation size used by RM
    uvm_map_rm_params_t map_params; // RM mapping attributes for PTE queries
} uvm_ext_map_dynbar1_t;

static uvm_ext_map_dynbar1_t *uvm_ext_map_dynbar1_clone(const uvm_ext_map_dynbar1_t *src,
                                                        NvU64 map_offset)
{
    uvm_ext_map_dynbar1_t *dst = uvm_kvmalloc_zero(sizeof(*dst));

    if (!dst)
        return NULL;

    // The demand-failure latch lives in the shared mem_handle, so split halves
    // retain the same fail-closed state without copying mutable state here.
    dst->map_offset = map_offset;
    dst->alloc_size = src->alloc_size;
    dst->map_params = src->map_params;
    return dst;
}

static NV_STATUS uvm_pte_buffer_init(uvm_va_range_t *va_range,
                                     uvm_gpu_t *gpu,
                                     const uvm_map_rm_params_t *map_rm_params,
                                     NvU64 length,
                                     NvU64 page_size,
                                     uvm_pte_buffer_t *pte_buffer)
{
    uvm_gpu_va_space_t *gpu_va_space = uvm_gpu_va_space_get(va_range->va_space, gpu);
    uvm_page_tree_t *tree = &gpu_va_space->page_tables;
    size_t num_all_ptes;

    memset(pte_buffer, 0, sizeof(*pte_buffer));

    pte_buffer->va_range = va_range;
    pte_buffer->gpu = gpu;
    pte_buffer->mapping_info.cachingType        = map_rm_params->caching_type;
    pte_buffer->mapping_info.mappingType        = map_rm_params->mapping_type;
    pte_buffer->mapping_info.formatType         = map_rm_params->format_type;
    pte_buffer->mapping_info.elementBits        = map_rm_params->element_bits;
    pte_buffer->mapping_info.compressionType    = map_rm_params->compression_type;
    if (va_range->type == UVM_VA_RANGE_TYPE_EXTERNAL)
        pte_buffer->mapping_info.mappingPageSize = page_size;

    pte_buffer->page_size = page_size;
    pte_buffer->pte_size = uvm_mmu_pte_size(tree, page_size);
    num_all_ptes = uvm_div_pow2_64(length, page_size);
    pte_buffer->max_pte_offset = uvm_div_pow2_64(map_rm_params->map_offset, page_size) + num_all_ptes;
    pte_buffer->buffer_size = min(MAX_PTE_BUFFER_SIZE, num_all_ptes * pte_buffer->pte_size);

    pte_buffer->mapping_info.pteBuffer = uvm_kvmalloc(pte_buffer->buffer_size);
    if (!pte_buffer->mapping_info.pteBuffer)
        return NV_ERR_NO_MEMORY;

    return NV_OK;
}

static void uvm_pte_buffer_deinit(uvm_pte_buffer_t *pte_buffer)
{
    uvm_kvfree(pte_buffer->mapping_info.pteBuffer);
}

// Get the PTEs for mapping the [map_offset, map_offset + map_size) VA range.
static NV_STATUS uvm_pte_buffer_get(uvm_pte_buffer_t *pte_buffer,
                                    NvHandle mem_handle,
                                    NvU64 map_offset,
                                    NvU64 map_size,
                                    NvU64 **ptes_out,
                                    bool *need_l2_invalidate_at_unmap)
{
    NV_STATUS status;
    size_t pte_offset;
    size_t num_ptes;
    size_t ptes_left;
    uvm_va_range_t *va_range = pte_buffer->va_range;
    uvm_gpu_va_space_t *gpu_va_space = uvm_gpu_va_space_get(va_range->va_space, pte_buffer->gpu);

    UVM_ASSERT(IS_ALIGNED(map_offset, pte_buffer->page_size));
    UVM_ASSERT(IS_ALIGNED(map_size, pte_buffer->page_size));

    pte_offset = uvm_div_pow2_64(map_offset, pte_buffer->page_size);
    num_ptes = uvm_div_pow2_64(map_size, pte_buffer->page_size);

    UVM_ASSERT(num_ptes <= pte_buffer->buffer_size / pte_buffer->pte_size);

    // If the requested range is already fully cached, just calculate its
    // offset within the buffer and return.
    if (pte_buffer->pte_offset <= pte_offset && pte_buffer->pte_offset + pte_buffer->num_ptes >= pte_offset + num_ptes) {
        pte_offset -= pte_buffer->pte_offset;
        *ptes_out = (NvU64 *)((char *)pte_buffer->mapping_info.pteBuffer + pte_offset * pte_buffer->pte_size);
        *need_l2_invalidate_at_unmap = pte_buffer->mapping_info.bNeedL2InvalidateAtUnmap;
        return NV_OK;
    }

    // Otherwise get max possible PTEs from RM starting at the requested offset.
    pte_buffer->pte_offset = pte_offset;
    ptes_left = pte_buffer->max_pte_offset - pte_offset;
    pte_buffer->num_ptes = min(pte_buffer->buffer_size / pte_buffer->pte_size, ptes_left);

    UVM_ASSERT_MSG(pte_buffer->num_ptes >= num_ptes, "buffer num ptes %zu < num ptes %zu\n",
            pte_buffer->num_ptes, num_ptes);

    // TODO: Bug 1735291: RM can determine the buffer size from the map_size
    //       parameter.
    pte_buffer->mapping_info.pteBufferSize = pte_buffer->num_ptes * pte_buffer->pte_size;

    if (va_range->type == UVM_VA_RANGE_TYPE_CHANNEL) {
        uvm_va_range_channel_t *channel_range;

        channel_range = uvm_va_range_to_channel(va_range);
        status = uvm_rm_locked_call(nvUvmInterfaceGetChannelResourcePtes(gpu_va_space->duped_gpu_va_space,
                                                                         channel_range->rm_descriptor,
                                                                         map_offset,
                                                                         pte_buffer->num_ptes * pte_buffer->page_size,
                                                                         &pte_buffer->mapping_info));
    }
    else {
        status = uvm_rm_locked_call(nvUvmInterfaceGetExternalAllocPtes(gpu_va_space->duped_gpu_va_space,
                                                                       mem_handle,
                                                                       map_offset,
                                                                       pte_buffer->num_ptes * pte_buffer->page_size,
                                                                       &pte_buffer->mapping_info));
    }

    if (status != NV_OK) {
        if (status != NV_ERR_NOT_READY) {
            UVM_ERR_PRINT("Failed to get %s mappings for VA range [0x%llx, 0x%llx], offset 0x%llx, size 0x%llx: %s\n",
                          va_range->type == UVM_VA_RANGE_TYPE_CHANNEL ? "channel" : "external",
                          va_range->node.start,
                          va_range->node.end,
                          map_offset,
                          map_size,
                          nvstatusToString(status));
        }
        return status;
    }

    *ptes_out = pte_buffer->mapping_info.pteBuffer;
    *need_l2_invalidate_at_unmap = pte_buffer->mapping_info.bNeedL2InvalidateAtUnmap;
    return NV_OK;
}

// Copies the input ptes buffer to the given physical address, with an optional
// TLB invalidate. The copy acquires the input tracker then updates it.
static NV_STATUS copy_ptes(uvm_page_tree_t *tree,
                           NvU64 page_size,
                           uvm_gpu_phys_address_t pte_addr,
                           NvU64 *ptes,
                           NvU32 num_ptes,
                           bool last_mapping,
                           uvm_range_tree_node_t *range_node,
                           uvm_tracker_t *tracker)
{
    uvm_push_t push;
    NV_STATUS status;
    NvU32 pte_size = uvm_mmu_pte_size(tree, page_size);

    UVM_ASSERT(((NvU64)pte_size) * num_ptes == pte_size * num_ptes);
    UVM_ASSERT(pte_size * num_ptes <= MAX_COPY_SIZE_PER_PUSH);

    status = uvm_push_begin_acquire(tree->gpu->channel_manager,
                                    UVM_CHANNEL_TYPE_MEMOPS,
                                    tracker,
                                    &push,
                                    "Writing %u bytes of PTEs to {%s, 0x%llx}",
                                    pte_size * num_ptes,
                                    uvm_aperture_string(pte_addr.aperture),
                                    pte_addr.address);
    if (status != NV_OK)
        return status;

    uvm_pte_batch_single_write_ptes(&push, pte_addr, ptes, pte_size, num_ptes);

    if (last_mapping) {
        // Do a TLB invalidate if this is the last mapping in the VA range
        // Membar: This is a permissions upgrade, so no post-invalidate membar
        //         is needed.
        uvm_tlb_batch_single_invalidate(tree,
                                        &push,
                                        range_node->start,
                                        uvm_range_tree_node_size(range_node),
                                        page_size,
                                        UVM_MEMBAR_NONE);
    }
    else {
        // For pushes prior to the last one, the PTE batch write has
        // already pushed a membar that's enough to order the PTE writes
        // with the TLB invalidate in the last push and that's all
        // that's needed.
        // If a failure happens before the push for the last mapping, it is
        // still ok as what will follow is more CE writes to unmap the PTEs and
        // those will get ordered by the membar from the PTE batch.
        uvm_push_set_flag(&push, UVM_PUSH_FLAG_NEXT_MEMBAR_NONE);
    }

    uvm_push_end(&push);

    // The push acquired the tracker so it's ok to just overwrite it with
    // the entry tracking the push.
    uvm_tracker_overwrite_with_push(tracker, &push);

    return NV_OK;
}

// Map all of pt_range, which is contained with the va_range and begins at
// virtual address map_start. The PTE values are queried from RM and the pushed
// writes are added to the input tracker.
//
// If the mapped range ends on range_node->end, a TLB invalidate for upgrade is
// also issued.
//
// b_all_zero_ptes (optional): once true it stays true only while every PTE
// RM returned for the mapped extent is all-zero (marker form, see the
// dynamic BAR1 P2P tier-2 comment above).
static NV_STATUS map_rm_pt_range(uvm_page_tree_t *tree,
                                 uvm_page_table_range_t *pt_range,
                                 uvm_pte_buffer_t *pte_buffer,
                                 uvm_range_tree_node_t *range_node,
                                 NvHandle mem_handle,
                                 NvU64 map_start,
                                 NvU64 map_offset,
                                 uvm_tracker_t *tracker,
                                 bool *need_l2_invalidate_out,
                                 bool *b_all_zero_ptes)
{
    uvm_gpu_phys_address_t pte_addr;
    NvU64 page_size = pt_range->page_size;
    NvU32 pte_size = uvm_mmu_pte_size(tree, page_size);
    NvU64 addr, end;
    size_t max_ptes, ptes_left, num_ptes;
    NvU64 map_size;
    bool last_mapping;
    NV_STATUS status = NV_OK;

    end = map_start + uvm_page_table_range_size(pt_range) - 1;

    UVM_ASSERT(map_start >= range_node->start);
    UVM_ASSERT(end <= range_node->end);
    UVM_ASSERT(page_size & tree->hal->page_sizes());
    UVM_ASSERT(IS_ALIGNED(map_start, page_size));
    UVM_ASSERT(IS_ALIGNED(map_offset, page_size));

    pte_addr = uvm_page_table_range_entry_address(tree, pt_range, 0);
    max_ptes = min((size_t)(uvm_mmu_pde_coverage(tree, page_size) / page_size), MAX_COPY_SIZE_PER_PUSH / pte_size);
    max_ptes = min(max_ptes, pte_buffer->buffer_size / pte_size);

    addr = map_start;
    ptes_left = (size_t)uvm_div_pow2_64(uvm_page_table_range_size(pt_range), page_size);
    while (addr < end) {
        NvU64 *pte_bits;
        bool need_l2_invalidate = false;

        num_ptes = min(max_ptes, ptes_left);
        map_size = num_ptes * page_size;
        UVM_ASSERT(addr + map_size <= end + 1);

        status = uvm_pte_buffer_get(pte_buffer, mem_handle, map_offset, map_size, &pte_bits, &need_l2_invalidate);
        if (status != NV_OK)
            return status;

        if (b_all_zero_ptes && *b_all_zero_ptes) {
            bool chunk_all_zero = true;
            size_t p, q;

            for (p = 0; p < num_ptes && chunk_all_zero; p++) {
                const NvU64 *pte = pte_bits + p * (pte_size / sizeof(NvU64));

                for (q = 0; q < pte_size / sizeof(NvU64); q++) {
                    if (pte[q] != 0) {
                        chunk_all_zero = false;
                        break;
                    }
                }
            }

            if (!chunk_all_zero)
                *b_all_zero_ptes = false;
        }

        if (need_l2_invalidate)
            *need_l2_invalidate_out = true;

        last_mapping = (addr + map_size - 1 == range_node->end);

        // These copies are technically independent, except for the last one
        // which issues the TLB invalidate and thus must wait for all others.
        // However, since each copy will saturate the bus anyway we force them
        // to serialize to avoid bus contention.
        status = copy_ptes(tree,
                           page_size,
                           pte_addr,
                           pte_bits,
                           num_ptes,
                           last_mapping,
                           range_node,
                           tracker);
        if (status != NV_OK)
            return status;

        ptes_left -= num_ptes;
        pte_addr.address += num_ptes * pte_size;
        addr += map_size;
        map_offset += map_size;
    }

    return NV_OK;
}

// Determine the appropriate membar for downgrades on a VA range with type
// UVM_VA_RANGE_TYPE_EXTERNAL or UVM_VA_RANGE_TYPE_CHANNEL.
static uvm_membar_t va_range_downgrade_membar(uvm_va_range_t *va_range, uvm_ext_gpu_map_t *ext_gpu_map)
{
    if (va_range->type == UVM_VA_RANGE_TYPE_CHANNEL) {
        return uvm_hal_downgrade_membar_type(uvm_va_range_to_channel(va_range)->gpu_va_space->gpu,
                                             uvm_va_range_to_channel(va_range)->aperture == UVM_APERTURE_VID);
    }

    // If fabricmem is False and there is no mem_handle, this is a sparse
    // mapping. UVM_MEMBAR_GPU is sufficient because the debug pages remain
    // allocated until the GPU is torn down. GPU tear down implies that our
    // context has been switched out. In turn, this implies a sysmembar.
    // TODO: Bug 5731784: Add test for fabric loopback allocations when FM
    //       support is ready.
    if (!ext_gpu_map->is_fabricmem && !ext_gpu_map->mem_handle)
        return UVM_MEMBAR_GPU;

    // EGM uses the same barriers as sysmem.
    return uvm_hal_downgrade_membar_type(ext_gpu_map->base.gpu,
                                         !ext_gpu_map->is_sysmem &&
                                         !ext_gpu_map->is_fabricmem &&
                                         ext_gpu_map->base.gpu == ext_gpu_map->owning_gpu);
}

NV_STATUS uvm_va_range_map_rm_allocation(uvm_va_range_t *va_range,
                                         uvm_gpu_t *mapping_gpu,
                                         const UvmGpuMemoryInfo *mem_info,
                                         const uvm_map_rm_params_t *map_rm_params,
                                         uvm_ext_gpu_map_t *ext_gpu_map,
                                         uvm_tracker_t *out_tracker)
{
    uvm_gpu_va_space_t *gpu_va_space = uvm_gpu_va_space_get(va_range->va_space, mapping_gpu);
    uvm_page_tree_t *page_tree;
    uvm_pte_buffer_t pte_buffer;
    uvm_page_table_range_vec_t *pt_range_vec;
    uvm_page_table_range_t *pt_range;
    uvm_range_tree_node_t *node;
    NvU64 addr, size;
    NvU64 map_offset = map_rm_params->map_offset;
    size_t i;
    NV_STATUS status;
    bool need_l2_invalidate = false;
    uvm_tracker_t *tracker;

    // Track local pushes in a separate tracker, instead of adding them
    // directly to the output tracker, to avoid false dependencies
    // (serialization) on unrelated work. The local tracker is added to the
    // output tracker before the function returns.
    uvm_tracker_t local_tracker = UVM_TRACKER_INIT();

    // Local tracker is used when this function is called to map allocations
    // other than external allocations. Otherwise, the external allocations
    // use their own tracker.
    if (ext_gpu_map)
        tracker = &ext_gpu_map->tracker;
    else
        tracker = &local_tracker;

    UVM_ASSERT(gpu_va_space);
    UVM_ASSERT(va_range->type == UVM_VA_RANGE_TYPE_EXTERNAL || va_range->type == UVM_VA_RANGE_TYPE_CHANNEL);
    UVM_ASSERT(IS_ALIGNED(mem_info->size, mem_info->pageSize));
    UVM_ASSERT(out_tracker);

    page_tree = &gpu_va_space->page_tables;

    UVM_ASSERT(uvm_mmu_page_size_supported(page_tree, mem_info->pageSize));

    if (va_range->type == UVM_VA_RANGE_TYPE_EXTERNAL) {
        // We should be never called with ext_gpu_map == NULL
        // and UVM_VA_RANGE_TYPE_EXTERNAL
        UVM_ASSERT(ext_gpu_map != NULL);
        node = &ext_gpu_map->base.node;
        pt_range_vec = &ext_gpu_map->base.pt_range_vec;
    }
    else {
        node = &va_range->node;
        pt_range_vec = &uvm_va_range_to_channel(va_range)->pt_range_vec;
    }

    if (map_offset + uvm_range_tree_node_size(node) > mem_info->size)
        return NV_ERR_INVALID_OFFSET;

    UVM_ASSERT(IS_ALIGNED(node->start, mem_info->pageSize) &&
               IS_ALIGNED(node->end + 1, mem_info->pageSize) &&
               IS_ALIGNED(map_offset, mem_info->pageSize));

    // dynamic BAR1 P2P tier-2: for a cross-GPU vidmem mapping, probe whether
    // RM returns the marker (all-zero) PTE form for this allocation (the
    // over-cap demand-window case). When it does, the mapping's page tables
    // are built with 4K pages on purpose: HW reports an invalid entry at the
    // 2M big-page level as a NON-replayable FAULT_PDE (RM's Xid-31
    // containment path, unreachable by fault service), while an invalid 4K
    // entry is delivered as a replayable INVALID_PTE fault - the only form
    // the demand-window service can consume. Other mappings keep the
    // allocation page size and skip the scan.
    bool b_demand_candidate = ext_gpu_map &&
                              ext_gpu_map->mem_handle &&
                              (ext_gpu_map->owning_gpu != mapping_gpu) &&
                              !ext_gpu_map->is_sysmem &&
                              !ext_gpu_map->is_egm &&
                              !ext_gpu_map->is_fabricmem;

    status = uvm_pte_buffer_init(va_range,
                                 mapping_gpu,
                                 map_rm_params,
                                 uvm_range_tree_node_size(node),
                                 mem_info->pageSize,
                                 &pte_buffer);
    if (status != NV_OK)
        return status;

    NvU64 vec_page_size = mem_info->pageSize;

    if (b_demand_candidate) {
        NvU64 *probe_ptes;
        bool probe_l2;
        bool probe_zero;
        NvU32 probe_pte_size = uvm_mmu_pte_size(page_tree, mem_info->pageSize);
        NvU32 q;

        status = uvm_pte_buffer_get(&pte_buffer,
                                    ext_gpu_map->mem_handle->rm_handle,
                                    map_offset,
                                    mem_info->pageSize,
                                    &probe_ptes,
                                    &probe_l2);
        if (status != NV_OK)
            goto out;

        probe_zero = true;
        for (q = 0; q < probe_pte_size / sizeof(NvU64); q++) {
            if (probe_ptes[q] != 0) {
                probe_zero = false;
                break;
            }
        }

        if (!probe_zero) {
            // RM served a real window PTE: this is an eager mapping.
            b_demand_candidate = false;
        }
        else if (mem_info->pageSize != UVM_PAGE_SIZE_4K) {
            uvm_pte_buffer_deinit(&pte_buffer);
            status = uvm_pte_buffer_init(va_range,
                                         mapping_gpu,
                                         map_rm_params,
                                         uvm_range_tree_node_size(node),
                                         UVM_PAGE_SIZE_4K,
                                         &pte_buffer);
            if (status != NV_OK)
                return status;
            vec_page_size = UVM_PAGE_SIZE_4K;
        }
    }

    // Initialize L2 invalidation flag
    if (ext_gpu_map) 
        ext_gpu_map->need_l2_invalidate_at_unmap = false;

    // Allocate all page tables for this VA range.
    //
    // TODO: Bug 1766649: Benchmark to see if we get any performance improvement
    //       from parallelizing page range allocation with writing PTEs for
    //       earlier ranges.
    status = uvm_page_table_range_vec_init(page_tree,
                                           node->start,
                                           uvm_range_tree_node_size(node),
                                           vec_page_size,
                                           UVM_PMM_ALLOC_FLAGS_EVICT,
                                           pt_range_vec);
    if (status != NV_OK)
        goto out;

    addr = node->start;
    {
        // dynamic BAR1 P2P tier-2: confirm the marker form across the whole
        // extent before tagging the mapping demand-eligible (the probe above
        // only checked the first page; RM is all-or-nothing per allocation,
        // this guards against a mixed surprise).
        bool b_zero_ptes = b_demand_candidate;
        bool *b_all_zero_ptes = b_demand_candidate ? &b_zero_ptes : NULL;

        for (i = 0; i < pt_range_vec->range_count; i++) {
            pt_range = &pt_range_vec->ranges[i];
            need_l2_invalidate = false;

            // External allocations track pushes in their own trackers. User channel
            // mappings don't have their own trackers, so for those the local tracker
            // is used.
            status = map_rm_pt_range(page_tree,
                                     pt_range,
                                     &pte_buffer,
                                     node,
                                     ext_gpu_map ? ext_gpu_map->mem_handle->rm_handle : 0,
                                     addr,
                                     map_offset,
                                     tracker,
                                     &need_l2_invalidate,
                                     b_all_zero_ptes);
            if (status != NV_OK)
                goto out;

            size = uvm_page_table_range_size(pt_range);
            addr += size;
            map_offset += size;

            if(need_l2_invalidate) {
                UVM_ASSERT(ext_gpu_map);
                ext_gpu_map->need_l2_invalidate_at_unmap = true;
            }
        }

        if (b_demand_candidate && b_zero_ptes) {
            uvm_ext_map_dynbar1_t *dynbar1 = uvm_kvmalloc_zero(sizeof(*dynbar1));

            if (!dynbar1) {
                // Not fatal for the mapping: without the state it behaves
                // exactly like a demand-disabled boot (markers contain the
                // faults). Complain once.
                UVM_ERR_PRINT("Out of memory tagging demand-window peer mapping [0x%llx, 0x%llx]\n",
                              node->start, node->end);
            }
            else {
                dynbar1->map_offset = map_rm_params->map_offset;
                // RM clamps demand windows to this logical allocation extent.
                dynbar1->alloc_size = mem_info->size;
                dynbar1->map_params = *map_rm_params;
                ext_gpu_map->dynbar1 = dynbar1;

                // DBG-gated (boot-49 hygiene): one line per over-cap peer
                // mapping per accessor floods the console on every model
                // swap of a tensor-split supervisor; same treatment as the
                // per-slide lines (boot-44). Census via uvm_debug_prints.
                UVM_DBG_PRINT("dynamic BAR1 P2P: peer mapping [0x%llx, 0x%llx] on %s marked demand-window eligible (tables %lluK)\n",
                              node->start, node->end, uvm_gpu_name(mapping_gpu),
                              vec_page_size / 1024);
            }
        }
    }

    status = uvm_tracker_add_tracker(out_tracker, tracker);

out:
    if (status != NV_OK) {
        // We could have any number of mappings in flight to these page tables,
        // so wait for everything before we clear and free them.
        if (uvm_tracker_wait(tracker) != NV_OK) {
            // System-fatal error. Just leak.
            return status;
        }

        if (pt_range_vec->ranges) {
            uvm_page_table_range_vec_clear_ptes(pt_range_vec, va_range_downgrade_membar(va_range, ext_gpu_map));
            uvm_page_table_range_vec_deinit(pt_range_vec);
        }
    }

    uvm_pte_buffer_deinit(&pte_buffer);
    uvm_tracker_deinit(&local_tracker);
    return status;
}

static bool uvm_api_mapping_type_invalid(UvmGpuMappingType map_type)
{
    switch (map_type) {
        case UvmGpuMappingTypeDefault:
        case UvmGpuMappingTypeReadWriteAtomic:
        case UvmGpuMappingTypeReadWrite:
        case UvmGpuMappingTypeReadOnly:
            return false;
        default:
            return true;
    }
}

static bool uvm_api_caching_type_invalid(UvmGpuCachingType cache_type)
{
    switch (cache_type) {
        case UvmGpuCachingTypeDefault:
        case UvmGpuCachingTypeForceUncached:
        case UvmGpuCachingTypeForceCached:
            return false;
        default:
            return true;
    }
}

static bool uvm_api_kind_type_invalid(UvmGpuFormatType format_type,
                                      UvmGpuFormatElementBits element_bits,
                                      UvmGpuCompressionType compression_type)
{
    if (compression_type >= UvmGpuCompressionTypeCount)
        return true;

    switch (format_type) {
        case UvmGpuFormatTypeDefault:
        case UvmGpuFormatTypeBlockLinear:
            break;
        default:
            return true;
    }

    switch (element_bits) {
        case UvmGpuFormatElementBitsDefault:
        case UvmGpuFormatElementBits8:
        case UvmGpuFormatElementBits16:
        // CUDA does not support 24-bit width
        case UvmGpuFormatElementBits32:
        case UvmGpuFormatElementBits64:
        case UvmGpuFormatElementBits128:
            break;
        default:
            return true;
    }

    if (((format_type != UvmGpuFormatTypeDefault) && (element_bits == UvmGpuFormatElementBitsDefault)) ||
        ((element_bits != UvmGpuFormatElementBitsDefault) && (format_type == UvmGpuFormatTypeDefault)))
        return true;

    return false;
}

static void uvm_release_rm_handle(struct nv_kref *ref)
{
    uvm_ext_gpu_mem_handle *mem_handle = container_of(ref, uvm_ext_gpu_mem_handle, ref_count);

    if (mem_handle->rm_handle) {
        NV_STATUS status;

        status = uvm_rm_locked_call(nvUvmInterfaceFreeDupedHandle(uvm_gpu_device_handle(mem_handle->gpu),
                                                                  mem_handle->rm_handle));
        UVM_ASSERT(status == NV_OK);
    }
    uvm_kvfree(mem_handle);
}

static NV_STATUS uvm_create_external_range(uvm_va_space_t *va_space, UVM_CREATE_EXTERNAL_RANGE_PARAMS *params)
{
    uvm_va_range_external_t *external_range = NULL;
    struct mm_struct *mm;
    NV_STATUS status = NV_OK;

    // Before we know the page size used by the allocation, we can only enforce
    // 4K alignment as that's the minimum page size used for GPU allocations.
    // Later uvm_map_external_allocation_on_gpu() will enforce alignment to the
    // page size used by the allocation.
    if (uvm_api_range_invalid_4k(params->base, params->length))
        return NV_ERR_INVALID_ADDRESS;

    // The mm needs to be locked in order to remove stale HMM va_blocks.
    mm = uvm_va_space_mm_or_current_retain_lock(va_space);
    uvm_va_space_down_write(va_space);

    // Create the new external VA range.
    // uvm_va_range_create_external handles any collisions when it attempts to
    // insert the new range into the va_space range tree.
    status = uvm_va_range_create_external(va_space, mm, params->base, params->length, &external_range);
    if (status != NV_OK) {
        UVM_DBG_PRINT_RL("Failed to create external VA range [0x%llx, 0x%llx)\n",
                         params->base,
                         params->base + params->length);
    }

    uvm_va_space_up_write(va_space);
    uvm_va_space_mm_or_current_release_unlock(va_space, mm);
    return status;
}

NV_STATUS uvm_api_create_external_range(UVM_CREATE_EXTERNAL_RANGE_PARAMS *params, struct file *filp)
{
    uvm_va_space_t *va_space = uvm_va_space_get(filp);
    return uvm_create_external_range(va_space, params);
}

static NV_STATUS set_ext_gpu_map_location(uvm_ext_gpu_map_t *ext_gpu_map,
                                          uvm_va_space_t *va_space,
                                          uvm_gpu_t *mapping_gpu,
                                          const UvmGpuMemoryInfo *mem_info)
{
    uvm_gpu_t *owning_gpu;

    if (mem_info->egm)
        UVM_ASSERT(mem_info->sysmem);

    // mem_info->fabric == True means that the allocation is a fabric allocation,
    // which includes allocations on direct-connected GPUs.
    // !mem_info->deviceDescendant also means that mem_info->uuid is invalid. In
    // this case the owning GPU is NULL, meaning that UVM is oblivious to the
    // topology and relies on RM and/or the fabric manager (FM) for memory
    // lifetime management and GPU ref counting.
    if (mem_info->fabricmem && !mem_info->deviceDescendant) {
        UVM_ASSERT(!mem_info->sysmem);
        ext_gpu_map->owning_gpu = NULL;
        ext_gpu_map->is_sysmem = false;
        ext_gpu_map->is_fabricmem = true;
        return NV_OK;
    }

    // This is a local or peer allocation, so the owning GPU must have been
    // registered. This also checks for if EGM owning GPU is registered.
    owning_gpu = uvm_va_space_get_gpu_by_mem_info(va_space, mem_info);
    if (!owning_gpu)
        return NV_ERR_INVALID_DEVICE;

    // Even if the allocation is in sysmem then it still matters which GPU owns
    // it, because our dup is not enough to keep the owning GPU around and that
    // exposes a bug in RM where the memory can outlast the GPU and then cause
    // crashes when it's eventually freed.
    // TODO: Bug 1811006: Bug tracking the RM issue, its fix might change the
    // semantics of sysmem allocations.

    // Check if peer access for peer memory is enabled.
    if (owning_gpu != mapping_gpu && (!mem_info->sysmem || mem_info->egm)) {
        // TODO: Bug 1757136: In SLI, the returned UUID may be different but a
        //       local mapping must be used. We need to query SLI groups to know
        //       that.
        if (!uvm_va_space_peer_enabled(va_space, mapping_gpu, owning_gpu))
            return NV_ERR_INVALID_DEVICE;
    }

    ext_gpu_map->owning_gpu = owning_gpu;
    ext_gpu_map->is_sysmem = mem_info->sysmem;
    ext_gpu_map->is_egm = mem_info->egm;
    ext_gpu_map->is_fabricmem = mem_info->fabricmem;

    return NV_OK;
}

static uvm_ext_gpu_map_t *uvm_va_range_ext_gpu_map(uvm_va_range_external_t *external_range,
                                                   uvm_gpu_t *mapping_gpu,
                                                   NvU64 addr)
{
    uvm_ext_gpu_map_t *ext_gpu_map = NULL;
    uvm_range_tree_node_t *node;
    uvm_ext_gpu_range_tree_t *range_tree;

    uvm_assert_rwsem_locked(&external_range->va_range.va_space->lock);

    range_tree = uvm_ext_gpu_range_tree(external_range, mapping_gpu);

    uvm_assert_mutex_locked(&range_tree->lock);

    if (uvm_processor_mask_test(&external_range->mapped_gpus, mapping_gpu->id)) {
        UVM_ASSERT(!uvm_range_tree_empty(&range_tree->tree));
        node = uvm_range_tree_find(&range_tree->tree, addr);
        if (node) {
            ext_gpu_map = uvm_ext_gpu_map_container(node);
            UVM_ASSERT(ext_gpu_map->base.gpu == mapping_gpu);
        }
    }
    else {
        UVM_ASSERT(uvm_range_tree_empty(&range_tree->tree));
    }

    return ext_gpu_map;
}

static NV_STATUS uvm_ext_gpu_map_split(uvm_range_tree_t *tree,
                                       uvm_ext_gpu_map_t *existing_map,
                                       NvU64 new_end,
                                       uvm_ext_gpu_map_t **new_map)
{
    uvm_ext_gpu_map_t *new;
    NV_STATUS status;
    NvU64 new_start = new_end + 1;

    if (!IS_ALIGNED(new_start, existing_map->base.pt_range_vec.page_size))
        return NV_ERR_INVALID_ADDRESS;

    UVM_ASSERT(new_start >= existing_map->base.node.start && new_start < existing_map->base.node.end);

    new = uvm_kvmalloc_zero(sizeof(*new));
    if (!new)
        return NV_ERR_NO_MEMORY;

    RB_CLEAR_NODE(&new->base.node.rb_node);
    new->mem_handle = existing_map->mem_handle;
    new->base.gpu = existing_map->base.gpu;
    new->owning_gpu = existing_map->owning_gpu;
    new->is_sysmem = existing_map->is_sysmem;
    new->is_egm = existing_map->is_egm;
    new->is_fabricmem = existing_map->is_fabricmem;
    new->need_l2_invalidate_at_unmap = existing_map->need_l2_invalidate_at_unmap;

    // dynamic BAR1 P2P tier-2: the upper half keeps demand eligibility and
    // shares the lower half's mem_handle, including its failure latch.
    if (existing_map->dynbar1) {
        new->dynbar1 = uvm_ext_map_dynbar1_clone(existing_map->dynbar1,
                                                 existing_map->dynbar1->map_offset +
                                                 (new_start - existing_map->base.node.start));
        if (!new->dynbar1) {
            uvm_kvfree(new);
            return NV_ERR_NO_MEMORY;
        }
    }

    // Initialize the new ext_gpu_map tracker as a copy of the existing_map tracker.
    // This way, any operations on any of the two ext_gpu_maps will be able to
    // wait for any uncompleted work prior to the split.
    status = uvm_tracker_init_from(&new->tracker, &existing_map->tracker);
    if (status != NV_OK) {
        uvm_kvfree(new->dynbar1);
        uvm_kvfree(new);
        return status;
    }

    status = uvm_page_table_range_vec_split_upper(&existing_map->base.pt_range_vec,
                                                  new_start - 1,
                                                  &new->base.pt_range_vec);
    if (status != NV_OK) {
        uvm_tracker_deinit(&new->tracker);
        uvm_kvfree(new->dynbar1);
        uvm_kvfree(new);
        return status;
    }

    new->base.node.start = new_start;

    // Sparse mappings don't have actual allocations.
    if (new->mem_handle)
        nv_kref_get(&new->mem_handle->ref_count);

    uvm_range_tree_split(tree, &existing_map->base.node, &new->base.node);

    if (new_map)
        *new_map = new;

    return NV_OK;
}

static NV_STATUS uvm_unmap_external_in_range(uvm_va_range_external_t *external_range,
                                             uvm_gpu_t *gpu,
                                             NvU64 start,
                                             NvU64 end,
                                             struct list_head *deferred_list)
{
    uvm_ext_gpu_range_tree_t *range_tree = uvm_ext_gpu_range_tree(external_range, gpu);
    uvm_ext_gpu_map_t *ext_map, *ext_map_next = NULL;
    NV_STATUS status = NV_OK;

    uvm_assert_mutex_locked(&range_tree->lock);

    // If a previously existing sub-range is found (ext_map != NULL), the
    // new sub-range can be overlapping with the existing one in one of the
    // following ways:
    //
    //   1. complete overlap (exact start and end boundary match is special
    //      cases of this):
    //           [---- existing ----]
    //       [----       new        ----]
    //   2. partial overlap at the start (end boundary match is a special case
    //      of this):
    //           [---- existing ----]
    //               [----    new    ----]
    //   3. partial overlap at the end (start boundary match is a special case
    //      of this):
    //           [---- existing ----]
    //       [----   new    ----]
    //   4. completely contained (start of new != start of existing and end of
    //      new != end of existing, otherwise see 1):
    //           [---- existing ----]
    //                [-- new --]
    //
    // The algorithm below is:
    //   1. If the start of the new mapping is greater than the start of the
    //      existing mapping, split the existing mapping at start. The newly
    //      created uvm_ext_gpu_map_t will be inserted into the tree. Note that
    //      the newly created uvm_ext_gpu_map_t is the one that we want to visit
    //      next. When the loop visits the newly created uvm_ext_gpu_map_t and
    //      its boundaries are completely overlapped by the new mapping, it will
    //      cause the algorithm to destroy it.
    //   2. If the end of the new mapping is less than the end of the existing
    //      mapping, split the existing mapping at end. The newly created
    //      uvm_ext_gpu_map_t will be inserted into the tree. The overlapping
    //      portion of the existing mapping will be destroyed.
    //   3. If the existing mapping is completely overlapped by the new mapping,
    //      the existing mapping is destroyed.
    //
    // The loop cannot use any of the existing iterators because:
    //   1. It needs to be able to destroy ext_gpu_map structures. This means it
    //      can't use non-safe iterators.
    //   2. It needs to visit newly created uvm_ext_gpu_map_t, as a result of
    //      splits. This means it can't use safe iterators as they will skip the
    //      newly created uvm_ext_gpu_map_t.
    ext_map = uvm_ext_gpu_map_iter_first(external_range, gpu, start, end);
    while (ext_map) {
        if (start > ext_map->base.node.start) {
            status = uvm_ext_gpu_map_split(&range_tree->tree, ext_map, start - 1, &ext_map_next);
            if (status != NV_OK)
                break;
        }
        else {
            if (end < ext_map->base.node.end) {
                status = uvm_ext_gpu_map_split(&range_tree->tree, ext_map, end, NULL);
                if (status != NV_OK)
                    break;
                ext_map_next = NULL;
            }
            else {
                ext_map_next = uvm_ext_gpu_map_iter_next(external_range, ext_map, end);
            }

            uvm_ext_gpu_map_destroy(external_range, ext_map, deferred_list);
        }

        ext_map = ext_map_next;
    }

    return status;
}

static NV_STATUS uvm_map_external_allocation_on_gpu(uvm_va_range_external_t *external_range,
                                                    uvm_gpu_t *mapping_gpu,
                                                    const uvm_rm_user_object_t *user_rm_mem,
                                                    const uvm_map_rm_params_t *map_rm_params,
                                                    NvU64 base,
                                                    NvU64 length,
                                                    uvm_tracker_t *out_tracker)
{
    uvm_va_space_t *va_space = external_range->va_range.va_space;
    uvm_ext_gpu_map_t *ext_gpu_map = NULL;
    uvm_ext_gpu_range_tree_t *range_tree = uvm_ext_gpu_range_tree(external_range, mapping_gpu);
    UvmGpuMemoryInfo mem_info;
    uvm_gpu_va_space_t *gpu_va_space = uvm_gpu_va_space_get(va_space, mapping_gpu);
    NvU64 mapping_page_size;
    NvU64 biggest_mapping_page_size;
    NvU64 alignments;
    NvU64 smallest_alignment;
    NV_STATUS status;

    uvm_assert_rwsem_locked_read(&va_space->lock);

    // Check if the GPU can access the VA
    if (!uvm_gpu_can_address(mapping_gpu, base, length))
        return NV_ERR_OUT_OF_RANGE;

    uvm_mutex_lock(&range_tree->lock);

    status = uvm_unmap_external_in_range(external_range, mapping_gpu, base, base + length - 1, NULL);
    if (status != NV_OK)
        goto error;

    ext_gpu_map = uvm_kvmalloc_zero(sizeof(*ext_gpu_map));
    if (!ext_gpu_map) {
        status = NV_ERR_NO_MEMORY;
        goto error;
    }

    // Insert the ext_gpu_map into the external range immediately since some of
    // the below calls require it to be there.
    ext_gpu_map->base.node.start = base;
    ext_gpu_map->base.node.end = base + length - 1;
    RB_CLEAR_NODE(&ext_gpu_map->base.node.rb_node);
    uvm_tracker_init(&ext_gpu_map->tracker);
    ext_gpu_map->mem_handle = uvm_kvmalloc_zero(sizeof(*ext_gpu_map->mem_handle));
    if (!ext_gpu_map->mem_handle) {
        status = NV_ERR_NO_MEMORY;
        goto error;
    }

    // Due to the fact that any overlapping mappings were already unmapped,
    // adding the new mapping to the tree cannot fail.
    status = uvm_range_tree_add(&range_tree->tree, &ext_gpu_map->base.node);
    UVM_ASSERT(status == NV_OK);

    uvm_processor_mask_set_atomic(&external_range->mapped_gpus, mapping_gpu->id);
    ext_gpu_map->base.gpu = mapping_gpu;
    ext_gpu_map->mem_handle->gpu = mapping_gpu;
    nv_kref_init(&ext_gpu_map->mem_handle->ref_count);

    // Error paths after this point may call uvm_va_range_ext_gpu_map, so do a
    // sanity check now to make sure it doesn't trigger any asserts.
    UVM_ASSERT(uvm_va_range_ext_gpu_map(external_range, mapping_gpu, base) == ext_gpu_map);

    // Dup the memory. This verifies the input handles, takes a ref count on the
    // physical allocation so it can't go away under us, and returns us the
    // allocation info.
    status = uvm_rm_locked_call(nvUvmInterfaceDupMemory(uvm_gpu_device_handle(mapping_gpu),
                                                        user_rm_mem->user_client,
                                                        user_rm_mem->user_object,
                                                        &ext_gpu_map->mem_handle->rm_handle,
                                                        &mem_info));
    if (status != NV_OK) {
        UVM_DBG_PRINT("Failed to dup memory handle {0x%x, 0x%x}: %s, GPU: %s\n",
                      user_rm_mem->user_client,
                      user_rm_mem->user_object,
                      nvstatusToString(status),
                      uvm_gpu_name(mapping_gpu));
        goto error;
    }

    status = set_ext_gpu_map_location(ext_gpu_map, va_space, mapping_gpu, &mem_info);
    if (status != NV_OK)
        goto error;

    // Determine the proper mapping page size.
    // This will be the largest supported page size less than or equal to the
    // smallest of the base VA address, length, offset, and allocation page size
    // alignments.
    alignments = mem_info.pageSize | base | length | map_rm_params->map_offset;
    smallest_alignment = alignments & ~(alignments - 1);

    // Check that alignment bits did not get truncated.
    UVM_ASSERT(smallest_alignment);

    mapping_page_size = uvm_mmu_biggest_page_size_up_to(&gpu_va_space->page_tables, smallest_alignment);
    if (!mapping_page_size) {
        status = NV_ERR_INVALID_ADDRESS;
        goto error;
    }

    if (mapping_gpu->mem_info.size) {
        // Check for the maximum page size for the mapping of vidmem
        // allocations, the vMMU segment size may limit the range of page sizes.
        biggest_mapping_page_size = uvm_mmu_biggest_page_size_up_to(&gpu_va_space->page_tables,
                                                                    mapping_gpu->mem_info.max_vidmem_page_size);
        if (!ext_gpu_map->is_sysmem && (ext_gpu_map->base.gpu == ext_gpu_map->owning_gpu) &&
            (mapping_page_size > biggest_mapping_page_size))
            mapping_page_size = biggest_mapping_page_size;
    }

    mem_info.pageSize = mapping_page_size;

    status = uvm_va_range_map_rm_allocation(&external_range->va_range,
                                            mapping_gpu,
                                            &mem_info,
                                            map_rm_params,
                                            ext_gpu_map,
                                            out_tracker);
    if (status != NV_OK)
        goto error;

    uvm_mutex_unlock(&range_tree->lock);
    return NV_OK;

error:
    uvm_ext_gpu_map_destroy(external_range, ext_gpu_map, NULL);
    uvm_mutex_unlock(&range_tree->lock);
    return status;
}

// Actual implementation of UvmMapExternalAllocation
static NV_STATUS uvm_map_external_allocation(uvm_va_space_t *va_space, UVM_MAP_EXTERNAL_ALLOCATION_PARAMS *params)
{
    uvm_va_range_external_t *external_range = NULL;
    uvm_gpu_t *mapping_gpu;
    uvm_processor_mask_t *mapped_gpus;
    NV_STATUS status = NV_OK;
    size_t i;
    uvm_map_rm_params_t map_rm_params;
    uvm_rm_user_object_t user_rm_mem =
    {
        .rm_control_fd = params->rmCtrlFd,
        .user_client   = params->hClient,
        .user_object   = params->hMemory
    };
    uvm_tracker_t tracker = UVM_TRACKER_INIT();

    if (uvm_api_range_invalid_4k(params->base, params->length))
        return NV_ERR_INVALID_ADDRESS;

    if (params->gpuAttributesCount == 0 || params->gpuAttributesCount > UVM_MAX_GPUS)
        return NV_ERR_INVALID_ARGUMENT;

    mapped_gpus = uvm_processor_mask_cache_alloc();
    if (!mapped_gpus)
        return NV_ERR_NO_MEMORY;

    uvm_va_space_down_read_rm(va_space);
    external_range = uvm_va_range_external_find(va_space, params->base);

    if (!external_range ||
        external_range->va_range.node.end < params->base + params->length - 1) {
        uvm_va_space_up_read_rm(va_space);
        uvm_processor_mask_cache_free(mapped_gpus);
        return NV_ERR_INVALID_ADDRESS;
    }

    uvm_processor_mask_zero(mapped_gpus);
    for (i = 0; i < params->gpuAttributesCount; i++) {
        if (uvm_api_mapping_type_invalid(params->perGpuAttributes[i].gpuMappingType) ||
            uvm_api_caching_type_invalid(params->perGpuAttributes[i].gpuCachingType) ||
            uvm_api_kind_type_invalid(params->perGpuAttributes[i].gpuFormatType,
                                      params->perGpuAttributes[i].gpuElementBits,
                                      params->perGpuAttributes[i].gpuCompressionType)) {
            status = NV_ERR_INVALID_ARGUMENT;
            goto error;
        }

        mapping_gpu = uvm_va_space_get_gpu_by_uuid_with_gpu_va_space(va_space, &params->perGpuAttributes[i].gpuUuid);
        if (!mapping_gpu) {
            status = NV_ERR_INVALID_DEVICE;
            goto error;
        }

        // Use a tracker to get as much parallelization as possible among GPUs,
        // so one GPU can have its PTE writes in flight while we're working on
        // the next one.
        map_rm_params.map_offset = params->offset;
        map_rm_params.mapping_type = params->perGpuAttributes[i].gpuMappingType;
        map_rm_params.caching_type = params->perGpuAttributes[i].gpuCachingType;
        map_rm_params.format_type = params->perGpuAttributes[i].gpuFormatType;
        map_rm_params.element_bits = params->perGpuAttributes[i].gpuElementBits;
        map_rm_params.compression_type = params->perGpuAttributes[i].gpuCompressionType;
        status = uvm_map_external_allocation_on_gpu(external_range,
                                                    mapping_gpu,
                                                    &user_rm_mem,
                                                    &map_rm_params,
                                                    params->base,
                                                    params->length,
                                                    &tracker);
        if (status != NV_OK)
            goto error;

        uvm_processor_mask_set(mapped_gpus, mapping_gpu->id);
    }

    // Wait for outstanding page table operations to finish across all GPUs. We
    // just need to hold the VA space lock to prevent the GPUs on which we're
    // waiting from getting unregistered underneath us.
    status = uvm_tracker_wait_deinit(&tracker);

    uvm_va_space_up_read_rm(va_space);
    uvm_processor_mask_cache_free(mapped_gpus);

    return status;

error:
    // We still have to wait for page table writes to finish, since the teardown
    // could free them.
    (void)uvm_tracker_wait_deinit(&tracker);

    // Tear down only those mappings we created during this call
    for_each_va_space_gpu_in_mask(mapping_gpu, va_space, mapped_gpus) {
        uvm_ext_gpu_range_tree_t *range_tree = uvm_ext_gpu_range_tree(external_range, mapping_gpu);
        uvm_ext_gpu_map_t *ext_map, *ext_map_next;

        uvm_mutex_lock(&range_tree->lock);
        uvm_ext_gpu_map_for_each_in_safe(ext_map,
                                         ext_map_next,
                                         external_range,
                                         mapping_gpu,
                                         params->base,
                                         params->base + params->length - 1)
            uvm_ext_gpu_map_destroy(external_range, ext_map, NULL);
        uvm_mutex_unlock(&range_tree->lock);
    }

    uvm_va_space_up_read_rm(va_space);
    uvm_processor_mask_cache_free(mapped_gpus);

    return status;
}

NV_STATUS uvm_api_map_external_allocation(UVM_MAP_EXTERNAL_ALLOCATION_PARAMS *params, struct file *filp)
{
    uvm_va_space_t *va_space = uvm_va_space_get(filp);
    return uvm_map_external_allocation(va_space, params);
}

static NvU64 external_sparse_pte_maker(uvm_page_table_range_vec_t *range_vec, NvU64 offset, void *caller_data)
{
    return range_vec->tree->hal->make_sparse_pte();
}

static NV_STATUS uvm_map_external_sparse_on_gpu(uvm_va_range_external_t *external_range,
                                                uvm_gpu_t *mapping_gpu,
                                                NvU64 base,
                                                NvU64 length,
                                                struct list_head *deferred_free_list)
{
    uvm_va_space_t *va_space = external_range->va_range.va_space;
    uvm_ext_gpu_map_t *ext_gpu_map = NULL;
    uvm_ext_gpu_range_tree_t *range_tree = uvm_ext_gpu_range_tree(external_range, mapping_gpu);
    uvm_gpu_va_space_t *gpu_va_space = uvm_gpu_va_space_get(va_space, mapping_gpu);
    uvm_page_tree_t *page_tree;
    NV_STATUS status;

    uvm_assert_rwsem_locked(&va_space->lock);

    if (!uvm_gpu_can_address(mapping_gpu, base, length))
        return NV_ERR_OUT_OF_RANGE;

    UVM_ASSERT(gpu_va_space);

    page_tree = &gpu_va_space->page_tables;

    uvm_mutex_lock(&range_tree->lock);

    status = uvm_unmap_external_in_range(external_range, mapping_gpu, base, base + length - 1, deferred_free_list);
    if (status != NV_OK)
        goto error;

    ext_gpu_map = uvm_kvmalloc_zero(sizeof(*ext_gpu_map));
    if (!ext_gpu_map) {
        status = NV_ERR_NO_MEMORY;
        goto error;
    }

    ext_gpu_map->base.node.start = base;
    ext_gpu_map->base.node.end = base + length - 1;
    RB_CLEAR_NODE(&ext_gpu_map->base.node.rb_node);
    uvm_tracker_init(&ext_gpu_map->tracker);

    // Due to the fact that any overlapping mappings were already unmapped,
    // adding the new mapping to the tree cannot fail.
    status = uvm_range_tree_add(&range_tree->tree, &ext_gpu_map->base.node);
    UVM_ASSERT(status == NV_OK);

    uvm_processor_mask_set_atomic(&external_range->mapped_gpus, mapping_gpu->id);
    ext_gpu_map->base.gpu = mapping_gpu;

    UVM_ASSERT(uvm_va_range_ext_gpu_map(external_range, mapping_gpu, base) == ext_gpu_map);

    status = uvm_page_table_range_vec_init(page_tree,
                                           ext_gpu_map->base.node.start,
                                           uvm_range_tree_node_size(&ext_gpu_map->base.node),
                                           UVM_PAGE_SIZE_64K,
                                           UVM_PMM_ALLOC_FLAGS_EVICT,
                                           &ext_gpu_map->base.pt_range_vec);
    if (status != NV_OK)
        goto error;

    status = uvm_page_table_range_vec_write_ptes(&ext_gpu_map->base.pt_range_vec,
                                                 UVM_MEMBAR_NONE,
                                                 external_sparse_pte_maker,
                                                 NULL);
    if (status != NV_OK)
        goto error;

    uvm_mutex_unlock(&range_tree->lock);
    return NV_OK;

error:
    uvm_ext_gpu_map_destroy(external_range, ext_gpu_map, NULL);
    uvm_mutex_unlock(&range_tree->lock);
    return status;
}

static NV_STATUS uvm_map_external_sparse(uvm_va_space_t *va_space, UVM_MAP_EXTERNAL_SPARSE_PARAMS *params)
{
    uvm_va_range_external_t *external_range = NULL;
    uvm_gpu_t *mapping_gpu = NULL;
    NV_STATUS status = NV_OK;
    LIST_HEAD(deferred_free_list);

    if (uvm_api_range_invalid_64k(params->base, params->length))
        return NV_ERR_INVALID_ADDRESS;

    uvm_va_space_down_read(va_space);
    external_range = uvm_va_range_external_find(va_space, params->base);
    if (!external_range ||
        external_range->va_range.node.end < params->base + params->length - 1) {
        status = NV_ERR_INVALID_ADDRESS;
        goto out;
    }

    mapping_gpu = uvm_va_space_get_gpu_by_uuid_with_gpu_va_space(va_space, &params->gpuUuid);
    if (!mapping_gpu) {
        status = NV_ERR_INVALID_DEVICE;
        goto out;
    }

    status = uvm_map_external_sparse_on_gpu(external_range,
                                            mapping_gpu,
                                            params->base,
                                            params->length,
                                            &deferred_free_list);

    if (!list_empty(&deferred_free_list))
        uvm_gpu_retain(mapping_gpu);

out:
    uvm_va_space_up_read(va_space);

    if (!list_empty(&deferred_free_list)) {
        uvm_deferred_free_object_list(&deferred_free_list);
        uvm_gpu_release(mapping_gpu);
    }

    return status;
}

NV_STATUS uvm_api_map_external_sparse(UVM_MAP_EXTERNAL_SPARSE_PARAMS *params, struct file *filp)
{
    uvm_va_space_t *va_space = uvm_va_space_get(filp);
    return uvm_map_external_sparse(va_space, params);
}

// Version of free which returns but doesn't release the owning GPU
static uvm_gpu_t *uvm_ext_gpu_map_free_internal(uvm_ext_gpu_map_t *ext_gpu_map)
{
    uvm_gpu_t *owning_gpu;

    if (!ext_gpu_map)
        return NULL;

    UVM_ASSERT(!ext_gpu_map->base.pt_range_vec.ranges);

    if (ext_gpu_map->mem_handle)
        nv_kref_put(&ext_gpu_map->mem_handle->ref_count, uvm_release_rm_handle);

    uvm_kvfree(ext_gpu_map->dynbar1);
    ext_gpu_map->dynbar1 = NULL;

    owning_gpu = ext_gpu_map->owning_gpu;
    uvm_kvfree(ext_gpu_map);

    return owning_gpu;
}

void uvm_ext_gpu_map_free(uvm_ext_gpu_map_t *ext_gpu_map)
{
    uvm_gpu_t *owning_gpu = uvm_ext_gpu_map_free_internal(ext_gpu_map);
    if (owning_gpu)
        uvm_gpu_release(owning_gpu);
}

void uvm_ext_gpu_map_destroy(uvm_va_range_external_t *external_range,
                             uvm_ext_gpu_map_t *ext_gpu_map,
                             struct list_head *deferred_free_list)
{
    uvm_membar_t membar;
    uvm_ext_gpu_range_tree_t *range_tree;
    uvm_gpu_t *mapped_gpu;
    NV_STATUS status;
    if (!ext_gpu_map)
        return;

    (void)uvm_tracker_wait_deinit(&ext_gpu_map->tracker);

    // The external map is inserted into the tree prior to the rest of the mapping
    // steps. So, if it has not been inserted yet, there is nothing to clean up. Just
    // free the memory.
    if (RB_EMPTY_NODE(&ext_gpu_map->base.node.rb_node)) {
        uvm_kvfree(ext_gpu_map->dynbar1);
        uvm_kvfree(ext_gpu_map->mem_handle);
        uvm_kvfree(ext_gpu_map);
        return;
    }

    mapped_gpu = ext_gpu_map->base.gpu;

    range_tree = uvm_ext_gpu_range_tree(external_range, mapped_gpu);

    // Perform L2 cache invalidation for cached peer and sysmem mappings.
    if (ext_gpu_map->need_l2_invalidate_at_unmap) {
        uvm_aperture_t aperture;

        // Peer cache invalidation is not targeted to a specific peer, so we
        // just use UVM_APERTURE_PEER(0).
        if (ext_gpu_map->is_egm)
            aperture = UVM_APERTURE_PEER(0);
        else if (ext_gpu_map->is_sysmem)
            aperture = UVM_APERTURE_SYS;
        else
            aperture = UVM_APERTURE_PEER(0);

        status = uvm_mmu_l2_invalidate(mapped_gpu, aperture);
        UVM_ASSERT(status == NV_OK);
    }

    uvm_assert_mutex_locked(&range_tree->lock);
    UVM_ASSERT(uvm_gpu_va_space_get(external_range->va_range.va_space, mapped_gpu));

    uvm_range_tree_remove(&range_tree->tree, &ext_gpu_map->base.node);

    // Unmap the PTEs
    if (ext_gpu_map->base.pt_range_vec.ranges) {
        membar = va_range_downgrade_membar(&external_range->va_range, ext_gpu_map);
        uvm_page_table_range_vec_clear_ptes(&ext_gpu_map->base.pt_range_vec, membar);
        uvm_page_table_range_vec_deinit(&ext_gpu_map->base.pt_range_vec);
    }

    if (deferred_free_list && ext_gpu_map->mem_handle) {
        // If this is a GPU allocation, we have to prevent that GPU from going
        // away until we've freed the handle.
        if (ext_gpu_map->owning_gpu)
            uvm_gpu_retain(ext_gpu_map->owning_gpu);

        uvm_deferred_free_object_add(deferred_free_list,
                                     &ext_gpu_map->deferred_free,
                                     UVM_DEFERRED_FREE_OBJECT_TYPE_EXTERNAL_ALLOCATION);
    }
    else {
        uvm_ext_gpu_map_free_internal(ext_gpu_map);
    }

    // Check if the sub-range tree is empty. Only then can the GPU be removed from
    // the mapped_gpus bitmap.
    if (uvm_range_tree_empty(&range_tree->tree))
        uvm_processor_mask_clear_atomic(&external_range->mapped_gpus, mapped_gpu->id);
}

static NV_STATUS uvm_unmap_external(uvm_va_space_t *va_space,
                                    NvU64 base,
                                    NvU64 length,
                                    const NvProcessorUuid *gpu_uuid)
{
    uvm_va_range_external_t *external_range;
    uvm_gpu_t *gpu = NULL;
    NV_STATUS status = NV_OK;
    uvm_ext_gpu_range_tree_t *range_tree;
    LIST_HEAD(deferred_free_list);

    if (uvm_api_range_invalid_4k(base, length))
        return NV_ERR_INVALID_ADDRESS;

    uvm_va_space_down_read(va_space);

    external_range = uvm_va_range_external_find(va_space, base);
    if (!external_range || base + length - 1 > external_range->va_range.node.end) {
        status = NV_ERR_INVALID_ADDRESS;
        goto out;
    }

    gpu = uvm_va_space_get_gpu_by_uuid(va_space, gpu_uuid);
    if (!gpu) {
        status = NV_ERR_INVALID_DEVICE;
        goto out;
    }

    range_tree = uvm_ext_gpu_range_tree(external_range, gpu);
    uvm_mutex_lock(&range_tree->lock);
    status = uvm_unmap_external_in_range(external_range, gpu, base, base + length - 1, &deferred_free_list);
    uvm_mutex_unlock(&range_tree->lock);

    // If the deferred_free_list is not empty, retain the GPU which maps the
    // allocation because it's the parent of dup_handle. The owning GPU (if any)
    // is retained internally by the deferred free layer.
    if (!list_empty(&deferred_free_list))
        uvm_gpu_retain(gpu);

out:
    uvm_va_space_up_read(va_space);

    if (!list_empty(&deferred_free_list)) {
        uvm_deferred_free_object_list(&deferred_free_list);
        uvm_gpu_release(gpu);
    }

    return status;
}

NV_STATUS uvm_api_unmap_external(UVM_UNMAP_EXTERNAL_PARAMS *params, struct file *filp)
{
    uvm_va_space_t *va_space = uvm_va_space_get(filp);
    return uvm_unmap_external(va_space, params->base, params->length, &params->gpuUuid);
}

//
// dynamic BAR1 P2P tier-2 M4.1b: range-limited PTE revocation for the slide
// protocol.  Clears the PTEs backing [va_lo, va_hi) (page-aligned, inside
// the map) and issues one TLB invalidate over exactly that span with the
// downgrade membar.  Clear pushes chain through map->tracker, the
// invalidate acquires them, and the helper fully waits before returning:
// like the whole-vec clear it replaces, the caller is guaranteed no live
// translations over the range on success - but a slide now costs
// O(window) instead of O(mapping), and untouched regions keep their
// translations (no re-fault churn in later passes).  On failure the queued
// pushes stay tracked on map->tracker (waited at teardown); already-cleared
// PTEs are all-zero, identical to the demand markers, so any subsequent
// touch faults into the (about to be latched) contained path.
//
static NV_STATUS uvm_ext_map_demand_clear_range(uvm_va_range_external_t *external_range,
                                                uvm_ext_gpu_map_t *map,
                                                NvU64 va_lo,
                                                NvU64 va_hi)
{
    uvm_page_table_range_vec_t *vec = &map->base.pt_range_vec;
    uvm_page_tree_t *tree = vec->tree;
    NvU64 page_size = vec->page_size;
    NvU32 pte_size = uvm_mmu_pte_size(tree, page_size);
    NvU32 max_ptes = (NvU32)(MAX_COPY_SIZE_PER_PUSH / pte_size);
    uvm_membar_t membar = va_range_downgrade_membar(&external_range->va_range, map);
    NvU64 cursor = map->base.node.start;
    size_t r;
    NV_STATUS status = NV_OK;

    UVM_ASSERT(va_lo < va_hi);
    UVM_ASSERT(IS_ALIGNED(va_lo, page_size) && IS_ALIGNED(va_hi, page_size));

    for (r = 0; r < vec->range_count && status == NV_OK; r++) {
        uvm_page_table_range_t *pt_range = &vec->ranges[r];
        NvU64 range_size = uvm_page_table_range_size(pt_range);
        NvU64 range_end = cursor + range_size;
        NvU64 seg_lo, seg_hi;
        NvU32 entry, remain;

        if (range_end <= va_lo) {
            cursor = range_end;
            continue;
        }
        if (cursor >= va_hi)
            break;

        seg_lo = max_t(NvU64, va_lo, cursor);
        seg_hi = min_t(NvU64, va_hi, range_end);

        entry = (NvU32)((seg_lo - cursor) / page_size);
        remain = (NvU32)((seg_hi - seg_lo) / page_size);

        while (remain > 0) {
            NvU32 n = min_t(NvU32, remain, max_ptes);
            uvm_push_t push;
            uvm_pte_batch_t pte_batch;

            status = uvm_push_begin_acquire(tree->gpu->channel_manager,
                                            UVM_CHANNEL_TYPE_MEMOPS,
                                            &map->tracker,
                                            &push,
                                            "Clearing demand window PTEs [0x%llx, 0x%llx) on %s",
                                            seg_lo, seg_hi, uvm_gpu_name(tree->gpu));
            if (status != NV_OK)
                return status;

            uvm_pte_batch_begin(&push, &pte_batch);
            uvm_pte_batch_clear_ptes(&pte_batch,
                                     uvm_page_table_range_entry_address(tree, pt_range, entry),
                                     0, pte_size, n);
            uvm_pte_batch_end(&pte_batch);

            uvm_push_end(&push);
            uvm_tracker_overwrite_with_push(&map->tracker, &push);

            entry += n;
            remain -= n;
        }

        cursor = range_end;
    }

    if (status != NV_OK)
        return status;

    // One invalidate over the whole revoked span, ordered after every clear
    // push by acquiring map->tracker.
    {
        uvm_push_t push;

        status = uvm_push_begin_acquire(tree->gpu->channel_manager,
                                        UVM_CHANNEL_TYPE_MEMOPS,
                                        &map->tracker,
                                        &push,
                                        "Demand slide invalidate [0x%llx, 0x%llx) on %s",
                                        va_lo, va_hi, uvm_gpu_name(tree->gpu));
        if (status != NV_OK)
            return status;

        uvm_tlb_batch_single_invalidate(tree, &push, va_lo, va_hi - va_lo,
                                        page_size, membar);

        uvm_push_end(&push);
        uvm_tracker_overwrite_with_push(&map->tracker, &push);
    }

    return uvm_tracker_wait(&map->tracker);
}

//
// dynamic BAR1 P2P tier-2 M4 (window sliding). RM asked UVM to revoke the
// translations for allocation range [evict_base, evict_base+evict_len)
// because it must recycle that window's BAR1 range for a new demand fetch.
// Every mapping of this allocation on this GPU overlapping the range has
// exactly the overlapping PTEs cleared with the proper downgrade membar and
// TLB invalidate (uvm_ext_map_demand_clear_range); the helper waits for its
// GPU pushes before returning, so RM sees no live translation to the window
// once this returns successfully.
//
// Any mapping of this allocation that lacks demand state cannot be proven
// covered: fail closed (the caller latches and the containment path takes
// over, per the demand livelock law).
//
// In-flight DATA reads that already translated through the window are the
// same accepted race as map teardown (which presumes a quiescing client);
// the faulting batch itself is stalled awaiting replay.
//
static NV_STATUS uvm_ext_map_demand_evict_window(uvm_va_range_external_t *external_range,
                                                 uvm_gpu_t *gpu,
                                                 uvm_ext_gpu_map_t *fault_map,
                                                 NvU64 evict_base,
                                                 NvU64 evict_len)
{
    uvm_ext_gpu_range_tree_t *range_tree = uvm_ext_gpu_range_tree(external_range, gpu);
    uvm_range_tree_node_t *node;
    NvU64 revoked_start = NV_U64_MAX;
    NvU64 revoked_end = 0;
    NV_STATUS status;

    uvm_assert_rwsem_locked_read(&external_range->va_range.va_space->lock);
    uvm_assert_mutex_locked(&range_tree->lock);

    for (node = uvm_range_tree_iter_first(&range_tree->tree, 0, NV_U64_MAX);
         node != NULL;
         node = uvm_range_tree_iter_next(&range_tree->tree, node, NV_U64_MAX)) {
        uvm_ext_gpu_map_t *map = uvm_ext_gpu_map_container(node);
        NvU64 map_off, map_len, lo, hi;

        if ((map->mem_handle == NULL) ||
            (map->mem_handle->rm_handle != fault_map->mem_handle->rm_handle))
            continue;

        if (!map->dynbar1) {
            UVM_ERR_PRINT("dynamic BAR1 P2P: demand slide on %s hit mapping [0x%llx, 0x%llx] without demand state; refusing\n",
                          uvm_gpu_name(gpu), node->start, node->end);
            return NV_ERR_INVALID_STATE;
        }

        map_off = map->dynbar1->map_offset;
        map_len = node->end + 1 - node->start;

        lo = max_t(NvU64, map_off, evict_base);
        hi = min_t(NvU64, map_off + map_len, evict_base + evict_len);
        if (hi <= lo)
            continue;

        // Serialize against any outstanding page-table work on this mapping.
        status = uvm_tracker_wait(&map->tracker);
        if (status != NV_OK)
            return status;

        if (map->need_l2_invalidate_at_unmap) {
            // Same order as map teardown: drop peer cache lines before the
            // translations go away.
            status = uvm_mmu_l2_invalidate(gpu, UVM_APERTURE_PEER(0));
            if (status != NV_OK)
                return status;
            map->need_l2_invalidate_at_unmap = false;
        }

        // M4.1b: revoke only the evicted window's translations.  The
        // earlier whole-vec clear scaled with the mapping (a 3 GB mapping
        // wiped 1536 PTEs per slide) and re-poisoned already-served blocks
        // for the next pass; VA = node base + (alloc offset - map_offset).
        status = uvm_ext_map_demand_clear_range(external_range, map,
                                                node->start + (lo - map_off),
                                                node->start + (hi - map_off));
        if (status != NV_OK)
            return status;

        if (node->start < revoked_start)
            revoked_start = node->start;
        if (node->end + 1 > revoked_end)
            revoked_end = node->end + 1;
    }

    if (revoked_end > revoked_start) {
        // DBG-gated (uvm_debug_prints): slides fire in bursts (508 in a
        // boot-43 mesh_evict run) and console writes cost fault-service
        // time - same lesson as the M2 per-block line. Proof-of-slide when
        // gated: toggle the sysfs param and rerun, count dmesg deltas.
        UVM_DBG_PRINT("dynamic BAR1 P2P: demand window slid: revoked [0x%llx, 0x%llx) translations on %s (window was alloc [0x%llx, +0x%llx))\n",
                      revoked_start, revoked_end, uvm_gpu_name(gpu),
                      evict_base, evict_len);
    }

    return NV_OK;
}

//
// dynamic BAR1 P2P tier-2 M4.3 (pool stealing).  RM reported (via
// demandEvictHandle) that the window to revoke for the current demand fetch
// belongs to ANOTHER demand record of the same owner: revoke exactly like the
// M4 self-slide, but anchored at the VICTIM's mappings - every mapping of the
// victim allocation on this GPU whose allocation range overlaps
// [evict_base, evict_base+evict_len) gets its PTEs cleared (back to marker
// form) and its TLB entries flushed before returning, so RM can release the
// window and hand the space to the requester in the commit retry.  The victim
// is never latched: its next touch re-establishes a window normally and the
// pool decides again.
//
// Fail closed if no mapping of this va_space carries the handle on this GPU:
// UVM cannot prove the victim's translations are dead, so the caller latches
// (demand-failure law) rather than let RM free a possibly-translated window.
// (A handle collision after teardown can only ever revoke a demand map early;
// marker PTEs make that self-healing - the next access re-serves.)
//
// The caller holds the va_space read lock plus the range tree of the FAULTED
// mapping (locked_tree); every other per-GPU tree is locked by this function
// only for its lookup pass.  No path here holds two trees at once other than
// this function's sequential one-tree-at-a-time passes, so no lock order
// exists to invert.
//
static NV_STATUS uvm_ext_map_demand_evict_by_handle(uvm_va_space_t *va_space,
                                                    uvm_gpu_t *gpu,
                                                    NvU64 evict_handle,
                                                    NvU64 evict_base,
                                                    NvU64 evict_len,
                                                    uvm_ext_gpu_range_tree_t *locked_tree)
{
    uvm_va_range_t *va_range;
    bool found = false;

    uvm_assert_rwsem_locked_read(&va_space->lock);

    for (va_range = uvm_va_space_iter_first(va_space, 0, NV_U64_MAX);
         va_range != NULL;
         va_range = uvm_va_space_iter_next(va_range, NV_U64_MAX)) {
        uvm_va_range_external_t *external;
        uvm_ext_gpu_range_tree_t *tree;
        uvm_range_tree_node_t *node;
        uvm_ext_gpu_map_t *victim_map = NULL;
        bool we_locked = false;
        NV_STATUS s = NV_OK;

        if (va_range->type != UVM_VA_RANGE_TYPE_EXTERNAL)
            continue;

        external = uvm_va_range_to_external(va_range);
        tree = uvm_ext_gpu_range_tree(external, gpu);

        if (tree != locked_tree) {
            uvm_mutex_lock(&tree->lock);
            we_locked = true;
        }

        for (node = uvm_range_tree_iter_first(&tree->tree, 0, NV_U64_MAX);
             node != NULL;
             node = uvm_range_tree_iter_next(&tree->tree, node, NV_U64_MAX)) {
            uvm_ext_gpu_map_t *map = uvm_ext_gpu_map_container(node);

            if ((map->mem_handle != NULL) &&
                (map->mem_handle->rm_handle == evict_handle)) {
                victim_map = map;
                break;
            }
        }

        if (victim_map) {
            if (!victim_map->dynbar1) {
                // Same law as the self-slide: a mapping without demand state
                // cannot be proven covered.
                UVM_ERR_PRINT("dynamic BAR1 P2P: pool steal on %s hit victim handle 0x%llx mapping [0x%llx, 0x%llx] without demand state; refusing\n",
                              uvm_gpu_name(gpu), evict_handle,
                              victim_map->base.node.start,
                              victim_map->base.node.end);
                s = NV_ERR_INVALID_STATE;
            } else {
                s = uvm_ext_map_demand_evict_window(external, gpu, victim_map,
                                                    evict_base, evict_len);
            }
            found = true;
        }

        if (we_locked)
            uvm_mutex_unlock(&tree->lock);

        if (s != NV_OK)
            return s;
    }

    if (!found) {
        UVM_ERR_PRINT("dynamic BAR1 P2P: pool steal victim handle 0x%llx not found on %s of this va_space; refusing\n",
                      evict_handle, uvm_gpu_name(gpu));
        return NV_ERR_INVALID_STATE;
    }

    return NV_OK;
}

//
// dynamic BAR1 P2P tier-2 (RMDynBar1DemandWindow) demand-window fault
// service. See the header comment in uvm_map_external.h.
//
// Servicing one faulting mapping page:
//   1. Query the single PTE covering the faulted page from RM with
//      bDynBar1DemandFetch set. RM uses the mapping's live BAR1 window if it
//      covers the page, or slides the window to the fault-anchored
//      [fault, fault+cap] range on
//      the first touch (M4: refuse -> revoke -> commit; RM's
//      DYNBAR1_SLIDE_BUDGET latches any slide storm without coverage
//      reuse), and returns window-relative peer PTEs.
//   2. Write the PTE into the accessor's page table and TLB-invalidate the
//      page (an upgrade, so no membar is needed between write and
//      invalidate; copy_ptes handles both in one push).
//   3. Order the batch's fault replay behind the push (out_tracker).
//
// Any refusal (RM policy, zero PTEs returned, write failure) permanently
// closes demand service for this duplicated allocation, including all split
// mappings sharing its mem_handle. Marker PTEs stay in place and subsequent
// faults take the pre-existing contained-fatal path with no further RM calls,
// matching demand-disabled behavior.
//
// M4 exception (window sliding): when RM refuses ONLY because another range
// of the same allocation holds the live window, it reports that window back
// (demandEvictBase/Length). UVM revokes the window's translations on this
// GPU (uvm_ext_map_demand_evict_window), re-issues the fetch with
// bDemandEvictCommit, and RM swaps the window in one locked step. One slide
// attempt per fault; any other failure still closes demand per the law above.
//
// M4.3 exception to the exception (pool stealing): when demandEvictHandle
// additionally names ANOTHER demand record, the reported window is that
// victim's (the demand pool was full); UVM revokes the VICTIM's mappings
// (uvm_ext_map_demand_evict_by_handle) and commits - RM frees the victim's
// window and establishes ours in one locked step. The victim stays armed;
// its next touch re-windows normally.
//
NV_STATUS uvm_ext_map_demand_service_fault(uvm_va_space_t *va_space,
                                           uvm_gpu_t *gpu,
                                           NvU64 fault_addr,
                                           uvm_tracker_t *out_tracker,
                                           NvU64 *chunk_start_out,
                                           NvU64 *chunk_end_out)
{
    uvm_va_range_t *va_range;
    uvm_ext_gpu_map_t *ext_map;
    uvm_ext_gpu_range_tree_t *range_tree;
    uvm_gpu_va_space_t *gpu_va_space;
    uvm_page_tree_t *page_tree;
    uvm_page_table_range_vec_t *pt_range_vec;
    uvm_page_table_range_t *pt_range;
    uvm_range_tree_node_t *node;
    uvm_range_tree_node_t inv_node = { };
    UvmGpuExternalMappingInfo mapping_info = { };
    NvU64 *pte_bits;
    NvU64 chunk_start, chunk_end, chunk_size;
    NvU64 alloc_offset, cursor;
    NvU64 page_size;
    NvU64 num_ptes;
    NvU32 pte_size;
    size_t entry_index, r;
    NV_STATUS status;

    uvm_assert_rwsem_locked_read(&va_space->lock);

    va_range = uvm_va_space_iter_first(va_space, fault_addr, fault_addr);
    if (!va_range || (va_range->type != UVM_VA_RANGE_TYPE_EXTERNAL))
        return NV_ERR_INVALID_ADDRESS;

    // The VA-space read lock keeps the external range alive.  The per-GPU
    // range-tree mutex must additionally be held from lookup through all uses
    // of ext_map: map/unmap/split and window eviction mutate or traverse the
    // same tree, and teardown can free the mapping.
    range_tree = uvm_ext_gpu_range_tree(uvm_va_range_to_external(va_range), gpu);
    uvm_mutex_lock(&range_tree->lock);

    ext_map = uvm_va_range_ext_gpu_map(uvm_va_range_to_external(va_range), gpu, fault_addr);
    if (!ext_map || !ext_map->dynbar1 || !ext_map->mem_handle ||
        ext_map->mem_handle->dynbar1_demand_failed) {
        status = NV_ERR_INVALID_ADDRESS;
        goto out_unlock;
    }

    gpu_va_space = uvm_gpu_va_space_get(va_space, gpu);
    if (!gpu_va_space) {
        status = NV_ERR_INVALID_ADDRESS;
        goto out_unlock;
    }

    page_tree = &gpu_va_space->page_tables;
    pt_range_vec = &ext_map->base.pt_range_vec;
    node = &ext_map->base.node;
    page_size = pt_range_vec->page_size;
    pte_size = uvm_mmu_pte_size(page_tree, page_size);

    UVM_ASSERT(ext_map->mem_handle);

    // RM requires the demand offset and the final window length to be 2 MiB
    // aligned. RM may extend a request to its policy cap and then clamp it to
    // the logical allocation end, so checking only chunk_size is insufficient.
    // Restrict demand service to layouts for which all of those values are
    // aligned. Unsupported mappings keep their marker PTEs and use the existing
    // contained-fault path; this policy limitation must not latch failure.
    if ((ext_map->dynbar1->alloc_size == 0) ||
        !IS_ALIGNED(ext_map->dynbar1->alloc_size, UVM_PAGE_SIZE_2M) ||
        !IS_ALIGNED(ext_map->dynbar1->map_offset, UVM_PAGE_SIZE_2M) ||
        !IS_ALIGNED(node->start, UVM_PAGE_SIZE_2M) ||
        !IS_ALIGNED(uvm_range_tree_node_size(node), UVM_PAGE_SIZE_2M)) {
        status = NV_ERR_INVALID_ADDRESS;
        goto out_unlock;
    }

    //
    // Fill granularity is one 2 MB block: it matches the windowing
    // granularity on the RM side and the page-table extent granularity of
    // the 4K demand tables (one PTE table per 2 MB). Every fault therefore
    // installs the entire block, and faults arrive one 2 MB block apart.
    //
    chunk_start = UVM_ALIGN_DOWN(fault_addr, UVM_PAGE_SIZE_2M);
    if (chunk_start < node->start)
        chunk_start = node->start;
    chunk_end = chunk_start + UVM_PAGE_SIZE_2M;
    if (chunk_end > node->end + 1)
        chunk_end = node->end + 1;
    chunk_size = chunk_end - chunk_start;

    if (!IS_ALIGNED(chunk_size, page_size)) {
        // A demand mapping's node boundaries are allocation-page multiples
        // (>= 2 MB), so this cannot truncate mid-block. If it somehow does,
        // leave the mapping untouched (contained path handles it).
        status = NV_ERR_INVALID_ADDRESS;
        goto out_unlock;
    }

    num_ptes = chunk_size / page_size;

    pte_bits = uvm_kvmalloc(num_ptes * pte_size);
    if (!pte_bits) {
        status = NV_ERR_NO_MEMORY;    // transient; mapping stays armed
        goto out_unlock;
    }

    // Locate the page table range and entry covering the block start. The
    // vec's ranges tile [node->start, node->end] contiguously in order.
    pt_range = NULL;
    cursor = node->start;
    for (r = 0; r < pt_range_vec->range_count; r++) {
        pt_range = &pt_range_vec->ranges[r];
        if (chunk_start < cursor + uvm_page_table_range_size(pt_range))
            break;
        cursor += uvm_page_table_range_size(pt_range);
        pt_range = NULL;
    }

    if (!pt_range) {
        UVM_ASSERT(pt_range);
        status = NV_ERR_INVALID_ADDRESS;
        goto free_ptes;
    }

    entry_index = (chunk_start - cursor) / page_size;
    alloc_offset = ext_map->dynbar1->map_offset + (chunk_start - node->start);

    mapping_info.cachingType = ext_map->dynbar1->map_params.caching_type;
    mapping_info.mappingType = ext_map->dynbar1->map_params.mapping_type;
    mapping_info.formatType = ext_map->dynbar1->map_params.format_type;
    mapping_info.elementBits = ext_map->dynbar1->map_params.element_bits;
    mapping_info.compressionType = ext_map->dynbar1->map_params.compression_type;
    mapping_info.pteBuffer = pte_bits;
    mapping_info.pteBufferSize = num_ptes * pte_size;
    mapping_info.mappingPageSize = page_size;
    mapping_info.bDynBar1DemandFetch = NV_TRUE;

    status = uvm_rm_locked_call(nvUvmInterfaceGetExternalAllocPtes(gpu_va_space->duped_gpu_va_space,
                                                                   ext_map->mem_handle->rm_handle,
                                                                   alloc_offset,
                                                                   chunk_size,
                                                                   &mapping_info));

    // M4 window sliding: RM refused because another range of this allocation
    // holds the live window. Revoke the window's translations on this GPU
    // (TLB flushed and fully waited), then commit the swap in one locked RM
    // step. M4.3: when demandEvictHandle names ANOTHER record (the demand
    // pool is full), the window to revoke is that victim's, not ours.
    // Single attempt only: any further refusal closes demand for this
    // mapping (livelock law).
    if ((status == NV_ERR_MORE_PROCESSING_REQUIRED) &&
        (mapping_info.demandEvictLength != 0)) {
        NvU64 evict_base = mapping_info.demandEvictBase;
        NvU64 evict_len = mapping_info.demandEvictLength;

        if ((mapping_info.demandEvictHandle == 0) ||
            (mapping_info.demandEvictHandle == ext_map->mem_handle->rm_handle)) {
            status = uvm_ext_map_demand_evict_window(uvm_va_range_to_external(va_range),
                                                     gpu, ext_map,
                                                     evict_base, evict_len);
        } else {
            status = uvm_ext_map_demand_evict_by_handle(va_space, gpu,
                                                        mapping_info.demandEvictHandle,
                                                        evict_base, evict_len,
                                                        range_tree);
        }
        if (status == NV_OK) {
            mapping_info.bDemandEvictCommit = NV_TRUE;
            mapping_info.numWrittenPtes = 0;
            mapping_info.numRemainingPtes = 0;
            mapping_info.demandEvictBase = 0;
            mapping_info.demandEvictLength = 0;
            mapping_info.demandEvictHandle = 0;

            status = uvm_rm_locked_call(nvUvmInterfaceGetExternalAllocPtes(gpu_va_space->duped_gpu_va_space,
                                                                           ext_map->mem_handle->rm_handle,
                                                                           alloc_offset,
                                                                           chunk_size,
                                                                           &mapping_info));
        }
    }

    if (status != NV_OK) {
        ext_map->mem_handle->dynbar1_demand_failed = true;
        UVM_ERR_PRINT("dynamic BAR1 P2P: demand PTE fetch [0x%llx, 0x%llx) on %s refused (%s); mapping [0x%llx, 0x%llx] demand closed (RM logged the reason)\n",
                      chunk_start, chunk_end, uvm_gpu_name(gpu),
                      nvstatusToString(status), node->start, node->end);
        uvm_kvfree(pte_bits);
        goto out_unlock;
    }

    if ((mapping_info.numWrittenPtes != num_ptes) || (mapping_info.numRemainingPtes != 0)) {
        // RM did not serve the whole block (mode flip or spurious response).
        // Close demand; marker PTEs stay in place.
        ext_map->mem_handle->dynbar1_demand_failed = true;
        UVM_ERR_PRINT("dynamic BAR1 P2P: demand PTE fetch [0x%llx, 0x%llx) on %s served %llu/%llu PTEs (remaining=%llu); mapping [0x%llx, 0x%llx] demand closed\n",
                      chunk_start, chunk_end, uvm_gpu_name(gpu),
                      mapping_info.numWrittenPtes, num_ptes, mapping_info.numRemainingPtes,
                      node->start, node->end);
        uvm_kvfree(pte_bits);
        status = NV_ERR_INVALID_ADDRESS;
        goto out_unlock;
    }

    {
        size_t p, q;
        bool bogus = false;

        for (p = 0; p < num_ptes && !bogus; p++) {
            NvU64 *pte = pte_bits + p * (pte_size / sizeof(NvU64));
            bool non_zero = false;

            for (q = 0; q < pte_size / sizeof(NvU64); q++) {
                if (pte[q] != 0) {
                    non_zero = true;
                    break;
                }
            }

            if (!non_zero)
                bogus = true;     // a marker in the middle of a "served" window
        }

        if (bogus) {
            ext_map->mem_handle->dynbar1_demand_failed = true;
            UVM_ERR_PRINT("dynamic BAR1 P2P: demand PTE fetch [0x%llx, 0x%llx) on %s returned marker bits; mapping [0x%llx, 0x%llx] demand closed\n",
                          chunk_start, chunk_end, uvm_gpu_name(gpu),
                          node->start, node->end);
            uvm_kvfree(pte_bits);
            status = NV_ERR_INVALID_ADDRESS;
            goto out_unlock;
        }
    }

    if (mapping_info.bNeedL2InvalidateAtUnmap)
        ext_map->need_l2_invalidate_at_unmap = true;

    inv_node.start = chunk_start;
    inv_node.end = chunk_end - 1;

    // Write the served PTEs across the page table range(s) backing the
    // block. The final push also TLB-invalidates the whole block (an
    // upgrade, so no membar is needed between write and invalidate).
    {
        size_t done = 0;

        while (done < num_ptes) {
            NvU64 left_in_range = (NvU64)pt_range->entry_count - entry_index;
            NvU64 needed = num_ptes - done;
            NvU32 n = (NvU32)min_t(NvU64, left_in_range, needed);
            bool last;

            if (n == 0) {
                // Current range exhausted: step to the next one (the vec's
                // ranges tile the mapping contiguously).
                if (++r >= pt_range_vec->range_count) {
                    status = NV_ERR_INVALID_STATE;
                    break;
                }
                pt_range = &pt_range_vec->ranges[r];
                entry_index = 0;
                continue;
            }

            last = (done + n == num_ptes);

            status = copy_ptes(page_tree,
                               page_size,
                               uvm_page_table_range_entry_address(page_tree, pt_range, entry_index),
                               pte_bits + done * (pte_size / sizeof(NvU64)),
                               n,
                               last,
                               &inv_node,
                               &ext_map->tracker);
            if (status != NV_OK)
                break;

            done += n;
            entry_index += n;

            if (entry_index >= (NvU64)pt_range->entry_count) {
                if (++r < pt_range_vec->range_count)
                    pt_range = &pt_range_vec->ranges[r];
                entry_index = 0;
            }
        }
    }

free_ptes:
    uvm_kvfree(pte_bits);

    if (status != NV_OK) {
        if (ext_map->dynbar1 && ext_map->mem_handle &&
            !ext_map->mem_handle->dynbar1_demand_failed && status != NV_ERR_NO_MEMORY)
            ext_map->mem_handle->dynbar1_demand_failed = true;
        if (status != NV_ERR_NO_MEMORY) {
            UVM_ERR_PRINT("dynamic BAR1 P2P: demand PTE write for [0x%llx, 0x%llx) on %s failed (%s); demand closed\n",
                          chunk_start, chunk_end, uvm_gpu_name(gpu),
                          nvstatusToString(status));
        }
        goto out_unlock;
    }

    // Order the batch's fault replay behind the PTE write and TLB
    // invalidate. If there is no room in the batch tracker, just wait.
    status = uvm_tracker_add_tracker_safe(out_tracker, &ext_map->tracker);
    if (status != NV_OK) {
        status = uvm_tracker_wait(&ext_map->tracker);
        if (status != NV_OK)
            goto out_unlock;
    }
    status = NV_OK;

    *chunk_start_out = chunk_start;
    *chunk_end_out = chunk_end;

    // Per-block service log: KERN_DEBUG so a demand-served console stays
    // quiet (one line per 2 MB faulted is thousands per model load);
    // M2 acceptance on boot-38/39 already proved the path line-by-line.
    UVM_DBG_PRINT("dynamic BAR1 P2P: demand-served block [0x%llx, 0x%llx) of mapping [0x%llx, 0x%llx] on %s\n",
                   chunk_start, chunk_end, node->start, node->end, uvm_gpu_name(gpu));
    status = NV_OK;

out_unlock:
    uvm_mutex_unlock(&range_tree->lock);
    return status;
}
