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
	caps_.sphSizeBytes    = 128U; // SPH v4 (32 dwords) for sm >= 73 (Mesa nak/sph.rs)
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
		recordStep("powerAndReset.args", NNV_ERR_INVALID_ARG, 0U);
		return NNV_ERR_INVALID_ARG;
	}

	if (hasBpmp_) {
		if (bpmp_.pgSetState) {
			int prc = bpmp_.pgSetState(bpmp_.ctx, GA10B_BPMP_PD_GPU, 1U);
			if (prc != 0) {
				recordStep("pg_on", prc, GA10B_BPMP_PD_GPU);
				return NNV_ERR_HW_FAULT;
			}
		}
		// Match `linux-nvgpu` `ga10b_tegra_unrailgate`: unrailgate PD 0x23, enable clocks
		// (`sysclk`, `gpc0clk`, `gpc1clk`), then release reset 0x13 without asserting it first.
		if (bpmp_.clkEnable) {
			const uint32_t clks[3] = {
				GA10B_BPMP_CLK_GPU_SYS,
				GA10B_BPMP_CLK_GPU_GPC0,
				GA10B_BPMP_CLK_GPU_GPC1,
			};
			const char *names[3] = {"clk_sys", "clk_gpc0", "clk_gpc1"};
			for (size_t i = 0U; i < 3U; ++i) {
				int prc = bpmp_.clkEnable(bpmp_.ctx, clks[i]);
				if (prc != 0) {
					recordStep(names[i], prc, clks[i]);
					return NNV_ERR_HW_FAULT;
				}
			}
		}
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, 20U);
		}
		// Note: Tegra234 production BPMP-FW rejects MRQ_RESET(0x13) with -BPMP_EACCES (-13);
		// PD 0x23 unrailgate + clocks already bring GA10B out of reset cleanly (MC_BOOT_0=0xb7b000a1).
	}

	// Read MC_BOOT_0; avoid clobbering reserved or perfmon bits in MC_ENABLE
	// (explicit unit resets go through setMcEnableMask with RMW + readback).
	mcBoot0_ = mmio.read32(mmio.ctx, 0U, GA10B_MC_BOOT_0);
	if (mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 10U);
	}
	recordStep("mc_boot0", NNV_OK, mcBoot0_);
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

int HalGa10b::enablePrivRing(
	const NvidiaMmioOps &mmio,
	uint32_t *startResultsOut,
	uint32_t *intrStatus0Out) {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	constexpr uint32_t kMaxRetries = 60U;
	constexpr uint32_t kPollDelayUs = 500U;

	mmio.write32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_CMD, 0x00000004U);
	uint32_t retry = 0U;
	while (mmio.read32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_CMD) != 0U && retry < kMaxRetries) {
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, kPollDelayUs);
		}
		++retry;
	}
	uint32_t startRes = mmio.read32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_START_RESULTS);
	uint32_t intr0 = mmio.read32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_INTR_STATUS0);
	priStartResults_ = startRes;
	priIntrStatus0_ = intr0;
	if (startResultsOut) *startResultsOut = startRes;
	if (intrStatus0Out) *intrStatus0Out = intr0;
	if (retry == kMaxRetries) {
		return NNV_ERR_TIMEOUT;
	}
	return ((startRes & 0x1U) != 0U) ? NNV_OK : NNV_ERR_HW_FAULT;
}

static int pollMcDeviceEnable(const NvidiaMmioOps &mmio, uint32_t want) {
	constexpr uint32_t kMaxPolls = 50U;
	constexpr uint32_t kPollUs = 10U;
	uint32_t got = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
	for (uint32_t i = 0U; i < kMaxPolls && got != want; ++i) {
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, kPollUs);
		}
		got = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
	}
	return (got == want) ? NNV_OK : NNV_ERR_TIMEOUT;
}

int HalGa10b::enableEngines(
	const NvidiaMmioOps &mmio,
	const Ga10bTopDevice *devs,
	size_t devCount,
	uint32_t *devEnReadbackOut) const {
	if (!mmio.read32 || !mmio.write32 || !devs) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t grMask = 0U;
	uint32_t lceMask = 0U;
	for (size_t i = 0U; i < devCount; ++i) {
		const Ga10bTopDevice &d = devs[i];
		if (!d.isEngine || d.resetId >= 32U) {
			continue;
		}
		if (d.typeEnum == GA10B_DEVTYPE_GRAPHICS) {
			grMask |= (1U << d.resetId);
		} else if (d.typeEnum == GA10B_DEVTYPE_LCE) {
			lceMask |= (1U << d.resetId);
		}
	}

	int rc = NNV_OK;
	// Match `nvgpu_gr_enable_hw` (`gr.c:637-657`) + `ga10b_gr_init_reset_gpcs` (`gr_init_ga10b_fusa.c:427-444`)
	// before ACR accesses FECS/GPCCS.
	if (grMask != 0U) {
		uint32_t cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
		uint32_t dis = cur & ~grMask;
		mmio.write32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U), dis);
		int drc = pollMcDeviceEnable(mmio, dis);
		if (drc != NNV_OK) {
			rc = drc;
		}

		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL, 0U);
		(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL);
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, 20U);
		}
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL, 1U);
		(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL);

		cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
		uint32_t en = cur | grMask;
		mmio.write32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U), en);
		int erc = pollMcDeviceEnable(mmio, en);
		if (erc != NNV_OK) {
			rc = erc;
		}
	}

	if (lceMask != 0U) {
		uint32_t cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
		uint32_t en = cur | lceMask;
		mmio.write32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U), en);
		int erc = pollMcDeviceEnable(mmio, en);
		if (erc != NNV_OK) {
			rc = erc;
		}
		// Extra CE PRI read per `ga10b_ce_request_idle` (`ce_ga10b_fusa.c:253-260`) exits RESET0.
		for (size_t i = 0U; i < devCount; ++i) {
			if (devs[i].typeEnum == GA10B_DEVTYPE_LCE) {
				(void)mmio.read32(mmio.ctx, 0U, GA10B_CE_INTR_STATUS(devs[i].instId));
			}
		}
	}

	if (devEnReadbackOut) {
		*devEnReadbackOut = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
	}
	return rc;
}

