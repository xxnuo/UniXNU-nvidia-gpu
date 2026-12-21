// SPDX-License-Identifier: BSD-2-Clause-Patent
// Orin GA10B (0x17b, SM87) bare-metal HAL implementation.

#include "HalGa10b.h"

#include <string.h>

namespace unixnu::nv {

// Exact 17 prod/encrypted firmware blobs inventoried in `UniXNU-orin/proprietary-files.txt`
// from `/lib/firmware/nvidia/ga10b/`.
static const NvidiaFirmwareSpec kGa10bFirmwareList[] = {
	{"nvidia/ga10b/acr-gsp.data.encrypt.bin.prod",                  9472U},
	{"nvidia/ga10b/acr-gsp.manifest.encrypt.bin.out.bin.prod",      2048U},
	{"nvidia/ga10b/acr-gsp.text.encrypt.bin.prod",                 28672U},
	{"nvidia/ga10b/fecs_encrypt_prod.bin",                           272U},
	{"nvidia/ga10b/fecs_pkc_sig_encrypt.bin",                       2248U},
	{"nvidia/ga10b/gpccs_encrypt_prod.bin",                          272U},
	{"nvidia/ga10b/gpccs_pkc_sig_encrypt.bin",                      2248U},
	{"nvidia/ga10b/gpmu_ucode_next_prod_desc.bin",                    92U},
	{"nvidia/ga10b/gpmu_ucode_next_prod_image.bin",               172032U},
	{"nvidia/ga10b/NETA_img_prod_encrypted.bin",                  142960U},
	{"nvidia/ga10b/NETB_img_prod_encrypted.bin",                  142960U},
	{"nvidia/ga10b/NETC_img_prod_encrypted.bin",                  134000U},
	{"nvidia/ga10b/NETD_img_prod_encrypted.bin",                  142960U},
	{"nvidia/ga10b/pmu_pkc_prod_sig.bin",                           2248U},
	{"nvidia/ga10b/safety-scheduler.data.encrypt.bin.prod",         3072U},
	{"nvidia/ga10b/safety-scheduler.manifest.encrypt.bin.out.bin.prod", 2048U},
	{"nvidia/ga10b/safety-scheduler.text.encrypt.bin.prod",        13824U},
};

HalGa10b::HalGa10b(const Ga10bBpmpOps *bpmp) {
	caps_.abiVersion      = NATIVE_NV_ABI_VERSION;
	caps_.chipId          = NATIVE_NV_CHIP_GA10B;
	caps_.smVersion       = 87U;
	caps_.ioCoherent      = 1U;
	caps_.classGpfifo     = 0xC76FU; // AMPERE_CHANNEL_GPFIFO_B (verified live)
	caps_.class3d         = 0xC797U; // AMPERE_B (verified live)
	caps_.classCompute    = 0xC7C0U; // AMPERE_COMPUTE_B (verified live)
	caps_.classCopy       = 0xC7B5U; // AMPERE_DMA_COPY_B (verified live)
	caps_.qmdSizeBytes    = 256U;
	caps_.sphSizeBytes    = 80U;
	caps_.numGpc          = 2U;      // Verified live via GET_CHARACTERISTICS
	caps_.numTpcPerGpc    = 4U;      // 8 TPCs / 16 SMs
	caps_.pageTableLevels = 5U;
	caps_.bigPageSize     = 65536U;
	caps_.vaRangeStart    = 0x0000000100000000ULL;
	caps_.vaRangeEnd      = 0x0000002000000000ULL;

	if (bpmp != nullptr) {
		bpmp_ = *bpmp;
		hasBpmp_ = true;
	}
}

NvidiaBarRegion HalGa10b::barRegion(uint32_t index) const {
	switch (index) {
	case 0: return {GA10B_BAR0_PHYS, GA10B_BAR0_SIZE};
	case 1: return {GA10B_BAR1_PHYS, GA10B_BAR1_SIZE};
	case 2: return {GA10B_CTRL_PHYS, GA10B_CTRL_SIZE};
	default: return {0ULL, 0ULL};
	}
}

NvidiaIrqInfo HalGa10b::irqInfo() const {
	return {GA10B_IRQ_STALL0, GA10B_IRQ_STALL1, GA10B_IRQ_STALL2, GA10B_IRQ_NONSTALL};
}

size_t HalGa10b::firmwareCount() const {
	return sizeof(kGa10bFirmwareList) / sizeof(kGa10bFirmwareList[0]);
}

const NvidiaFirmwareSpec *HalGa10b::firmwareList() const {
	return kGa10bFirmwareList;
}

int HalGa10b::powerAndReset(const NvidiaMmioOps &mmio) {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}

