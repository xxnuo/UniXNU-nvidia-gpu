// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wire ABI between macOS userspace Metal plugin (NativeMetal) and
// UniXNU-nvidia-gpu IOAccelerator kernel driver.
//
// Invariant: every MIG-marshaled request/response payload fits within 4080 bytes
// so IOMethod dispatch never spills out of inline MIG descriptor buffers.

#ifndef UNIXNU_NATIVE_NVIDIA_ABI_H
#define UNIXNU_NATIVE_NVIDIA_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NATIVE_NV_ABI_VERSION           1U
#define NATIVE_NV_MIG_MAX_BYTES         4080U
#define NATIVE_NV_MAX_GPFIFO_BATCH      128U
#define NATIVE_NV_MAX_MAP_PAGES         256U
#define NATIVE_NV_MAX_BO_BYTES          (48ULL << 30U)
#define NATIVE_NV_FENCE_SLOTS           64U
#define NATIVE_NV_OPEN_TYPE_METAL       0x4E56U
#define NATIVE_NV_BO_MEM_TYPE_FLAG      0x80000000U
#define NNV_SYNC_FLAG_FOR_GPU           (1U << 0)
#define NNV_SYNC_FLAG_FOR_CPU           (1U << 1)
#define NNV_SYNC_FLAG_CPU_ONLY          (1U << 2)
// Bit flags reported in NativeNvidiaCaps.ioCoherent.
// COHERENT: GMMU maps sysmem with the SYS_MEM_COHERENT aperture (Tegra234 dma-coherent GA10B).
// NO_CPU_CMO: kernel elides CPU dc civac in SYNC_BO (GPU snoops CPU caches via SCF and coherent
// GPU writes invalidate CPU lines), so userspace may skip NNV_SYNC_FLAG_CPU_ONLY syncs entirely.
// GPU L2 flush/invalidate (non CPU_ONLY syncs) is still required.
#define NNV_CAPS_IOCOH_COHERENT         (1U << 0)
#define NNV_CAPS_IOCOH_NO_CPU_CMO       (1U << 1)

// Hardware chip IDs matching NativeMetal `air_to_nir_cabi.h` and `pushbuf-nvidia`.
#define NATIVE_NV_CHIP_GA10B            0x0000017bU
#define NATIVE_NV_CHIP_GB10B_SM100      0x000001abU
#define NATIVE_NV_CHIP_GB10B_SM120      0x000001b0U

// IOConnect selector numbers for NvidiaClient / NvidiaAccelerator.
enum NativeNvidiaSelector {
	NNV_SEL_QUERY_CAPS        = 0,
	NNV_SEL_ALLOC_BO          = 1,
	NNV_SEL_FREE_BO           = 2,
	NNV_SEL_MAP_BO            = 3,
	NNV_SEL_UNMAP_BO          = 4,
	NNV_SEL_CREATE_CHANNEL    = 5,
	NNV_SEL_DESTROY_CHANNEL   = 6,
	NNV_SEL_SUBMIT_GPFIFO     = 7,
	NNV_SEL_WAIT_FENCE        = 8,
	NNV_SEL_IMPORT_USER_RANGE = 9,
	NNV_SEL_SYNC_BO           = 10,
	NNV_SEL_DEBUG_LOG         = 11,
	NNV_SEL_WAIT_SEM          = 12,
	NNV_SEL_SET_PRIORITY      = 13,
	NNV_SEL_MAX
};

// TSG scheduling priority levels and default timeslices (NNV_SEL_SET_PRIORITY = 13).
#define NNV_PRIO_LOW              0U   // 默认 timeslice 1000 us
#define NNV_PRIO_MEDIUM           1U   // 默认 timeslice 2600 us
#define NNV_PRIO_HIGH             2U   // 默认 timeslice 5200 us (runlist 重复插入到每个 MED/LOW 之前)
#define NNV_PRIO_LOW_TIMESLICE_US    1000U
#define NNV_PRIO_MEDIUM_TIMESLICE_US 2600U
#define NNV_PRIO_HIGH_TIMESLICE_US   5200U
#define NNV_PRIO_MIN_TIMESLICE_US    1000U
#define NNV_PRIO_MAX_TIMESLICE_US    50000U
#define NNV_PRIO_ALL_CHANNELS        0xFFFFFFFFU