int HalGa10b::initMemoryAndRings(const NvidiaMmioOps &mmio) {
	if (!mmio.read32 || !mmio.write32) {
		recordStep("initMemoryAndRings.args", NNV_ERR_INVALID_ARG, 0U);
		return NNV_ERR_INVALID_ARG;
	}
	// Read active LTC count field bits [4:0] (`hw_fb_ga10b.h:281` `fb_mmu_num_active_ltcs_count_v`).
	activeLtcs_ = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_NUM_ACTIVE_LTCS) & 0x1FU;
	int prc = enablePrivRing(mmio, &priStartResults_, &priIntrStatus0_);
	if (prc != NNV_OK) {
		recordStep("priv_ring", prc, priStartResults_);
		return prc;
	}
	// Note: `configureFbAtomicMode` runs AFTER ACR boot per `nvgpu_init.c:989-995` (Bug 3268664).
	// Clear any pending bus interrupt status.
	mmio.write32(mmio.ctx, 0U, GA10B_BUS_INTR_0, 0xFFFFFFFFU);
	recordStep("initMemoryAndRings.ok", NNV_OK, activeLtcs_);
	return NNV_OK;
}

int HalGa10b::ringDoorbell(const NvidiaMmioOps &mmio, uint32_t runlistId, uint32_t token) {
	if (!mmio.write32 || runlistId > 0x7FU) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact GA10B path (`hal_ga10b.c:1359` -> `tu104_usermode_ring_doorbell`):
	// write `ctrl_doorbell_vector_f(chid) | ctrl_doorbell_runlist_id_f(runlistId)`
	// to `BAR0 + func_full_phys_offset(0x00b80000) + func_doorbell(0x00030090)`.
	uint32_t val = (token & 0xFFFU) | ((runlistId & 0x7FU) << 16U);
	mmio.write32(mmio.ctx, 0U, GA10B_FUNC_DOORBELL_BAR0, val);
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

static inline uint32_t alignUpU32(uint32_t v, uint32_t a) {
	return (v + (a - 1U)) & ~(a - 1U);
}

static inline uint32_t log2Pow2U32(uint32_t v) {
	uint32_t r = 0U;
	while ((v >>= 1U) != 0U) ++r;
	return r;
}

static inline uint32_t pbHdrInc(uint32_t subch, uint32_t mthd, uint32_t count) {
	return (1U << 29U) | ((count & 0x1FFFU) << 16U) | ((subch & 0x7U) << 13U) | ((mthd >> 2U) & 0x0FFFU);
}

int HalGa10b::parseTopDevices(
	const NvidiaMmioOps &mmio,
	Ga10bTopDevice *out,
	size_t maxCount,
	size_t *countOut) const {
	if (!mmio.read32 || !out || !countOut || maxCount == 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t cfg = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO_CFG);
	uint32_t ver = cfg & 0xFU;
	uint32_t numRows = (cfg >> 20U) & 0xFFFU;
	if (ver != 2U) {
		return NNV_ERR_HW_FAULT;
	}
	size_t count = 0U;
	uint32_t tok = 0U;
	while (tok < numRows && count < maxCount) {
		uint32_t rows[3] = {0U, 0U, 0U};
		while (tok < numRows) {
			rows[0] = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO2(tok++));
			if (rows[0] != 0U) break;
		}
		if (rows[0] == 0U) {
			break;
		}
		// Require chain bit on row 0 (`top_ga10b_fusa.c:49-56`).
		if (((rows[0] >> 31U) & 0x1U) == 0U || tok >= numRows) {
			break;
		}
		rows[1] = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO2(tok++));
		if (((rows[1] >> 31U) & 0x1U) != 0U && tok < numRows) {
			rows[2] = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO2(tok++));
		}
		Ga10bTopDevice d{};
		d.typeEnum  = (rows[0] >> 24U) & 0x7FU;
		d.instId    = (rows[0] >> 16U) & 0xFFU;
		d.faultId   = rows[0] & 0x7FFU;
		d.resetId   = rows[1] & 0xFFU;
		d.priBase   = ((rows[1] >> 8U) & 0xFFFFU) << 8U;
		d.isEngine  = ((rows[1] >> 30U) & 0x1U) != 0U;
		d.rlengId   = rows[2] & 0x3U;
		d.rlPriBase = ((rows[2] >> 10U) & 0xFFFFU) << 10U;
		if (d.isEngine && d.rlPriBase != 0U) {
			uint32_t dbCfg = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_DB_CONFIG);
			d.runlistId = (dbCfg >> 16U) & 0xFFFFU;
			uint32_t chCfg = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_CH_CONFIG);
			d.chramBar0Offset = ((chCfg >> 4U) & 0x0FFFFFFFU) << 4U;
			uint32_t st1 = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_ENGINE_STATUS1(d.rlengId));
			d.intrId = (st1 >> 16U) & 0x1FU;
		}
		out[count++] = d;
	}
	*countOut = count;
	return NNV_OK;
}

