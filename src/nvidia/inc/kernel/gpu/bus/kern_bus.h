
#ifndef NV_KERN_BUS_H
#define NV_KERN_BUS_H

#include "g_kern_bus_nvoc.h"

// Private per-map context used by the GM107 BAR1 allocator to report the
// actual VA allocation made for a dynamic peer window.  The context is pushed
// on a stack by nv_gpu_ops.c while the remote GPU lock is held, so nested map
// requests cannot overwrite one another's result.
typedef struct DynBar1P2PWindowMapContext
{
    NvU64 vaLo;          // base of the reserved BAR1 VA allocation
    NvU64 vaSize;        // reserved allocation size, including alignment padding
    NvU64 pageOffset;    // logical mapping offset within that allocation
    NvU64 mapLength;     // rounded mapping length, including pageOffset
    NvBool bValid;
    struct DynBar1P2PWindowMapContext *pPrev;
} DynBar1P2PWindowMapContext;

extern DynBar1P2PWindowMapContext *g_dynBar1P2PWindowMapContext[NV_MAX_DEVICES];

// Private bus-map markers.  They are deliberately outside BUS_MAP_FB_FLAGS_ALL_FLAGS:
// dynamic windows always use the unmanaged, non-reused path and must never share
// a BAR1 allocation with another owner.  The flags2 marker is consumed only by
// dmaAllocMapping_GM107() to select the dynamic placement and result reporting.
// Bit 2 is unused by NVOS46_FLAGS2 (GPU cache snoop occupies bits 1:0).
#define BUS_MAP_FB_FLAGS_DYNAMIC_P2P             NVBIT(30)
#define DMA_FLAGS2_DYN_BAR1_P2P                  NVBIT(2)

#endif // NV_KERN_BUS_H