// Error codes returned in response status (0 == OK).
enum NativeNvidiaStatus {
	NNV_OK                    = 0,
	NNV_ERR_INVALID_ARG       = -1,
	NNV_ERR_NO_MEMORY         = -2,
	NNV_ERR_NOT_FOUND         = -3,
	NNV_ERR_BUSY              = -4,
	NNV_ERR_TIMEOUT           = -5,
	NNV_ERR_HW_FAULT          = -6,
	NNV_ERR_VERSION_MISMATCH  = -7,
	NNV_ERR_UNSUPPORTED       = -8,
};

// Memory flags for BO allocation & GMMU mapping.
#define NNV_MEM_FLAG_COHERENT     (1U << 0)
#define NNV_MEM_FLAG_READ_ONLY    (1U << 1)
#define NNV_MEM_FLAG_BIG_PAGE_64K (1U << 2)
#define NNV_MEM_FLAG_VOLATILE     (1U << 3)
#define NNV_MEM_FLAG_PRIVILEGED   (1U << 4)
#define NNV_MEM_FLAG_USER_VISIBLE (1U << 5)
#define NNV_MEM_FLAG_GOP_SCANOUT  (1U << 6)
#define NNV_MEM_FLAG_PTE_KIND_SHIFT 8U
#define NNV_MEM_FLAG_PTE_KIND_MASK  0xFFU
#define NNV_MEM_FLAG_PTE_KIND(k)    (((uint32_t)(k) & NNV_MEM_FLAG_PTE_KIND_MASK) << NNV_MEM_FLAG_PTE_KIND_SHIFT)
#define NNV_PTE_KIND_PITCH          0x00U
#define NNV_PTE_KIND_GENERIC_MEMORY 0x06U

// Page size selectors matching Ampere/Blackwell GMMU.
#define NNV_PAGE_SIZE_4K          4096U
#define NNV_PAGE_SIZE_16K_XNU     16384U
#define NNV_PAGE_SIZE_64K         65536U
#define NNV_PAGE_SIZE_2M          (2U * 1024U * 1024U)

// Common request header (16 bytes).
typedef struct NativeNvidiaHeader {
	uint32_t abiVersion;
	uint32_t selector;
	uint32_t structSize;
	uint32_t flags;
} NativeNvidiaHeader;

// Device capability query response (72 bytes).
typedef struct NativeNvidiaCaps {
	uint32_t abiVersion;
	uint32_t chipId;
	uint32_t smVersion;
	uint32_t ioCoherent;
	uint32_t classGpfifo;
	uint32_t class3d;
	uint32_t classCompute;
	uint32_t classCopy;
	uint32_t qmdSizeBytes;
	uint32_t sphSizeBytes;
	uint32_t numGpc;
	uint32_t numTpcPerGpc;
	uint32_t pageTableLevels;
	uint32_t bigPageSize;
	uint64_t vaRangeStart;
	uint64_t vaRangeEnd;
} NativeNvidiaCaps;

// BO allocation request / response.
typedef struct NativeNvidiaAllocBoReq {
	NativeNvidiaHeader hdr;
	uint64_t sizeBytes;
	uint32_t memFlags;
	uint32_t alignBytes;
} NativeNvidiaAllocBoReq;

typedef struct NativeNvidiaAllocBoResp {
	int32_t  status;
	uint32_t boHandle;
	uint64_t allocatedBytes;
	uint64_t physAddrHint;
} NativeNvidiaAllocBoResp;

typedef struct NativeNvidiaFreeBoReq {
	NativeNvidiaHeader hdr;
	uint32_t boHandle;
	uint32_t reserved;
} NativeNvidiaFreeBoReq;