int HalGa10b::configureFbAtomicMode(const NvidiaMmioOps &mmio) const {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact `ga10b_fb_set_atomic_mode` (`fb_ga10b_fusa.c:26-68`).
	uint32_t mmuCtrl = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL);
	mmuCtrl &= ~((0x3U << 24U) | (1U << 27U));
	mmuCtrl |= (0x2U << 24U);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL, mmuCtrl);

	uint32_t fbhub = mmio.read32(mmio.ctx, 0U, GA10B_FB_FBHUB_NUM_ACTIVE_LTCS);
	fbhub |= (1U << 25U); // HUB_SYS_ATOMIC_MODE = USE_RMW
	mmio.write32(mmio.ctx, 0U, GA10B_FB_FBHUB_NUM_ACTIVE_LTCS, fbhub);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(0U), fbhub);

	uint32_t hshubCfg = mmio.read32(mmio.ctx, 0U, GA10B_FB_HSHUB_PRG_CONFIG(0U));
	uint32_t numHshubs = (hshubCfg >> 1U) & 0x3U;
	for (uint32_t i = 0U; i < numHshubs; ++i) {
		if (mmio.read32(mmio.ctx, 0U, GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(i)) != fbhub) {
			mmio.write32(mmio.ctx, 0U, GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(i), fbhub);
		}
	}
	return NNV_OK;
}

int HalGa10b::invalidateMmuTlb(const NvidiaMmioOps &mmio, uint64_t pdbPhys) const {
	if (!mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t pdbVal = (isIoCoherent() ? 0x2U : 0x2U) | // sys_mem aperture = 2
	                  ((static_cast<uint32_t>(pdbPhys >> 12U) & 0x0FFFFFFFU) << 4U);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_INVALIDATE_PDB, pdbVal);
	// ALL_VA (0x1) | ALL_PDB (0x2) | TRIGGER (1<<31).
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_INVALIDATE, 0x80000003U);
	return NNV_OK;
}

int HalGa10b::initCeAndRunlistHw(
	const NvidiaMmioOps &mmio,
	const Ga10bTopDevice *devs,
	size_t devCount) const {
	if (!mmio.read32 || !mmio.write32 || !devs) {
		return NNV_ERR_INVALID_ARG;
	}
	for (size_t i = 0U; i < devCount; ++i) {
		const Ga10bTopDevice &d = devs[i];
		if (d.typeEnum == GA10B_DEVTYPE_LCE) {
			// Enable CPU reporting (bit 31), disable GSP reporting (bit 30) (`ce_ga10b_fusa.c:82-125`).
			uint32_t ctrl = mmio.read32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_CTRL(d.instId));
			ctrl = (ctrl & ~(0x3U << 30U)) | (1U << 31U);
			mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_CTRL(d.instId), ctrl);

			uint32_t nctrl = mmio.read32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_NOTIFY_CTRL(d.instId));
			nctrl = (nctrl & ~(0x3U << 30U)) | (1U << 31U);
			mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_NOTIFY_CTRL(d.instId), nctrl);

			// Enable launcherr (bit 2) and nonblockpipe (bit 1).
			mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_EN(d.instId), 0x6U);
		}
		if (d.isEngine && d.rlPriBase != 0U) {
			// `ga10b_usermode_setup_hw`: mask_hw_init (0x7ff) | pending_enable (1<<31).
			uint32_t vcfg = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(0U));
			vcfg |= 0x800007FFU;
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(0U), vcfg);
			// Enable runlist scheduling (`0` = enabled), 100us USERD writeback (`fifo_ga10b_fusa.c:98-102`),
			// and tree 0 error/pbdma interrupts.
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_USERD_WRITEBACK, 0x00000064U);
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_SCHED_DISABLE, 0U);
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_INTR_0_EN_SET_TREE(0U), 0x00031007U);
		}
	}
	return NNV_OK;
}