	if (hasBpmp_) {
		if (bpmp_.pgSetState) {
			if (bpmp_.pgSetState(bpmp_.ctx, GA10B_BPMP_PD_GPU, 1U) != 0) {
				return NNV_ERR_HW_FAULT;
			}
		}
		if (bpmp_.resetAssert && bpmp_.resetAssert(bpmp_.ctx, GA10B_BPMP_RESET_GPU) != 0) {
			return NNV_ERR_HW_FAULT;
		}
		if (bpmp_.clkEnable) {
			if (bpmp_.clkEnable(bpmp_.ctx, GA10B_BPMP_CLK_GPU_SYS) != 0 ||
			    bpmp_.clkEnable(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0) != 0 ||
			    bpmp_.clkEnable(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC1) != 0) {
				return NNV_ERR_HW_FAULT;
			}
		}
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, 20U);
		}
		if (bpmp_.resetDeassert && bpmp_.resetDeassert(bpmp_.ctx, GA10B_BPMP_RESET_GPU) != 0) {
			return NNV_ERR_HW_FAULT;
		}
	}

	// Read MC_BOOT_0; avoid clobbering reserved or perfmon bits in MC_ENABLE
	// (explicit unit resets go through setMcEnableMask with RMW + readback).
	mcBoot0_ = mmio.read32(mmio.ctx, 0U, GA10B_MC_BOOT_0);
	if (mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 10U);
	}
	return NNV_OK;
}

int HalGa10b::setMcEnableMask(const NvidiaMmioOps &mmio, uint32_t unitMask, bool enable) {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	constexpr uint32_t kMcPerfmonBit = (1U << 28U);
	if ((unitMask & kMcPerfmonBit) != 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	if (enable && mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 20U);
	}
	uint32_t cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_ENABLE);
	uint32_t want = enable ? (cur | unitMask) : (cur & ~unitMask);
	mmio.write32(mmio.ctx, 0U, GA10B_MC_ENABLE, want);
	uint32_t got = mmio.read32(mmio.ctx, 0U, GA10B_MC_ENABLE);
	if (mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 20U);
	}
	return (got == want) ? NNV_OK : NNV_ERR_HW_FAULT;
}

int HalGa10b::readWprWindow(const NvidiaMmioOps &mmio, uint64_t *baseOut, uint64_t *sizeOut) {
	if (!mmio.read32 || !baseOut || !sizeOut) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact decoding from `fb_ga10b_fusa.c:163-183` (val bits [31:4] shifted left 12).
	uint32_t loVal = (mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_WPR1_ADDR_LO) >> 4U) & 0x0FFFFFFFU;
	uint32_t hiVal = (mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_WPR1_ADDR_HI) >> 4U) & 0x0FFFFFFFU;
	uint64_t start = static_cast<uint64_t>(loVal) << 12U;
	uint64_t end   = static_cast<uint64_t>(hiVal) << 12U;
	if (end < start) {
		return NNV_ERR_HW_FAULT;
	}
	*baseOut = start;
	*sizeOut = end - start;
	return NNV_OK;
}

int HalGa10b::initFaultBuffer(const NvidiaMmioOps &mmio, uint64_t faultBufPhys, uint32_t sizeBytes) {
	if (!mmio.write32 || (faultBufPhys & 0xFFFULL) != 0ULL || sizeBytes < 4096U || (sizeBytes % 32U) != 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	// Program non-replayable fault buffer index 0 (`hw_fb_ga10b.h:189-213`).
	uint32_t lo = static_cast<uint32_t>((faultBufPhys >> 12U) & 0xFFFFFU) << 12U;
	uint32_t hi = static_cast<uint32_t>(faultBufPhys >> 32U);
	uint32_t entries = sizeBytes / 32U;

	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_LO(0U), lo);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_HI(0U), hi);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_GET(0U), 0U);
	// Enable fault buffer (bit 31) and overflow interrupt (bit 29).
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_SIZE(0U),
	             (entries & 0xFFFFFU) | (1U << 29U) | (1U << 31U));
	return NNV_OK;
}