// GMMU map / unmap request / response.
typedef struct NativeNvidiaMapBoReq {
	NativeNvidiaHeader hdr;
	uint32_t boHandle;
	uint32_t pageSizeBytes;
	uint64_t requestedGpuVa; // 0 = auto-allocate
	uint64_t offsetBytes;
	uint64_t lengthBytes;
	uint32_t mapFlags;
	uint32_t reserved;
} NativeNvidiaMapBoReq;

typedef struct NativeNvidiaMapBoResp {
	int32_t  status;
	uint32_t reserved;
	uint64_t gpuVa;
	uint64_t mappedBytes;
} NativeNvidiaMapBoResp;

typedef struct NativeNvidiaUnmapBoReq {
	NativeNvidiaHeader hdr;
	uint64_t gpuVa;
	uint64_t lengthBytes;
} NativeNvidiaUnmapBoReq;

// Channel creation / destruction.
typedef struct NativeNvidiaCreateChannelReq {
	NativeNvidiaHeader hdr;
	uint32_t engineClass;
	uint32_t gpfifoEntries;
	uint32_t fenceSlot;
	uint32_t reserved;
} NativeNvidiaCreateChannelReq;

typedef struct NativeNvidiaCreateChannelResp {
	int32_t  status;
	uint32_t channelHandle;
	uint32_t hwChannelId;
	uint32_t fenceSlot;
	uint64_t gpfifoGpuVa;
	uint64_t userdGpuVa;
} NativeNvidiaCreateChannelResp;

typedef struct NativeNvidiaDestroyChannelReq {
	NativeNvidiaHeader hdr;
	uint32_t channelHandle;
	uint32_t reserved;
} NativeNvidiaDestroyChannelReq;

// GPFIFO batch entry (matches hardware GP_ENTRY0/GP_ENTRY1, 8 bytes).
typedef struct NativeNvidiaGpfifoEntry {
	uint32_t entry0;
	uint32_t entry1;
} NativeNvidiaGpfifoEntry;

// GPFIFO submit request (header + meta + up to 128 entries = 1064 bytes <= 4080B).
typedef struct NativeNvidiaSubmitReq {
	NativeNvidiaHeader hdr;
	uint32_t channelHandle;
	uint32_t entryCount;
	uint64_t fenceValue;
	uint32_t submitFlags;
	uint32_t reserved;
	NativeNvidiaGpfifoEntry entries[NATIVE_NV_MAX_GPFIFO_BATCH];
} NativeNvidiaSubmitReq;

typedef struct NativeNvidiaSubmitResp {
	int32_t  status;
	uint32_t gpPut;
	uint64_t submittedFence;
} NativeNvidiaSubmitResp;

typedef struct NativeNvidiaWaitFenceReq {
	NativeNvidiaHeader hdr;
	uint32_t fenceSlot;
	uint32_t timeoutMs;
	uint64_t targetValue;
} NativeNvidiaWaitFenceReq;

typedef struct NativeNvidiaWaitFenceResp {
	int32_t  status;
	uint32_t reserved;
	uint64_t completedValue;
} NativeNvidiaWaitFenceResp;

// Zero-copy userspace page-range import request / response.
typedef struct NativeNvidiaImportUserRangeReq {
	NativeNvidiaHeader hdr;
	uint64_t userAddr;
	uint64_t sizeBytes;
	uint32_t memFlags;
	uint32_t pageSizeBytes;
} NativeNvidiaImportUserRangeReq;

typedef struct NativeNvidiaImportUserRangeResp {
	int32_t  status;
	uint32_t boHandle;
	uint64_t gpuVa;
	uint64_t mappedBytes;
} NativeNvidiaImportUserRangeResp;

// Explicit BO cache maintenance request / response.
typedef struct NativeNvidiaSyncBoReq {
	NativeNvidiaHeader hdr;
	uint32_t boHandle;
	uint32_t syncFlags;
	uint64_t offsetBytes;
	uint64_t lengthBytes;
} NativeNvidiaSyncBoReq;