int HalGa10b::enableChannel(
	const NvidiaMmioOps &mmio,
	uint32_t chramBar0Offset,
	uint32_t chid,
	bool enable) const {
	if (!mmio.write32 || chramBar0Offset == 0U || chid >= 2048U) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t cmd = enable ? GA10B_CHRAM_UPDATE_ENABLE : GA10B_CHRAM_UPDATE_DISABLE;
	mmio.write32(mmio.ctx, 0U, chramBar0Offset + GA10B_CHRAM_CHANNEL(chid), cmd);
	return NNV_OK;
}

int HalGa10b::buildLsfWprBlob(
	const Ga10bLsfBlobItem *items,
	size_t itemCount,
	uint8_t *outBuf,
	size_t outCapacity,
	uint32_t *outSize) {
	if (!items || itemCount == 0U || itemCount > 16U || !outBuf || !outSize) {
		return NNV_ERR_INVALID_ARG;
	}
	// Reserve 256B-aligned WPR header table (one terminator slot with falconId=0xffffffff).
	uint32_t hdrTableBytes = alignUpU32(
		static_cast<uint32_t>((itemCount + 1U) * sizeof(Ga10bLsfWprHeaderWrapper)), 256U);
	if (hdrTableBytes > outCapacity) {
		return NNV_ERR_NO_MEMORY;
	}
	memset(outBuf, 0, hdrTableBytes);

	uint32_t cursor = hdrTableBytes;
	for (size_t i = 0U; i < itemCount; ++i) {
		const Ga10bLsfBlobItem &it = items[i];
		if (!it.image || it.imageSize == 0U) {
			return NNV_ERR_INVALID_ARG;
		}
		cursor = alignUpU32(cursor, 256U);
		uint32_t lsbOff = cursor;
		// Reserve a 256B-aligned metadata block followed by 4 KiB-aligned image + optional PKC sig.
		uint32_t imgOff = alignUpU32(lsbOff + 256U, 4096U);
		uint32_t sigOff = alignUpU32(imgOff + it.imageSize, 256U);
		uint32_t nextCursor = alignUpU32(sigOff + it.sigSize, 256U);
		if (nextCursor < cursor || nextCursor > outCapacity) {
			return NNV_ERR_NO_MEMORY;
		}
		memset(outBuf + lsbOff, 0, nextCursor - lsbOff);

		Ga10bLsfWprHeaderWrapper w{};
		w.identifier         = GA10B_WPR_HDR_ID_LSF_WPR_HDR;
		w.version            = GA10B_LSF_WPR_HDR_VER_2;
		w.size               = static_cast<uint32_t>(sizeof(Ga10bLsfWprHeaderWrapper));
		w.hdr.falconId       = it.falconId;
		w.hdr.lsbOffset      = lsbOff;
		w.hdr.bootstrapOwner = GA10B_FALCON_ID_GSPLITE;
		w.hdr.lazyBootstrap  = it.lazyBootstrap;
		w.hdr.binVersion     = it.binVersion;
		w.hdr.status         = GA10B_LSF_IMAGE_STATUS_COPY;
		memcpy(outBuf + i * sizeof(Ga10bLsfWprHeaderWrapper), &w, sizeof(w));

		// Record minimal LSB V2 image/sig layout offsets at block start.
		uint32_t meta[4] = {imgOff, it.imageSize, sigOff, it.sigSize};
		memcpy(outBuf + lsbOff, meta, sizeof(meta));
		memcpy(outBuf + imgOff, it.image, it.imageSize);
		if (it.sig && it.sigSize > 0U) {
			memcpy(outBuf + sigOff, it.sig, it.sigSize);
		}
		cursor = nextCursor;
	}

	// Sentinel entry terminates the WPR header array.
	Ga10bLsfWprHeaderWrapper end{};
	end.identifier   = GA10B_WPR_HDR_ID_LSF_WPR_HDR;
	end.version      = GA10B_LSF_WPR_HDR_VER_2;
	end.size         = static_cast<uint32_t>(sizeof(Ga10bLsfWprHeaderWrapper));
	end.hdr.falconId = 0xFFFFFFFFU;
	memcpy(outBuf + itemCount * sizeof(Ga10bLsfWprHeaderWrapper), &end, sizeof(end));

	*outSize = cursor;
	return NNV_OK;
}

void HalGa10b::buildFlcn2AcrDesc(
	Ga10bFlcn2AcrDesc *out,
	uint64_t nonWprBlobPhys,
	uint32_t nonWprBlobSize,
	uint64_t lsPmuDescPhys) {
	memset(out, 0, sizeof(*out));
	// Exact `ga10b_acr_patch_wpr_info_to_ucode` (`acr_sw_ga10b.c:307-322`):
	// wpr_region_id=0 and zeroed region_props tell ACR HS to read WPR1 bounds from HW.
	out->wprRegionId          = 0U;
	out->wprOffset            = 0U;
	out->regions.noRegions    = 1U;
	out->nonWprUcodeBlobSize  = nonWprBlobSize;
	out->nonWprUcodeBlobStart = nonWprBlobPhys;
	out->lsPmuDesc            = lsPmuDescPhys;
	out->gpuMode              = 0U;
}