int HalGa10b::initMemoryAndRings(const NvidiaMmioOps &mmio) {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	// Read active LTCs and enumerate+start PRI ring (`hw_pri_ringmaster_ga10b.h:49`).
	activeLtcs_ = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_NUM_ACTIVE_LTCS);
	mmio.write32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_CMD, 0x00000004U);
	if (mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 10U);
	}
	// Configure MMU atomic capability mode = RMW (bits [25:24] = 2) and sys_ncoh = L2 (bit 27 = 0).
	uint32_t mmuCtrl = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL);
	mmuCtrl &= ~((0x3U << 24U) | (1U << 27U));
	mmuCtrl |= (0x2U << 24U);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL, mmuCtrl);

	// Clear any pending bus interrupt status.
	mmio.write32(mmio.ctx, 0U, GA10B_BUS_INTR_0, 0xFFFFFFFFU);
	return NNV_OK;
}

int HalGa10b::ringDoorbell(const NvidiaMmioOps &mmio, uint32_t runlistId, uint32_t token) {
	if (!mmio.write32 || runlistId > 0x7FU) {
		return NNV_ERR_INVALID_ARG;
	}
	// `ctrl_doorbell_r(0)` = 0x00b64000, vector in [11:0], runlist_id in [22:16] (`hw_ctrl_ga10b.h:46-47`).
	uint32_t val = (token & 0xFFFU) | ((runlistId & 0x7FU) << 16U);
	mmio.write32(mmio.ctx, 0U, GA10B_CTRL_DOORBELL(0U), val);
	return NNV_OK;
}

uint64_t HalGa10b::readGpuTimerNs(const NvidiaMmioOps &mmio) {
	if (!mmio.read32) {
		return 0ULL;
	}
	// Safe high-low-high read against 32-bit rollover (`hw_timer_ga10b.h`).
	uint32_t hi1, lo, hi2;
	do {
		hi1 = mmio.read32(mmio.ctx, 0U, GA10B_TIMER_TIME_1);
		lo  = mmio.read32(mmio.ctx, 0U, GA10B_TIMER_TIME_0);
		hi2 = mmio.read32(mmio.ctx, 0U, GA10B_TIMER_TIME_1);
	} while (hi1 != hi2);
	return (static_cast<uint64_t>(hi1) << 32U) | lo;
}

void HalGa10b::acknowledgeFault(const NvidiaMmioOps &mmio, uint32_t newGetPtr) {
	if (!mmio.write32) {
		return;
	}
	// Write updated GET pointer and clear overflow/corrupted bits (31/30).
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_GET(0U),
	             (newGetPtr & 0xFFFFFU) | (1U << 30U) | (1U << 31U));
}

void HalGa10b::buildAcrDesc(
	Ga10bRmRiscvAcrDescWrapper *out,
	uint64_t nonWprBlobPhys,
	uint32_t nonWprBlobSize,
	uint32_t regionId) {
	memset(out, 0, sizeof(*out));
	out->genericHdr.identifier = GA10B_WPR_HDR_ID_ACR_DESC;
	out->genericHdr.version    = GA10B_ACR_DESC_HDR_VER_1;
	out->genericHdr.size       = static_cast<uint32_t>(sizeof(*out));
	out->riscvAcrDescV1.regionDesc[0].regionId        = regionId;
	out->riscvAcrDescV1.regionDesc[0].nonWprBlobStart = nonWprBlobPhys;
	out->riscvAcrDescV1.regionDesc[0].nonWprBlobSize  = nonWprBlobSize;
}

int HalGa10b::submitRunlist(
	const NvidiaMmioOps &mmio,
	uint32_t runlistPriBase,
	uint64_t runlistPhys,
	uint32_t numEntries) {
	if (!mmio.write32 || (runlistPhys & 0x3FFULL) != 0ULL || numEntries == 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact `hw_runlist_ga10b.h:122-129` + `runlist_fifo_ga10b_fusa.c:39-52`:
	// align shift = 10, target bits [1:0] = sys_mem_coherent(2) / noncoherent(3), hi[7:0].
	uint32_t target = isIoCoherent() ? 0x2U : 0x3U;
	uint32_t lo = ((static_cast<uint32_t>(runlistPhys >> 10U) & 0x3FFFFFU) << 10U) | target;
	uint32_t hi = static_cast<uint32_t>(runlistPhys >> 32U) & 0xFFU;
	mmio.write32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT_BASE_LO, lo);
	mmio.write32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT_BASE_HI, hi);
	// Submit count in [15:0] (HW runlist submission).
	mmio.write32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT, numEntries & 0xFFFFU);
	return NNV_OK;
}

} // namespace unixnu::nv
