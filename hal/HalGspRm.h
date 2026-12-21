// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thor GB10B (10de:2b00, Blackwell SM100/SM120) GSP-RM r595.113 HAL contract.
// Grounded in nv-tegra `nv-unified-gpu-display-driver` (`gsp_fw_wpr_meta.h`,
// `msgq_priv.h`, `message_queue_priv.h`, `g_rpc-message-header.h`, `rpc_headers.h`).

#ifndef UNIXNU_HAL_GSP_RM_H
#define UNIXNU_HAL_GSP_RM_H

#include "NvidiaHal.h"

namespace unixnu::nv {

constexpr uint16_t GB10B_PCI_VENDOR_ID          = 0x10DEU;
constexpr uint16_t GB10B_PCI_DEVICE_ID          = 0x2B00U;

// `gsp_fw_wpr_meta.h:210-212`
constexpr uint64_t GSP_FW_WPR_META_VERIFIED     = 0xa0a0a0a0a0a0a0a0ULL;
constexpr uint64_t GSP_FW_WPR_META_MAGIC        = 0xdc3aae21371a60b3ULL;
constexpr uint64_t GSP_FW_WPR_META_REVISION     = 1ULL;

// `rpc_headers.h:58-61`
constexpr uint32_t GSP_RPC_SIGNATURE_VALID      = 0x43505256U; // "VRPC"
constexpr uint32_t GSP_RPC_HEADER_VERSION_3_0   = (3U << 24U) | (0U << 16U);

// `msgq_priv.h:38`
constexpr uint32_t GSP_MSGQ_VERSION             = 0U;
constexpr uint32_t GSP_MSGQ_FLAGS_SWAP_RX       = 1U;
constexpr uint32_t GSP_MSGQ_MIN_ENTRY_SIZE      = 16U;

// `gsp_fw_wpr_meta.h:60-198` (exact 256-byte prefix layout consumed by Booter/FMC).
struct GspFwWprMeta {
	uint64_t magic;
	uint64_t revision;
	uint64_t sysmemAddrOfRadix3Elf;
	uint64_t sizeOfRadix3Elf;
	uint64_t sysmemAddrOfBootloader;
	uint64_t sizeOfBootloader;
	uint64_t bootloaderCodeOffset;
	uint64_t bootloaderDataOffset;
	uint64_t bootloaderManifestOffset;
	uint64_t sysmemAddrOfSignature;
	uint64_t sizeOfSignature;
	uint64_t gspFwRsvdStart;
	uint64_t nonWprHeapOffset;
	uint64_t nonWprHeapSize;
	uint64_t gspFwWprStart;
	uint64_t gspFwHeapOffset;
	uint64_t gspFwHeapSize;
	uint64_t gspFwOffset;
	uint64_t bootBinOffset;
	uint64_t frtsOffset;
	uint64_t frtsSize;
	uint64_t gspFwWprEnd;
	uint64_t fbSize;
	uint64_t vgaWorkspaceOffset;
	uint64_t vgaWorkspaceSize;
	uint64_t bootCount;
	uint64_t partitionRpcAddr;
	uint16_t partitionRpcRequestOffset;
	uint16_t partitionRpcReplyOffset;
	uint32_t elfCodeOffset;
	uint32_t elfDataOffset;
	uint32_t elfCodeSize;
	uint32_t elfDataSize;
	uint32_t lsUcodeVersion;
	uint8_t  gspFwHeapVfPartitionCount;
	uint8_t  flags;
	uint8_t  padding[2];
	uint32_t pmuReservedSize;
	uint64_t verified;
};
static_assert(sizeof(GspFwWprMeta) == 256, "GspFwWprMeta must be 256 bytes");

// `msgq_priv.h:49-65`
struct GspMsgqTxHeader {
	uint32_t version;
	uint32_t size;
	uint32_t msgSize;
	uint32_t msgCount;
	uint32_t writePtr;
	uint32_t flags;
	uint32_t rxHdrOff;
	uint32_t entryOff;
};

struct GspMsgqRxHeader {
	uint32_t readPtr;
};

// `g_rpc-message-header.h:41-52` (32 bytes before payload).
struct GspRpcHeaderV0300 {
	uint32_t headerVersion;
	uint32_t signature;
	uint32_t length;
	uint32_t function;
	uint32_t rpcResult;
	uint32_t rpcResultPrivate;
	uint32_t sequence;
	uint32_t cpuRmGfid;
};
static_assert(sizeof(GspRpcHeaderV0300) == 32, "rpc_message_header_v03_00 must be 32 bytes");

// `message_queue_priv.h:43-51` (48 bytes before rpc header; 8-byte aligned).
struct GspMsgQueueElement {
	uint8_t  authTagBuffer[16];
	uint8_t  aadBuffer[16];
	uint32_t checkSum;
	uint32_t seqNum;
	uint32_t elemCount;
	uint32_t padAlign;
	GspRpcHeaderV0300 rpc;
};
static_assert(sizeof(GspMsgQueueElement) == 80, "GspMsgQueueElement header must be 80 bytes");

// 3-level radix3 page-table layout used to pass `gsp_ga10x.bin` ELF to GSP FMC/Booter.
struct GspRadix3Plan {
	uint32_t elfPages;
	uint32_t lvl2Entries; // pointers to 4 KiB ELF pages
	uint32_t lvl1Entries; // pointers to lvl2 4 KiB pages
	uint32_t lvl0Entries; // pointers to lvl1 4 KiB pages
	uint32_t totalTablePages;
};

// Pure-memory message-queue codec matching `message_queue_cpu.c` checksum rules.
class GspRpcQueue {
public:
	bool init(uint8_t *ringBuf, uint32_t ringBytes, uint32_t entrySize);
	int enqueue(uint32_t function, const void *payload, uint32_t payloadBytes, uint32_t *seqOut = nullptr);
	int dequeue(uint32_t *functionOut, uint32_t *seqOut, uint8_t *payloadOut, uint32_t payloadCap, uint32_t *payloadLenOut);