int HalGa10b::parseNetlistCtxswSegments(
	const uint8_t *netData,
	size_t netSize,
	Ga10bNetlistCtxswSegments *out) {
	if (!netData || !out || netSize < 8U) {
		return NNV_ERR_INVALID_ARG;
	}
	memset(out, 0, sizeof(*out));
	uint32_t numRegions = 0U;
	memcpy(&numRegions, netData + 4U, sizeof(numRegions));
	if (numRegions == 0U || numRegions > 256U || 8U + static_cast<size_t>(numRegions) * 12U > netSize) {
		return NNV_ERR_INVALID_ARG;
	}
	for (uint32_t i = 0U; i < numRegions; ++i) {
		uint32_t rec[3] = {0U, 0U, 0U}; // region_id, data_size, data_offset
		memcpy(rec, netData + 8U + static_cast<size_t>(i) * 12U, sizeof(rec));
		uint64_t end = static_cast<uint64_t>(rec[2]) + static_cast<uint64_t>(rec[1]);
		if (end > netSize) {
			return NNV_ERR_INVALID_ARG;
		}
		switch (rec[0]) {
		case 0U: out->fecsData  = netData + rec[2]; out->fecsDataSize  = rec[1]; break;
		case 1U: out->fecsCode  = netData + rec[2]; out->fecsCodeSize  = rec[1]; break;
		case 2U: out->gpccsData = netData + rec[2]; out->gpccsDataSize = rec[1]; break;
		case 3U: out->gpccsCode = netData + rec[2]; out->gpccsCodeSize = rec[1]; break;
		default: break;
		}
	}
	if (!out->fecsCode || !out->fecsData || !out->gpccsCode || !out->gpccsData ||
	    out->fecsCodeSize == 0U || out->fecsDataSize == 0U ||
	    out->gpccsCodeSize == 0U || out->gpccsDataSize == 0U) {
		return NNV_ERR_NOT_FOUND;
	}
	return NNV_OK;
}