typedef struct NativeNvidiaSyncBoResp {
	int32_t  status;
	uint32_t reserved;
} NativeNvidiaSyncBoResp;

// Userspace -> UART diagnostic breadcrumb log request (no response payload).
typedef struct NativeNvidiaDebugLogReq {
	NativeNvidiaHeader hdr;
	char message[240];
} NativeNvidiaDebugLogReq;

// Kernel non-stall-IRQ semaphore wait request / response (NNV_SEL_WAIT_SEM = 12).
typedef struct NativeNvidiaWaitSemReq {
	NativeNvidiaHeader hdr;
	uint32_t boHandle;
	uint32_t reserved;
	uint64_t offsetBytes;
	uint64_t targetValue;
	uint64_t timeoutNs;
} NativeNvidiaWaitSemReq;

typedef struct NativeNvidiaWaitSemResp {
	int32_t  status;
	uint32_t reserved;
	uint64_t completedValue;
} NativeNvidiaWaitSemResp;

// Channel / client TSG priority and timeslice request / response (NNV_SEL_SET_PRIORITY = 13).
typedef struct NativeNvidiaSetPriorityReq {
	NativeNvidiaHeader hdr;       // 16 bytes, selector = NNV_SEL_SET_PRIORITY
	uint32_t channelId;           // 0xFFFFFFFFU 表示作用于当前 client 的全部已建 channel 并更新默认优先级
	uint32_t priority;            // NNV_PRIO_LOW / MEDIUM / HIGH
	uint32_t timesliceUs;         // 0 表示按 priority 采用内核默认值
	uint32_t reserved;            // 0
} NativeNvidiaSetPriorityReq;     // 32 bytes

typedef struct NativeNvidiaSetPriorityResp {
	int32_t  status;
	uint32_t appliedPriority;
	uint32_t appliedTimesliceUs;
	uint32_t reserved;
} NativeNvidiaSetPriorityResp;    // 16 bytes

// Read-only shared fence page mapped into userspace clients (exact 4096 bytes).
typedef struct NativeNvidiaFencePage {
	volatile uint32_t magic;        // 'NVFN' = 0x4E46564E
	volatile uint32_t abiVersion;
	volatile uint32_t faultCount;
	volatile uint32_t lastFaultCode;
	volatile uint64_t lastFaultVa;
	volatile uint64_t reserved[5];
	volatile uint64_t completed[NATIVE_NV_FENCE_SLOTS];
	volatile uint64_t timestamps[NATIVE_NV_FENCE_SLOTS];
	uint8_t pad[4096 - 64 - (NATIVE_NV_FENCE_SLOTS * 16)];
} NativeNvidiaFencePage;

#define NATIVE_NV_FENCE_MAGIC           0x4E46564EU

#ifdef __cplusplus
static_assert(sizeof(NativeNvidiaHeader) == 16, "header size");
static_assert(sizeof(NativeNvidiaCaps) == 72, "caps size");
static_assert(sizeof(NativeNvidiaAllocBoReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaMapBoReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaCreateChannelReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaSubmitReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaWaitFenceReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaImportUserRangeReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaImportUserRangeResp) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaSyncBoReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaSyncBoResp) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaDebugLogReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaWaitSemReq) == 48, "wait sem req size");
static_assert(sizeof(NativeNvidiaWaitSemReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaWaitSemResp) == 16, "wait sem resp size");
static_assert(sizeof(NativeNvidiaWaitSemResp) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaSetPriorityReq) == 32, "set priority req size");
static_assert(sizeof(NativeNvidiaSetPriorityReq) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaSetPriorityResp) == 16, "set priority resp size");
static_assert(sizeof(NativeNvidiaSetPriorityResp) <= NATIVE_NV_MIG_MAX_BYTES, "MIG limit");
static_assert(sizeof(NativeNvidiaFencePage) == 4096, "fence page must be 4 KiB");
}
#endif

#endif /* UNIXNU_NATIVE_NVIDIA_ABI_H */