	uint32_t writePtr() const { return tx_ ? tx_->writePtr : 0U; }
	uint32_t readPtr() const { return rx_ ? rx_->readPtr : 0U; }
	static uint32_t computeChecksum(const uint8_t *data, size_t lenBytes);

private:
	uint8_t *base_ = nullptr;
	GspMsgqTxHeader *tx_ = nullptr;
	GspMsgqRxHeader *rx_ = nullptr;
	uint8_t *entries_ = nullptr;
	uint32_t entrySize_ = 0U;
	uint32_t entryCount_ = 0U;
	uint32_t nextSeq_ = 0U;
};

class HalGspRm final : public NvidiaHal {
public:
	explicit HalGspRm(uint32_t chipId = NATIVE_NV_CHIP_GB10B_SM100);

	const char *name() const override { return "gb10b-gsprm"; }
	const NativeNvidiaCaps &caps() const override { return caps_; }
	bool isIoCoherent() const override { return true; }
	uint32_t pageTableLevels() const override { return 6U; } // Blackwell ver3 PT

	uint32_t barCount() const override { return 2U; }
	NvidiaBarRegion barRegion(uint32_t index) const override;
	NvidiaIrqInfo irqInfo() const override;

	size_t firmwareCount() const override;
	const NvidiaFirmwareSpec *firmwareList() const override;

	int powerAndReset(const NvidiaMmioOps &mmio) override;
	int readWprWindow(const NvidiaMmioOps &mmio, uint64_t *baseOut, uint64_t *sizeOut) override;
	int initFaultBuffer(const NvidiaMmioOps &mmio, uint64_t faultBufPhys, uint32_t sizeBytes) override;
	int initMemoryAndRings(const NvidiaMmioOps &mmio) override;
	int ringDoorbell(const NvidiaMmioOps &mmio, uint32_t runlistId, uint32_t token) override;
	uint64_t readGpuTimerNs(const NvidiaMmioOps &mmio) override;
	void acknowledgeFault(const NvidiaMmioOps &mmio, uint32_t newGetPtr) override;

	// Compute radix3 sizing for a GSP ELF image (`4 KiB` pages, 512 uint64_t entries/page).
	static GspRadix3Plan planRadix3(uint64_t elfSizeBytes);

	// Populate a 256-byte `GspFwWprMeta` descriptor aligned to 128 KiB WPR2 boundaries.
	static int buildWprMeta(
		GspFwWprMeta *out,
		uint64_t fbSize,
		uint64_t radix3Pa,
		uint64_t elfSize,
		uint64_t bootPa,
		uint64_t bootSize,
		uint64_t sigPa,
		uint64_t sigSize,
		uint64_t wprHeapSize);

	void setBarRegions(NvidiaBarRegion bar0, NvidiaBarRegion bar1);

private:
	NativeNvidiaCaps caps_{};
	NvidiaBarRegion bar0_{};
	NvidiaBarRegion bar1_{};
};

} // namespace unixnu::nv

#endif /* UNIXNU_HAL_GSP_RM_H */