int HalGa10b::buildNonSafetyLsfWprBlob(
	uint64_t wprBase,
	const Ga10bNonSafetyLsfItem *items,
	size_t itemCount,
	uint8_t *outBuf,
	size_t outCapacity,
	uint32_t *outSize) {
	if (!items || itemCount == 0U || itemCount > 16U || !outBuf || !outSize) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t cursor = static_cast<uint32_t>((itemCount + 1U) * sizeof(Ga10bLsfWprHeader));
	if (cursor > outCapacity) {
		return NNV_ERR_NO_MEMORY;
	}
	memset(outBuf, 0, cursor);

	for (size_t i = 0U; i < itemCount; ++i) {
		const Ga10bNonSafetyLsfItem &it = items[i];
		if (!it.blFw || it.blFwSize < sizeof(Ga10bCtxswBlDesc) ||
		    !it.code || it.codeSize == 0U || !it.data || it.dataSize == 0U ||
		    !it.sigFw || it.sigFwSize < GA10B_LSF_UCODE_DESC_WRAPPER_B) {
			return NNV_ERR_INVALID_ARG;
		}
		Ga10bCtxswBlDesc blDesc{};
		memcpy(&blDesc, it.blFw, sizeof(blDesc));
		uint32_t blRawBytes = it.blFwSize - static_cast<uint32_t>(sizeof(Ga10bCtxswBlDesc));
		if (blDesc.size == 0U || blDesc.size > blRawBytes) {
			return NNV_ERR_INVALID_ARG;
		}

		// Segment layout matches `nvgpu_gr_falcon_init_ctxsw_ucode_segments` + `acr_blob_construct.c`.
		uint32_t blCodeSize = alignUpU32(blDesc.size, 256U);
		uint32_t appCodeOff = blCodeSize;
		uint32_t appCodeSize = alignUpU32(it.codeSize, 256U);
		uint32_t appDataOff = appCodeOff + appCodeSize;
		uint32_t appDataSize = alignUpU32(it.dataSize, 256U);
		uint32_t ucodeImageSize = appDataOff + appDataSize;
		uint32_t blDataSize = alignUpU32(static_cast<uint32_t>(sizeof(Ga10bFlcnBlDmemDesc)), 256U);

		cursor = alignUpU32(cursor, 256U);
		uint32_t lsbOff = cursor;
		cursor += static_cast<uint32_t>(sizeof(Ga10bLsfLsbHeaderV1));
		cursor = alignUpU32(cursor, 4096U);
		uint32_t ucodeOff = cursor;
		cursor += ucodeImageSize;
		cursor = alignUpU32(cursor, 256U);
		uint32_t blDataOff = cursor;
		uint32_t nextCursor = cursor + blDataSize;
		if (nextCursor < lsbOff || nextCursor > outCapacity) {
			return NNV_ERR_NO_MEMORY;
		}
		memset(outBuf + lsbOff, 0, nextCursor - lsbOff);

		Ga10bLsfLsbHeaderV1 lsb{};
		memcpy(lsb.signature, it.sigFw, GA10B_LSF_UCODE_DESC_WRAPPER_B);
		// Override `lsf_ucode_desc_v2.falcon_id` (wrapper offset 8) per `acr_blob_construct.c:231,379`.
		memcpy(lsb.signature + 8U, &it.falconId, sizeof(it.falconId));
		uint32_t binVersion = 0U;
		memcpy(&binVersion, lsb.signature + 8U + 2168U, sizeof(binVersion)); // ls_ucode_version

		lsb.ucodeOff    = ucodeOff;
		lsb.ucodeSize   = blCodeSize + appCodeSize;
		lsb.dataSize    = appDataSize;
		lsb.blCodeSize  = blCodeSize;
		lsb.blImemOff   = blDesc.imemOffset;
		lsb.blDataOff   = blDataOff;
		lsb.blDataSize  = blDataSize;
		lsb.appCodeOff  = blCodeSize;
		lsb.appCodeSize = appCodeSize;
		lsb.appDataOff  = blCodeSize + appCodeSize;
		lsb.appDataSize = appDataSize;
		lsb.flags       = it.isPrivLoad ? GA10B_LSF_FLAG_FORCE_PRIV_LOAD : 0U;
		memcpy(outBuf + lsbOff, &lsb, sizeof(lsb));

		// Copy [boot, code, data] into WPR ucode region.
		memcpy(outBuf + ucodeOff, it.blFw + sizeof(Ga10bCtxswBlDesc), blDesc.size);
		memcpy(outBuf + ucodeOff + appCodeOff, it.code, it.codeSize);
		memcpy(outBuf + ucodeOff + appDataOff, it.data, it.dataSize);

		// Populate `flcn_bl_dmem_desc` (`acr_blob_construct_v2.c:330-344`).
		uint64_t addrBase = wprBase + static_cast<uint64_t>(ucodeOff);
		uint64_t addrCode = addrBase + static_cast<uint64_t>(appCodeOff);
		uint64_t addrData = addrBase + static_cast<uint64_t>(appDataOff);
		Ga10bFlcnBlDmemDesc bl{};
		bl.ctxDma         = 0U; // GK20A_PMU_DMAIDX_UCODE
		bl.codeDmaBaseLo  = static_cast<uint32_t>(addrCode);
		bl.codeDmaBaseHi  = static_cast<uint32_t>(addrCode >> 32U);
		bl.nonSecCodeOff  = 0U;
		bl.nonSecCodeSize = (it.falconId == GA10B_FALCON_ID_GPCCS) ? appCodeSize : it.codeSize;
		bl.codeEntryPoint = 0U;
		bl.dataDmaBaseLo  = static_cast<uint32_t>(addrData);
		bl.dataDmaBaseHi  = static_cast<uint32_t>(addrData >> 32U);
		bl.dataSize       = (it.falconId == GA10B_FALCON_ID_GPCCS) ? appDataSize : it.dataSize;
		bl.argc           = 1U;
		memcpy(outBuf + blDataOff, &bl, sizeof(bl));

		Ga10bLsfWprHeader wh{};
		wh.falconId       = it.falconId;
		wh.lsbOffset      = lsbOff;
		wh.bootstrapOwner = GA10B_FALCON_ID_GSPLITE;
		wh.lazyBootstrap  = it.lazyBootstrap ? 1U : 0U;
		wh.binVersion     = binVersion;
		wh.status         = GA10B_LSF_IMAGE_STATUS_COPY;
		memcpy(outBuf + i * sizeof(Ga10bLsfWprHeader), &wh, sizeof(wh));

		cursor = nextCursor;
	}

	Ga10bLsfWprHeader term{};
	term.falconId = 0xFFFFFFFFU;
	memcpy(outBuf + itemCount * sizeof(Ga10bLsfWprHeader), &term, sizeof(term));
	*outSize = cursor;
	return NNV_OK;
}

static void falconWriteImem(
	const NvidiaMmioOps &mmio,
	uint32_t base,
	const uint8_t *src,
	uint32_t size,
	bool secure) {
	uint32_t ctrl = (1U << 24U) | (secure ? (1U << 28U) : 0U); // aincw | secure
	mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_IMEMC(0U), ctrl);
	uint32_t words = (size + 3U) / 4U;
	for (uint32_t i = 0U; i < words; ++i) {
		if ((i & 63U) == 0U) {
			mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_IMEMT(0U), i / 64U);
		}
		uint32_t w = 0U;
		size_t off = static_cast<size_t>(i) * 4U;
		size_t rem = (off < size) ? (size - off) : 0U;
		if (rem > 4U) rem = 4U;
		if (rem > 0U) memcpy(&w, src + off, rem);
		mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_IMEMD(0U), w);
	}
}

static void falconWriteDmem(
	const NvidiaMmioOps &mmio,
	uint32_t base,
	uint32_t dstOff,
	const uint8_t *src,
	uint32_t size) {
	uint32_t ctrl = (dstOff & 0xFFFFFCU) | (1U << 24U); // offs/blk + aincw
	mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_DMEMC(0U), ctrl);
	uint32_t words = (size + 3U) / 4U;
	for (uint32_t i = 0U; i < words; ++i) {
		uint32_t w = 0U;
		size_t off = static_cast<size_t>(i) * 4U;
		size_t rem = (off < size) ? (size - off) : 0U;
		if (rem > 4U) rem = 4U;
		if (rem > 0U) memcpy(&w, src + off, rem);
		mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_DMEMD(0U), w);
	}
}

