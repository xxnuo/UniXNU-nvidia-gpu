// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thor GB10B (10de:2b00) GSP-RM r595.113 HAL implementation.

#include "HalGspRm.h"

#include <string.h>

namespace unixnu::nv {

static constexpr uint64_t kWpr2Align = 128ULL * 1024ULL;
static constexpr uint64_t kPage4K    = 4096ULL;
static constexpr uint64_t kRadixEnts = kPage4K / sizeof(uint64_t); // 512

// Register offsets aligned with `hw_fb_ga10b.h` / `hw_timer_ga10b.h` / `hw_ctrl_ga10b.h`
// (WPR2, TIMER, and CTRL doorbell live at matching offsets across Ampere..Blackwell).
static constexpr uint32_t kGb10bWpr2AddrLo    = 0x001fa824U;
static constexpr uint32_t kGb10bWpr2AddrHi    = 0x001fa828U;
static constexpr uint32_t kGb10bTimerTime0    = 0x00009400U;
static constexpr uint32_t kGb10bTimerTime1    = 0x00009410U;
static constexpr uint32_t kGb10bCtrlDoorbell0 = 0x00b64000U;

static const NvidiaFirmwareSpec kGb10bFirmwareList[] = {
	{"nvidia/gb10b/gsp_ga10x.bin", 0U},
	{"nvidia/gb10b/gsp_tu10x.bin", 0U},
};

static uint64_t alignDown(uint64_t v, uint64_t a) {
	return v & ~(a - 1ULL);
}

static uint64_t alignUp(uint64_t v, uint64_t a) {
	return (v + a - 1ULL) & ~(a - 1ULL);
}

uint32_t GspRpcQueue::computeChecksum(const uint8_t *data, size_t lenBytes) {
	uint32_t sum = 0U;
	size_t i = 0U;
	while (i + 4U <= lenBytes) {
		uint32_t word = 0U;
		memcpy(&word, data + i, 4U);
		sum ^= word;
		i += 4U;
	}
	if (i < lenBytes) {
		uint32_t tail = 0U;
		memcpy(&tail, data + i, lenBytes - i);
		sum ^= tail;
	}
	return sum;
}

bool GspRpcQueue::init(uint8_t *ringBuf, uint32_t ringBytes, uint32_t entrySize) {
	if (!ringBuf || entrySize < sizeof(GspMsgQueueElement) || (entrySize & (entrySize - 1U)) != 0U) {
		return false;
	}
	constexpr uint32_t kRxOff    = 64U;
	constexpr uint32_t kEntryOff = 128U;
	if (ringBytes < kEntryOff + entrySize * 2U) {
		return false;
	}
	uint32_t count = (ringBytes - kEntryOff) / entrySize;
	memset(ringBuf, 0, ringBytes);

	base_       = ringBuf;
	tx_         = reinterpret_cast<GspMsgqTxHeader *>(base_);
	rx_         = reinterpret_cast<GspMsgqRxHeader *>(base_ + kRxOff);
	entries_    = base_ + kEntryOff;
	entrySize_  = entrySize;
	entryCount_ = count;
	nextSeq_    = 0U;

	tx_->version  = GSP_MSGQ_VERSION;
	tx_->size     = ringBytes;
	tx_->msgSize  = entrySize;
	tx_->msgCount = count;
	tx_->writePtr = 0U;
	tx_->flags    = GSP_MSGQ_FLAGS_SWAP_RX;
	tx_->rxHdrOff = kRxOff;
	tx_->entryOff = kEntryOff;
	rx_->readPtr  = 0U;
	return true;
}

int GspRpcQueue::enqueue(uint32_t function, const void *payload, uint32_t payloadBytes, uint32_t *seqOut) {
	if (!tx_ || !rx_ || !entries_) {
		return NNV_ERR_INVALID_ARG;
	}
	if (payloadBytes > 0U && !payload) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t totalBytes = static_cast<uint32_t>(sizeof(GspMsgQueueElement)) + payloadBytes;
	uint32_t elemCount = (totalBytes + entrySize_ - 1U) / entrySize_;
	if (elemCount >= entryCount_) {
		return NNV_ERR_NO_MEMORY;
	}
	uint32_t used = (tx_->writePtr + entryCount_ - rx_->readPtr) % entryCount_;
	uint32_t freeSlots = entryCount_ - 1U - used;
	if (elemCount > freeSlots) {
		return NNV_ERR_BUSY;
	}

	uint32_t wp = tx_->writePtr;
	uint32_t seq = nextSeq_++;

	GspMsgQueueElement hdr{};
	hdr.seqNum            = seq;
	hdr.elemCount         = elemCount;
	hdr.rpc.headerVersion = GSP_RPC_HEADER_VERSION_3_0;
	hdr.rpc.signature     = GSP_RPC_SIGNATURE_VALID;
	hdr.rpc.length        = static_cast<uint32_t>(sizeof(GspRpcHeaderV0300)) + payloadBytes;
	hdr.rpc.function      = function;
	hdr.rpc.sequence      = seq;

	// Compute XOR checksum over element header + payload (zeroed checkSum field).
	uint32_t csum = computeChecksum(reinterpret_cast<const uint8_t *>(&hdr), sizeof(hdr));
	if (payloadBytes > 0U) {
		csum ^= computeChecksum(static_cast<const uint8_t *>(payload), payloadBytes);
	}
	hdr.checkSum = csum;

	// Copy header and payload across circular ring slots.
	size_t bytesRemaining = totalBytes;
	size_t copied = 0U;
	for (uint32_t e = 0U; e < elemCount; ++e) {
		uint8_t *slot = entries_ + ((wp + e) % entryCount_) * entrySize_;
		memset(slot, 0, entrySize_);
		size_t chunk = (bytesRemaining < entrySize_) ? bytesRemaining : entrySize_;
		size_t offInSlot = 0U;
		while (offInSlot < chunk) {
			if (copied < sizeof(hdr)) {
				size_t take = sizeof(hdr) - copied;
				if (take > chunk - offInSlot) {
					take = chunk - offInSlot;
				}
				memcpy(slot + offInSlot, reinterpret_cast<const uint8_t *>(&hdr) + copied, take);
				copied += take;
				offInSlot += take;
			} else {
				size_t pOff = copied - sizeof(hdr);
				size_t take = chunk - offInSlot;
				memcpy(slot + offInSlot, static_cast<const uint8_t *>(payload) + pOff, take);
				copied += take;
				offInSlot += take;
			}
		}
		bytesRemaining -= chunk;
	}

	tx_->writePtr = (wp + elemCount) % entryCount_;
	if (seqOut) {
		*seqOut = seq;
	}
	return NNV_OK;
}

int GspRpcQueue::dequeue(
	uint32_t *functionOut,
	uint32_t *seqOut,
	uint8_t *payloadOut,
	uint32_t payloadCap,
	uint32_t *payloadLenOut) {
	if (!tx_ || !rx_ || !entries_) {
		return NNV_ERR_INVALID_ARG;
	}
	if (rx_->readPtr == tx_->writePtr) {
		return NNV_ERR_NOT_FOUND;
	}

	uint32_t rp = rx_->readPtr;
	GspMsgQueueElement hdr{};
	memcpy(&hdr, entries_ + rp * entrySize_, sizeof(hdr));
	if (hdr.rpc.signature != GSP_RPC_SIGNATURE_VALID || hdr.elemCount == 0U || hdr.elemCount >= entryCount_) {
		return NNV_ERR_HW_FAULT;
	}
	if (hdr.rpc.length < sizeof(GspRpcHeaderV0300)) {
		return NNV_ERR_HW_FAULT;
	}
	uint32_t payloadLen = hdr.rpc.length - static_cast<uint32_t>(sizeof(GspRpcHeaderV0300));
	if (payloadLen > 0U && !payloadOut) {
		return NNV_ERR_INVALID_ARG;
	}
	if (payloadLen > payloadCap) {
		return NNV_ERR_NO_MEMORY;
	}

	// Read back full payload and verify XOR checksum equals zero after including stored checkSum.
	uint32_t storedCsum = hdr.checkSum;
	hdr.checkSum = 0U;
	uint32_t csum = computeChecksum(reinterpret_cast<const uint8_t *>(&hdr), sizeof(hdr));

	size_t copied = 0U;
	for (uint32_t e = 0U; e < hdr.elemCount && copied < sizeof(hdr) + payloadLen; ++e) {
		const uint8_t *slot = entries_ + ((rp + e) % entryCount_) * entrySize_;
		size_t start = (e == 0U) ? sizeof(hdr) : 0U;
		size_t avail = entrySize_ - start;
		size_t need = (sizeof(hdr) + payloadLen) - (e == 0U ? sizeof(hdr) : copied);
		size_t take = (avail < need) ? avail : need;
		if (e == 0U) {
			copied = sizeof(hdr);
		}
		if (take > 0U && payloadOut) {
			memcpy(payloadOut + (copied - sizeof(hdr)), slot + start, take);
			copied += take;
		}
	}
	if (payloadLen > 0U && payloadOut) {
		csum ^= computeChecksum(payloadOut, payloadLen);
	}
	if (csum != storedCsum) {
		return NNV_ERR_HW_FAULT;
	}

	rx_->readPtr = (rp + hdr.elemCount) % entryCount_;
	if (functionOut) {
		*functionOut = hdr.rpc.function;
	}
	if (seqOut) {
		*seqOut = hdr.seqNum;
	}
	if (payloadLenOut) {
		*payloadLenOut = payloadLen;
	}
	return NNV_OK;
}

HalGspRm::HalGspRm(uint32_t chipId) {
	caps_.abiVersion      = NATIVE_NV_ABI_VERSION;
	caps_.chipId          = chipId;
	caps_.ioCoherent      = 1U;
	caps_.classGpfifo     = 0xCA6FU; // BLACKWELL_CHANNEL_GPFIFO_B
	caps_.classCopy       = 0xCAB5U; // BLACKWELL_DMA_COPY_B
	if (chipId == NATIVE_NV_CHIP_GB10B_SM120) {
		caps_.smVersion    = 120U;
		caps_.class3d      = 0xCE97U; // BLACKWELL_B
		caps_.classCompute = 0xCEC0U; // BLACKWELL_COMPUTE_B
	} else {
		caps_.smVersion    = 100U;
		caps_.class3d      = 0xCD97U; // BLACKWELL_A
		caps_.classCompute = 0xCDC0U; // BLACKWELL_COMPUTE_A
	}
	caps_.qmdSizeBytes    = 384U;
	caps_.sphSizeBytes    = 128U;
	caps_.numGpc          = 0U; // Queried dynamically via GSP-RM RPC after FMC boot
	caps_.numTpcPerGpc    = 0U;
	caps_.pageTableLevels = 6U;
	caps_.bigPageSize     = 65536U;
	caps_.vaRangeStart    = 0x0000000100000000ULL;
	caps_.vaRangeEnd      = 0x0000004000000000ULL;
}

NvidiaBarRegion HalGspRm::barRegion(uint32_t index) const {
	if (index == 0U) return bar0_;
	if (index == 1U) return bar1_;
	return {0ULL, 0ULL};
}

NvidiaIrqInfo HalGspRm::irqInfo() const {
	return {0U, 0U, 0U, 0U}; // PCIe MSI/MSI-X assigned dynamically
}

size_t HalGspRm::firmwareCount() const {
	return sizeof(kGb10bFirmwareList) / sizeof(kGb10bFirmwareList[0]);
}

const NvidiaFirmwareSpec *HalGspRm::firmwareList() const {
	return kGb10bFirmwareList;
}

void HalGspRm::setBarRegions(NvidiaBarRegion bar0, NvidiaBarRegion bar1) {
	bar0_ = bar0;
	bar1_ = bar1;
}

int HalGspRm::powerAndReset(const NvidiaMmioOps &mmio) {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	// On Blackwell GSP-RM, PCIe BAR0 must be live and firmware boot runs through
	// RISC-V FMC (`gsp_ga10x.bin` radix3 + WPR2 metadata). Return UNSUPPORTED if
	// BAR0 has not been assigned by the PCIe enumerator yet.
	if (bar0_.physBase == 0ULL) {
		return NNV_ERR_UNSUPPORTED;
	}
	return NNV_OK;
}

int HalGspRm::readWprWindow(const NvidiaMmioOps &mmio, uint64_t *baseOut, uint64_t *sizeOut) {
	if (!mmio.read32 || !baseOut || !sizeOut) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t loVal = (mmio.read32(mmio.ctx, 0U, kGb10bWpr2AddrLo) >> 4U) & 0x0FFFFFFFU;
	uint32_t hiVal = (mmio.read32(mmio.ctx, 0U, kGb10bWpr2AddrHi) >> 4U) & 0x0FFFFFFFU;
	uint64_t start = static_cast<uint64_t>(loVal) << 12U;
	uint64_t end   = static_cast<uint64_t>(hiVal) << 12U;
	if (end < start) {
		return NNV_ERR_HW_FAULT;
	}
	*baseOut = start;
	*sizeOut = end - start;
	return NNV_OK;
}

int HalGspRm::initFaultBuffer(const NvidiaMmioOps &, uint64_t, uint32_t) {
	// Managed by GSP-RM firmware once FMC completes boot.
	return NNV_OK;
}

int HalGspRm::initMemoryAndRings(const NvidiaMmioOps &) {
	// Ring & channel allocations are requested via `GspRpcQueue` RM calls.
	return NNV_OK;
}

int HalGspRm::ringDoorbell(const NvidiaMmioOps &mmio, uint32_t runlistId, uint32_t token) {
	if (!mmio.write32 || runlistId > 0x7FU) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t val = (token & 0xFFFFU) | ((runlistId & 0x7FU) << 16U);
	mmio.write32(mmio.ctx, 0U, kGb10bCtrlDoorbell0, val);
	return NNV_OK;
}

uint64_t HalGspRm::readGpuTimerNs(const NvidiaMmioOps &mmio) {
	if (!mmio.read32) {
		return 0ULL;
	}
	uint32_t hi1, lo, hi2;
	do {
		hi1 = mmio.read32(mmio.ctx, 0U, kGb10bTimerTime1);
		lo  = mmio.read32(mmio.ctx, 0U, kGb10bTimerTime0);
		hi2 = mmio.read32(mmio.ctx, 0U, kGb10bTimerTime1);
	} while (hi1 != hi2);
	return (static_cast<uint64_t>(hi1) << 32U) | lo;
}

void HalGspRm::acknowledgeFault(const NvidiaMmioOps &, uint32_t) {}

GspRadix3Plan HalGspRm::planRadix3(uint64_t elfSizeBytes) {
	GspRadix3Plan p{};
	if (elfSizeBytes == 0ULL) {
		return p;
	}
	uint64_t pages = (elfSizeBytes + kPage4K - 1ULL) / kPage4K;
	uint64_t lvl2Pages = (pages + kRadixEnts - 1ULL) / kRadixEnts;
	uint64_t lvl1Pages = (lvl2Pages + kRadixEnts - 1ULL) / kRadixEnts;
	p.elfPages        = static_cast<uint32_t>(pages);
	p.lvl2Entries     = static_cast<uint32_t>(pages);
	p.lvl1Entries     = static_cast<uint32_t>(lvl2Pages);
	p.lvl0Entries     = static_cast<uint32_t>(lvl1Pages);
	p.totalTablePages = static_cast<uint32_t>(1ULL + lvl1Pages + lvl2Pages);
	return p;
}

int HalGspRm::buildWprMeta(
	GspFwWprMeta *out,
	uint64_t fbSize,
	uint64_t radix3Pa,
	uint64_t elfSize,
	uint64_t bootPa,
	uint64_t bootSize,
	uint64_t sigPa,
	uint64_t sigSize,
	uint64_t wprHeapSize) {
	if (!out || fbSize < (16ULL << 20U) || elfSize == 0ULL || bootSize == 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	memset(out, 0, sizeof(*out));
	out->magic                    = GSP_FW_WPR_META_MAGIC;
	out->revision                 = GSP_FW_WPR_META_REVISION;
	out->sysmemAddrOfRadix3Elf    = radix3Pa;
	out->sizeOfRadix3Elf          = elfSize;
	out->sysmemAddrOfBootloader   = bootPa;
	out->sizeOfBootloader         = bootSize;
	out->sysmemAddrOfSignature    = sigPa;
	out->sizeOfSignature          = sigSize;
	out->fbSize                   = fbSize;

	// Layout top-down from end of FB (`gsp_fw_wpr_meta.h:38-58`).
	uint64_t vgaSize   = 0x100000ULL;
	uint64_t frtsSize  = 0x100000ULL;
	uint64_t bootAlign = alignUp(bootSize, kPage4K);
	uint64_t elfAlign  = alignUp(elfSize, kPage4K);
	uint64_t heapAlign = alignUp(wprHeapSize, kWpr2Align);
	uint64_t nonWprSz  = 0x100000ULL;

	uint64_t cursor = alignDown(fbSize, 1ULL << 20U);
	out->vgaWorkspaceSize   = vgaSize;
	out->vgaWorkspaceOffset = cursor - vgaSize;
	cursor = alignDown(out->vgaWorkspaceOffset, kWpr2Align);

	out->gspFwWprEnd   = cursor;
	out->frtsSize      = frtsSize;
	out->frtsOffset    = cursor - frtsSize;
	cursor = out->frtsOffset;

	out->bootBinOffset = cursor - bootAlign;
	cursor = out->bootBinOffset;

	out->gspFwOffset   = alignDown(cursor - elfAlign, kPage4K);
	cursor = out->gspFwOffset;

	out->gspFwHeapSize   = heapAlign;
	out->gspFwHeapOffset = alignDown(cursor - heapAlign, kWpr2Align);
	cursor = out->gspFwHeapOffset;

	out->gspFwWprStart = alignDown(cursor - kPage4K, kWpr2Align);
	if (out->gspFwWprStart < nonWprSz) {
		return NNV_ERR_NO_MEMORY;
	}
	out->nonWprHeapSize   = nonWprSz;
	out->nonWprHeapOffset = out->gspFwWprStart - nonWprSz;
	out->gspFwRsvdStart   = out->nonWprHeapOffset;
	out->gspFwHeapVfPartitionCount = 0U;
	return NNV_OK;
}

} // namespace unixnu::nv