int HalGa10b::bootstrapGspRiscvAcr(
	const NvidiaMmioOps &mmio,
	const void *manifest,
	uint32_t manifestSize,
	const void *code,
	uint32_t codeSize,
	const void *data,
	uint32_t dataSize,
	uint64_t acrDescPhys,
	uint32_t timeoutMs,
	uint32_t *bromRetcodeOut,
	uint32_t *mailbox0Out,
	uint32_t *mailbox1Out) const {
	if (!mmio.read32 || !mmio.write32 || !manifest || !code || !data ||
	    manifestSize == 0U || codeSize == 0U || dataSize == 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	// 1. Reset GSP engine (`gsp_ga10b.c:33-42`).
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_ENGINE, 1U);
	if (mmio.delayUs) mmio.delayUs(mmio.ctx, 10U);
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_ENGINE, 0U);

	// 2. Wait for IMEM/DMEM scrubbing done (`hw_falcon_ga10b.h:103-104`).
	uint32_t scrubTries = 2000U;
	while (scrubTries-- > 0U) {
		uint32_t hwcfg2 = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_HWCFG2);
		if (((hwcfg2 >> 12U) & 0x1U) == 0U) break;
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 10U);
	}
	if (scrubTries == 0U) {
		return NNV_ERR_TIMEOUT;
	}

	uint32_t hwcfg = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_HWCFG);
	uint32_t dmemSize = ((hwcfg >> 9U) & 0x1FFU) << 8U;
	if (dmemSize < dataSize || dmemSize < manifestSize || dataSize > dmemSize - manifestSize) {
		return NNV_ERR_INVALID_ARG;
	}

	// 3. Write ACR sysmem descriptor physical address into MAILBOX_0/1 (`riscv.c:66-85`).
	// Note: do NOT write `PGSP_FBIF_TRANSCFG(0)` (`0x110600`); RISC-V BROM/ACR locks it down (`0xbadf5620`).
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX0,
	             static_cast<uint32_t>(acrDescPhys & 0xFFFFFFFFULL));
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX1,
	             static_cast<uint32_t>(acrDescPhys >> 32U));
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_BCR_CTRL, 0x11U);

	// 5. Load code -> IMEM@0 (secure), data -> DMEM@0, manifest -> DMEM@(dmemSize - manifestSize).
	falconWriteImem(mmio, GA10B_PGSP_FALCON_BASE, static_cast<const uint8_t *>(code), codeSize, true);
	falconWriteDmem(mmio, GA10B_PGSP_FALCON_BASE, 0U, static_cast<const uint8_t *>(data), dataSize);
	falconWriteDmem(mmio, GA10B_PGSP_FALCON_BASE, dmemSize - manifestSize,
	                static_cast<const uint8_t *>(manifest), manifestSize);

	// 6. Start RISC-V CPU (`falcon_ga10b_fusa.c:52-53`).
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_CPUCTL, 1U);

	// 7. Poll BROM return code (3=PASS, 2=FAIL) (`falcon_ga10b_fusa.c:103-113`).
	uint32_t maxPolls = (timeoutMs == 0U ? 1000U : timeoutMs) * 10U;
	uint32_t br = 0U;
	bool bromDone = false;
	for (uint32_t i = 0U; i < maxPolls; ++i) {
		br = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_BR_RETCODE);
		uint32_t res = br & 0x3U;
		if (res == 3U) {
			bromDone = true;
			break;
		}
		if (res == 2U) {
			if (bromRetcodeOut) *bromRetcodeOut = br;
			return NNV_ERR_HW_FAULT;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	if (bromRetcodeOut) *bromRetcodeOut = br;
	if (!bromDone) {
		return NNV_ERR_TIMEOUT;
	}

	// 8. Wait for RISC-V CPU halted (bit 4) and check MAILBOX_0 == 0 (`acr_bootstrap.c:209`).
	bool halted = false;
	for (uint32_t i = 0U; i < maxPolls; ++i) {
		uint32_t ctl = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_CPUCTL);
		if (((ctl >> 4U) & 0x1U) != 0U) {
			halted = true;
			break;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	if (!halted) {
		return NNV_ERR_TIMEOUT;
	}
	uint32_t mb0 = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX0);
	uint32_t mb1 = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX1);
	if (mailbox0Out) *mailbox0Out = mb0;
	if (mailbox1Out) *mailbox1Out = mb1;
	return (mb0 == 0U) ? NNV_OK : NNV_ERR_HW_FAULT;
}

void HalGa10b::setupGa10bRamfc(
	uint32_t *raminW,
	uint64_t gpfifoVa,
	uint32_t gpfifoEntries,
	uint32_t chid,
	uint32_t subctxId,
	uint32_t rlengId,
	uint32_t engIntrVector,
	bool privileged) {
	if (!raminW || gpfifoEntries < 4U) {
		return;
	}
	// Preserve RAMIN PDB words [128..129]; clear RAMFC [0..127] (512B).
	memset(raminW, 0, 512U);
	uint32_t limit2 = log2Pow2U32(gpfifoEntries) & 0x1FU;

	raminW[4U]   = 0x0000C76FU; // GPU_LIT_GPFIFO_CLASS (`pbdma_gp10b_fusa.c:30-34`, `hal_ga10b_litter.c:149`)
	raminW[12U]  = 0x00000102U; // retry_man_2 | retry_exp_2
	raminW[18U]  = static_cast<uint32_t>(gpfifoVa & 0xFFFFFFF8ULL); // ram_fc_gp_base_w
	raminW[19U]  = (static_cast<uint32_t>(gpfifoVa >> 32U) & 0xFFU) | (limit2 << 16U); // ram_fc_gp_base_hi_w
	raminW[33U]  = 0x20400000U; // first_true | type_inc (`pbdma_gv11b_fusa.c:265-272`)
	raminW[37U]  = 0x30000001U; // subdevice_id=1 | status_active | channel_dma_enable
	raminW[43U]  = (rlengId & 0x3U) | (1U << 16U) | (1U << 17U); // eng_ctx_valid | ce_ctx_valid
	raminW[62U]  = (engIntrVector & 0xFFFU) | (1U << 31U); // CPU enable, GSP disable
	raminW[63U]  = ((subctxId & 0x3FU) << 8U) | ((chid & 0xFFFU) << 16U); // set_channel_info
	raminW[131U] = 0xCAFECA11U; // ram_in_engine_fw_magic_value (`ramin_ga10b_fusa.c:54-58`)
	raminW[134U] = subctxId & 0x3FU; // ram_in_engine_wfi_veid_w

	uint32_t cfg = (1U << 12U); // userd_writeback_enable
	if (privileged) {
		cfg |= (1U << 8U); // auth_level_privileged
		raminW[57U] = (1U << 5U); // hce_priv_mode_yes
	}
	raminW[61U] = cfg;
}

int HalGa10b::buildCeCopyAndSem64Pushbuf(
	uint32_t *outWords,
	size_t maxWords,
	uint64_t srcVa,
	uint64_t dstVa,
	uint32_t lenBytes,
	uint64_t semVa,
	uint64_t semValue,
	uint32_t *wordsOut) {
	if (!outWords || !wordsOut || lenBytes == 0U || (semVa & 7ULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	// SET_OBJECT(2) + OFFSET_IN..LINE_COUNT(9) + LAUNCH_DMA(2) + 2x (SET_SEM_A(4) + LAUNCH_DMA(2)) = 25 dwords.
	constexpr size_t kNeeded = 25U;
	if (maxWords < kNeeded) {
		return NNV_ERR_NO_MEMORY;
	}
	size_t n = 0U;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_SET_OBJECT, 1U);
	outWords[n++] = 0xC7B5U;

	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_OFFSET_IN_UPPER, 8U);
	outWords[n++] = static_cast<uint32_t>(srcVa >> 32U);
	outWords[n++] = static_cast<uint32_t>(srcVa);
	outWords[n++] = static_cast<uint32_t>(dstVa >> 32U);
	outWords[n++] = static_cast<uint32_t>(dstVa);
	outWords[n++] = lenBytes;
	outWords[n++] = lenBytes;
	outWords[n++] = lenBytes;
	outWords[n++] = 1U;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_LAUNCH_DMA, 1U);
	outWords[n++] = GA10B_CE_XFER_NON_PIPELINED | GA10B_CE_SRC_PITCH | GA10B_CE_DST_PITCH | GA10B_CE_FLUSH_ENABLE;

	// High 32 bits then low 32 bits (matching `pushbuf-nvidia::ce::semaphore_release_64`).
	uint64_t hiAddr = semVa + 4ULL;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_SET_SEMAPHORE_A, 3U);
	outWords[n++] = static_cast<uint32_t>(hiAddr >> 32U);
	outWords[n++] = static_cast<uint32_t>(hiAddr);
	outWords[n++] = static_cast<uint32_t>(semValue >> 32U);
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_LAUNCH_DMA, 1U);
	outWords[n++] = GA10B_CE_XFER_NONE | GA10B_CE_FLUSH_ENABLE | GA10B_CE_SEM_RELEASE_ONE_WORD;

	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_SET_SEMAPHORE_A, 3U);
	outWords[n++] = static_cast<uint32_t>(semVa >> 32U);
	outWords[n++] = static_cast<uint32_t>(semVa);
	outWords[n++] = static_cast<uint32_t>(semValue);
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_LAUNCH_DMA, 1U);
	outWords[n++] = GA10B_CE_XFER_NONE | GA10B_CE_FLUSH_ENABLE | GA10B_CE_SEM_RELEASE_ONE_WORD;

	*wordsOut = static_cast<uint32_t>(n);
	return NNV_OK;
}

} // namespace unixnu::nv
