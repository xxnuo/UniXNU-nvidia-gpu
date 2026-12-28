#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and execute ASan+UBSan (-Werror) host tests for UniXNU-nvidia-gpu."""

import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TMP = ROOT / ".tmp"
TMP.mkdir(parents=True, exist_ok=True)

TEST_CPP = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
#include <zlib.h>

#include "NativeNvidiaABI.h"
#include "HalGa10b.h"
#include "HalGspRm.h"
#include "NvidiaAccelerator.h"
#include "NvidiaGpuAddon.h"

using namespace unixnu::nv;

struct MockPage {
    void *ptr = nullptr;
    size_t size = 0;
};

struct MockMem {
    uint64_t nextPhys = 0x0000000100000000ULL;
    std::map<uint64_t, MockPage> pages;

    static bool allocPage(void *ctx, uint64_t *physOut, void **cpuOut) {
        return allocBo(ctx, 4096, 4096, physOut, cpuOut);
    }
    static void freePage(void *ctx, uint64_t phys, void *cpu) {
        freeBo(ctx, phys, cpu, 4096);
    }
    static bool allocBo(void *ctx, size_t bytes, size_t align, uint64_t *physOut, void **cpuOut) {
        auto *m = static_cast<MockMem *>(ctx);
        size_t a = align < 4096 ? 4096 : align;
        size_t sz = (bytes + a - 1) & ~(a - 1);
        void *p = nullptr;
        if (posix_memalign(&p, a, sz) != 0) return false;
        std::memset(p, 0, sz);
        uint64_t phys = (m->nextPhys + a - 1) & ~(static_cast<uint64_t>(a) - 1);
        m->nextPhys = phys + sz;
        m->pages[phys] = {p, sz};
        *physOut = phys;
        *cpuOut = p;
        return true;
    }
    static void freeBo(void *ctx, uint64_t phys, void *cpu, size_t) {
        auto *m = static_cast<MockMem *>(ctx);
        auto it = m->pages.find(phys);
        assert(it != m->pages.end() && it->second.ptr == cpu);
        std::free(cpu);
        m->pages.erase(it);
    }
};

struct MockMmio {
    std::map<uint32_t, uint32_t> regs;
    uint32_t lastDoorbell = 0;
    uint32_t doorbellCount = 0;
    uint32_t lastPriCmd = 0;
    uint32_t gpccsRstWrites = 0;
    uint64_t timer = 0x0000000100001234ULL;
    int bpmpCalls = 0;
    std::vector<uint32_t> enabledClks;
    std::vector<std::pair<uint32_t, int64_t>> setRates;
    uint32_t mmuCtrlReads = 0;
    uint32_t mmuCtrlReadBeforeInv = 0;
    uint32_t mmuCtrlReadAfterInv = 0;
    uint32_t invWrites = 0;
    uint32_t runlistSubmitInfoReads = 0;
    std::vector<uint64_t> submittedRunlistAddrs;
    uint32_t mmuSpaceDelay = 0;
    uint32_t mmuEmptyDelay = 0;
    uint32_t rlPendingDelay = 0;

    static uint32_t rd(void *ctx, uint32_t, uint32_t off) {
        auto *m = static_cast<MockMmio *>(ctx);
        if (off == GA10B_TIMER_TIME_0) return static_cast<uint32_t>(m->timer);
        if (off == GA10B_TIMER_TIME_1) return static_cast<uint32_t>(m->timer >> 32);
        if (off == GA10B_PRI_RINGMASTER_CMD) return 0U;
        if (off == GA10B_PRI_RINGMASTER_START_RESULTS) return 1U;
        if (off == GA10B_FLUSH_FB_FLUSH || off == GA10B_FLUSH_L2_FLUSH_DIRTY ||
            off == GA10B_FLUSH_L2_SYSTEM_INVALIDATE) return 0U;
        if (off == GA10B_FB_MMU_CBC_MAX) {
            auto it = m->regs.find(off);
            return it == m->regs.end() ? 0U : it->second;
        }
        if (off == GA10B_LTC_CBC_PARAM2) return (4U << 28U);
        if (off >= GA10B_LTC0_LTS0_CBC_CTRL1 && off < GA10B_LTC0_LTS0_CBC_CTRL1 + 0x4000U) return 0U;
        if (off == GA10B_FB_MMU_CTRL) {
            m->mmuCtrlReads++;
            if (m->invWrites == 0) {
                m->mmuCtrlReadBeforeInv++;
                if (m->mmuSpaceDelay > 0) { m->mmuSpaceDelay--; return 0x00008000U; } // space=0, empty=1
                return 0x00018000U; // pri_fifo_space=1, pri_fifo_empty=1
            } else {
                m->mmuCtrlReadAfterInv++;
                if (m->mmuEmptyDelay > 0) { m->mmuEmptyDelay--; return 0x00010000U; } // space=1, empty=0
                return 0x00018000U;
            }
        }
        if ((off & 0xFFFFU) == GA10B_RUNLIST_SUBMIT_INFO) {
            m->runlistSubmitInfoReads++;
            if (m->rlPendingDelay > 0) { m->rlPendingDelay--; return GA10B_RUNLIST_SUBMIT_INFO_PENDING; }
            return 0U;
        }
        auto it = m->regs.find(off);
        return it == m->regs.end() ? 0U : it->second;
    }
    static void wr(void *ctx, uint32_t, uint32_t off, uint32_t val) {
        auto *m = static_cast<MockMmio *>(ctx);
        if (off == GA10B_FB_MMU_CBC_BASE) {
            m->regs[off] = val;
            m->regs[GA10B_FB_MMU_CBC_MAX] |= GA10B_FB_MMU_CBC_MAX_SAFE;
            return;
        }
        if ((off & 0xFFFF0000U) == 0x00C20000U) {
            if (val == GA10B_CHRAM_UPDATE_ENABLE) {
                m->regs[off] = 0x00000002U;
            } else if (val == GA10B_CHRAM_UPDATE_DISABLE) {
                m->regs[off] &= ~0x00000002U;
            } else if (val == GA10B_CHRAM_UPDATE_CLEAR) {
                m->regs[off] = 0U;
            } else {
                m->regs[off] = val;
            }
            return;
        }
        if ((off & 0xFFFFU) == GA10B_RUNLIST_PREEMPT) {
            m->regs[off] = val & ~GA10B_RUNLIST_PREEMPT_PENDING_MASK;
            uint32_t rlBase = off & ~0xFFFFU;
            uint32_t chBase = (rlBase == 0x00C00000U) ? 0x00C20000U : 0x00C22000U;
            if ((val & GA10B_RUNLIST_PREEMPT_TYPE_TSG) != 0U) {
                uint32_t chid = val & 0xFFFU;
                m->regs[chBase + GA10B_CHRAM_CHANNEL(chid)] &= ~GA10B_CHRAM_ACTIVE_MASK;
            } else {
                for (uint32_t c = 0U; c < 64U; ++c) {
                    m->regs[chBase + GA10B_CHRAM_CHANNEL(c)] &= ~GA10B_CHRAM_ACTIVE_MASK;
                }
            }
            return;
        }
        m->regs[off] = val;
        if (off == GA10B_PRI_RINGMASTER_CMD) m->lastPriCmd = val;
        if (off == GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL) m->gpccsRstWrites++;
        if (off == GA10B_FB_MMU_INVALIDATE) m->invWrites++;
        if ((off & 0xFFFFU) == GA10B_RUNLIST_SUBMIT && val != 0U) {
            uint32_t base = off & ~0xFFFFU;
            uint64_t lo = m->regs[base + GA10B_RUNLIST_SUBMIT_BASE_LO] & ~0x3FFU;
            uint64_t hi = m->regs[base + GA10B_RUNLIST_SUBMIT_BASE_HI] & 0xFFU;
            m->submittedRunlistAddrs.push_back((hi << 32U) | lo);
        }
        if (off == GA10B_FUNC_DOORBELL_BAR0) {
            m->lastDoorbell = val;
            m->doorbellCount++;
        }
    }
    static void delay(void *, uint32_t) {}
    static int pg(void *ctx, uint32_t, uint32_t) { ++static_cast<MockMmio *>(ctx)->bpmpCalls; return 0; }
    static int rst(void *ctx, uint32_t) { ++static_cast<MockMmio *>(ctx)->bpmpCalls; return 0; }
    static int clk(void *ctx, uint32_t id) {
        auto *m = static_cast<MockMmio *>(ctx);
        ++m->bpmpCalls;
        m->enabledClks.push_back(id);
        return 0;
    }
    static int clkSet(void *ctx, uint32_t id, int64_t hz, int64_t *actualHz) {
        auto *m = static_cast<MockMmio *>(ctx);
        ++m->bpmpCalls;
        m->setRates.push_back({id, hz});
        if (actualHz) *actualHz = hz;
        return 0;
    }
};

static void testGmmu5Level() {
    MockMem mem;
    GmmuPageAllocator pa{&mem, MockMem::allocPage, MockMem::freePage};
    NvidiaGmmu gmmu;
    assert(gmmu.init(pa, true, 0x0000000100000000ULL, 0x0000002000000000ULL));

    GmmuMapAttrs attrs{};
    // 1. 4 KiB mapping
    assert(gmmu.mapRange(0x100000000ULL, 0x200000000ULL, 4096, NNV_PAGE_SIZE_4K, attrs) == NNV_OK);
    uint64_t outPa = 0; uint32_t leaf = 0; bool coh = false;
    assert(gmmu.translate(0x100000abcULL, &outPa, &leaf, &coh));
    assert(outPa == 0x200000abcULL && leaf == 4096 && coh);

    // 2. 16 KiB XNU host page -> 4x 4 KiB GPU PTEs
    assert(gmmu.mapRange(0x100010000ULL, 0x200010000ULL, 16384, NNV_PAGE_SIZE_16K_XNU, attrs) == NNV_OK);
    for (uint64_t i = 0; i < 4; ++i) {
        assert(gmmu.translate(0x100010000ULL + i * 4096 + 0x100, &outPa, &leaf, &coh));
        assert(outPa == 0x200010000ULL + i * 4096 + 0x100 && leaf == 4096 && coh);
    }

    // 3. Conflict guard: cannot put 64 KiB big page inside a PDE0 already holding 4 KiB PTEs
    assert(gmmu.mapRange(0x100020000ULL, 0x200020000ULL, 65536, NNV_PAGE_SIZE_64K, attrs) == NNV_ERR_BUSY);

    // 4. 64 KiB big page in fresh 2 MiB PDE0 slot
    assert(gmmu.mapRange(0x100200000ULL, 0x200200000ULL, 65536, NNV_PAGE_SIZE_64K, attrs) == NNV_OK);
    assert(gmmu.translate(0x10020f000ULL, &outPa, &leaf, &coh));
    assert(outPa == 0x20020f000ULL && leaf == 65536 && coh);

    // 5. 2 MiB contiguous mapping (32x 64 KiB PTEs)
    assert(gmmu.mapRange(0x100400000ULL, 0x200400000ULL, NNV_PAGE_SIZE_2M, NNV_PAGE_SIZE_2M, attrs) == NNV_OK);
    assert(gmmu.translate(0x1005ff123ULL, &outPa, &leaf, &coh));
    assert(outPa == 0x2005ff123ULL && leaf == 65536 && coh);

    // 6. Unmap & verify translation fails
    assert(gmmu.unmapRange(0x100010000ULL, 16384) == NNV_OK);
    assert(!gmmu.translate(0x100010000ULL, &outPa));
    assert(gmmu.translate(0x100000000ULL, &outPa));

    // 7. RAMIN PDB encoding check (ver2 + 64KB + coh target=2)
    uint32_t ramin[256] = {};
    gmmu.encodeRaminPdb(ramin);
    assert((ramin[128] & 0x3U) == RAMIN_PDB_TARGET_SYSMEM_COH);
    assert((ramin[128] & RAMIN_PDB_USE_VER2_PT_FORMAT) != 0U);
    assert((ramin[128] & RAMIN_PDB_BIG_PAGE_64KB) != 0U);
    assert(ramin[166] == 1U && ramin[168] == ramin[128] && ramin[169] == ramin[129]);

    // 8. Fault buffer decode (including client_type bit 20)
    uint32_t fw[8] = {0x00123000U, 0x00000001U, 0x00456000U, 0x00000002U, 0x5566U, 0x77U, 0x40U, 0x80100202U};
    auto fi = NvidiaGmmu::decodeFaultEntry(fw);
    assert(fi.valid && fi.instPtr == 0x100123000ULL && fi.faultAddr == 0x200456000ULL);
    assert(fi.engineId == 0x40U && fi.faultType == 2U && fi.clientId == 2U && fi.clientType == 1U);
    uint32_t fwGpc[8] = {0x00123000U, 0x00000001U, 0x00456000U, 0x00000002U, 0x5566U, 0x77U, 0x40U, 0x80001102U};
    auto fiGpc = NvidiaGmmu::decodeFaultEntry(fwGpc);
    assert(fiGpc.valid && fiGpc.clientId == 0x11U && fiGpc.clientType == 0U);

    gmmu.destroy();
    assert(mem.pages.empty());
    std::printf("[PASS] test_gmmu_5level\n");
}

static void testHalGa10bAndGspRm() {
    MockMmio mmioState;
    mmioState.regs[GA10B_MC_BOOT_0] = 0x17b000a1U;
    mmioState.regs[GA10B_FB_MMU_NUM_ACTIVE_LTCS] = 2U;
    mmioState.regs[GA10B_FB_MMU_WPR1_ADDR_LO] = 0x00010000U << 4U; // 0x10000000
    mmioState.regs[GA10B_FB_MMU_WPR1_ADDR_HI] = 0x00018000U << 4U; // 0x18000000
    NvidiaMmioOps mmio{&mmioState, MockMmio::rd, MockMmio::wr, MockMmio::delay};
    Ga10bBpmpOps bpmp{&mmioState, MockMmio::pg, MockMmio::rst, MockMmio::rst, MockMmio::clk, MockMmio::clkSet, nullptr};

    HalGa10b ga(&bpmp);
    assert(ga.isIoCoherent());
    assert(ga.caps().sphSizeBytes == 128U);
    assert(ga.firmwareCount() == 17U);
    assert(ga.barRegion(0).physBase == 0x17000000ULL);
    assert(ga.barRegion(1).physBase == 0x18000000ULL);
    assert(ga.barRegion(2).physBase == 0x03b41000ULL);
    assert(ga.irqInfo().stall0Spi == 0x44U && ga.irqInfo().nonStallSpi == 0x43U);
    assert(ga.powerAndReset(mmio) == NNV_OK && mmioState.bpmpCalls == 8);
    assert(mmioState.enabledClks.size() == 4U &&
           mmioState.enabledClks[0] == GA10B_BPMP_CLK_FUSE &&
           mmioState.enabledClks[1] == GA10B_BPMP_CLK_GPU_SYS &&
           mmioState.enabledClks[2] == GA10B_BPMP_CLK_GPU_GPC0 &&
           mmioState.enabledClks[3] == GA10B_BPMP_CLK_GPU_GPC1);
    assert(mmioState.setRates.size() == 3U &&
           mmioState.setRates[0].first == GA10B_BPMP_CLK_GPU_SYS &&
           mmioState.setRates[0].second == GA10B_BPMP_DEFAULT_CLK_HZ &&
           mmioState.setRates[1].first == GA10B_BPMP_CLK_GPU_GPC0 &&
           mmioState.setRates[1].second == GA10B_BPMP_DEFAULT_CLK_HZ &&
           mmioState.setRates[2].first == GA10B_BPMP_CLK_GPU_GPC1 &&
           mmioState.setRates[2].second == GA10B_BPMP_DEFAULT_CLK_HZ);
    assert(ga.mcBoot0() == 0x17b000a1U);

    uint64_t wBase = 0, wSize = 0;
    assert(ga.readWprWindow(mmio, &wBase, &wSize) == NNV_OK);
    assert(wBase == 0x10000000ULL && wSize == 0x08000000ULL);
    assert(ga.initFaultBuffer(mmio, 0x80000000ULL, 4096U) == NNV_OK);
    assert(ga.initMemoryAndRings(mmio) == NNV_OK && ga.activeLtcs() == 2U);
    assert(mmioState.lastPriCmd == 0x00000004U && ga.priStartResults() == 1U);
    assert(ga.setMcEnableMask(mmio, 1U << 28U, true) == NNV_ERR_INVALID_ARG); // perfmon bit guarded
    assert(ga.setMcEnableMask(mmio, 0x00000002U, true) == NNV_OK);
    assert((mmioState.regs[GA10B_MC_ENABLE] & 0x00000002U) == 0x00000002U);
    assert(ga.submitRunlist(mmio, 0x00800000U, 0x0000000212345000ULL, 4U) == NNV_OK);
    assert(mmioState.regs[0x00800000U + GA10B_RUNLIST_SUBMIT_BASE_LO] == (0x12345000U | 0x2U));
    assert(mmioState.regs[0x00800000U + GA10B_RUNLIST_SUBMIT_BASE_HI] == 0x2U);
    assert(mmioState.runlistSubmitInfoReads >= 2U);
    mmioState.mmuCtrlReads = 0; mmioState.mmuCtrlReadBeforeInv = 0; mmioState.mmuCtrlReadAfterInv = 0;
    mmioState.invWrites = 0; mmioState.mmuSpaceDelay = 2; mmioState.mmuEmptyDelay = 3;
    assert(ga.invalidateMmuTlb(mmio, 0x0000000123450000ULL) == NNV_OK);
    assert(mmioState.mmuCtrlReadBeforeInv == 3U && mmioState.mmuCtrlReadAfterInv == 4U);
    assert(mmioState.regs[GA10B_FB_MMU_INVALIDATE] == 0x80000001U);
    assert(ga.invalidateMmuTlb(mmio, 0ULL) == NNV_OK);
    assert(mmioState.regs[GA10B_FB_MMU_INVALIDATE] == 0x80000003U);
    assert(ga.ringDoorbell(mmio, 0U, 0x1ABCDU) == NNV_OK);
    assert(mmioState.lastDoorbell == 0x00000BCDU); // 12-bit vector mask
    assert(ga.readGpuTimerNs(mmio) == 0x0000000100001234ULL);
    ga.acknowledgeFault(mmio, 3U);
    assert((mmioState.regs[GA10B_FB_MMU_FAULT_BUF_GET(0)] & 0xC0000003U) == 0xC0000003U);

    Ga10bRmRiscvAcrDescWrapper acr{};
    HalGa10b::buildAcrDesc(&acr, 0x90000000ULL, 0x40000U);
    assert(acr.genericHdr.identifier == GA10B_WPR_HDR_ID_ACR_DESC);
    assert(acr.genericHdr.version == GA10B_ACR_DESC_HDR_VER_1);
    assert(acr.genericHdr.size == 176U);
    assert(acr.riscvAcrDescV1.regionDesc[0].regionId == 1U);
    assert(acr.riscvAcrDescV1.regionDesc[0].nonWprBlobSize == 0x40000U);

    // Non-safety ACR + netlist parser + TSG runlist + activeLtcs mask (0x41001402 -> 2).
    mmioState.regs[GA10B_FB_MMU_NUM_ACTIVE_LTCS] = 0x41001402U;
    assert(ga.initMemoryAndRings(mmio) == NNV_OK && ga.activeLtcs() == 2U);

    std::vector<uint8_t> net(1024, 0);
    uint32_t hdr[2] = {1U, 4U};
    memcpy(net.data(), hdr, sizeof(hdr));
    uint32_t regs[4][3] = {
        {0U, 64U, 128U}, {1U, 128U, 256U}, {2U, 32U, 512U}, {3U, 96U, 640U},
    };
    memcpy(net.data() + 8, regs, sizeof(regs));
    Ga10bNetlistCtxswSegments segs{};
    assert(HalGa10b::parseNetlistCtxswSegments(net.data(), net.size(), &segs) == NNV_OK);
    assert(segs.fecsDataSize == 64U && segs.fecsCodeSize == 128U);
    assert(segs.gpccsDataSize == 32U && segs.gpccsCodeSize == 96U);

    std::vector<uint8_t> blFw(272, 0), sigFw(GA10B_LSF_UCODE_DESC_WRAPPER_B, 0), blob(32768, 0);
    Ga10bCtxswBlDesc blDesc{0U, 256U, 0U, 0U};
    memcpy(blFw.data(), &blDesc, sizeof(blDesc));
    Ga10bNonSafetyLsfItem nsItems[2] = {
        {GA10B_FALCON_ID_FECS, false, false, blFw.data(), 272U,
         segs.fecsCode, segs.fecsCodeSize, segs.fecsData, segs.fecsDataSize, sigFw.data(), 2248U},
        {GA10B_FALCON_ID_GPCCS, true, false, blFw.data(), 272U,
         segs.gpccsCode, segs.gpccsCodeSize, segs.gpccsData, segs.gpccsDataSize, sigFw.data(), 2248U},
    };
    uint32_t nsBlobSz = 0U;
    assert(HalGa10b::buildNonSafetyLsfWprBlob(0x1049000000ULL, nsItems, 2U, blob.data(), blob.size(), &nsBlobSz) == NNV_OK);
    assert(nsBlobSz > 4096U && nsBlobSz <= blob.size());
    Ga10bLsfWprHeader w0{}, w1{}, wEnd{};
    memcpy(&w0, blob.data(), sizeof(w0));
    memcpy(&w1, blob.data() + sizeof(w0), sizeof(w1));
    memcpy(&wEnd, blob.data() + 2 * sizeof(w0), sizeof(wEnd));
    assert(w0.falconId == GA10B_FALCON_ID_FECS && w1.falconId == GA10B_FALCON_ID_GPCCS && wEnd.falconId == 0xFFFFFFFFU);
    Ga10bFlcn2AcrDesc flcn2{};
    HalGa10b::buildFlcn2AcrDesc(&flcn2, 0x90000000ULL, nsBlobSz, 0ULL);
    assert(flcn2.wprRegionId == 0U && flcn2.regions.noRegions == 1U && flcn2.nonWprUcodeBlobSize == nsBlobSz);

    NvidiaRunlistEntry tsgE{};
    NvidiaChannelManager::encodeRunlistTsgEntry(&tsgE, 3U, 1U, 128U);
    assert((tsgE.w[0] & 0x1U) == 1U && tsgE.w[1] == 1U && tsgE.w[2] == 3U && tsgE.w[3] == 0U);

    // GB10B GSP-RM contract tests
    HalGspRm gsp(NATIVE_NV_CHIP_GB10B_SM120);
    assert(gsp.caps().class3d == 0xCE97U && gsp.caps().classCompute == 0xCEC0U && gsp.caps().classCopy == 0xCAB5U);
    assert(gsp.pageTableLevels() == 6U);
    assert(gsp.powerAndReset(mmio) == NNV_ERR_UNSUPPORTED); // BAR0 not assigned yet
    gsp.setBarRegions({0x2000000000ULL, 0x1000000ULL}, {0x2010000000ULL, 0x10000000ULL});
    assert(gsp.powerAndReset(mmio) == NNV_OK);

    auto r3 = HalGspRm::planRadix3(32ULL << 20U);
    assert(r3.elfPages == 8192U && r3.lvl2Entries == 8192U && r3.lvl1Entries == 16U && r3.lvl0Entries == 1U);

    GspFwWprMeta wpr{};
    assert(HalGspRm::buildWprMeta(&wpr, 16ULL << 30U, 0x100000ULL, 32ULL << 20U,
                                  0x200000ULL, 0x10000U, 0x300000ULL, 0x1000U, 64ULL << 20U) == NNV_OK);
    assert(wpr.magic == GSP_FW_WPR_META_MAGIC && wpr.revision == GSP_FW_WPR_META_REVISION);
    assert((wpr.gspFwWprStart & ((128ULL << 10U) - 1ULL)) == 0ULL);
    assert(wpr.gspFwWprEnd > wpr.gspFwWprStart);

    // GSP msgq RPC enqueue / dequeue + wrap-around + checksum integrity
    std::vector<uint8_t> ring(128 + 128 * 8, 0);
    GspRpcQueue q;
    assert(q.init(ring.data(), static_cast<uint32_t>(ring.size()), 128U));
    uint8_t txPay[200];
    for (size_t i = 0; i < sizeof(txPay); ++i) txPay[i] = static_cast<uint8_t>(i * 3 + 7);
    for (int iter = 0; iter < 5; ++iter) {
        uint32_t seqTx = 0, seqRx = 0, fnRx = 0, lenRx = 0;
        assert(q.enqueue(0x2080U + iter, txPay, sizeof(txPay), &seqTx) == NNV_OK);
        uint8_t rxPay[256] = {};
        assert(q.dequeue(&fnRx, &seqRx, nullptr, sizeof(rxPay), &lenRx) == NNV_ERR_INVALID_ARG);
        assert(q.dequeue(&fnRx, &seqRx, rxPay, sizeof(rxPay), &lenRx) == NNV_OK);
        assert(fnRx == static_cast<uint32_t>(0x2080 + iter) && seqRx == seqTx && lenRx == sizeof(txPay));
        assert(std::memcmp(rxPay, txPay, sizeof(txPay)) == 0);
    }
    std::printf("[PASS] test_hal_ga10b_and_gsprm\n");
}

static void testEndToEndClientAndChannel() {
    MockMem mem;
    MockMmio mmioState;
    NvidiaMmioOps mmio{&mmioState, MockMmio::rd, MockMmio::wr, MockMmio::delay};
    GmmuPageAllocator ptAlloc{&mem, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mem, MockMem::allocBo, MockMem::freeBo};
    HalGa10b ga;
    NvidiaAcceleratorCore core;
    assert(core.attach(&ga, mmio, ptAlloc, boOps));

    // Query caps
    NativeNvidiaCaps caps{};
    size_t outSz = sizeof(caps);
    assert(core.client().dispatch(NNV_SEL_QUERY_CAPS, nullptr, 0, &caps, &outSz) == NNV_OK);
    assert(caps.chipId == NATIVE_NV_CHIP_GA10B && caps.classCompute == 0xC7C0U);

    // Alloc + Map BO (16 KiB aligned for XNU host page)
    NativeNvidiaAllocBoReq aReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_ALLOC_BO, sizeof(NativeNvidiaAllocBoReq), 0}, 16384, NNV_MEM_FLAG_COHERENT, 16384};
    NativeNvidiaAllocBoResp aResp{};
    outSz = sizeof(aResp);
    assert(core.client().dispatch(NNV_SEL_ALLOC_BO, &aReq, sizeof(aReq), &aResp, &outSz) == NNV_OK);
    assert(aResp.boHandle != 0 && aResp.allocatedBytes == 16384);

    NativeNvidiaMapBoReq mReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_MAP_BO, sizeof(NativeNvidiaMapBoReq), 0}, aResp.boHandle, NNV_PAGE_SIZE_16K_XNU, 0, 0, 16384, NNV_MEM_FLAG_COHERENT, 0};
    NativeNvidiaMapBoResp mResp{};
    outSz = sizeof(mResp);
    assert(core.client().dispatch(NNV_SEL_MAP_BO, &mReq, sizeof(mReq), &mResp, &outSz) == NNV_OK);
    assert(mResp.gpuVa != 0 && mResp.mappedBytes == 16384);

    // Cannot free mapped BO
    NativeNvidiaFreeBoReq fReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_FREE_BO, sizeof(NativeNvidiaFreeBoReq), 0}, aResp.boHandle, 0};
    assert(core.client().dispatch(NNV_SEL_FREE_BO, &fReq, sizeof(fReq), nullptr, nullptr) == NNV_ERR_BUSY);

    // Create channel + encode runlist entry + submit GPFIFO + signal & wait fence
    NativeNvidiaCreateChannelReq cReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_CREATE_CHANNEL, sizeof(NativeNvidiaCreateChannelReq), 0}, 0xC7C0U, 64, 3, 0};
    NativeNvidiaCreateChannelResp cResp{};
    outSz = sizeof(cResp);
    assert(core.client().dispatch(NNV_SEL_CREATE_CHANNEL, &cReq, sizeof(cReq), &cResp, &outSz) == NNV_OK);
    assert(core.channels().setChannelRunlist(cResp.channelHandle, 1U, 0U, 31U));

    NvidiaRunlistEntry rle{};
    NvidiaChannelManager::encodeRunlistChannelEntry(&rle, cResp.hwChannelId, 0x10000000ULL, 0x10001000ULL, true);
    assert((rle.w[0] & 0xF0U) == 0xA0U);

    NativeNvidiaSubmitReq sReq{};
    sReq.hdr = {NATIVE_NV_ABI_VERSION, NNV_SEL_SUBMIT_GPFIFO, sizeof(NativeNvidiaSubmitReq), 0};
    sReq.channelHandle = cResp.channelHandle;
    sReq.entryCount = 2;
    sReq.fenceValue = 42;
    sReq.entries[0] = {static_cast<uint32_t>(mResp.gpuVa), static_cast<uint32_t>((mResp.gpuVa >> 32) | (16U << 10))};
    sReq.entries[1] = {static_cast<uint32_t>(mResp.gpuVa + 64), static_cast<uint32_t>((mResp.gpuVa >> 32) | (8U << 10))};
    NativeNvidiaSubmitResp sResp{};
    outSz = sizeof(sResp);
    assert(core.client().dispatch(NNV_SEL_SUBMIT_GPFIFO, &sReq, sizeof(sReq), &sResp, &outSz) == NNV_OK);
    assert(sResp.gpPut == 2 && mmioState.doorbellCount == 1);
    assert(mmioState.lastDoorbell == ((1U << 16U) | cResp.hwChannelId));

    // Wait before signal -> TIMEOUT; after signal -> OK
    NativeNvidiaWaitFenceReq wReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_WAIT_FENCE, sizeof(NativeNvidiaWaitFenceReq), 0}, 3, 10, 42};
    NativeNvidiaWaitFenceResp wResp{};
    outSz = sizeof(wResp);
    assert(core.client().dispatch(NNV_SEL_WAIT_FENCE, &wReq, sizeof(wReq), &wResp, &outSz) == NNV_ERR_TIMEOUT);
    core.channels().signalFence(3, 42, 999999ULL);
    outSz = sizeof(wResp);
    assert(core.client().dispatch(NNV_SEL_WAIT_FENCE, &wReq, sizeof(wReq), &wResp, &outSz) == NNV_OK);
    assert(wResp.completedValue == 42);

    // Reject bad ABI version
    NativeNvidiaAllocBoReq badReq = aReq;
    badReq.hdr.abiVersion = 99;
    outSz = sizeof(aResp);
    assert(core.client().dispatch(NNV_SEL_ALLOC_BO, &badReq, sizeof(badReq), &aResp, &outSz) == NNV_ERR_VERSION_MISMATCH);

    // Teardown cleanly -> zero leaked mock pages
    NativeNvidiaDestroyChannelReq dReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_DESTROY_CHANNEL, sizeof(NativeNvidiaDestroyChannelReq), 0}, cResp.channelHandle, 0};
    assert(core.client().dispatch(NNV_SEL_DESTROY_CHANNEL, &dReq, sizeof(dReq), nullptr, nullptr) == NNV_OK);
    // Verify ping-pong runlist buffers alternate physical addresses without mutating the live page
    NvidiaRunlistTarget ceTgt{};
    ceTgt.configured = true; ceTgt.runlistId = 1U; ceTgt.rlengId = 0U;
    ceTgt.rlPriBase = 0x00800000U; ceTgt.chramBase = 0x00820000U; ceTgt.intrId = 31U;
    core.channels().configureRunlistTargets(NvidiaRunlistTarget{}, ceTgt);
    mmioState.submittedRunlistAddrs.clear();
    mmioState.rlPendingDelay = 1;
    uint32_t h1 = 0, h2 = 0;
    assert(core.channels().createChannel(0xC7B5U, 64, 0, &h1, nullptr, nullptr, nullptr) == NNV_OK);
    assert(core.channels().createChannel(0xC7B5U, 64, 1, &h2, nullptr, nullptr, nullptr) == NNV_OK);
    assert(mmioState.submittedRunlistAddrs.size() == 2U);
    assert(mmioState.submittedRunlistAddrs[0] != mmioState.submittedRunlistAddrs[1]);
    assert(core.channels().destroyChannel(h1) == NNV_OK);
    assert(core.channels().destroyChannel(h2) == NNV_OK);
    assert(mmioState.submittedRunlistAddrs.size() == 3U);
    assert(mmioState.submittedRunlistAddrs[2] == mmioState.submittedRunlistAddrs[0]);
    NativeNvidiaUnmapBoReq uReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_UNMAP_BO, sizeof(NativeNvidiaUnmapBoReq), 0}, mResp.gpuVa, 16384};
    assert(core.client().dispatch(NNV_SEL_UNMAP_BO, &uReq, sizeof(uReq), nullptr, nullptr) == NNV_OK);
    assert(core.client().dispatch(NNV_SEL_FREE_BO, &fReq, sizeof(fReq), nullptr, nullptr) == NNV_OK);

    core.detach();
    assert(mem.pages.empty());
    std::printf("[PASS] test_end_to_end_client_and_channel\n");
}

static void *hostAlloc(void *, size_t n) { return std::malloc(n); }
static void hostFree(void *, void *p, size_t) { std::free(p); }

static void putLe32(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 24));
}

static void putLe64(std::vector<uint8_t> &v, uint64_t x) {
    putLe32(v, static_cast<uint32_t>(x));
    putLe32(v, static_cast<uint32_t>(x >> 32));
}

static void testPhaseCPaths() {
    // 1. NGPUADD2 parse + inflate + traversal rejection
    const char *path = "firmware/nvidia/ga10b/test.bin";
    const char *payload = "GA10B-PHASE-C-FIRMWARE-PAYLOAD-0123456789";
    uLong rawLen = static_cast<uLong>(std::strlen(payload));
    uLongf compLen = compressBound(rawLen);
    std::vector<uint8_t> comp(compLen);
    assert(compress(comp.data(), &compLen, reinterpret_cast<const Bytef *>(payload), rawLen) == Z_OK);
    comp.resize(compLen);

    std::vector<uint8_t> addon;
    addon.insert(addon.end(), {'N', 'G', 'P', 'U', 'A', 'D', 'D', '2'});
    putLe32(addon, 1U);
    putLe32(addon, 0U);
    size_t totalPos = addon.size();
    putLe64(addon, 0ULL);

    uint32_t nameBytes = static_cast<uint32_t>(std::strlen(path) + 1U);
    putLe32(addon, nameBytes);
    putLe32(addon, 0644U);
    putLe64(addon, rawLen);
    putLe64(addon, comp.size());
    addon.insert(addon.end(), path, path + nameBytes);
    while (addon.size() % 8U) addon.push_back(0U);
    addon.insert(addon.end(), comp.begin(), comp.end());
    while (addon.size() % 8U) addon.push_back(0U);
    uint64_t total = addon.size();
    std::memcpy(addon.data() + totalPos, &total, 8);

    uint32_t fcnt = 0U;
    assert(ngpuadd2Validate(addon.data(), addon.size(), &fcnt) == NNV_OK && fcnt == 1U);
    const uint8_t *pk = nullptr;
    uint64_t pkSz = 0ULL, rwSz = 0ULL;
    assert(ngpuadd2FindEntry(addon.data(), addon.size(), path, &pk, &pkSz, &rwSz) == NNV_OK);
    assert(pkSz == comp.size() && rwSz == rawLen);
    std::vector<uint8_t> out(rwSz);
    assert(ngpuadd2InflateEntry(pk, pkSz, out.data(), rwSz, hostAlloc, hostFree, nullptr) == NNV_OK);
    assert(std::memcmp(out.data(), payload, rawLen) == 0);
    assert(ngpuadd2FindEntry(addon.data(), addon.size(), "firmware/../bad", &pk, &pkSz, &rwSz) == NNV_ERR_NOT_FOUND);
    assert(ngpuadd2Validate(addon.data(), addon.size() - 1U, &fcnt) == NNV_ERR_INVALID_ARG);

    // 2. top_device_info2 3-row parser + FB atomic mode + CE/runlist setup + CHRAM enable
    MockMmio mm;
    mm.regs[GA10B_TOP_DEVICE_INFO_CFG] = (2U) | (6U << 20U); // version=2, 6 rows
    // Row 0..2: LCE0 (type=19, inst=0, fault=1, eng=1, pri=0x104000, rlPri=0x00800000, rleng=0)
    mm.regs[GA10B_TOP_DEVICE_INFO2(0)] = (1U << 31U) | (GA10B_DEVTYPE_LCE << 24U) | (0U << 16U) | 1U;
    mm.regs[GA10B_TOP_DEVICE_INFO2(1)] = (1U << 31U) | (1U << 30U) | (0x1040U << 8U) | 7U;
    mm.regs[GA10B_TOP_DEVICE_INFO2(2)] = ((0x00800000U >> 10U) << 10U) | 0U;
    // Row 3..5: GR0 (type=0, inst=0, fault=2, eng=1, pri=0x400000, rlPri=0x00800000, rleng=1)
    mm.regs[GA10B_TOP_DEVICE_INFO2(3)] = (1U << 31U) | (GA10B_DEVTYPE_GRAPHICS << 24U) | 2U;
    mm.regs[GA10B_TOP_DEVICE_INFO2(4)] = (1U << 31U) | (1U << 30U) | (0x4000U << 8U) | 3U;
    mm.regs[GA10B_TOP_DEVICE_INFO2(5)] = ((0x00800000U >> 10U) << 10U) | 1U;
    mm.regs[0x00800000U + GA10B_RUNLIST_CH_CONFIG] = 0x00820000U; // chram base
    mm.regs[GA10B_FB_HSHUB_PRG_CONFIG(0)] = (1U << 1U); // 1 hshub
    NvidiaMmioOps mmio{&mm, MockMmio::rd, MockMmio::wr, MockMmio::delay};

    HalGa10b ga;
    Ga10bTopDevice devs[8]{};
    size_t dc = 0U;
    assert(ga.parseTopDevices(mmio, devs, 8U, &dc) == NNV_OK && dc == 2U);
    assert(devs[0].typeEnum == GA10B_DEVTYPE_LCE && devs[0].chramBar0Offset == 0x00820000U);
    assert(devs[1].typeEnum == GA10B_DEVTYPE_GRAPHICS && devs[1].rlengId == 1U);
    assert(ga.configureFbAtomicMode(mmio) == NNV_OK);
    assert((mm.regs[GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(0)] & (1U << 25U)) != 0U);
    uint32_t devEnRb = 0U;
    assert(ga.enableEngines(mmio, devs, dc, &devEnRb) == NNV_OK);
    assert(devEnRb == ((1U << 7U) | (1U << 3U)) && mm.gpccsRstWrites == 2U);
    assert(mm.regs[GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL] == 1U);
    assert(ga.initCeAndRunlistHw(mmio, devs, dc) == NNV_OK);
    assert((mm.regs[0x00800000U + GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(0)] & 0x800007FFU) == 0x800007FFU);
    assert(mm.regs[0x00800000U + GA10B_RUNLIST_USERD_WRITEBACK] == 0x64U);
    assert(mm.regs[GA10B_CE_LCE_INTR_EN(0)] == 0x6U);
    assert(ga.enableChannel(mmio, 0x00820000U, 5U, true) == NNV_OK);
    assert(mm.regs[0x00820000U + GA10B_CHRAM_CHANNEL(5)] == GA10B_CHRAM_UPDATE_ENABLE);

    // 3. GSP RISC-V ACR mock MMIO sequence + LSF WPR blob construction
    struct AcrMock {
        std::map<uint32_t, uint32_t> regs;
        uint32_t imemWrites = 0U;
        uint32_t dmemWrites = 0U;
        static uint32_t rd(void *c, uint32_t, uint32_t off) {
            auto *a = static_cast<AcrMock *>(c);
            if (off == GA10B_PGSP_FALCON_BASE + GA10B_FALCON_HWCFG2) return 0U; // scrub done
            if (off == GA10B_PGSP_FALCON_BASE + GA10B_FALCON_HWCFG) return (64U << 9U) | 64U; // 16K DMEM/IMEM
            if (off == GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_BR_RETCODE) return 3U; // PASS
            if (off == GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_CPUCTL) return (1U << 4U); // halted
            if (off == GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX0) return 0U; // ACR OK
            if (off == GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX1) return 0x42U;
            return a->regs[off];
        }
        static void wr(void *c, uint32_t, uint32_t off, uint32_t val) {
            auto *a = static_cast<AcrMock *>(c);
            a->regs[off] = val;
            if (off == GA10B_PGSP_FALCON_BASE + GA10B_FALCON_IMEMD(0)) a->imemWrites++;
            if (off == GA10B_PGSP_FALCON_BASE + GA10B_FALCON_DMEMD(0)) a->dmemWrites++;
        }
    } acrMock;
    NvidiaMmioOps acrMmio{&acrMock, AcrMock::rd, AcrMock::wr, MockMmio::delay};
    const uint8_t fakeFw[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    uint32_t br = 0U, mb0 = 99U, mb1 = 0U;
    assert(ga.bootstrapGspRiscvAcr(acrMmio, fakeFw, 16U, fakeFw, 16U, fakeFw, 16U, 0x90000000ULL, 100U, &br, &mb0, &mb1) == NNV_OK);
    assert(br == 3U && mb0 == 0U && mb1 == 0x42U && acrMock.imemWrites == 4U && acrMock.dmemWrites == 8U);
    assert(acrMock.regs[GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_BCR_CTRL] == 0x11U);
    assert(acrMock.regs[GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_CPUCTL] == 1U);

    uint8_t wprBuf[16384]{};
    uint32_t wprOutSz = 0U;
    Ga10bLsfBlobItem item{GA10B_FALCON_ID_FECS, 1U, fakeFw, 16U, fakeFw, 16U, 0U};
    assert(HalGa10b::buildLsfWprBlob(&item, 1U, wprBuf, sizeof(wprBuf), &wprOutSz) == NNV_OK);
    assert(wprOutSz >= 4096U);
    Ga10bLsfWprHeaderWrapper hdr0{};
    std::memcpy(&hdr0, wprBuf, sizeof(hdr0));
    assert(hdr0.identifier == GA10B_WPR_HDR_ID_LSF_WPR_HDR && hdr0.hdr.falconId == GA10B_FALCON_ID_FECS);

    // 4. RAMFC + NVC7B5 copy + sem64 pushbuffer encoding
    uint32_t ramin[256]{};
    HalGa10b::setupGa10bRamfc(ramin, 0x100000000ULL, 64U, 7U, 0U, 0U, 2U, false);
    assert(ramin[4] == 0x0000C76FU && ramin[33] == 0x20400000U);
    assert(ramin[18] == 0U && ramin[19] == ((6U << 16U) | 1U));
    assert(ramin[61] == (1U << 12U) && ramin[63] == (7U << 16U));
    assert(ramin[62] == ((1U << 31U) | 2U) && ramin[131] == 0xCAFECA11U);

    uint32_t pb[32]{};
    uint32_t pbLen = 0U;
    assert(HalGa10b::buildCeCopyAndSem64Pushbuf(
        pb, 32U, 0x100001000ULL, 0x100002000ULL, 4096U, 0x100003000ULL, 0xDECAFBAD12345678ULL, &pbLen) == NNV_OK);
    assert(pbLen == 25U && pb[1] == 0xC7B5U);
    assert(pb[16] == 0xDECAFBADU && pb[22] == 0x12345678U);
    std::printf("[PASS] test_phase_c_paths\n");
}

static void testGr0GoldenCtxAndRouting() {
    // 1. parseNetlistRegions with AV, AIV, AV64 + unaligned-size rejection.
    std::vector<uint8_t> netBuf;
    auto pushU32 = [&](uint32_t v) {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(&v);
        netBuf.insert(netBuf.end(), p, p + 4);
    };
    struct RegSpec { uint32_t id; std::vector<uint8_t> data; };
    std::vector<RegSpec> specs;
    auto mkU32Vec = [](std::initializer_list<uint32_t> vals) {
        std::vector<uint8_t> b;
        for (uint32_t v : vals) {
            const uint8_t *p = reinterpret_cast<const uint8_t *>(&v);
            b.insert(b.end(), p, p + 4);
        }
        return b;
    };
    specs.push_back({0U, mkU32Vec({0x10U})});
    specs.push_back({1U, mkU32Vec({0x11U})});
    specs.push_back({2U, mkU32Vec({0x12U})});
    specs.push_back({3U, mkU32Vec({0x13U})});
    specs.push_back({4U, mkU32Vec({0x0100U, 0xAAAAU})});
    specs.push_back({5U, mkU32Vec({0x00401000U, 0U, 0xBBBB0001U})});
    specs.push_back({7U, mkU32Vec({0x0200U, 0xCCCCU})});
    specs.push_back({28U, mkU32Vec({0x0300U, 0xDDDDU})});
    specs.push_back({34U, mkU32Vec({0x0400U, 0x1111U, 0x2222U})});
    specs.push_back({48U, mkU32Vec({0x00402000U, 0x48U})});
    specs.push_back({49U, mkU32Vec({0x00402004U, 0x49U})});
    specs.push_back({50U, mkU32Vec({0x00402008U, 0x50U})});
    specs.push_back({51U, mkU32Vec({0x0040200CU, 0x51U})});

    pushU32(0U);
    pushU32(static_cast<uint32_t>(specs.size()));
    uint32_t dataOff = static_cast<uint32_t>(8U + specs.size() * 12U);
    for (const auto &s : specs) {
        pushU32(s.id);
        pushU32(static_cast<uint32_t>(s.data.size()));
        pushU32(dataOff);
        dataOff += static_cast<uint32_t>(s.data.size());
    }
    for (const auto &s : specs) {
        netBuf.insert(netBuf.end(), s.data.begin(), s.data.end());
    }
    Ga10bNetlistRegions net{};
    assert(HalGa10b::parseNetlistRegions(netBuf.data(), netBuf.size(), &net) == NNV_OK);
    assert(net.swBundleInitCount == 1U && net.swCtxLoadCount == 1U && net.swMethodInitCount == 1U);
    assert(net.swVeidBundleInitCount == 1U && net.swBundle64InitCount == 1U);
    assert(net.swNonCtxLocalComputeCount == 1U && net.swNonCtxLocalGfxCount == 1U);
    assert(net.swNonCtxGlobalComputeCount == 1U && net.swNonCtxGlobalGfxCount == 1U);

    // 2. Priv access map bitmap exact bit positions.
    std::vector<uint32_t> privMap(GA10B_GR_PRIV_ACCESS_MAP_SIZE / 4U, 0U);
    HalGa10b::buildPrivAccessMap(privMap.data(), GA10B_GR_PRIV_ACCESS_MAP_SIZE);
    auto hasReg = [&](uint32_t addr) {
        uint32_t bit = addr >> 2U;
        uint32_t byte = bit >> 3U;
        uint32_t shift = bit & 7U;
        return (privMap[byte / 4U] & (1U << (((byte % 4U) * 8U) + shift))) != 0U;
    };
    assert(hasReg(0x418380U) && hasReg(0x419eacU) && !hasReg(0x418384U));

    // 3. ctx_header + main header + RAMIN GR/method pointers + NVC797 64-bit report semaphore pushbuf.
    uint32_t hdr[0x300U / 4U]{};
    HalGa10b::initGrCtxHeader(hdr, 0x100008000ULL, 0x100009000ULL, 0x10000A000ULL);
    assert(hdr[0x0cU / 4U] == 0x21U && hdr[0x1cU / 4U] == 1U && hdr[0xa0U / 4U] == 2U);
    assert(hdr[0x78U / 4U] == 1U && hdr[0x7cU / 4U] == 0x00008000U);
    assert(hdr[0xa4U / 4U] == 0x0000A000U && hdr[0xa8U / 4U] == 1U);

    uint32_t mainHdr[0x300U / 4U]{};
    mainHdr[0x08U / 4U] = 2U;
    mainHdr[0x3cU / 4U] = 0xFFFFU;
    mainHdr[0xe4U / 4U] = 2U;
    mainHdr[0xfcU / 4U] = 0x600dc0deU;
    mainHdr[0x100U / 4U] = 0xdeadce11U;
    mainHdr[0x1fcU / 4U] = 0xfaceb00cU;
    mainHdr[0x200U / 4U] = 0x0baff1edU;
    mainHdr[0x2fcU / 4U] = 0xca5cadedU;
    mainHdr[0xd0U / 4U] = 9U;
    mainHdr[0xf4U / 4U] = 7U;
    mainHdr[0xf8U / 4U] = 5U;
    HalGa10b::initMainGrCtxHeaderPreSave(mainHdr);
    assert(mainHdr[0x1cU / 4U] == 1U && mainHdr[0x20U / 4U] == 0U && mainHdr[0x60U / 4U] == 0U);
    HalGa10b::initMainGrCtxHeaderFields(mainHdr, 0x100009000ULL, 0x10000A000ULL, 0U);
    assert(mainHdr[0x08U / 4U] == 2U && mainHdr[0xe4U / 4U] == 2U);
    assert(mainHdr[0xfcU / 4U] == 0x600dc0deU && mainHdr[0x100U / 4U] == 0xdeadce11U);
    assert(mainHdr[0x1fcU / 4U] == 0xfaceb00cU && mainHdr[0x200U / 4U] == 0x0baff1edU);
    assert(mainHdr[0x2fcU / 4U] == 0xca5cadedU);
    assert(mainHdr[0x1cU / 4U] == 1U && mainHdr[0xa0U / 4U] == 2U);
    assert(mainHdr[0x80U / 4U] == 0U && mainHdr[0x84U / 4U] == 1U);
    assert((mainHdr[0x3cU / 4U] & (1U << 3U)) == 0U && mainHdr[0x3cU / 4U] == 0xFFF7U);
    assert(mainHdr[0xd0U / 4U] == 0U && mainHdr[0xd4U / 4U] == 0U && mainHdr[0xd8U / 4U] == 0U &&
           mainHdr[0xdcU / 4U] == 0U && mainHdr[0xf4U / 4U] == 0U && mainHdr[0xf8U / 4U] == 0U);
    assert(mainHdr[0x14U / 4U] == 0x00009000U && mainHdr[0x18U / 4U] == 1U);
    assert(mainHdr[0xa4U / 4U] == 0x0000A000U && mainHdr[0xa8U / 4U] == 1U);

    uint32_t ramin[256]{};
    HalGa10b::setRaminGrPtr(ramin, 0x10000B000ULL);
    HalGa10b::setRaminEngMethodBuffer(ramin, 0x0000000100104000ULL);
    assert(ramin[132U] == 0x0000B004U && ramin[133U] == 1U);
    assert(ramin[136U] == 0x00104000U && ramin[137U] == 1U);

    uint32_t pb3d[16]{};
    uint32_t pb3dLen = 0U;
    assert(HalGa10b::build3dSem64Pushbuf(pb3d, 16U, 0x100004000ULL, 0xCAFEBABE87654321ULL, &pb3dLen) == NNV_OK);
    assert(pb3dLen == 14U && pb3d[1] == 0xC797U);
    assert(pb3d[3] == 0xCAFEBABEU && pb3d[5] == 0x00004004U && pb3d[7] == 0x0000203CU);
    assert(pb3d[9] == 0x87654321U && pb3d[11] == 0x00004000U && pb3d[13] == 0x0000203CU);

    // 4. Mock GR0 FECS handshake + golden ctx sequence (assert startcpu bit 1 = 0x2U!).
    struct GrMock {
        std::map<uint32_t, uint32_t> regs;
        std::map<uint32_t, uint32_t> atFecsStart;
        uint32_t lastMethod = 0U;
        uint32_t fecsStartVal = 0U;
        uint32_t gpccsStartVal = 0U;
        static uint32_t rd(void *c, uint32_t, uint32_t off) {
            auto *g = static_cast<GrMock *>(c);
            if (off == GA10B_GR_FECS_BASE + GA10B_FALCON_HWCFG2 || off == GA10B_GR_GPCCS_BASE + GA10B_FALCON_HWCFG2) return 0U;
            if (off == GA10B_GR_STATUS || off == GA10B_GR_FE_PWR_MODE) return 0U;
            if (off == GA10B_GR_GPC0_FS_GPC || off == GA10B_GR_GPC0_FS_GPC + GA10B_GR_GPC_STRIDE) return 4U;
            if (off == GA10B_GR_FECS_CTXSW_MAILBOX(0U)) {
                if (g->lastMethod == 0x10U) return 0x20000U;
                if (g->lastMethod == 0x16U) return 0x1000U;
                if (g->lastMethod == 0x03U) return 0x10U;
                if (g->lastMethod == 0x09U) return 0x1U;
                return 1U;
            }
            return g->regs[off];
        }
        static void wr(void *c, uint32_t, uint32_t off, uint32_t val) {
            auto *g = static_cast<GrMock *>(c);
            g->regs[off] = val;
            if (off == GA10B_GR_FECS_CPUCTL_ALIAS) {
                g->fecsStartVal = val;
                g->atFecsStart = g->regs;
            }
            if (off == GA10B_GR_GPCCS_CPUCTL_ALIAS) g->gpccsStartVal = val;
            if (off == GA10B_GR_FECS_METHOD_PUSH) g->lastMethod = val;
            // Simulate CTXSW_RESET_CTL wiping context-switched SYS/GPC/ROP/ZBC registers!
            if ((off == GA10B_GR_FECS_CTXSW_RESET_CTL && val == 0x00000010U) ||
                (off == GA10B_GR_GPCCS_CTXSW_RESET_CTL && val == 0x00000020U)) {
                g->regs[GA10B_GR_RSTR2D_MAP_TABLE_CFG] = 0U;
                g->regs[GA10B_GR_RSTR2D_GPC_MAP(0U)] = 0U;
                g->regs[GA10B_GR_RSTR2D_GPC_MAP(1U)] = 0U;
                g->regs[GA10B_GR_CRSTR_MAP_TABLE_CFG] = 0U;
                g->regs[GA10B_GR_PPCS_WWDX_MAP_TABLE_CFG] = 0U;
                g->regs[GA10B_GR_PD_NUM_TPC_PER_GPC(0U)] = 0U;
                g->regs[GA10B_GR_DS_NUM_TPC_PER_GPC(0U)] = 0U;
                g->regs[GA10B_GR_CWD_FS] = 0U;
                g->regs[GA10B_GR_GPCS_MMU_NUM_ACTIVE_LTCS] = 0U;
                for (uint32_t w = 0U; w < 4U; ++w) {
                    g->regs[GA10B_GR_ROPS_CROP_ZBC_COLOR(w)] = 0U;
                }
            }
        }
    } grMock;
    NvidiaMmioOps grMmio{&grMock, GrMock::rd, GrMock::wr, MockMmio::delay};
    HalGa10b ga;
    // Verify early clock gating & BAR2 bind helpers.
    Ga10bTopDevice mockDev{};
    mockDev.rlPriBase = 0x00800000U;
    assert(ga.loadEarlyClockGatingProd(grMmio, &mockDev, 1U) == NNV_OK);
    assert(grMock.regs[0x001200a8U] == 0U && grMock.regs[0x00100d14U] == 0x00010c20U);
    assert(grMock.regs[0x00800050U] == 0x00004042U && grMock.regs[0x00800054U] == 0U);
    assert(ga.bindBar2Block(grMmio, 0x0000000123456000ULL) == NNV_OK);
    assert(grMock.regs[GA10B_BUS_BAR2_BLOCK] == (0xA0000000U | 0x00123456U));
    assert(ga.postAcrLtcAndFlushInit(grMmio, 0x12345000ULL) == NNV_OK);
    assert(grMock.regs.find(GA10B_LTC_TSTG_SET_MGMT_3) == grMock.regs.end());
    assert(grMock.regs.find(GA10B_FB_NISO_FLUSH_SYSMEM_ADDR) == grMock.regs.end());
    uint32_t goldenSz = 0U, zcullSz = 0U;
    assert(ga.startFecsAndDiscoverGrCtxSize(grMmio, net, &goldenSz, &zcullSz, nullptr) == NNV_OK);
    assert(grMock.gpccsStartVal == 0x2U && grMock.fecsStartVal == 0x2U);
    assert(grMock.atFecsStart.find(GA10B_GR_ENGINE_CONFIG) == grMock.atFecsStart.end());
    assert(grMock.atFecsStart.find(GA10B_GR_FECS_HOST_INT_ENABLE) == grMock.atFecsStart.end());
    assert(grMock.atFecsStart.find(GA10B_GR_PD_NUM_TPC_PER_GPC(0U)) == grMock.atFecsStart.end());
    assert(grMock.atFecsStart.find(GA10B_GR_CWD_FS) == grMock.atFecsStart.end());
    assert(grMock.atFecsStart.find(GA10B_GR_INTR_NOTIFY_CTRL) == grMock.atFecsStart.end());
    assert(grMock.regs[GA10B_GR_GPFIFO_CTL] == 0x00010001U);
    assert(grMock.regs[GA10B_GR_INTR_EN] == 0x007901D3U);
    assert(grMock.regs[GA10B_GR_PD_NUM_TPC_PER_GPC(0U)] == 0x44U);
    assert(grMock.regs[GA10B_GR_DS_NUM_TPC_PER_GPC(0U)] == 0x44U);
    assert(grMock.regs[GA10B_GR_CWD_FS] == 0x0802U);
    assert(grMock.regs[GA10B_GR_CWD_GPC_TPC_ID(0U)] == 0x02120313U);
    assert(grMock.regs[GA10B_GR_CWD_GPC_TPC_ID(1U)] == 0x00100111U);
    assert(grMock.regs[GA10B_GR_CWD_SM_ID(0U)] == 0x01030507U);
    assert(grMock.regs[GA10B_GR_CWD_SM_ID(1U)] == 0x00020406U);
    assert(grMock.regs[GA10B_GR_RSTR2D_GPC_MAP(0U)] == 0x02008020U);
    assert(grMock.regs[GA10B_GR_RSTR2D_GPC_MAP(1U)] == 0x00000020U);
    assert(grMock.regs[GA10B_GR_RSTR2D_MAP_TABLE_CFG] == 0x0803U);
    assert(grMock.regs[GA10B_GR_GPCS_TPCS_TPCCS_TPC_EXCEPTION_EN] == 0x16U);
    assert(grMock.regs[GA10B_GR_GPCS_GPCCS_GPC_EXCEPTION_EN] == 0xFC0F603FU);
    assert(grMock.regs[GA10B_GR_GPCS_ROPS_ZROP_HWW_ESR] == 0xC0000000U);
    assert(grMock.regs[GA10B_GR_GPCS_ROPS_CROP_HWW_ESR] == 0xC0000000U);
    assert(grMock.regs[0x00409134U] == 0x00000140U && grMock.regs[0x0041bc98U] == 0x0000c242U);
    // Verify non-PES-aware TPC mapping with fallback {0x5, 0xA}:
    // GPC0 phys [0,1,2,3] -> [7,3,5,1], GPC1 phys [0,1,2,3] -> [6,2,4,0].
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(0U)] == 7U);
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(1U)] == 3U);
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(2U)] == 5U);
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(3U)] == 1U);
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(0U) + GA10B_GR_GPC_STRIDE] == 6U);
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(1U) + GA10B_GR_GPC_STRIDE] == 2U);
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(2U) + GA10B_GR_GPC_STRIDE] == 4U);
    assert(grMock.regs[GA10B_GR_GPC0_GPM_PD_SM_ID(3U) + GA10B_GR_GPC_STRIDE] == 0U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + 0U * GA10B_GR_TPC_IN_GPC_STRIDE] == 7U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + 1U * GA10B_GR_TPC_IN_GPC_STRIDE] == 3U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + 2U * GA10B_GR_TPC_IN_GPC_STRIDE] == 5U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + 3U * GA10B_GR_TPC_IN_GPC_STRIDE] == 1U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + GA10B_GR_GPC_STRIDE + 0U * GA10B_GR_TPC_IN_GPC_STRIDE] == 6U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + GA10B_GR_GPC_STRIDE + 1U * GA10B_GR_TPC_IN_GPC_STRIDE] == 2U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + GA10B_GR_GPC_STRIDE + 2U * GA10B_GR_TPC_IN_GPC_STRIDE] == 4U);
    assert(grMock.regs[GA10B_GR_GPC0_TPC0_SM_CFG + GA10B_GR_GPC_STRIDE + 3U * GA10B_GR_TPC_IN_GPC_STRIDE] == 0U);
    assert(grMock.regs.find(0x00400134U) == grMock.regs.end());
    assert(goldenSz == 0x20000U && zcullSz == 0x1000U);
    assert(grMock.regs[0x00402000U] == 0x48U && grMock.regs[0x0040200CU] == 0x51U);

    Ga10bGrGlobalCtx gctx{};
    gctx.circularVa = 0x100010000ULL; gctx.circularSize = GA10B_GR_BUNDLE_CB_SIZE;
    gctx.pagepoolVa = 0x100020000ULL; gctx.pagepoolSize = GA10B_GR_PAGEPOOL_CB_SIZE;
    gctx.attribVa   = 0x100040000ULL; gctx.attribSize   = GA10B_GR_ATTRIB_CB_SIZE;
    gctx.rtvVa      = 0x100140000ULL; gctx.rtvSize      = GA10B_GR_RTV_CB_SIZE;
    gctx.privAccessMapVa = 0x1001C0000ULL;
    gctx.goldenRaminPhys = 0x80000000ULL;
    gctx.goldenCtxHeaderVa = 0x100240000ULL;
    gctx.goldenGrCtxVa = 0x100250000ULL;
    gctx.goldenGrCtxBytes = 0x20000U;
    assert(ga.buildAndSaveGoldenGrCtx(grMmio, net, gctx, nullptr) == NNV_OK);
    assert(grMock.regs[GA10B_GR_GPCCS_CTXSW_RESET_CTL] == 0x00000A20U);
    assert(grMock.regs[GA10B_GR_RSTR2D_MAP_TABLE_CFG] == 0x0803U);
    assert(grMock.regs[GA10B_GR_RSTR2D_GPC_MAP(0U)] == 0x02008020U);
    assert(grMock.regs[GA10B_GR_RSTR2D_GPC_MAP(1U)] == 0x00000020U);
    assert(grMock.regs[GA10B_GR_CRSTR_MAP_TABLE_CFG] == 0x0803U);
    assert(grMock.regs[GA10B_GR_PPCS_WWDX_MAP_TABLE_CFG] == 0x0803U);
    assert(grMock.regs[GA10B_GR_PD_NUM_TPC_PER_GPC(0U)] == 0x44U);
    assert(grMock.regs[GA10B_GR_DS_NUM_TPC_PER_GPC(0U)] == 0x44U);
    assert(grMock.regs[GA10B_GR_CWD_FS] == 0x0802U);
    assert(grMock.regs[GA10B_GR_GPCS_MMU_NUM_ACTIVE_LTCS] == 2U);
    assert(grMock.regs[0x00401000U] == 0xBBBB0001U);
    assert(grMock.regs[GA10B_GR_PIPE_BUNDLE_CONFIG] == 0U);
    assert(grMock.regs[GA10B_GR_MME_SHADOW_RAM_INDEX] == (0x80000000U | 0x0200U));
    assert(grMock.regs[GA10B_GR_FECS_CURRENT_CTX] == 0U);
    assert(grMock.regs[GA10B_GR_GPCS_TPCS_TEX_RM_CB_0] == static_cast<uint32_t>(gctx.attribVa >> 12U));
    assert(grMock.regs[GA10B_GR_GPCS_TPCS_TEX_RM_CB_1] == (((gctx.attribSize / 128U) & 0x1FFFFFU) | 0x80000000U));

    // 5. Dynamic runlist target routing: 0xC797/0xC7C0 -> rlId=0 (with GR ctx), 0xC7B5 -> rlId=1.
    MockMem mctx;
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};
    NvidiaAcceleratorCore core;
    MockMmio rm;
    NvidiaMmioOps rMmio{&rm, MockMmio::rd, MockMmio::wr, MockMmio::delay};
    assert(core.attach(&ga, rMmio, ptAlloc, boOps));
    // Verify non-volatile coherent mapBo leaves GMMU_PTE_VOL_TRUE == 0 (L2 cached),
    // while explicit NNV_MEM_FLAG_VOLATILE sets GMMU_PTE_VOL_TRUE == 1 (L2 bypass).
    uint32_t cohBo = 0U, volBo = 0U;
    uint64_t cohVa = 0ULL, volVa = 0ULL;
    assert(core.memory().allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &cohBo, nullptr, nullptr) == NNV_OK);
    assert(core.memory().mapBo(cohBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &cohVa, nullptr) == NNV_OK);
    assert(core.memory().allocBo(4096U, NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE, NNV_PAGE_SIZE_4K, &volBo, nullptr, nullptr) == NNV_OK);
    assert(core.memory().mapBo(volBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE, &volVa, nullptr) == NNV_OK);
    auto readPdePa = [&](uint64_t tblPa, uint32_t idx) -> uint64_t {
        auto *w = static_cast<const uint32_t *>(mctx.pages.at(tblPa).ptr) + idx * 2U;
        return ((static_cast<uint64_t>(w[1]) << 24U) | ((w[0] >> 8U) & 0x00FFFFFFU)) << 12U;
    };
    auto readPteW0 = [&](uint64_t va) -> uint32_t {
        uint64_t pde2Pa = readPdePa(core.gmmu().rootPdbPhys(), static_cast<uint32_t>((va >> 47U) & 0x3ULL));
        uint64_t pde1Pa = readPdePa(pde2Pa, static_cast<uint32_t>((va >> 38U) & 0x1FFULL));
        uint64_t pde0Pa = readPdePa(pde1Pa, static_cast<uint32_t>((va >> 29U) & 0x1FFULL));
        auto *pde0W = static_cast<const uint32_t *>(mctx.pages.at(pde0Pa).ptr) + static_cast<uint32_t>((va >> 21U) & 0xFFULL) * 4U;
        uint64_t ptPa = ((static_cast<uint64_t>(pde0W[3]) << 24U) | ((pde0W[2] >> 8U) & 0x00FFFFFFU)) << 12U;
        auto *pteW = static_cast<const uint32_t *>(mctx.pages.at(ptPa).ptr) + static_cast<uint32_t>((va >> 12U) & 0x1FFULL) * 2U;
        return pteW[0];
    };
    uint32_t cohPte0 = readPteW0(cohVa);
    uint32_t volPte0 = readPteW0(volVa);
    assert((cohPte0 & GMMU_PTE_VALID_TRUE) != 0U && (cohPte0 & GMMU_PTE_APERTURE_SYSMEM_COH) == GMMU_PTE_APERTURE_SYSMEM_COH && (cohPte0 & GMMU_PTE_VOL_TRUE) == 0U);
    assert((volPte0 & GMMU_PTE_VALID_TRUE) != 0U && (volPte0 & GMMU_PTE_APERTURE_SYSMEM_COH) == GMMU_PTE_APERTURE_SYSMEM_COH && (volPte0 & GMMU_PTE_VOL_TRUE) != 0U);
    for (uint64_t goff = 0ULL; goff < NNV_AUTO_VA_GUARD_BYTES; goff += NNV_PAGE_SIZE_4K) {
        uint64_t gpa = 0ULL;
        assert(core.gmmu().translate(cohVa + 4096ULL + goff, &gpa));
        assert((readPteW0(cohVa + 4096ULL + goff) & GMMU_PTE_READ_ONLY_TRUE) != 0U);
        assert(core.gmmu().translate(volVa + 4096ULL + goff, &gpa));
        assert((readPteW0(volVa + 4096ULL + goff) & GMMU_PTE_READ_ONLY_TRUE) != 0U);
    }
    assert(!core.gmmu().translate(volVa + 4096ULL + NNV_AUTO_VA_GUARD_BYTES, nullptr));
    assert(core.memory().unmapBo(cohVa, 4096ULL) == NNV_OK);
    assert(!core.gmmu().translate(cohVa, nullptr) && !core.gmmu().translate(cohVa + 4096ULL, nullptr));
    assert(core.memory().freeBo(cohBo) == NNV_OK);
    assert(core.memory().unmapBo(volVa, 4096ULL) == NNV_OK);
    assert(!core.gmmu().translate(volVa, nullptr) && !core.gmmu().translate(volVa + 4096ULL, nullptr));
    assert(core.memory().freeBo(volBo) == NNV_OK);
    assert(ga.initFbHw(rMmio, 0x12AD57000ULL, 0x10AE79000ULL, 0x10A731000ULL) == NNV_OK);
    assert(rm.regs[GA10B_FB_NISO_FLUSH_SYSMEM_ADDR] == 0x012AD570U);
    assert(rm.regs[GA10B_FB_MMU_DEBUG_WR] == (0x2U | (0x0010AE79U << 4U)));
    assert(rm.regs[GA10B_FB_MMU_DEBUG_RD] == (0x2U | (0x0010A731U << 4U)));
    assert(rm.regs.find(GA10B_LTC_TSTG_SET_MGMT_3) == rm.regs.end());
    NvidiaRunlistTarget grT{true, 0U, 0U, 0x00C00000U, 0x00C20000U, 31U};
    NvidiaRunlistTarget ceT{true, 1U, 0U, 0x00C00400U, 0x00C22000U, 31U};
    core.channels().configureRunlistTargets(grT, ceT);
    std::vector<uint8_t> golden(4096U, 0x5AU);
    auto *goldenW = reinterpret_cast<uint32_t *>(golden.data());
    goldenW[0x08U / 4U] = 2U;
    goldenW[0xe4U / 4U] = 2U;
    goldenW[0xfcU / 4U] = 0x600dc0deU;
    goldenW[0x1fcU / 4U] = 0xfaceb00cU;
    core.channels().setGrGoldenContext(golden.data(), static_cast<uint32_t>(golden.size()), 0x1001C0000ULL);
    core.channels().setBar2EngMethodBufferPool(GA10B_BAR2_ENG_METHOD_VA_BASE, GA10B_ENG_METHOD_BUF_BYTES);

    uint32_t hCe = 0U, idCe = 0U, hGr = 0U, idGr = 0U, hComp = 0U, idComp = 0U;
    assert(core.channels().createChannel(0xC7B5U, 64U, 0U, &hCe, &idCe, nullptr, nullptr) == NNV_OK);
    // Verify BAR2 VM maps all 64 eng_method_buffer slots and GA10B_BAR2_FAULT_BUF_VA without overlap.
    {
        MockMem bar2Pool;
        GmmuPageAllocator bar2Alloc{&bar2Pool, MockMem::allocPage, MockMem::freePage};
        NvidiaGmmu bar2Gmmu;
        assert(bar2Gmmu.init(bar2Alloc, true, GA10B_BAR2_VA_START, GA10B_BAR2_VA_END));
        GmmuMapAttrs bar2Attrs{};
        bar2Attrs.coherent = true;
        bar2Attrs.vol = true;
        for (uint32_t ci = 0U; ci < NNV_MAX_CHANNELS; ++ci) {
            uint64_t va = GA10B_BAR2_ENG_METHOD_VA_BASE + static_cast<uint64_t>(ci) * GA10B_ENG_METHOD_BUF_BYTES;
            assert(va + GA10B_ENG_METHOD_BUF_BYTES <= GA10B_BAR2_FAULT_BUF_VA);
            assert(bar2Gmmu.mapRange(va, 0x20000000ULL + static_cast<uint64_t>(ci) * GA10B_ENG_METHOD_BUF_BYTES,
                                     GA10B_ENG_METHOD_BUF_BYTES, NNV_PAGE_SIZE_4K, bar2Attrs) == NNV_OK);
        }
        assert(bar2Gmmu.mapRange(GA10B_BAR2_FAULT_BUF_VA, 0x20400000ULL,
                                 GA10B_FAULT_BUF_BYTES, NNV_PAGE_SIZE_4K, bar2Attrs) == NNV_OK);
        uint64_t fbPa = 0ULL;
        assert(bar2Gmmu.translate(GA10B_BAR2_FAULT_BUF_VA, &fbPa) && fbPa == 0x20400000ULL);
    }
    assert(core.channels().createChannel(0xC797U, 64U, 0U, &hGr, &idGr, nullptr, nullptr) == NNV_OK);
    assert(core.channels().createChannel(0xC7C0U, 64U, 0U, &hComp, &idComp, nullptr, nullptr) == NNV_OK);
    const NvidiaChannelSlot *sCe = core.channels().findChannel(hCe);
    const NvidiaChannelSlot *sGr = core.channels().findChannel(hGr);
    const NvidiaChannelSlot *sComp = core.channels().findChannel(hComp);
    assert(sCe->runlistId == 1U && sCe->grCtxBo == 0U);
    assert(sGr->runlistId == 0U && sGr->grCtxBo != 0U && sGr->ctxHeaderGpuVa != 0ULL);
    assert(sComp->runlistId == 0U && sComp->grCtxBo != 0U);
    assert(rm.regs[0x00C22000U + GA10B_CHRAM_CHANNEL(idCe)] == GA10B_CHRAM_UPDATE_ENABLE);
    assert(rm.regs[0x00C20000U + GA10B_CHRAM_CHANNEL(idGr)] == GA10B_CHRAM_UPDATE_ENABLE);
    assert(rm.regs[0x00C00400U + GA10B_RUNLIST_SUBMIT] == 2U);
    assert(rm.regs[0x00C00000U + GA10B_RUNLIST_SUBMIT] == 4U);
    auto *grCtxCopy = static_cast<uint8_t *>(core.memory().findBo(sGr->grCtxBo)->cpuVirt);
    auto *grCtxW = reinterpret_cast<uint32_t *>(grCtxCopy);
    assert(grCtxCopy[0] == 0x5AU && grCtxCopy[4095] == 0x5AU);
    assert(grCtxW[0x08U / 4U] == 2U && grCtxW[0xe4U / 4U] == 2U);
    assert(grCtxW[0xfcU / 4U] == 0x600dc0deU && grCtxW[0x1fcU / 4U] == 0xfaceb00cU);
    assert(grCtxW[0x1cU / 4U] == 1U && grCtxW[0xa0U / 4U] == 2U && grCtxW[0x84U / 4U] == 1U);
    assert(grCtxW[0xa4U / 4U] == 0x001C0000U && grCtxW[0xa8U / 4U] == 1U);
    assert(grCtxW[0x14U / 4U] == static_cast<uint32_t>(sGr->patchCtxGpuVa));
    auto *grRaminW = static_cast<uint32_t *>(core.memory().findBo(sGr->raminBo)->cpuVirt);
    uint64_t expectMb = GA10B_BAR2_ENG_METHOD_VA_BASE + static_cast<uint64_t>(sGr->hwChannelId) * GA10B_ENG_METHOD_BUF_BYTES;
    assert(grRaminW[136U] == static_cast<uint32_t>(expectMb) && grRaminW[137U] == static_cast<uint32_t>(expectMb >> 32U));
    // Simulate active channel on PBDMA+engine (0xC6) before teardown -> must TSG-preempt, clear CHRAM, and avoid reusing hwChid.
    rm.regs[0x00C20000U + GA10B_CHRAM_CHANNEL(idGr)] = 0x000000C6U;
    assert(core.channels().destroyChannel(hGr) == NNV_OK);
    assert(rm.regs[0x00C00000U + GA10B_RUNLIST_PREEMPT] == (GA10B_RUNLIST_PREEMPT_TYPE_TSG | idGr));
    assert(rm.regs[0x00C20000U + GA10B_CHRAM_CHANNEL(idGr)] == 0U);
    assert(rm.regs[0x00C00000U + GA10B_RUNLIST_SUBMIT] == 2U);
    uint32_t hGr2 = 0U, idGr2 = 0U;
    assert(core.channels().createChannel(0xC797U, 64U, 0U, &hGr2, &idGr2, nullptr, nullptr) == NNV_OK);
    assert(idGr2 != idGr);
    assert(core.channels().destroyChannel(hGr2) == NNV_OK);
    assert(core.channels().destroyChannel(hComp) == NNV_OK);
    assert(rm.regs[0x00C00000U + GA10B_RUNLIST_SUBMIT] == 0U);
    assert(core.channels().destroyChannel(hCe) == NNV_OK);
    core.detach();
    std::printf("[PASS] test_gr0_golden_ctx_and_routing\n");
}

static void testLsPmuNextCoreAndPtcb() {
    HalGa10b ga;

    // 1. 3-item [PMU_NEXT_CORE(13), GPCCS(3), FECS(2)] WPR blob layout.
    Ga10bFalconNextCoreUcodeDesc nd{};
    nd.version = 6U;
    nd.bootloaderOffset = 0x7000U;
    nd.bootloaderSize = 0x13f0U;
    nd.bootloaderParamOffset = 0x83f0U;
    nd.bootloaderParamSize = 0x10U;
    nd.nextCoreElfOffset = 0x8400U;
    nd.nextCoreElfSize = 0x21880U;
    nd.isMonitorEnabled = 1U;
    std::vector<uint8_t> pmuImg(0x2a000U, 0x33U);
    std::vector<uint8_t> sig(GA10B_LSF_UCODE_DESC_WRAPPER_B, 0x00U);
    uint32_t binVer = 0x42U;
    std::memcpy(sig.data() + 8U + 2168U, &binVer, 4U);
    std::vector<uint8_t> bl(272U, 0x44U);
    uint32_t blDesc[4] = {0U, 256U, 0x3800U, 0x3800U};
    std::memcpy(bl.data(), blDesc, sizeof(blDesc));
    std::vector<uint8_t> code(512U, 0x55U);
    std::vector<uint8_t> data(256U, 0x66U);

    Ga10bNonSafetyLsfItem items[3]{};
    items[0].falconId = GA10B_FALCON_ID_PMU_NEXT_CORE;
    items[0].isPrivLoad = false;
    items[0].lazyBootstrap = false;
    items[0].sigFw = sig.data();
    items[0].sigFwSize = static_cast<uint32_t>(sig.size());
    items[0].isNextCore = true;
    items[0].nextCoreDesc = reinterpret_cast<const uint8_t *>(&nd);
    items[0].nextCoreDescSize = static_cast<uint32_t>(sizeof(nd));
    items[0].nextCoreImage = pmuImg.data();
    items[0].nextCoreImageSize = static_cast<uint32_t>(pmuImg.size());
    items[1] = {GA10B_FALCON_ID_GPCCS, true, true, bl.data(), 272U, code.data(), 512U, data.data(), 256U, sig.data(), 2248U};
    items[2] = {GA10B_FALCON_ID_FECS, false, true, bl.data(), 272U, code.data(), 512U, data.data(), 256U, sig.data(), 2248U};

    std::vector<uint8_t> blob(512U * 1024U, 0U);
    uint32_t blobSz = 0U;
    assert(HalGa10b::buildNonSafetyLsfWprBlob(0x1049000000ULL, items, 3U, blob.data(), blob.size(), &blobSz) == NNV_OK);
    Ga10bLsfWprHeader wh[4]{};
    std::memcpy(wh, blob.data(), sizeof(wh));
    assert(wh[0].falconId == 13U && wh[0].lazyBootstrap == 0U && wh[0].binVersion == 0x42U);
    assert(wh[1].falconId == 3U  && wh[1].lazyBootstrap == 1U);
    assert(wh[2].falconId == 2U  && wh[2].lazyBootstrap == 1U);
    assert(wh[3].falconId == 0xFFFFFFFFU);
    Ga10bLsfLsbHeaderV1 lsb0{};
    std::memcpy(&lsb0, blob.data() + wh[0].lsbOffset, sizeof(lsb0));
    uint32_t patchedFid = 0U;
    std::memcpy(&patchedFid, lsb0.signature + 8U, 4U);
    assert(patchedFid == 13U);
    assert(lsb0.ucodeOff == 0x1000U);
    assert(lsb0.ucodeSize == 0x8400U);
    assert(lsb0.dataSize == 0x21c00U);
    assert(lsb0.blDataOff == 0x2b000U && lsb0.blDataSize == 256U);
    assert(lsb0.blCodeSize == 0U && lsb0.appCodeSize == 0U && lsb0.flags == 0U);
    // Reserve 0x8000 bytes after PMU blData -> GPCCS LSB starts at 0x2b000 + 0x100 + 0x8000 = 0x33100.
    assert(wh[1].lsbOffset == 0x33100U);
    assert(blob[lsb0.ucodeOff] == 0x33U && blob[lsb0.ucodeOff + pmuImg.size() - 1U] == 0x33U);
    assert(blobSz > wh[2].lsbOffset);

    // 2. Ga10bPmuBootParams layout + super-surface header VA programming.
    std::vector<uint8_t> ss(GA10B_PMU_SUPER_SURFACE_DMA_BYTES, 0U);
    Ga10bPmuBootParams bp{};
    HalGa10b::buildPmuBootParams(&bp, 0x90000000ULL, 8192U, GA10B_PMU_SUPER_SURFACE_VA,
                                 GA10B_PMU_SUPER_SURFACE_BYTES, 0x80005000ULL, ss.data(),
                                 GA10B_PMU_TRACE_BUF_VA, GA10B_PMU_TRACE_BUF_BYTES);
    assert(bp.bl.bootType == 0x4E56524DU && bp.bl.size == 168U && bp.bl.version == 1U);
    assert(bp.rtos.coreDumpPhys == 0x90000000ULL && bp.rtos.coreDumpSize == 8192U);
    assert(bp.cmdLineArgs.cpuFreqHz == 204000000U);
    // Offset 124..135 (`cmdLineArgs.gc6Ctx` / `args_v5.nvgpu_trace_buf`).
    assert(bp.cmdLineArgs.gc6Ctx.lo == 0x00010000U);
    assert(bp.cmdLineArgs.gc6Ctx.hi == 0xA0000000U);
    assert(bp.cmdLineArgs.gc6Ctx.params == 0x20004000U);
    uint32_t tbRaw[3]{};
    std::memcpy(tbRaw, reinterpret_cast<const uint8_t *>(&bp) + 124U, sizeof(tbRaw));
    assert(tbRaw[0] == 0x00010000U && tbRaw[1] == 0xA0000000U && tbRaw[2] == 0x20004000U);
    assert(bp.cmdLineArgs.superSurface.lo == 0x00100000U);
    assert(bp.cmdLineArgs.superSurface.hi == 0xA0000000U);
    assert(bp.cmdLineArgs.superSurface.params == (GA10B_PMU_SUPER_SURFACE_BYTES | (1U << 29U)));
    assert(bp.cmdLineArgs.ctxBindAddr == (0x00080005U | 0x60000000U));
    uint32_t hdrVaLo = 0U, hdrVaHi = 0U;
    std::memcpy(&hdrVaLo, ss.data() + GA10B_PMU_SS_HDR_ADDR_OFF, 4U);
    std::memcpy(&hdrVaHi, ss.data() + GA10B_PMU_SS_HDR_ADDR_OFF + 4U, 4U);
    assert(hdrVaLo == 0x00100000U && hdrVaHi == 0U);

    // 3. Mock MMIO PTCB handshake: PMU_INIT -> ACR_INIT_WPR_REGION -> ACR_BOOTSTRAP_GR_FALCONS.
    struct PmuMock {
        uint8_t *ss = nullptr;
        uint32_t cmdHead = 0U;
        uint32_t msgHead = 1U;
        uint32_t msgTail = 0U;
        uint32_t irqStat = GA10B_PPWR_FALCON_IRQSTAT_SWGEN0;
        uint32_t hwcfg2Toggle = 0U;
        std::map<uint32_t, uint32_t> regs;
        std::vector<uint32_t> sentFuncs;
        static uint32_t rd(void *c, uint32_t, uint32_t off) {
            auto *m = static_cast<PmuMock *>(c);
            if (off == GA10B_PPWR_FALCON2_BASE + GA10B_PRISCV_BR_RETCODE) return 3U;
            if (off == GA10B_PPWR_FALCON_BASE + GA10B_FALCON_HWCFG2) {
                return ((m->hwcfg2Toggle++ % 3U) == 0U) ? (1U << 13U) : 0U;
            }
            if (off == GA10B_PPWR_FALCON_IRQSTAT) return m->irqStat;
            if (off == GA10B_PPWR_PMU_MSGQ_HEAD) return m->msgHead;
            if (off == GA10B_PPWR_PMU_MSGQ_TAIL) return m->msgTail;
            if (off == GA10B_PPWR_PMU_QUEUE_HEAD(0U)) return m->cmdHead;
            return m->regs[off];
        }
        static void wr(void *c, uint32_t, uint32_t off, uint32_t val) {
            auto *m = static_cast<PmuMock *>(c);
            m->regs[off] = val;
            if (off == GA10B_PPWR_FALCON_IRQSCLR) m->irqStat &= ~val;
            if (off == GA10B_PPWR_PMU_MSGQ_TAIL) m->msgTail = val;
            if (off == GA10B_PPWR_PMU_QUEUE_HEAD(0U)) {
                uint32_t slot = m->cmdHead;
                m->cmdHead = val;
                Ga10bPmuRpcHeader req{};
                std::memcpy(&req, m->ss + GA10B_PMU_SS_PTCB_CMDQ_OFF + slot * GA10B_PMU_FBQ_ELEMENT_BYTES, sizeof(req));
                assert(req.unitId == GA10B_PMU_UNIT_ACR && req.taskId == 0x19U);
                m->sentFuncs.push_back(req.function);
                if (req.function == GA10B_PMU_RPC_ACR_INIT_WPR) {
                    Ga10bPmuRpcAcrInitWprRegion r{};
                    std::memcpy(&r, m->ss + GA10B_PMU_SS_PTCB_CMDQ_OFF + slot * GA10B_PMU_FBQ_ELEMENT_BYTES, 24U);
                    assert(req.rpcSize == 0U && r.wprRegionId == 1U && r.wprOffset == 0U);
                } else if (req.function == GA10B_PMU_RPC_ACR_BOOT_GR) {
                    Ga10bPmuRpcAcrBootstrapGrFalcons r{};
                    std::memcpy(&r, m->ss + GA10B_PMU_SS_PTCB_CMDQ_OFF + slot * GA10B_PMU_FBQ_ELEMENT_BYTES, 36U);
                    assert(req.rpcSize == 0U && r.falconIdMask == ((1U << 2U) | (1U << 3U)) && r.flags == 0U);
                }
                // Post an unrelated event first, then the real response to verify MSGQ drain loop.
                Ga10bPmuRpcHeader noise{};
                noise.unitId = 0x05U;
                std::memcpy(m->ss + GA10B_PMU_SS_PTCB_MSGQ_OFF + m->msgHead * GA10B_PMU_FBQ_ELEMENT_BYTES, &noise, sizeof(noise));
                m->msgHead = (m->msgHead + 1U) % GA10B_PMU_FBQ_NUM_ELEMENTS;
                Ga10bPmuRpcHeader resp = req;
                resp.flags = GA10B_PMU_RPC_FLAG_RESPONSE;
                resp.flcnStatus = 0U;
                std::memcpy(m->ss + GA10B_PMU_SS_PTCB_MSGQ_OFF + m->msgHead * GA10B_PMU_FBQ_ELEMENT_BYTES, &resp, sizeof(resp));
                m->msgHead = (m->msgHead + 1U) % GA10B_PMU_FBQ_NUM_ELEMENTS;
                m->irqStat |= GA10B_PPWR_FALCON_IRQSTAT_SWGEN0;
            }
        }
    } pm;
    pm.ss = ss.data();
    // Seed PMU_INIT message in MSGQ[0] (offset 0x8800).
    Ga10bPmuRpcHeader initMsg{};
    initMsg.unitId = GA10B_PMU_UNIT_INIT_DGPU;
    initMsg.function = 0x00U;
    std::memcpy(ss.data() + GA10B_PMU_SS_PTCB_MSGQ_OFF, &initMsg, sizeof(initMsg));

    NvidiaMmioOps pmMmio{&pm, PmuMock::rd, PmuMock::wr, MockMmio::delay};
    uint32_t br = 0U, rpcSt = 0xFFU, failStep = 99U;
    assert(ga.bootstrapLsPmuAndGrFalcons(pmMmio, 0x88001000ULL, ss.data(), 50U, &br, &rpcSt, &failStep) == NNV_OK);
    assert(br == 3U && rpcSt == 0U && failStep == 0U);
    assert(pm.regs[0x0010a134U] == 0x00040140U && pm.regs[0x0010aa70U] == 0x00000045U);
    assert(pm.regs[GA10B_PPWR_FALCON_BASE + GA10B_FALCON_MAILBOX0] == 0x88001000U);
    assert(pm.regs[GA10B_PPWR_FALCON_BASE + GA10B_FALCON_MAILBOX1] == 0x80600000U);
    assert(pm.regs[GA10B_PPWR_FALCON2_BASE + GA10B_PRISCV_CPUCTL] == 0x1U);
    assert(pm.sentFuncs.size() == 2U && pm.sentFuncs[0] == 0x00U && pm.sentFuncs[1] == 0x03U);
    assert(pm.msgTail == pm.msgHead && pm.irqStat == 0U);
    std::printf("[PASS] test_ls_pmu_next_core_and_ptcb\n");
}

static void testPhaseDImportSyncCleanupAndScale() {
    MockMem mctx;
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};
    MockMmio rm;
    NvidiaMmioOps rMmio{&rm, MockMmio::rd, MockMmio::wr, MockMmio::delay};
    HalGa10b ga;
    auto *core = new NvidiaAcceleratorCore();
    assert(core->attach(&ga, rMmio, ptAlloc, boOps));
    assert(NATIVE_NV_OPEN_TYPE_METAL == 0x4E56U);
    assert(NATIVE_NV_BO_MEM_TYPE_FLAG == 0x80000000U);
    assert(NNV_SEL_MAX == 14);
    assert(NNV_SEL_SET_PRIORITY == 13);

    // 0. Verify allocBoEx backingObj passthrough on both fence page and owned BO.
    static uint32_t dummyFenceBacking = 0xF00DU;
    static uint32_t dummyBoBacking = 0xBEEFU;
    uint32_t backingIdx = 0U;
    NvidiaBoBackingOps boOpsEx{
        &mctx, MockMem::allocBo, MockMem::freeBo,
        [](void *ctx, size_t bytes, size_t align, uint64_t *physOut, void **cpuOut, void **backingObjOut) -> bool {
            if (!MockMem::allocBo(ctx, bytes, align, physOut, cpuOut)) return false;
            *backingObjOut = &dummyBoBacking;
            return true;
        }};
    boOpsEx.ctx = &mctx;
    (void)backingIdx;
    auto *coreEx = new NvidiaAcceleratorCore();
    assert(coreEx->attach(&ga, rMmio, ptAlloc, boOpsEx));
    assert(coreEx->memory().fencePageBackingObj() == &dummyBoBacking);
    uint32_t exBo = 0U;
    assert(coreEx->memory().allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &exBo, nullptr, nullptr, 7U) == NNV_OK);
    assert(coreEx->memory().findBo(exBo)->backingObj == &dummyBoBacking);
    NativeNvidiaDebugLogReq dreq{};
    dreq.hdr = {NATIVE_NV_ABI_VERSION, NNV_SEL_DEBUG_LOG, sizeof(dreq), 0U};
    std::snprintf(dreq.message, sizeof(dreq.message), "hello boot24");
    size_t dOut = 0U;
    assert(coreEx->client().dispatchForClient(7U, NNV_SEL_DEBUG_LOG, &dreq, sizeof(dreq), nullptr, &dOut) == NNV_OK);
    assert(dOut == 0U);
    dreq.hdr.abiVersion = 99U;
    assert(coreEx->client().dispatchForClient(7U, NNV_SEL_DEBUG_LOG, &dreq, sizeof(dreq), nullptr, &dOut) == NNV_ERR_VERSION_MISMATCH);
    (void)dummyFenceBacking;
    coreEx->memory().freeAllForClient(7U);
    coreEx->detach();
    delete coreEx;

    // 1. importExternalPages scatter-gather mapping (coherent + volatile) + releaseCb on freeBo.
    uint32_t releaseCalls = 0U;
    auto relCb = [](void *ctx, void *, uint64_t sz) {
        assert(sz == 12288ULL);
        ++(*static_cast<uint32_t *>(ctx));
    };
    std::vector<uint8_t> userBacking(12288U, 0xABU);
    const uint64_t sgPages[3] = {0x0000000200010000ULL, 0x0000000200050000ULL, 0x0000000200090000ULL};
    uint32_t impBo = 0U;
    uint64_t impVa = 0ULL, impLen = 0ULL;
    assert(core->memory().importExternalPages(sgPages, 3U, userBacking.data(), NNV_MEM_FLAG_USER_VISIBLE,
                                              1U, &releaseCalls, relCb, &impBo, &impVa, &impLen) == NNV_OK);
    assert(impLen == 12288ULL);
    assert(core->gmmu().takeTlbDirty());
    uint64_t pa = 0ULL;
    bool coh = false;
    assert(core->gmmu().translate(impVa + 0U, &pa, nullptr, &coh) && pa == sgPages[0] && coh);
    assert(core->gmmu().translate(impVa + 4096ULL, &pa, nullptr, &coh) && pa == sgPages[1] && coh);
    assert(core->gmmu().translate(impVa + 8192ULL, &pa, nullptr, &coh) && pa == sgPages[2] && coh);
    auto readPteW0ForGmmu = [&](uint64_t va) -> uint32_t {
        auto readPde = [&](uint64_t tblPa, uint32_t idx) -> uint64_t {
            auto *w = static_cast<const uint32_t *>(mctx.pages.at(tblPa).ptr) + idx * 2U;
            return ((static_cast<uint64_t>(w[1]) << 24U) | ((w[0] >> 8U) & 0x00FFFFFFU)) << 12U;
        };
        uint64_t pde2Pa = readPde(core->gmmu().rootPdbPhys(), static_cast<uint32_t>((va >> 47U) & 0x3ULL));
        uint64_t pde1Pa = readPde(pde2Pa, static_cast<uint32_t>((va >> 38U) & 0x1FFULL));
        uint64_t pde0Pa = readPde(pde1Pa, static_cast<uint32_t>((va >> 29U) & 0x1FFULL));
        auto *pde0W = static_cast<const uint32_t *>(mctx.pages.at(pde0Pa).ptr) + static_cast<uint32_t>((va >> 21U) & 0xFFULL) * 4U;
        uint64_t ptPa = ((static_cast<uint64_t>(pde0W[3]) << 24U) | ((pde0W[2] >> 8U) & 0x00FFFFFFU)) << 12U;
        auto *pteW = static_cast<const uint32_t *>(mctx.pages.at(ptPa).ptr) + static_cast<uint32_t>((va >> 12U) & 0x1FFULL) * 2U;
        return pteW[0];
    };
    for (uint64_t goff = 0ULL; goff < NNV_AUTO_VA_GUARD_BYTES; goff += NNV_PAGE_SIZE_4K) {
        assert(core->gmmu().translate(impVa + impLen + goff, &pa, nullptr, &coh) && coh);
        uint32_t gpte0 = readPteW0ForGmmu(impVa + impLen + goff);
        assert((gpte0 & GMMU_PTE_VALID_TRUE) != 0U && (gpte0 & GMMU_PTE_READ_ONLY_TRUE) != 0U);
    }
    assert(!core->gmmu().translate(impVa + impLen + NNV_AUTO_VA_GUARD_BYTES, &pa));

    // 2. Ownership enforcement + NNV_SEL_SYNC_BO + NNV_SEL_IMPORT_USER_RANGE host stub.
    NativeNvidiaSyncBoReq sreq{};
    sreq.hdr = {NATIVE_NV_ABI_VERSION, NNV_SEL_SYNC_BO, sizeof(sreq), 0U};
    sreq.boHandle = impBo;
    sreq.syncFlags = NNV_SYNC_FLAG_FOR_GPU | NNV_SYNC_FLAG_FOR_CPU;
    sreq.offsetBytes = 0ULL;
    sreq.lengthBytes = 4096ULL;
    NativeNvidiaSyncBoResp sresp{};
    size_t outLen = sizeof(sresp);
    assert(core->client().dispatchForClient(2U, NNV_SEL_SYNC_BO, &sreq, sizeof(sreq), &sresp, &outLen) == NNV_ERR_NOT_FOUND);
    outLen = sizeof(sresp);
    assert(core->client().dispatchForClient(1U, NNV_SEL_SYNC_BO, &sreq, sizeof(sreq), &sresp, &outLen) == NNV_OK);
    assert(sresp.status == NNV_OK);
    sreq.syncFlags = 0U;
    outLen = sizeof(sresp);
    assert(core->client().dispatchForClient(1U, NNV_SEL_SYNC_BO, &sreq, sizeof(sreq), &sresp, &outLen) == NNV_ERR_INVALID_ARG);

    NativeNvidiaImportUserRangeReq ireq{};
    ireq.hdr = {NATIVE_NV_ABI_VERSION, NNV_SEL_IMPORT_USER_RANGE, sizeof(ireq), 0U};
    NativeNvidiaImportUserRangeResp iresp{};
    outLen = sizeof(iresp);
    assert(core->client().dispatchForClient(1U, NNV_SEL_IMPORT_USER_RANGE, &ireq, sizeof(ireq), &iresp, &outLen) == NNV_ERR_UNSUPPORTED);
    assert(iresp.status == NNV_ERR_UNSUPPORTED);

    // Verify imported BO cannot be double-mapped via mapBo and frees cleanly with releaseCb.
    uint64_t dummyVa = 0ULL;
    assert(core->memory().mapBo(impBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, 0U, &dummyVa, nullptr, 1U, true) == NNV_ERR_UNSUPPORTED);
    assert(core->memory().freeBo(impBo, 2U, true) == NNV_ERR_NOT_FOUND);
    assert(core->memory().freeBo(impBo, 1U, true) == NNV_OK);
    assert(releaseCalls == 1U);
    assert(!core->gmmu().translate(impVa, &pa));
    assert(!core->gmmu().translate(impVa + impLen, &pa));

    // 3. Per-client channel + BO + imported BO cleanup leaves other client intact.
    uint32_t c1Bo = 0U, c2Bo = 0U, c1Imp = 0U, c1Ch = 0U, c2Ch = 0U;
    uint64_t c1ImpVa = 0ULL, c1Va = 0ULL, c2Va = 0ULL;
    assert(core->memory().allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &c1Bo, nullptr, nullptr, 10U) == NNV_OK);
    assert(core->memory().mapBo(c1Bo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &c1Va, nullptr, 10U, true) == NNV_OK);
    assert(core->memory().importExternalPages(sgPages, 3U, userBacking.data(), 0U, 10U,
                                              &releaseCalls, relCb, &c1Imp, &c1ImpVa, nullptr) == NNV_OK);
    assert(core->channels().createChannel(0xC7B5U, 64U, 0U, &c1Ch, nullptr, nullptr, nullptr, 10U) == NNV_OK);
    assert(core->memory().allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &c2Bo, nullptr, nullptr, 20U) == NNV_OK);
    assert(core->memory().mapBo(c2Bo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &c2Va, nullptr, 20U, true) == NNV_OK);
    assert(core->channels().createChannel(0xC7B5U, 64U, 1U, &c2Ch, nullptr, nullptr, nullptr, 20U) == NNV_OK);

    core->channels().destroyAllForClient(10U);
    core->memory().freeAllForClient(10U);
    assert(releaseCalls == 2U);
    assert(!core->channels().findChannel(c1Ch) && core->channels().findChannel(c2Ch));
    assert(!core->memory().findBo(c1Bo) && !core->memory().findBo(c1Imp) && core->memory().findBo(c2Bo));
    assert(!core->gmmu().translate(c1Va, &pa) && core->gmmu().translate(c2Va, &pa));

    // Verify PTE_VOL == 0 for non-volatile coherent BOs and PTE_VOL == 1 for explicit volatile BOs.
    {
        uint32_t cBo = 0U, vBo = 0U;
        uint64_t cVa = 0ULL, vVa = 0ULL;
        const uint64_t testPa[1] = {0x0000000200100000ULL};
        assert(core->memory().importExternalPages(testPa, 1U, userBacking.data(), NNV_MEM_FLAG_COHERENT,
                                                  1U, nullptr, nullptr, &cBo, &cVa, nullptr) == NNV_OK);
        assert(core->memory().importExternalPages(testPa, 1U, userBacking.data(), NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE,
                                                  1U, nullptr, nullptr, &vBo, &vVa, nullptr) == NNV_OK);
        assert((core->memory().findBo(cBo)->memFlags & NNV_MEM_FLAG_VOLATILE) == 0U);
        assert((core->memory().findBo(vBo)->memFlags & NNV_MEM_FLAG_VOLATILE) != 0U);
        assert(core->memory().freeBo(cBo, 1U, true) == NNV_OK);
        assert(core->memory().freeBo(vBo, 1U, true) == NNV_OK);
    }

    // Verify configureCbc, flushL2, LTC L2 bypass clear, TEX_RM_CB_0/1, and build3dClearAndSem64Pushbuf.
    {
        rm.regs[GA10B_LTC_TSTG_SET_MGMT_2] = GA10B_LTC_TSTG_SET_MGMT_2_L2_BYPASS | 0x42U;
        assert(ga.configureFbAtomicMode(rMmio) == NNV_OK);
        assert((rm.regs[GA10B_LTC_TSTG_SET_MGMT_2] & GA10B_LTC_TSTG_SET_MGMT_2_L2_BYPASS) == 0U);
        assert((rm.regs[GA10B_LTC_TSTG_SET_MGMT_2] & 0x42U) == 0x42U);

        uint32_t cbcMax = 0U;
        assert(ga.configureCbc(rMmio, 0x0000000100100000ULL, 256U * 1024U, 512U, &cbcMax) == NNV_OK);
        assert(rm.regs[GA10B_FB_MMU_CBC_TOP] == (256U * 1024U) / 4096U);
        assert(rm.regs[GA10B_FB_MMU_CBC_BASE] == 0x0000000100100000ULL / 4096U);
        assert(cbcMax == (GA10B_FB_MMU_CBC_MAX_SAFE | 512U));
        assert(rm.regs[GA10B_LTC_CBC_CTRL2] == 0U && rm.regs[GA10B_LTC_CBC_CTRL3] == 511U);
        assert(ga.configureCbc(rMmio, 0x1001000ULL, 256U * 1024U, 512U) == NNV_ERR_INVALID_ARG);
        assert(ga.flushL2(rMmio, true) == NNV_OK);
        assert(rm.regs[GA10B_FLUSH_L2_FLUSH_DIRTY] == 1U);
        assert(rm.regs[GA10B_FLUSH_L2_SYSTEM_INVALIDATE] == 1U);

        const uint32_t clrBits[4] = {0x3e800000U, 0x3f000000U, 0x3f400000U, 0x3f800000U};
        uint32_t pb[128]{};
        uint32_t pbWords = 0U;
        assert(HalGa10b::build3dClearAndSem64Pushbuf(
                   pb, 128U, 0x102000000ULL, 256U, 64U, 64U, clrBits, 0x103000000ULL, 0x55ULL, &pbWords) == NNV_OK);
        assert(pbWords > 40U && pbWords <= 104U);
        assert(pb[0] == ((1U << 29U) | (1U << 16U) | (0U << 13U)) && pb[1] == 0xC797U);
        // Walk every packet header and verify exact clc797.h method offsets (catching 0x0244/0x0ff0/0x036c typos).
        auto isAllowedMthd = [](uint32_t m) -> bool {
            if (m == 0x0244U || m == 0x0ff0U || m == 0x036cU) return false;
            if (m >= 0x19e0U && m <= 0x19fcU) return true;
            if (m >= 0x0850U && m <= 0x09d0U && ((m - 0x0810U) % 64U) == 0U) return true;
            if (m >= 0x0800U && m <= 0x0820U) return true;
            if (m >= 0x0e00U && m <= 0x0e08U) return true;
            if (m >= 0x0d6cU && m <= 0x0d70U) return true;
            if (m >= 0x0d80U && m <= 0x0d8cU) return true;
            if (m >= 0x0158U && m <= 0x0168U) return true;
            switch (m) {
                case 0x0000U: case 0x0310U: case 0x19ccU: case 0x0218U: case 0x10fcU:
                case 0x1290U: case 0x12d8U: case 0x12dcU: case 0x0facU: case 0x0f90U:
                case 0x121cU: case 0x1a00U: case 0x1538U: case 0x0ff4U: case 0x0ff8U:
                case 0x194cU: case 0x1944U: case 0x10f8U: case 0x19d0U:
                    return true;
                default:
                    return false;
            }
        };
        uint32_t cur = 0U;
        bool sawSpa = false, sawCtSel = false, sawScissor = false, sawClearVal = false, sawClipH = false, sawClipV = false, sawZtSel = false;
        while (cur < pbWords) {
            uint32_t hdr = pb[cur++];
            assert((hdr >> 29U) == 1U && ((hdr >> 13U) & 0x7U) == GA10B_SUBCH_3D);
            uint32_t cnt = (hdr >> 16U) & 0x1FFFU;
            uint32_t baseMthd = (hdr & 0xFFFU) << 2U;
            assert(cnt > 0U && cur + cnt <= pbWords);
            for (uint32_t k = 0U; k < cnt; ++k) {
                uint32_t m = baseMthd + k * 4U;
                assert(isAllowedMthd(m));
                if (m == 0x0310U) sawSpa = true;
                if (m == 0x121cU) sawCtSel = true;
                if (m == 0x0e00U) sawScissor = true;
                if (m == 0x0d80U) sawClearVal = true;
                if (m == 0x0ff4U) sawClipH = true;
                if (m == 0x0ff8U) sawClipV = true;
                if (m == 0x1538U) sawZtSel = true;
            }
            cur += cnt;
        }
        assert(cur == pbWords && sawSpa && sawCtSel && sawScissor && sawClearVal && sawClipH && sawClipV && sawZtSel);
    }

    // 4. Verify 4096-BO capacity (allocate up to table full and free cleanly).
    std::vector<uint32_t> bulkBos;
    uint32_t liveBefore = core->memory().liveBoCount();
    assert(NNV_MAX_BOS == 4096U && NNV_MAX_MAPPINGS == 4096U && NNV_MAX_CHANNELS == 64U);
    for (uint32_t i = liveBefore; i < NNV_MAX_BOS; ++i) {
        uint32_t h = 0U;
        assert(core->memory().allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &h, nullptr, nullptr, 30U) == NNV_OK);
        bulkBos.push_back(h);
    }
    uint32_t overflowBo = 0U;
    assert(core->memory().allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &overflowBo, nullptr, nullptr, 30U) == NNV_ERR_NO_MEMORY);
    assert(core->memory().liveBoCount() == NNV_MAX_BOS);
    core->memory().freeAllForClient(30U);
    assert(core->memory().liveBoCount() == liveBefore);

    core->channels().destroyAllForClient(20U);
    core->memory().freeAllForClient(20U);
    core->detach();
    delete core;
    assert(mctx.pages.empty());
    std::printf("[PASS] test_phase_d_import_sync_cleanup_and_scale\n");
}

static void testNonStallInterruptTreeAndWaitSemAbi() {
    MockMem mctx;
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};
    MockMmio mm;
    NvidiaMmioOps mmio{&mm, MockMmio::rd, MockMmio::wr, MockMmio::delay};
    HalGa10b ga;

    // Seed GA10B POR non-stall notify vectors:
    // base=0, GR0 POR vector=16 (intrId=16), LCE0 (GRCE) POR vector=16, LCE2 POR vector=35 (leaf1 bit 3).
    mm.regs[GA10B_CTRL_LEGACY_ENGINE_NONSTALL_INTR_BASE_VECTORID] = 0U;
    mm.regs[GA10B_GR_INTR_NOTIFY_CTRL] = 16U | (1U << 30U); // GSP initially set, must be cleared
    mm.regs[GA10B_CE_LCE_INTR_NOTIFY_CTRL(0U)] = 16U;
    mm.regs[GA10B_CE_LCE_INTR_NOTIFY_CTRL(2U)] = 35U | (1U << 30U);
    mm.regs[GA10B_CE_LCE_INTR_EN(0U)] = 0x4U; // launcherr only -> bit 1 must be enabled
    mm.regs[GA10B_CE_LCE_INTR_EN(2U)] = 0x6U;

    Ga10bTopDevice devs[3]{};
    devs[0].typeEnum = GA10B_DEVTYPE_GRAPHICS;
    devs[0].instId = 0U;
    devs[0].intrId = 16U;
    devs[0].isEngine = true;
    devs[1].typeEnum = GA10B_DEVTYPE_LCE;
    devs[1].instId = 0U;
    devs[1].intrId = 20U; // intentionally mismatched (GRCE shares GR0 vector 16)
    devs[1].isEngine = true;
    devs[2].typeEnum = GA10B_DEVTYPE_LCE;
    devs[2].instId = 2U;
    devs[2].intrId = 3U;
    devs[2].isEngine = true;

    uint64_t subtreeMask = 0ULL;
    uint32_t baseVec = 99U, grVec = 99U;
    uint64_t ceMask = 0ULL;
    assert(ga.enableNonStallInterrupts(mmio, devs, 3U, &subtreeMask, &baseVec, &grVec, &ceMask) == NNV_OK);
    const uint64_t expectedMask = (1ULL << 16U) | (1ULL << 35U);
    assert(subtreeMask == expectedMask);
    assert(baseVec == 0U);
    assert(grVec == 16U);
    assert(ceMask == expectedMask);
    assert((mm.regs[GA10B_GR_INTR_NOTIFY_CTRL] & (1U << 31U)) != 0U);
    assert((mm.regs[GA10B_GR_INTR_NOTIFY_CTRL] & (1U << 30U)) == 0U);
    assert((mm.regs[GA10B_GR_INTR_NOTIFY_CTRL] & 0xFFFU) == 16U);
    assert((mm.regs[GA10B_CE_LCE_INTR_NOTIFY_CTRL(2U)] & (1U << 31U)) != 0U);
    assert((mm.regs[GA10B_CE_LCE_INTR_NOTIFY_CTRL(2U)] & (1U << 30U)) == 0U);
    assert((mm.regs[GA10B_CE_LCE_INTR_EN(0U)] & 0x2U) != 0U);
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_LEAF_EN_SET(0U)] == (1U << 16U));
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_LEAF_EN_SET(1U)] == (1U << 3U));
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_TOP_EN_SET(0U)] == 1U);

    // Ack when TOP[0] bit 0 is clear -> returns false, acked=0.
    mm.regs[GA10B_FUNC_PRIV_INTR_TOP(0U)] = 0U;
    uint64_t acked = 0xDEADBEEFULL;
    assert(!HalGa10b::ackNonStallInterrupts(mmio, true, &acked));
    assert(acked == 0ULL);

    // Ack when TOP[0] bit 0 is set and leaf0+leaf1 have pending bits.
    mm.regs[GA10B_FUNC_PRIV_INTR_TOP(0U)] = 1U;
    mm.regs[GA10B_FUNC_PRIV_INTR_LEAF(0U)] = (1U << 16U);
    mm.regs[GA10B_FUNC_PRIV_INTR_LEAF(1U)] = (1U << 3U);
    mm.regs[GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(0U)] = 0U;
    mm.regs[GA10B_FUNC_PRIV_INTR_TOP_EN_SET(0U)] = 0U;
    assert(HalGa10b::ackNonStallInterrupts(mmio, true, &acked));
    assert(acked == expectedMask);
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(0U)] == 1U);
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_TOP_EN_SET(0U)] == 1U);

    // Disable masks top + leaves.
    ga.disableNonStallInterrupts(mmio, subtreeMask);
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(0U)] == 1U);
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_LEAF_EN_CLEAR(0U)] == (1U << 16U));
    assert(mm.regs[GA10B_FUNC_PRIV_INTR_LEAF_EN_CLEAR(1U)] == (1U << 3U));

    // Verify NNV_SEL_WAIT_SEM ABI validation & host unsupported fallback.
    auto *core = new NvidiaAcceleratorCore();
    assert(core->attach(&ga, mmio, ptAlloc, boOps));
    NativeNvidiaWaitSemReq wreq{};
    wreq.hdr = {NATIVE_NV_ABI_VERSION, NNV_SEL_WAIT_SEM, sizeof(wreq), 0U};
    wreq.boHandle = 1U;
    wreq.offsetBytes = 0ULL;
    wreq.targetValue = 7ULL;
    wreq.timeoutNs = 1000000ULL;
    NativeNvidiaWaitSemResp wresp{};
    size_t wOut = sizeof(wresp);
    assert(core->client().dispatchForClient(5U, NNV_SEL_WAIT_SEM, &wreq, sizeof(wreq), &wresp, &wOut) == NNV_ERR_UNSUPPORTED);
    assert(wOut == sizeof(wresp));
    assert(wresp.status == NNV_ERR_UNSUPPORTED);
    wreq.hdr.abiVersion = 99U;
    wOut = sizeof(wresp);
    assert(core->client().dispatchForClient(5U, NNV_SEL_WAIT_SEM, &wreq, sizeof(wreq), &wresp, &wOut) == NNV_ERR_VERSION_MISMATCH);
    core->detach();
    delete core;
    assert(mctx.pages.empty());
    std::printf("[PASS] test_nonstall_interrupt_tree_and_wait_sem_abi\n");
}

static void testGopScanoutNcohAndBoAccountingAndGrBusy() {
    MockMem mctx;
    MockMmio mm;
    HalGa10b ga;
    NvidiaMmioOps mmio{&mm, MockMmio::rd, MockMmio::wr, nullptr};
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};

    auto *core = new NvidiaAcceleratorCore();
    assert(core->attach(&ga, mmio, ptAlloc, boOps));
    auto &mem = core->memory();

    assert(mem.allocatedBoBytes() == 0ULL);
    assert(mem.inUseBoBytes() == 0ULL);

    // 1. Allocate owned BOs for two clients.
    uint32_t bo1 = 0U, bo2 = 0U;
    uint64_t bytes1 = 0ULL, bytes2 = 0ULL;
    assert(mem.allocBo(16384ULL, NNV_MEM_FLAG_COHERENT, 4096U, &bo1, &bytes1, nullptr, 10U) == NNV_OK);
    assert(mem.allocBo(32768ULL, NNV_MEM_FLAG_COHERENT, 4096U, &bo2, &bytes2, nullptr, 20U) == NNV_OK);
    assert(mem.allocatedBoBytes() == bytes1 + bytes2);
    assert(mem.inUseBoBytes() == bytes1 + bytes2);

    // 2. Import regular external pages -> COH PTE + COHERENT flag, counted in inUseBoBytes only.
    uint64_t regPages[4] = {0x200000000ULL, 0x200001000ULL, 0x200002000ULL, 0x200003000ULL};
    uint32_t regBo = 0U;
    uint64_t regVa = 0ULL, regMapped = 0ULL;
    assert(mem.importExternalPages(regPages, 4U, nullptr, NNV_MEM_FLAG_VOLATILE, 10U,
                                   nullptr, nullptr, &regBo, &regVa, &regMapped) == NNV_OK);
    const NvidiaBoRecord *regRec = mem.findBo(regBo);
    assert(regRec && regRec->imported);
    assert((regRec->memFlags & NNV_MEM_FLAG_COHERENT) != 0U);
    uint64_t regPhys = 0ULL;
    uint32_t regLeafSz = 0U;
    bool regCoh = false;
    assert(core->gmmu().translate(regVa, &regPhys, &regLeafSz, &regCoh));
    assert(regPhys == regPages[0] && regCoh);
    assert(mem.allocatedBoBytes() == bytes1 + bytes2);
    assert(mem.inUseBoBytes() == bytes1 + bytes2 + regMapped);

    // 3. Import GOP scanout pages -> NCOH PTE + COHERENT cleared on BO record.
    uint64_t gopPages[16]{};
    for (size_t i = 0; i < 16U; ++i) gopPages[i] = 0x1035e00000ULL + i * 4096ULL;
    uint32_t gopBo = 0U;
    uint64_t gopVa = 0ULL, gopMapped = 0ULL;
    const uint32_t gopFlags = (NNV_MEM_FLAG_GOP_SCANOUT | NNV_MEM_FLAG_VOLATILE);
    assert(mem.importExternalPages(gopPages, 16U, nullptr, gopFlags, 10U,
                                   nullptr, nullptr, &gopBo, &gopVa, &gopMapped) == NNV_OK);
    const NvidiaBoRecord *gopRec = mem.findBo(gopBo);
    assert(gopRec && gopRec->imported);
    assert((gopRec->memFlags & NNV_MEM_FLAG_COHERENT) == 0U);
    assert((gopRec->memFlags & NNV_MEM_FLAG_GOP_SCANOUT) != 0U);
    uint64_t gopPhys = 0ULL;
    uint32_t gopLeafSz = 0U;
    bool gopCoh = true;
    assert(core->gmmu().translate(gopVa, &gopPhys, &gopLeafSz, &gopCoh));
    assert(gopPhys == gopPages[0] && !gopCoh);
    assert(mem.allocatedBoBytes() == bytes1 + bytes2);
    assert(mem.inUseBoBytes() == bytes1 + bytes2 + regMapped + gopMapped);

    // 4. Verify freeAllForClient and freeBo accounting.
    mem.freeAllForClient(10U);
    assert(mem.allocatedBoBytes() == bytes2);
    assert(mem.inUseBoBytes() == bytes2);
    assert(mem.freeBo(bo2, 20U, true) == NNV_OK);
    assert(mem.allocatedBoBytes() == 0ULL);
    assert(mem.inUseBoBytes() == 0ULL);

    // 5. Verify NvidiaAcceleratorCore::isGrHwBusy() on GA10B_GR_STATUS.
    mm.regs[GA10B_GR_STATUS] = 0U;
    assert(!core->isGrHwBusy());
    mm.regs[GA10B_GR_STATUS] = 0x1U;
    assert(core->isGrHwBusy());
    mm.regs[GA10B_GR_STATUS] = 0xBADF1234U;
    assert(!core->isGrHwBusy());
    mm.regs[GA10B_GR_STATUS] = 0xFFFFFFFFU;
    assert(!core->isGrHwBusy());

    // 6. Verify GA10B hardware PMU idle counters init + sampling + saturation/error rejection.
    assert(GA10B_PPWR_PMU_IDLE_MASK_1(0U) == 0x0010be80U);
    assert(GA10B_PPWR_PMU_IDLE_MASK_2(0U) == 0x0010bec0U);
    for (uint32_t i = 1U; i <= 3U; ++i) {
        mm.regs[GA10B_PPWR_PMU_IDLE_MASK(i)]   = 0xDEADBEEFU;
        mm.regs[GA10B_PPWR_PMU_IDLE_MASK_1(i)] = 0xFFFFFFFFU;
        mm.regs[GA10B_PPWR_PMU_IDLE_MASK_2(i)] = 0xA5A5A5A5U;
    }
    core->initHwIdleCounters();
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK(1U)] ==
           (GA10B_PPWR_PMU_IDLE_MASK_GR | GA10B_PPWR_PMU_IDLE_MASK_CE2));
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK_1(1U)] == 0U);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK_2(1U)] == 0U);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK(2U)] == 0U);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK_1(2U)] == 0U);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK_2(2U)] == 0U);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK(3U)] == GA10B_PPWR_PMU_IDLE_MASK_GR);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK_1(3U)] == 0U);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_MASK_2(3U)] == 0U);
    assert((mm.regs[GA10B_PPWR_PMU_IDLE_CTRL(1U)] & 0x7U) == GA10B_PPWR_PMU_IDLE_CTRL_VALUE_BUSY);
    assert((mm.regs[GA10B_PPWR_PMU_IDLE_CTRL(2U)] & 0x7U) == GA10B_PPWR_PMU_IDLE_CTRL_VALUE_ALWAYS);
    assert((mm.regs[GA10B_PPWR_PMU_IDLE_CTRL(3U)] & 0x7U) == GA10B_PPWR_PMU_IDLE_CTRL_VALUE_BUSY);

    uint32_t devPct = 99U, grPct = 99U;
    // 0 total cycles -> rejected (returns false)
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(1U)] = 0U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] = 0U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(3U)] = 0U;
    assert(!core->sampleHwUtilization(&devPct, &grPct));

    // Normal sample: dev=12%, gr=7%
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(1U)] = 120000U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] = 1000000U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(3U)] = 70000U;
    assert(core->sampleHwUtilization(&devPct, &grPct));
    assert(devPct == 12U && grPct == 7U);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(1U)] == GA10B_PPWR_PMU_IDLE_COUNT_RESET);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] == GA10B_PPWR_PMU_IDLE_COUNT_RESET);
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(3U)] == GA10B_PPWR_PMU_IDLE_COUNT_RESET);

    // Saturated total window (>= 0x7F000000) or 0xBADF -> rejected
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(1U)] = 1000U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] = 0x7FFFFFFFU;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(3U)] = 1000U;
    assert(!core->sampleHwUtilization(&devPct, &grPct));
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] = 0xBADF0001U;
    assert(!core->sampleHwUtilization(&devPct, &grPct));

    // 7. Verify NvidiaPerfTelemetry multi-sample 64-bit HW accumulation across >2s polling interval
    // (~3.12B cycles at 1300.5 MHz > 31-bit counter limit) without saturation or MMIO thrashing.
    auto addMockCycles = [&](uint64_t totalCyc, uint64_t devCyc, uint64_t grCyc) {
        auto add1 = [&](uint32_t reg, uint64_t delta) {
            uint64_t cur = mm.regs[reg] & GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK;
            uint64_t nxt = cur + delta;
            if (nxt > GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK) {
                nxt = GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK;
            }
            mm.regs[reg] = static_cast<uint32_t>(nxt);
        };
        add1(GA10B_PPWR_PMU_IDLE_COUNT(1U), devCyc);
        add1(GA10B_PPWR_PMU_IDLE_COUNT(2U), totalCyc);
        add1(GA10B_PPWR_PMU_IDLE_COUNT(3U), grCyc);
    };

    mm.regs[GA10B_GR_STATUS] = 0U;
    core->initHwIdleCounters();
    NvidiaPerfTelemetry perf{};
    uint64_t tNs = 1000000000ULL; // 1.0 s baseline
    perf.resetHwAccumulatorsLocked(tNs);
    uint32_t outDev = 99U, outGr = 99U, outTiler = 99U;
    assert(perf.sampleStatisticsLocked(core, tNs, &outDev, &outGr, &outTiler));
    assert(outDev == 0U && outGr == 0U && outTiler == 0U);

    // Simulate 144 frames at 60 Hz (16,666,667 ns/frame = 2.40 s total, 3.1212B cycles at 1300.5 MHz):
    // First 72 frames: 20% device / 10% GR; second 72 frames: 40% device / 30% GR -> exact 30% / 20% avg.
    constexpr uint64_t kFrameNs   = 16666667ULL;
    constexpr uint64_t kFrameCyc  = 21675000ULL; // ~16.67 ms * 1300.5 MHz
    uint32_t hwResetsObserved = 0U;
    for (uint32_t f = 0U; f < 144U; ++f) {
        const uint64_t devCyc = (f < 72U) ? (kFrameCyc * 20ULL / 100ULL) : (kFrameCyc * 40ULL / 100ULL);
        const uint64_t grCyc  = (f < 72U) ? (kFrameCyc * 10ULL / 100ULL) : (kFrameCyc * 30ULL / 100ULL);
        perf.recordGpuSubmitLocked(core, true, tNs);
        perf.recordWaitSemBeginLocked(core, tNs + 50000ULL);
        addMockCycles(kFrameCyc, devCyc, grCyc);
        // Counter 2 must never approach 31-bit saturation (0x7F000000) during active frames.
        assert((mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] & GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK) < 0x40000000U);
        tNs += kFrameNs;
        perf.recordWaitSemEndLocked(core, true, tNs);
        if (mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] == GA10B_PPWR_PMU_IDLE_COUNT_RESET) {
            ++hwResetsObserved;
        }
    }
    // Across 2.4 s with 400 ms sampling interval, expect 5..6 periodic hardware samples (not 144).
    assert(hwResetsObserved >= 5U && hwResetsObserved <= 6U);
    assert(perf.perfHwAccTotal_ > 0x7FFFFFFFULL); // 64-bit accumulator exceeded 31-bit counter max!
    assert(perf.sampleStatisticsLocked(core, tNs, &outDev, &outGr, &outTiler));
    assert(outDev == 30U && outGr == 20U && outTiler == 20U);
    assert(perf.perfHwAccTotal_ == 0ULL && perf.perfHwAccDevBusy_ == 0ULL && perf.perfHwAccGrBusy_ == 0ULL);

    // 8. Saturated idle counter (>1.64 s without submits/waits, even after an unwaited submit)
    // must report 0% instead of falling through to stale software accumulation / spiking to 99%.
    perf.recordGpuSubmitLocked(core, true, tNs + 1000000ULL);
    tNs += 2500000000ULL; // 2.5 s completely idle -> 31-bit counter saturates to 0x7FFFFFFF
    mm.regs[GA10B_GR_STATUS] = 0U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(1U)] = 2000U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] = 0x7FFFFFFFU;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(3U)] = 1000U;
    outDev = outGr = outTiler = 99U;
    assert(perf.sampleStatisticsLocked(core, tNs, &outDev, &outGr, &outTiler));
    assert(outDev == 0U && outGr == 0U && outTiler == 0U);

    // Also verify a 450 ms 80%-busy burst followed by a 2.05 s saturated idle tail scales down (~14%), not 80%/99%.
    addMockCycles(585000000ULL, 468000000ULL, 468000000ULL); // 450 ms @ 80%
    perf.recordWaitSemBeginLocked(core, tNs + 10000ULL);
    tNs += 450000000ULL;
    perf.recordWaitSemEndLocked(core, true, tNs);
    assert(perf.perfHwAccTotal_ == 585000000ULL);
    tNs += 2050000000ULL; // +2.05 s idle (total window = 2.50 s) -> counter saturates
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(1U)] = 0U;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] = 0x7FFFFFFFU;
    mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(3U)] = 0U;
    assert(perf.sampleStatisticsLocked(core, tNs, &outDev, &outGr, &outTiler));
    assert(outDev == 14U && outGr == 14U && outTiler == 14U);

    // 9. Verify software fallback (no HW idle counters) with 60 Hz inter-frame idle gaps (16.6 ms):
    // unwaited submit followed 16.4 ms later by a 200 us WAIT_SEM must NOT miscount 16.4 ms idle gap as busy.
    NvidiaPerfTelemetry swPerf{};
    uint64_t swNs = 5000000000ULL;
    assert(swPerf.sampleStatisticsLocked(nullptr, swNs, &outDev, &outGr, &outTiler));
    for (uint32_t f = 0U; f < 60U; ++f) {
        swPerf.recordGpuSubmitLocked(nullptr, true, swNs);
        swPerf.recordWaitSemBeginLocked(nullptr, swNs + 16466667ULL); // 16.47 ms idle gap (> 1 ms stale cap)
        swNs += kFrameNs;                                             // 200 us wait
        swPerf.recordWaitSemEndLocked(nullptr, true, swNs);
    }
    assert(swPerf.sampleStatisticsLocked(nullptr, swNs, &outDev, &outGr, &outTiler));
    assert(outDev <= 4U && outGr <= 4U); // ~3% (300 us tail + 200 us wait per 16.67 ms), never 99%!

    core->detach();
    delete core;
    assert(mctx.pages.empty());
    std::printf("[PASS] test_gop_scanout_ncoh_bo_accounting_and_gr_busy\n");
}

static void testSetPriorityAbiAndRunlistInterleave() {
    static_assert(sizeof(NativeNvidiaSetPriorityReq) == 32, "req size");
    static_assert(sizeof(NativeNvidiaSetPriorityResp) == 16, "resp size");
    assert(NNV_PRIO_LOW == 0U && NNV_PRIO_MEDIUM == 1U && NNV_PRIO_HIGH == 2U);
    assert(NvidiaChannelManager::defaultTimesliceForPriority(NNV_PRIO_LOW) == 1000U);
    assert(NvidiaChannelManager::defaultTimesliceForPriority(NNV_PRIO_MEDIUM) == 2600U);
    assert(NvidiaChannelManager::defaultTimesliceForPriority(NNV_PRIO_HIGH) == 5200U);

    // 1. Timeslice encoding bitfields (`hw_ram_ga10b.h:168-172`, `runlist_ram_gv11b_fusa.c:46-75`).
    auto checkTsgTs = [](uint32_t tsUs, uint32_t expectTimeout, uint32_t expectScale) {
        NvidiaRunlistEntry e{};
        NvidiaChannelManager::encodeRunlistTsgEntry(&e, 9U, 1U, tsUs);
        assert((e.w[0] & 0x1U) == 1U);
        assert(((e.w[0] >> 16U) & 0xFU) == expectScale);
        assert(((e.w[0] >> 24U) & 0xFFU) == expectTimeout);
        assert(e.w[1] == 1U && e.w[2] == 9U && e.w[3] == 0U);
    };
    checkTsgTs(1000U, 250U, 2U); // 250 << 2 = 1000 us
    checkTsgTs(2600U, 162U, 4U); // 162 << 4 = 2592 us
    checkTsgTs(5200U, 162U, 5U); // 162 << 5 = 5184 us
    checkTsgTs(0xFFFFFFFFU, 0xFFU, 0xFU); // clamped

    // 2. Interleave ordering & overflow fallback.
    auto extractChids = [](const NvidiaRunlistEntry *entries, uint32_t count) {
        std::vector<uint32_t> ids;
        for (uint32_t i = 0U; i < count; i += 2U) {
            assert((entries[i].w[0] & 0x1U) == 1U);
            assert((entries[i + 1U].w[0] & 0x1U) == 0U);
            assert(entries[i].w[2] == (entries[i + 1U].w[2] & 0xFFFU));
            ids.push_back(entries[i].w[2]);
        }
        return ids;
    };

    NvidiaRunlistSchedInput items3[3] = {
        {10U, NNV_PRIO_LOW,    1000U, 0x10000ULL, 0x20000ULL},
        {20U, NNV_PRIO_MEDIUM, 2600U, 0x11000ULL, 0x21000ULL},
        {30U, NNV_PRIO_HIGH,   5200U, 0x12000ULL, 0x22000ULL},
    };
    NvidiaRunlistEntry out[64]{};
    bool fellBack = true;
    uint32_t n = NvidiaChannelManager::buildRunlistSchedule(items3, 3U, true, out, 64U, &fellBack);
    assert(n == 8U && !fellBack);
    assert((extractChids(out, n) == std::vector<uint32_t>{30U, 20U, 30U, 10U}));

    NvidiaRunlistSchedInput items4[4] = {
        {1U, NNV_PRIO_HIGH,   5200U, 0x10000ULL, 0x20000ULL},
        {2U, NNV_PRIO_HIGH,   5200U, 0x11000ULL, 0x21000ULL},
        {3U, NNV_PRIO_MEDIUM, 2600U, 0x12000ULL, 0x22000ULL},
        {4U, NNV_PRIO_LOW,    1000U, 0x13000ULL, 0x23000ULL},
    };
    n = NvidiaChannelManager::buildRunlistSchedule(items4, 4U, true, out, 64U, &fellBack);
    assert(n == 12U && !fellBack);
    assert((extractChids(out, n) == std::vector<uint32_t>{1U, 2U, 3U, 1U, 2U, 4U}));

    NvidiaRunlistSchedInput items5[5] = {
        {1U, NNV_PRIO_HIGH,   5200U, 0x10000ULL, 0x20000ULL},
        {2U, NNV_PRIO_MEDIUM, 2600U, 0x11000ULL, 0x21000ULL},
        {3U, NNV_PRIO_MEDIUM, 2600U, 0x12000ULL, 0x22000ULL},
        {4U, NNV_PRIO_LOW,    1000U, 0x13000ULL, 0x23000ULL},
        {5U, NNV_PRIO_LOW,    1000U, 0x14000ULL, 0x24000ULL},
    };
    n = NvidiaChannelManager::buildRunlistSchedule(items5, 5U, true, out, 64U, &fellBack);
    assert(n == 16U && !fellBack);
    assert((extractChids(out, n) == std::vector<uint32_t>{1U, 2U, 1U, 3U, 1U, 4U, 1U, 5U}));

    // Overflow fallback: 4 HIGH + 4 MED + 4 LOW needs 2*(8*5)=80 entries; cap=32 must fall back flat (24 entries).
    NvidiaRunlistSchedInput items12[12]{};
    for (uint32_t i = 0U; i < 4U; ++i) {
        items12[i]      = {100U + i, NNV_PRIO_LOW,    1000U, 0x10000ULL, 0x20000ULL};
        items12[4U + i] = {200U + i, NNV_PRIO_MEDIUM, 2600U, 0x10000ULL, 0x20000ULL};
        items12[8U + i] = {300U + i, NNV_PRIO_HIGH,   5200U, 0x10000ULL, 0x20000ULL};
    }
    n = NvidiaChannelManager::buildRunlistSchedule(items12, 12U, true, out, 32U, &fellBack);
    assert(n == 24U && fellBack);
    auto flatIds = extractChids(out, n);
    assert((flatIds == std::vector<uint32_t>{300U, 301U, 302U, 303U, 200U, 201U, 202U, 203U, 100U, 101U, 102U, 103U}));

    // 3. End-to-end NNV_SEL_SET_PRIORITY ABI dispatch + ownership + client default + runlist resubmit.
    MockMem mctx;
    MockMmio mm;
    HalGa10b ga;
    NvidiaMmioOps mmio{&mm, MockMmio::rd, MockMmio::wr, MockMmio::delay};
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};
    auto *core = new NvidiaAcceleratorCore();
    assert(core->attach(&ga, mmio, ptAlloc, boOps));
    NvidiaRunlistTarget ceTgt{true, 1U, 0U, 0x00800000U, 0x00820000U, 31U};
    core->channels().configureRunlistTargets(NvidiaRunlistTarget{}, ceTgt);

    uint32_t h1 = 0U, h2 = 0U, h3 = 0U;
    assert(core->channels().createChannel(0xC7B5U, 64U, 0U, &h1, nullptr, nullptr, nullptr, 10U) == NNV_OK);
    assert(core->channels().createChannel(0xC7B5U, 64U, 1U, &h2, nullptr, nullptr, nullptr, 20U) == NNV_OK);
    assert(core->channels().findChannel(h1)->priority == NNV_PRIO_MEDIUM);
    assert(core->channels().findChannel(h1)->timesliceUs == 2600U);

    size_t submitsBefore = mm.submittedRunlistAddrs.size();
    NativeNvidiaSetPriorityReq preq{};
    NativeNvidiaSetPriorityResp presp{};
    preq.hdr = {NATIVE_NV_ABI_VERSION, NNV_SEL_SET_PRIORITY, sizeof(preq), 0U};
    preq.channelId = h1;
    preq.priority = NNV_PRIO_HIGH;
    preq.timesliceUs = 0U;
    size_t pOut = sizeof(presp);
    // Ownership check: client 20 cannot modify client 10's channel.
    assert(core->client().dispatchForClient(20U, NNV_SEL_SET_PRIORITY, &preq, sizeof(preq), &presp, &pOut) == NNV_ERR_NOT_FOUND);
    // Client 10 sets h1 -> HIGH (5200 us) -> triggers runlist resubmit.
    pOut = sizeof(presp);
    assert(core->client().dispatchForClient(10U, NNV_SEL_SET_PRIORITY, &preq, sizeof(preq), &presp, &pOut) == NNV_OK);
    assert(pOut == sizeof(presp) && presp.status == NNV_OK);
    assert(presp.appliedPriority == NNV_PRIO_HIGH && presp.appliedTimesliceUs == 5200U);
    assert(core->channels().findChannel(h1)->priority == NNV_PRIO_HIGH);
    assert(core->channels().findChannel(h1)->timesliceUs == 5200U);
    assert(mm.submittedRunlistAddrs.size() == submitsBefore + 1U);
    // Verify submitted HW runlist actually has 4 entries (H, M) -> wait: 1H + 1M = [H, M] = 4 entries.
    assert(mm.regs[0x00800000U + GA10B_RUNLIST_SUBMIT] == 4U);

    // Client-wide 0xFFFFFFFFU updates default priority for future channels and updates existing ones.
    preq.channelId = NNV_PRIO_ALL_CHANNELS;
    preq.priority = NNV_PRIO_LOW;
    preq.timesliceUs = 0U;
    pOut = sizeof(presp);
    assert(core->client().dispatchForClient(20U, NNV_SEL_SET_PRIORITY, &preq, sizeof(preq), &presp, &pOut) == NNV_OK);
    assert(presp.appliedPriority == NNV_PRIO_LOW && presp.appliedTimesliceUs == 1000U);
    assert(core->channels().findChannel(h2)->priority == NNV_PRIO_LOW);
    assert(core->channels().createChannel(0xC7B5U, 64U, 2U, &h3, nullptr, nullptr, nullptr, 20U) == NNV_OK);
    assert(core->channels().findChannel(h3)->priority == NNV_PRIO_LOW);
    assert(core->channels().findChannel(h3)->timesliceUs == 1000U);
    // Now 1H + 2L -> [H, L0, H, L1] = 4 pairs = 8 entries!
    assert(mm.regs[0x00800000U + GA10B_RUNLIST_SUBMIT] == 8U);

    // Validation failures: bad priority, out-of-range timeslice, bad ABI version.
    preq.priority = 3U;
    pOut = sizeof(presp);
    assert(core->client().dispatchForClient(20U, NNV_SEL_SET_PRIORITY, &preq, sizeof(preq), &presp, &pOut) == NNV_ERR_INVALID_ARG);
    preq.priority = NNV_PRIO_HIGH;
    preq.timesliceUs = 500U;
    pOut = sizeof(presp);
    assert(core->client().dispatchForClient(20U, NNV_SEL_SET_PRIORITY, &preq, sizeof(preq), &presp, &pOut) == NNV_ERR_INVALID_ARG);
    preq.timesliceUs = 60000U;
    pOut = sizeof(presp);
    assert(core->client().dispatchForClient(20U, NNV_SEL_SET_PRIORITY, &preq, sizeof(preq), &presp, &pOut) == NNV_ERR_INVALID_ARG);
    preq.hdr.abiVersion = 99U;
    preq.timesliceUs = 0U;
    pOut = sizeof(presp);
    assert(core->client().dispatchForClient(20U, NNV_SEL_SET_PRIORITY, &preq, sizeof(preq), &presp, &pOut) == NNV_ERR_VERSION_MISMATCH);

    core->channels().destroyAllForClient(10U);
    core->channels().destroyAllForClient(20U);
    core->detach();
    delete core;
    assert(mctx.pages.empty());
    std::printf("[PASS] test_set_priority_abi_and_runlist_interleave\n");
}

static void testO1BoAndMapChurn() {
    MockMem mctx;
    MockMmio mm;
    HalGa10b ga;
    NvidiaMmioOps mmio{&mm, MockMmio::rd, MockMmio::wr, nullptr};
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};
    auto *core = new NvidiaAcceleratorCore();
    assert(core->attach(&ga, mmio, ptAlloc, boOps));
    auto &mem = core->memory();

    struct LiveEntry { uint32_t bo; uint64_t va; };
    std::vector<LiveEntry> live;
    live.reserve(512U);
    uint64_t state = 0x123456789ABCDEF0ULL;
    auto nextRand = [&]() -> uint64_t {
        state ^= state << 13U;
        state ^= state >> 7U;
        state ^= state << 17U;
        return state;
    };

    for (uint32_t step = 0U; step < 25000U; ++step) {
        bool doAlloc = live.empty() || (live.size() < 512U && (nextRand() & 1U) == 0U);
        if (doAlloc) {
            uint32_t bo = 0U;
            uint64_t va = 0ULL;
            assert(mem.allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &bo, nullptr, nullptr, 1U) == NNV_OK);
            assert(mem.mapBo(bo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 4096U, NNV_MEM_FLAG_COHERENT, &va, nullptr, 1U, true) == NNV_OK);
            live.push_back({bo, va});
        } else {
            size_t pick = static_cast<size_t>(nextRand() % live.size());
            LiveEntry e = live[pick];
            live[pick] = live.back();
            live.pop_back();
            const NvidiaBoRecord *br = mem.findBo(e.bo);
            const NvidiaMappingRecord *mr = mem.findMap(e.va, 4096ULL);
            assert(br && br->handle == e.bo && br->mapCount == 1U);
            assert(mr && mr->boHandle == e.bo && mr->gpuVa == e.va);
            assert(mem.unmapBo(e.va, 4096ULL, 1U, true) == NNV_OK);
            assert(mem.findMap(e.va, 4096ULL) == nullptr);
            assert(mem.freeBo(e.bo, 1U, true) == NNV_OK);
            assert(mem.findBo(e.bo) == nullptr);
        }
        if ((step & 0x3FFU) == 0U && !live.empty()) {
            const LiveEntry &probe = live[static_cast<size_t>(nextRand() % live.size())];
            assert(mem.findBo(probe.bo) != nullptr);
            assert(mem.findMap(probe.va, 4096ULL) != nullptr);
            assert(mem.liveBoCount() == live.size());
            assert(mem.liveMappingCount() == live.size());
        }
    }
    for (const auto &e : live) {
        assert(mem.unmapBo(e.va, 4096ULL, 1U, true) == NNV_OK);
        assert(mem.freeBo(e.bo, 1U, true) == NNV_OK);
    }
    assert(mem.liveBoCount() == 0U && mem.liveMappingCount() == 0U && mem.allocatedBoBytes() == 0ULL);
    core->detach();
    delete core;
    assert(mctx.pages.empty());
    std::printf("[PASS] test_o1_bo_and_map_churn\n");
}

static void testLockOrderAndGfxpAndL2EvictLast() {
    // 1. Verify lock order & that submitGpfifo / IODelay never hold conflicting locks.
    struct LockAudit {
        // Order: runlist=1 < submit=2 < chan=3 < mem=4; leaf tlb=5.
        std::vector<int> stack;
        uint32_t runlistAcqs = 0U;
        uint32_t submitAcqs = 0U;
        uint32_t chanAcqs = 0U;
        uint32_t memAcqs = 0U;
        uint32_t tlbAcqs = 0U;
        bool inDelaySawSubmit = false;
        bool inDelaySawChan = false;
        bool inDelaySawMem = false;
        uint32_t delayCalls = 0U;
        void push(int id) {
            if (!stack.empty()) {
                int top = stack.back();
                assert(top != 5); // tlb is leaf
                assert(top < id); // strict ascending order
            }
            stack.push_back(id);
            if (id == 1) ++runlistAcqs;
            if (id == 2) ++submitAcqs;
            if (id == 3) ++chanAcqs;
            if (id == 4) ++memAcqs;
            if (id == 5) ++tlbAcqs;
        }
        void pop(int id) {
            assert(!stack.empty() && stack.back() == id);
            stack.pop_back();
        }
        bool holds(int id) const {
            for (int x : stack) if (x == id) return true;
            return false;
        }
    } audit;

    MockMmio mm;
    struct AuditMmioCtx { MockMmio *mm; LockAudit *audit; } amCtx{&mm, &audit};
    auto auditDelay = [](void *c, uint32_t) {
        auto *a = static_cast<AuditMmioCtx *>(c)->audit;
        ++a->delayCalls;
        if (a->holds(2)) a->inDelaySawSubmit = true;
        if (a->holds(3)) a->inDelaySawChan = true;
        if (a->holds(4)) a->inDelaySawMem = true;
    };
    auto auditRd = [](void *c, uint32_t b, uint32_t o) { return MockMmio::rd(static_cast<AuditMmioCtx *>(c)->mm, b, o); };
    auto auditWr = [](void *c, uint32_t b, uint32_t o, uint32_t v) { MockMmio::wr(static_cast<AuditMmioCtx *>(c)->mm, b, o, v); };
    NvidiaMmioOps mmio{&amCtx, auditRd, auditWr, auditDelay};

    // Verify GA10B L2 max_evict_last default=16 when 0, preserved when non-zero, plus FB atomic RMW/L2.
    HalGa10b ga;
    mm.regs[GA10B_FB_HSHUB_PRG_CONFIG(0U)] = (1U << 1U);
    mm.regs[GA10B_LTC_TSTG_SET_MGMT_0] = 0x00000042U;
    mm.regs[GA10B_FB_MMU_CTRL] = (1U << 27U) | (1U << 24U);
    assert(ga.configureFbAtomicMode(mmio) == NNV_OK);
    assert((mm.regs[GA10B_FB_MMU_CTRL] & (0x3U << 24U)) == (0x2U << 24U));
    assert((mm.regs[GA10B_FB_MMU_CTRL] & (1U << 27U)) == 0U);
    assert((mm.regs[GA10B_LTC_TSTG_SET_MGMT_0] & GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_MASK) == (16U << 16U));
    assert((mm.regs[GA10B_LTC_TSTG_SET_MGMT_0] & 0xFFU) == 0x42U);
    mm.regs[GA10B_LTC_TSTG_SET_MGMT_0] = (8U << 16U) | 0x42U;
    assert(ga.configureFbAtomicMode(mmio) == NNV_OK);
    assert((mm.regs[GA10B_LTC_TSTG_SET_MGMT_0] & GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_MASK) == (8U << 16U));

    // Verify GFXP FECS discovery (0x1a), headers, and patch list.
    struct GfxpFecsMock {
        std::map<uint32_t, uint32_t> regs;
        uint32_t lastMethod = 0U;
        bool sawMethod1a = false;
        static uint32_t rd(void *c, uint32_t, uint32_t off) {
            auto *g = static_cast<GfxpFecsMock *>(c);
            if (off == GA10B_GR_FECS_BASE + GA10B_FALCON_HWCFG2 || off == GA10B_GR_GPCCS_BASE + GA10B_FALCON_HWCFG2) return 0U;
            if (off == GA10B_GR_STATUS || off == GA10B_GR_FE_PWR_MODE) return 0U;
            if (off == GA10B_GR_GPC0_FS_GPC || off == GA10B_GR_GPC0_FS_GPC + GA10B_GR_GPC_STRIDE) return 4U;
            if (off == GA10B_GR_FECS_CTXSW_MAILBOX(0U)) {
                if (g->lastMethod == 0x10U) return 0x20000U;
                if (g->lastMethod == 0x16U) return 0x1000U;
                if (g->lastMethod == GA10B_GR_FECS_METHOD_DISCOVER_PREEMPTION_IMAGE_SIZE) return 0x180000U;
                return 1U;
            }
            return g->regs[off];
        }
        static void wr(void *c, uint32_t, uint32_t off, uint32_t val) {
            auto *g = static_cast<GfxpFecsMock *>(c);
            g->regs[off] = val;
            if (off == GA10B_GR_FECS_METHOD_PUSH) {
                g->lastMethod = val;
                if (val == GA10B_GR_FECS_METHOD_DISCOVER_PREEMPTION_IMAGE_SIZE) g->sawMethod1a = true;
            }
        }
    } gfMock;
    NvidiaMmioOps gfMmio{&gfMock, GfxpFecsMock::rd, GfxpFecsMock::wr, MockMmio::delay};
    Ga10bNetlistRegions emptyNet{};
    uint32_t gSz = 0U, zSz = 0U, pSz = 0U;
    assert(ga.startFecsAndDiscoverGrCtxSize(gfMmio, emptyNet, &gSz, &zSz, nullptr, true, nullptr) == NNV_OK);
    assert(!gfMock.sawMethod1a);
    gfMock.lastMethod = 0U;
    assert(ga.startFecsAndDiscoverGrCtxSize(gfMmio, emptyNet, &gSz, &zSz, nullptr, true, &pSz) == NNV_OK);
    assert(gfMock.sawMethod1a && pSz == 0x180000U);

    uint32_t patchBuf[1024]{};
    uint32_t pCnt = HalGa10b::buildGfxpPatchList(
        patchBuf, sizeof(patchBuf),
        0x100010000ULL, GA10B_GR_GFXP_SPILL_BYTES,
        0x100040000ULL, GA10B_GR_GFXP_PAGEPOOL_BYTES,
        0x100080000ULL, GA10B_GR_GFXP_ATTRIB_CB_BYTES,
        0x100220000ULL);
    assert(pCnt == 18U);
    assert(patchBuf[18U * 2U - 2U] == GA10B_GR_SCC_RM_GFXP_RESERVE);
    assert(patchBuf[18U * 2U - 1U] == GA10B_GR_GFXP_RTV_CB_ADDER_DIV_256B);
    // Reject >40-bit VA for >>8 registers.
    assert(HalGa10b::buildGfxpPatchList(
        patchBuf, sizeof(patchBuf),
        0x10000000000ULL, GA10B_GR_GFXP_SPILL_BYTES,
        0x100040000ULL, GA10B_GR_GFXP_PAGEPOOL_BYTES,
        0x100080000ULL, GA10B_GR_GFXP_ATTRIB_CB_BYTES,
        0x100220000ULL) == 0U);

    MockMem mctx;
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};
    auto *core = new NvidiaAcceleratorCore();
    assert(core->attach(&ga, mmio, ptAlloc, boOps));

    NvidiaChannelLockOps lops{};
    lops.ctx           = &audit;
    lops.lockRunlist   = [](void *c) { static_cast<LockAudit *>(c)->push(1); };
    lops.unlockRunlist = [](void *c) { static_cast<LockAudit *>(c)->pop(1); };
    lops.lockSubmit    = [](void *c) { static_cast<LockAudit *>(c)->push(2); };
    lops.unlockSubmit  = [](void *c) { static_cast<LockAudit *>(c)->pop(2); };
    lops.lockChan      = [](void *c) { static_cast<LockAudit *>(c)->push(3); };
    lops.unlockChan    = [](void *c) { static_cast<LockAudit *>(c)->pop(3); };
    lops.lockMem       = [](void *c) { static_cast<LockAudit *>(c)->push(4); };
    lops.unlockMem     = [](void *c) { static_cast<LockAudit *>(c)->pop(4); };
    lops.lockTlb       = [](void *c) { static_cast<LockAudit *>(c)->push(5); };
    lops.unlockTlb     = [](void *c) { static_cast<LockAudit *>(c)->pop(5); };
    core->channels().setLockOps(lops);

    NvidiaRunlistTarget grT{true, 0U, 0U, 0x00C00000U, 0x00C20000U, 31U};
    core->channels().configureRunlistTargets(grT, NvidiaRunlistTarget{});
    std::vector<uint8_t> golden(4096U, 0U);

    // Default (enableGfxp=false) leaves gfxpEnabled=false.
    core->channels().setGrGoldenContext(golden.data(), 4096U, 0x1001C0000ULL, 0x40000U, false);
    uint32_t hWfi = 0U, hGfxp = 0U;
    mm.rlPendingDelay = 2U;
    assert(core->channels().createChannel(0xC797U, 64U, 0U, &hWfi, nullptr, nullptr, nullptr, 1U) == NNV_OK);
    const NvidiaChannelSlot *sWfi = core->channels().findChannel(hWfi);
    assert(sWfi && !sWfi->gfxpEnabled && sWfi->preemptCtxswBo == 0U);

    // Opt-in GFXP allocates and binds all 5 preemption buffers & writes ctxsw offsets 0x64/0x68/0x70/0x74/0x80.
    core->channels().setGrGoldenContext(golden.data(), 4096U, 0x1001C0000ULL, 0x40000U, true);
    assert(core->channels().createChannel(0xC797U, 64U, 1U, &hGfxp, nullptr, nullptr, nullptr, 1U) == NNV_OK);
    const NvidiaChannelSlot *sGfxp = core->channels().findChannel(hGfxp);
    assert(sGfxp && sGfxp->gfxpEnabled && sGfxp->preemptCtxswBo != 0U && sGfxp->spillBo != 0U &&
           sGfxp->pagepoolBo != 0U && sGfxp->betacbBo != 0U && sGfxp->rtvCbBo != 0U);
    auto *grW = static_cast<const uint32_t *>(core->memory().findBo(sGfxp->grCtxBo)->cpuVirt);
    auto *hdrW = static_cast<const uint32_t *>(core->memory().findBo(sGfxp->ctxHeaderBo)->cpuVirt);
    uint64_t expShift = sGfxp->preemptCtxswGpuVa >> 8U;
    assert(grW[0x80U / 4U] == 1U && grW[0x10U / 4U] == 18U);
    assert(grW[0x68U / 4U] == static_cast<uint32_t>(expShift) && grW[0x64U / 4U] == static_cast<uint32_t>(expShift >> 32U));
    assert(grW[0x74U / 4U] == static_cast<uint32_t>(expShift) && grW[0x70U / 4U] == static_cast<uint32_t>(expShift >> 32U));
    assert(hdrW[0x68U / 4U] == static_cast<uint32_t>(expShift) && hdrW[0x64U / 4U] == static_cast<uint32_t>(expShift >> 32U));

    // Hot-path submitGpfifo with clean TLB must NOT acquire runlistLock, memLock, or tlbLock.
    assert(!core->gmmu().hasTlbDirty());
    audit.runlistAcqs = audit.submitAcqs = audit.chanAcqs = audit.memAcqs = audit.tlbAcqs = 0U;
    NativeNvidiaGpfifoEntry gpe{0x1000U, (8U << 10U)};
    uint32_t gpPut = 0U, engCls = 0U;
    assert(core->channels().submitGpfifo(hGfxp, &gpe, 1U, 1ULL, &gpPut, 1U, true, &engCls) == NNV_OK);
    assert(engCls == 0xC797U && audit.submitAcqs == 1U && audit.chanAcqs == 1U);
    assert(audit.runlistAcqs == 0U && audit.memAcqs == 0U && audit.tlbAcqs == 0U);

    // Dirty TLB triggers tlbLock on submitGpfifo and clears tlbDirty_.
    core->gmmu().markTlbDirty();
    assert(core->channels().submitGpfifo(hGfxp, &gpe, 1U, 2ULL, &gpPut, 1U, true, &engCls) == NNV_OK);
    assert(audit.tlbAcqs == 1U && !core->gmmu().hasTlbDirty());

    // Destroy active channel: teardownChannelHw + submitRunlist IODelay must run WITHOUT submit/chan/mem locks.
    mm.regs[0x00C20000U + GA10B_CHRAM_CHANNEL(sGfxp->hwChannelId)] = 0x000000C6U;
    mm.rlPendingDelay = 2U;
    audit.delayCalls = 0U;
    audit.inDelaySawSubmit = audit.inDelaySawChan = audit.inDelaySawMem = false;
    assert(core->channels().destroyChannel(hGfxp, 1U, true) == NNV_OK);
    assert(audit.delayCalls > 0U && !audit.inDelaySawSubmit && !audit.inDelaySawChan && !audit.inDelaySawMem);
    assert(core->channels().destroyChannel(hWfi, 1U, true) == NNV_OK);
    assert(audit.stack.empty());

    core->detach();
    delete core;
    assert(mctx.pages.empty());
    std::printf("[PASS] test_lock_order_gfxp_and_l2_evict_last\n");
}

static void testPhase5ADvfsPmuAndThermal() {
    // 1. Ordered BPMP NAFLL clock scale-up / scale-down + error rollback + OPP validation.
    struct MockBpmpDvfs {
        std::vector<std::pair<uint32_t, int64_t>> calls;
        int64_t sysHz  = GA10B_BPMP_DEFAULT_CLK_HZ;
        int64_t gpc0Hz = GA10B_BPMP_DEFAULT_CLK_HZ;
        int64_t gpc1Hz = GA10B_BPMP_DEFAULT_CLK_HZ;
        int64_t minHz  = 114750000LL;
        int64_t maxHz  = GA10B_BPMP_DEFAULT_CLK_HZ;
        uint32_t flags = GA10B_BPMP_CLK_HAS_SET_RATE;
        uint32_t failClkId = 0U;
        bool failGetRate = false;
        bool failRoundRate = false;

        int64_t rateOf(uint32_t id) const {
            if (id == GA10B_BPMP_CLK_GPU_SYS)  return sysHz;
            if (id == GA10B_BPMP_CLK_GPU_GPC0) return gpc0Hz;
            if (id == GA10B_BPMP_CLK_GPU_GPC1) return gpc1Hz;
            return 0;
        }
        static int setRate(void *c, uint32_t id, int64_t hz, int64_t *actualOut) {
            auto *b = static_cast<MockBpmpDvfs *>(c);
            b->calls.push_back({id, hz});
            if (b->failClkId != 0U && id == b->failClkId) {
                return -1;
            }
            if (id == GA10B_BPMP_CLK_GPU_SYS)  b->sysHz  = hz;
            if (id == GA10B_BPMP_CLK_GPU_GPC0) b->gpc0Hz = hz;
            if (id == GA10B_BPMP_CLK_GPU_GPC1) b->gpc1Hz = hz;
            // Invariant across every single intermediate step: sysclk >= gpc0clk && sysclk >= gpc1clk!
            assert(b->sysHz >= b->gpc0Hz);
            assert(b->sysHz >= b->gpc1Hz);
            if (actualOut) *actualOut = hz;
            return 0;
        }
        static int getRate(void *c, uint32_t id, int64_t *out) {
            auto *b = static_cast<MockBpmpDvfs *>(c);
            if (b->failGetRate) return -1;
            if (out) *out = b->rateOf(id);
            return 0;
        }
        static int roundRate(void *c, uint32_t, int64_t req, int64_t *out) {
            auto *b = static_cast<MockBpmpDvfs *>(c);
            if (b->failRoundRate) return -1;
            int64_t r = req;
            if (r < b->minHz) r = b->minHz;
            if (r > b->maxHz) r = b->maxHz;
            if (out) *out = r;
            return 0;
        }
        static int getFlags(void *c, uint32_t, uint32_t *out) {
            auto *b = static_cast<MockBpmpDvfs *>(c);
            if (out) *out = b->flags;
            return 0;
        }
    } bpmpMock;

    Ga10bBpmpOps bpmpOps{};
    bpmpOps.ctx          = &bpmpMock;
    bpmpOps.clkSetRate   = MockBpmpDvfs::setRate;
    bpmpOps.clkGetRate   = MockBpmpDvfs::getRate;
    bpmpOps.clkRoundRate = MockBpmpDvfs::roundRate;
    bpmpOps.clkGetFlags  = MockBpmpDvfs::getFlags;

    HalGa10b hal(&bpmpOps);
    uint64_t opps[GA10B_DVFS_MAX_OPPS]{};
    uint64_t bootHz = 0ULL;
    size_t oppCnt = hal.buildValidatedOppTable(opps, GA10B_DVFS_MAX_OPPS, &bootHz);
    assert(oppCnt == 6U && bootHz == GA10B_DVFS_OPP_1300P5_MHZ);
    assert(opps[0] == 306000000ULL && opps[1] == 510000000ULL && opps[2] == 714000000ULL &&
           opps[3] == 918000000ULL && opps[4] == 1122000000ULL && opps[5] == 1300500000ULL);

    // Fused-down SKU clamp + dedup check (maxHz = 918 MHz -> 4 unique OPPs).
    bpmpMock.maxHz = 918000000LL;
    assert(hal.buildValidatedOppTable(opps, GA10B_DVFS_MAX_OPPS) == 4U);
    assert(opps[0] == 306000000ULL && opps[3] == 918000000ULL);
    bpmpMock.maxHz = GA10B_BPMP_DEFAULT_CLK_HZ;

    // Safe DVFS disable when BPMP queries fail or rate change is denied.
    bpmpMock.failGetRate = true;
    assert(hal.buildValidatedOppTable(opps, GA10B_DVFS_MAX_OPPS) == 0U);
    bpmpMock.failGetRate = false;
    bpmpMock.failRoundRate = true;
    assert(hal.buildValidatedOppTable(opps, GA10B_DVFS_MAX_OPPS) == 0U);
    bpmpMock.failRoundRate = false;
    bpmpMock.flags = GA10B_BPMP_CLK_HAS_SET_RATE | GA10B_BPMP_CLK_RATE_PARENT_CHG_DENIED;
    assert(hal.buildValidatedOppTable(opps, GA10B_DVFS_MAX_OPPS) == 0U);
    bpmpMock.flags = GA10B_BPMP_CLK_HAS_SET_RATE;
    assert(hal.buildValidatedOppTable(opps, GA10B_DVFS_MAX_OPPS) == 6U);

    // Scale DOWN (1300.5 -> 306 MHz): GPC1 (0xec) -> GPC0 (0x29) -> SYS (0x130).
    hal.seedCurrentClockRateHz(GA10B_DVFS_OPP_1300P5_MHZ);
    bpmpMock.calls.clear();
    uint64_t applied = 0ULL;
    assert(hal.setGpuClockRateHz(GA10B_DVFS_OPP_306_MHZ, &applied) == NNV_OK);
    assert(applied == GA10B_DVFS_OPP_306_MHZ && hal.currentClockRateHz() == GA10B_DVFS_OPP_306_MHZ);
    assert(bpmpMock.calls.size() == 3U);
    assert(bpmpMock.calls[0].first == GA10B_BPMP_CLK_GPU_GPC1 && bpmpMock.calls[0].second == 306000000LL);
    assert(bpmpMock.calls[1].first == GA10B_BPMP_CLK_GPU_GPC0 && bpmpMock.calls[1].second == 306000000LL);
    assert(bpmpMock.calls[2].first == GA10B_BPMP_CLK_GPU_SYS  && bpmpMock.calls[2].second == 306000000LL);

    // Duplicate rate request is a 0-IPC no-op.
    bpmpMock.calls.clear();
    assert(hal.setGpuClockRateHz(GA10B_DVFS_OPP_306_MHZ, &applied) == NNV_OK);
    assert(bpmpMock.calls.empty() && applied == GA10B_DVFS_OPP_306_MHZ);

    // Scale UP (306 -> 918 MHz): SYS (0x130) -> GPC0 (0x29) -> GPC1 (0xec).
    assert(hal.setGpuClockRateHz(GA10B_DVFS_OPP_918_MHZ, &applied) == NNV_OK);
    assert(applied == GA10B_DVFS_OPP_918_MHZ && hal.currentClockRateHz() == GA10B_DVFS_OPP_918_MHZ);
    assert(bpmpMock.calls.size() == 3U);
    assert(bpmpMock.calls[0].first == GA10B_BPMP_CLK_GPU_SYS  && bpmpMock.calls[0].second == 918000000LL);
    assert(bpmpMock.calls[1].first == GA10B_BPMP_CLK_GPU_GPC0 && bpmpMock.calls[1].second == 918000000LL);
    assert(bpmpMock.calls[2].first == GA10B_BPMP_CLK_GPU_GPC1 && bpmpMock.calls[2].second == 918000000LL);

    // Scale-UP partial failure on GPC1 rolls back GPC0 then SYS (maintaining sysclk >= gpcclk!).
    bpmpMock.calls.clear();
    bpmpMock.failClkId = GA10B_BPMP_CLK_GPU_GPC1;
    assert(hal.setGpuClockRateHz(GA10B_DVFS_OPP_1300P5_MHZ, &applied) == NNV_ERR_HW_FAULT);
    assert(hal.currentClockRateHz() == GA10B_DVFS_OPP_918_MHZ);
    assert(bpmpMock.sysHz == 918000000LL && bpmpMock.gpc0Hz == 918000000LL && bpmpMock.gpc1Hz == 918000000LL);
    assert(bpmpMock.calls.size() == 5U);
    assert(bpmpMock.calls[3].first == GA10B_BPMP_CLK_GPU_GPC0 && bpmpMock.calls[3].second == 918000000LL);
    assert(bpmpMock.calls[4].first == GA10B_BPMP_CLK_GPU_SYS  && bpmpMock.calls[4].second == 918000000LL);

    // Scale-DOWN partial failure on SYS rolls back GPC0 then GPC1 (maintaining sysclk >= gpcclk!).
    bpmpMock.calls.clear();
    bpmpMock.failClkId = GA10B_BPMP_CLK_GPU_SYS;
    assert(hal.setGpuClockRateHz(GA10B_DVFS_OPP_306_MHZ, &applied) == NNV_ERR_HW_FAULT);
    assert(hal.currentClockRateHz() == GA10B_DVFS_OPP_918_MHZ);
    assert(bpmpMock.sysHz == 918000000LL && bpmpMock.gpc0Hz == 918000000LL && bpmpMock.gpc1Hz == 918000000LL);
    assert(bpmpMock.calls.size() == 5U);
    assert(bpmpMock.calls[3].first == GA10B_BPMP_CLK_GPU_GPC0 && bpmpMock.calls[3].second == 918000000LL);
    assert(bpmpMock.calls[4].first == GA10B_BPMP_CLK_GPU_GPC1 && bpmpMock.calls[4].second == 918000000LL);
    bpmpMock.failClkId = 0U;

    // 2. Single monotonic 64-bit PMU accumulator shared by PerformanceStatistics and DVFS
    //    without counter stealing, protected by pmuLock (NOT submitLock).
    MockMem mctx;
    MockMmio mm;
    mm.regs[GA10B_MC_BOOT_0] = 0x17b000a1U;
    mm.regs[GA10B_FB_MMU_NUM_ACTIVE_LTCS] = 2U;
    NvidiaMmioOps mmio{&mm, MockMmio::rd, MockMmio::wr, MockMmio::delay};
    GmmuPageAllocator ptAlloc{&mctx, MockMem::allocPage, MockMem::freePage};
    NvidiaBoBackingOps boOps{&mctx, MockMem::allocBo, MockMem::freeBo};
    auto *core = new NvidiaAcceleratorCore();
    assert(core->attach(&hal, mmio, ptAlloc, boOps));

    uint32_t pmuLocks = 0U, pmuUnlocks = 0U;
    struct PmuLockCounter { uint32_t *l; uint32_t *u; } plc{&pmuLocks, &pmuUnlocks};
    core->setPmuLockOps({
        &plc,
        [](void *c) { ++(*static_cast<PmuLockCounter *>(c)->l); },
        [](void *c) { ++(*static_cast<PmuLockCounter *>(c)->u); },
    });

    core->initHwIdleCounters();
    NvidiaPerfTelemetry perf{};
    uint64_t nowNs = 10000000000ULL;
    perf.resetHwAccumulatorsLocked(nowNs, core);
    NvidiaDvfsWindowSample dvfsWin{};
    assert(core->sampleDvfsWindow(nowNs, &dvfsWin));

    auto setHwWindowCycles = [&](uint32_t totalCyc, uint32_t devCyc, uint32_t grCyc) {
        mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(1U)] = devCyc;
        mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] = totalCyc;
        mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(3U)] = grCyc;
    };

    // Simulate 1.0 s of steady 60% device / 45% GR load (10 x 100 ms = 1.3B cycles total),
    // with out-of-phase PerformanceStatistics reads at 350 ms and 902 ms (< 5 ms dedup window!).
    // 100 ms @ 1.3 GHz = 130,000,000 cycles; 50 ms = 65,000,000 cycles.
    for (uint32_t tick = 1U; tick <= 3U; ++tick) {
        core->noteSubmitKickoff();
        core->noteSubmitKickoff();
        setHwWindowCycles(130000000U, 78000000U, 58500000U);
        nowNs += 100000000ULL;
        assert(core->sampleDvfsWindow(nowNs, &dvfsWin));
        assert(dvfsWin.hwCountersValid && dvfsWin.utilPct == 60U &&
               dvfsWin.devUtilPct == 60U && dvfsWin.grUtilPct == 45U && dvfsWin.submitDelta == 2ULL);
    }

    // Out-of-phase Stats.app read at +50 ms (t = +350 ms): must see ALL 0..350 ms cycles (60% / 45%)!
    setHwWindowCycles(65000000U, 39000000U, 29250000U);
    nowNs += 50000000ULL;
    uint32_t stDev = 0U, stGr = 0U, stTiler = 0U;
    assert(perf.sampleStatisticsLocked(core, nowNs, &stDev, &stGr, &stTiler));
    assert(stDev == 60U && stGr == 45U && stTiler == 45U);

    // Next DVFS poll 50 ms later (t = +400 ms): must STILL see the full 300..400 ms 100 ms window
    // (65M + 65M = 130M cycles, 60% / 45%), NOT just the 350..400 ms half!
    core->noteSubmitKickoff();
    setHwWindowCycles(65000000U, 39000000U, 29250000U);
    nowNs += 50000000ULL;
    assert(core->sampleDvfsWindow(nowNs, &dvfsWin));
    assert(dvfsWin.hwCountersValid && dvfsWin.totalCycles == 130000000ULL);
    assert(dvfsWin.utilPct == 60U && dvfsWin.devUtilPct == 60U && dvfsWin.grUtilPct == 45U);
    assert(dvfsWin.submitDelta == 1ULL);

    // Run 5 more 100 ms DVFS ticks (t = +500..+900 ms) at 80% load.
    for (uint32_t tick = 0U; tick < 5U; ++tick) {
        setHwWindowCycles(130000000U, 104000000U, 104000000U);
        nowNs += 100000000ULL;
        assert(core->sampleDvfsWindow(nowNs, &dvfsWin));
        assert(dvfsWin.utilPct == 80U);
    }

    // Stats.app reads 2 ms after DVFS poll (t = +902 ms, < 5 ms dedup guard):
    // must NOT reset HW counters (leaving pre-loaded mock count untouched) while still reporting
    // accurate utilization over the 350..900 ms window ((65M*60% + 650M*80%) / 715M = 78%)!
    setHwWindowCycles(2600000U, 2080000U, 2080000U);
    assert(perf.sampleStatisticsLocked(core, nowNs + 2000000ULL, &stDev, &stGr, &stTiler));
    assert(mm.regs[GA10B_PPWR_PMU_IDLE_COUNT(2U)] == 2600000U); // untouched due to <5 ms dedup guard!
    assert(stDev == 78U && stGr == 77U);
    assert(pmuLocks > 0U && pmuLocks == pmuUnlocks);

    // 3. Zero-blocking instant-boost wakeup hooks & telemetry publication.
    uint32_t wakeCount = 0U;
    core->setDvfsWakeCallback([](void *c) { ++(*static_cast<uint32_t *>(c)); }, &wakeCount);
    core->updateDvfsTelemetry(true, GA10B_DVFS_OPP_306_MHZ, 0U, 6U,
                              GA10B_DVFS_OPP_1300P5_MHZ, NNV_DVFS_EMC_FLOOR_IDLE_KHZ, 5U);
    NvidiaDvfsTelemetrySnapshot snap{};
    core->getDvfsTelemetry(&snap);
    assert(snap.enabled && snap.curClockMhz == 306U && snap.curOppIdx == 0U &&
           snap.oppCount == 6U && snap.thermalCapMhz == 1300U &&
           snap.emcFloorKhz == NNV_DVFS_EMC_FLOOR_IDLE_KHZ);

    // At OPP 0 (306 MHz), burst of 3 submits wakes DVFS thread exactly ONCE.
    core->noteSubmitKickoff();
    core->noteSubmitKickoff();
    core->noteSubmitKickoff();
    assert(wakeCount == 1U && core->hasPendingDvfsBoost());
    assert(core->takePendingDvfsBoost() == NNV_DVFS_BOOST_SUBMIT);
    assert(!core->hasPendingDvfsBoost());

    // Once at OPP 3 (918 MHz), submits pay zero wakeups; display fence wait wakes once to reach OPP 5.
    wakeCount = 0U;
    core->updateDvfsTelemetry(true, GA10B_DVFS_OPP_918_MHZ, 3U, 6U,
                              GA10B_DVFS_OPP_1300P5_MHZ, NNV_DVFS_EMC_FLOOR_MID_KHZ, 5U);
    core->noteSubmitKickoff();
    assert(wakeCount == 0U && !core->hasPendingDvfsBoost());
    core->noteDisplayWait();
    core->noteDisplayWait();
    assert(wakeCount == 1U && core->takePendingDvfsBoost() == NNV_DVFS_BOOST_DISPLAY_WAIT);

    // At thermal cap (curOpp == maxAllowedOpp == 3), display wait does NOT wake redundantly.
    wakeCount = 0U;
    core->updateDvfsTelemetry(true, GA10B_DVFS_OPP_918_MHZ, 3U, 6U,
                              GA10B_DVFS_OPP_918_MHZ, NNV_DVFS_EMC_FLOOR_MID_KHZ, 3U);
    core->noteDisplayWait();
    assert(wakeCount == 0U && !core->hasPendingDvfsBoost());

    // 4. Full DVFS state machine: hysteretic step-down, 1.0 s idle floor, instant boost,
    //    85 C / 90 C thermal cap + <= 80 C hysteresis release, and EMC tier deduplication.
    NvidiaDvfsGovernor gov;
    assert(gov.init(opps, 6U, GA10B_DVFS_OPP_1300P5_MHZ));
    gov.commitEmcFloorKhz(NNV_DVFS_EMC_FLOOR_HIGH_KHZ);
    assert(gov.currentOppIdx() == 5U && gov.recommendedPollMs() == 100U);

    uint32_t emcCalls = 0U;
    uint32_t lastEmcKhz = NNV_DVFS_EMC_FLOOR_HIGH_KHZ;
    auto applyDecision = [&](const NvidiaDvfsDecision &d) {
        if (d.emcChanged && d.targetRateHz >= gov.currentRateHz()) {
            ++emcCalls;
            lastEmcKhz = d.targetEmcFloorKhz;
            gov.commitEmcFloorKhz(d.targetEmcFloorKhz);
        }
        if (d.clockChanged) {
            gov.commitClockChange(d.targetOppIdx, d.targetRateHz);
        }
        if (d.emcChanged && gov.lastCommittedEmcFloorKhz() != d.targetEmcFloorKhz) {
            ++emcCalls;
            lastEmcKhz = d.targetEmcFloorKhz;
            gov.commitEmcFloorKhz(d.targetEmcFloorKhz);
        }
    };

    // Light active load (10% util, submitDelta=1 -> NOT completely idle):
    // steps down -1 OPP every 300 ms, deduplicating EMC calls within tiers.
    NvidiaDvfsWindowSample lightSample{10U, 10U, 10U, 1ULL, 10000000ULL, true, false};
    for (int t = 1; t <= 2; ++t) {
        auto d = gov.evaluateTick(lightSample, 0U, true, 55000, 100ULL);
        assert(!d.clockChanged && !d.emcChanged && d.targetOppIdx == 5U);
        applyDecision(d);
    }
    {   // 300 ms -> OPP 4 (1122 MHz), still HIGH EMC tier (3199000 kHz -> 0 EMC IPC!)
        auto d = gov.evaluateTick(lightSample, 0U, true, 55000, 100ULL);
        assert(d.clockChanged && d.targetOppIdx == 4U && d.targetRateHz == 1122000000ULL);
        assert(!d.emcChanged && d.targetEmcFloorKhz == NNV_DVFS_EMC_FLOOR_HIGH_KHZ);
        applyDecision(d);
        assert(emcCalls == 0U);
    }
    for (int t = 0; t < 2; ++t) applyDecision(gov.evaluateTick(lightSample, 0U, true, 55000, 100ULL));
    {   // 600 ms -> OPP 3 (918 MHz), crosses into MID EMC tier (2133000 kHz -> 1 EMC IPC!)
        auto d = gov.evaluateTick(lightSample, 0U, true, 55000, 100ULL);
        assert(d.clockChanged && d.targetOppIdx == 3U && d.targetRateHz == 918000000ULL);
        assert(d.emcChanged && d.targetEmcFloorKhz == NNV_DVFS_EMC_FLOOR_MID_KHZ);
        applyDecision(d);
        assert(emcCalls == 1U && lastEmcKhz == NNV_DVFS_EMC_FLOOR_MID_KHZ);
    }
    // 900 ms -> OPP 2 (714 MHz) and 1200 ms -> OPP 1 (510 MHz): both stay in MID EMC tier (0 extra EMC IPCs!)
    for (int t = 0; t < 6; ++t) applyDecision(gov.evaluateTick(lightSample, 0U, true, 55000, 100ULL));
    assert(gov.currentOppIdx() == 1U && gov.currentRateHz() == 510000000ULL);
    assert(emcCalls == 1U && lastEmcKhz == NNV_DVFS_EMC_FLOOR_MID_KHZ);

    // High load burst (util=85% > 70%) -> immediate jump to 1300.5 MHz (OPP 5) + HIGH EMC tier.
    NvidiaDvfsWindowSample heavySample{85U, 85U, 85U, 8ULL, 100000000ULL, true, true};
    {
        auto d = gov.evaluateTick(heavySample, 0U, true, 60000, 100ULL);
        assert(d.clockChanged && d.targetOppIdx == 5U && d.targetRateHz == 1300500000ULL);
        assert(d.emcChanged && d.targetEmcFloorKhz == NNV_DVFS_EMC_FLOOR_HIGH_KHZ);
        applyDecision(d);
        assert(emcCalls == 2U);
    }

    // Completely idle from 1300.5 MHz (util=0%, submitDelta=0) for 1.0 s (10 x 100 ms):
    // must reach OPP 0 (306 MHz), safe 1600 MHz EMC floor, and switch poll interval to 500 ms!
    NvidiaDvfsWindowSample idleSample{0U, 0U, 0U, 0ULL, 100000000ULL, true, false};
    for (int t = 1; t <= 9; ++t) {
        auto d = gov.evaluateTick(idleSample, 0U, true, 55000, 100ULL);
        applyDecision(d);
        assert(gov.currentOppIdx() > 0U); // at 900 ms from OPP 5, stepped down 3 times -> OPP 2 (714 MHz)
    }
    assert(gov.currentOppIdx() == 2U);
    {   // 10th tick (1000 ms completely idle): snaps directly from OPP 2 (714 MHz) -> OPP 0 (306 MHz)!
        auto d = gov.evaluateTick(idleSample, 0U, true, 55000, 100ULL);
        assert(d.clockChanged && d.targetOppIdx == 0U && d.targetRateHz == 306000000ULL);
        assert(d.emcChanged && d.targetEmcFloorKhz == NNV_DVFS_EMC_FLOOR_IDLE_KHZ);
        assert(d.nextPollMs == 500U);
        applyDecision(d);
        assert(gov.recommendedPollMs() == 500U && lastEmcKhz == 1600000U);
    }

    // Instant boost on submit wakeup after 15 ms at 306 MHz -> jumps 306 -> 918 MHz, active 100 ms poll!
    {
        auto d = gov.evaluateTick(idleSample, NNV_DVFS_BOOST_SUBMIT, true, 58000, 15ULL);
        assert(d.clockChanged && d.targetOppIdx == 3U && d.targetRateHz == 918000000ULL);
        assert(d.emcChanged && d.targetEmcFloorKhz == NNV_DVFS_EMC_FLOOR_MID_KHZ);
        assert(d.nextPollMs == 100U);
        applyDecision(d);
    }

    // Display fence wait wakeup -> jumps immediately to 1300.5 MHz (OPP 5)!
    {
        auto d = gov.evaluateTick(idleSample, NNV_DVFS_BOOST_DISPLAY_WAIT, true, 58000, 10ULL);
        assert(d.clockChanged && d.targetOppIdx == 5U && d.targetRateHz == 1300500000ULL);
        assert(d.emcChanged && d.targetEmcFloorKhz == NNV_DVFS_EMC_FLOOR_HIGH_KHZ);
        applyDecision(d);
    }

    // Thermal protection & hysteresis under continuous 95% heavy load:
    //   85 C -> cap 918 MHz
    //   82 C -> hold 918 MHz (5 C hysteresis)
    //   90 C -> cap 510 MHz (same 2133 MHz EMC tier -> 0 extra EMC call)
    //   87 C -> hold 510 MHz
    //   83 C -> step up emergency cap 510 -> 918 MHz (still capped below 1300.5 MHz)
    //   80 C -> full release to 1300.5 MHz!
    NvidiaDvfsWindowSample maxLoad{95U, 95U, 95U, 16ULL, 100000000ULL, true, true};
    {
        uint32_t prevEmc = emcCalls;
        auto d85 = gov.evaluateTick(maxLoad, NNV_DVFS_BOOST_DISPLAY_WAIT, true, 85000, 100ULL);
        assert(d85.thermalCapHz == 918000000ULL && d85.targetOppIdx == 3U && d85.targetRateHz == 918000000ULL);
        applyDecision(d85);
        assert(emcCalls == prevEmc + 1U && lastEmcKhz == NNV_DVFS_EMC_FLOOR_MID_KHZ);

        auto d82 = gov.evaluateTick(maxLoad, 0U, true, 82000, 100ULL);
        assert(d82.thermalCapHz == 918000000ULL && d82.targetOppIdx == 3U && !d82.clockChanged);
        applyDecision(d82);

        prevEmc = emcCalls;
        auto d90 = gov.evaluateTick(maxLoad, NNV_DVFS_BOOST_DISPLAY_WAIT, true, 90000, 100ULL);
        assert(d90.thermalCapHz == 510000000ULL && d90.targetOppIdx == 1U && d90.targetRateHz == 510000000ULL);
        assert(!d90.emcChanged); // 918 MHz and 510 MHz share 2133000 kHz EMC tier!
        applyDecision(d90);
        assert(emcCalls == prevEmc);

        auto d87 = gov.evaluateTick(maxLoad, 0U, true, 87000, 100ULL);
        assert(d87.thermalCapHz == 510000000ULL && d87.targetOppIdx == 1U);
        applyDecision(d87);

        auto d83 = gov.evaluateTick(maxLoad, 0U, true, 83000, 100ULL);
        assert(d83.thermalCapHz == 918000000ULL && d83.targetOppIdx == 3U);
        applyDecision(d83);

        auto d80 = gov.evaluateTick(maxLoad, 0U, true, 80000, 100ULL);
        assert(d80.thermalCapHz == 1300500000ULL && d80.targetOppIdx == 5U && d80.targetRateHz == 1300500000ULL);
        assert(d80.emcChanged && d80.targetEmcFloorKhz == NNV_DVFS_EMC_FLOOR_HIGH_KHZ);
        applyDecision(d80);
    }

    core->detach();
    delete core;
    assert(mctx.pages.empty());
    std::printf("[PASS] test_phase5a_dvfs_pmu_and_thermal\n");
}

int main() {
    testGmmu5Level();
    testHalGa10bAndGspRm();
    testEndToEndClientAndChannel();
    testPhaseCPaths();
    testGr0GoldenCtxAndRouting();
    testLsPmuNextCoreAndPtcb();
    testPhaseDImportSyncCleanupAndScale();
    testNonStallInterruptTreeAndWaitSemAbi();
    testGopScanoutNcohAndBoAccountingAndGrBusy();
    testSetPriorityAbiAndRunlistInterleave();
    testO1BoAndMapChurn();
    testLockOrderAndGfxpAndL2EvictLast();
    testPhase5ADvfsPmuAndThermal();
    std::printf("ALL UNIXNU-NVIDIA-GPU HOST TESTS PASSED\n");
    return 0;
}
'''

def main() -> int:
    test_src = TMP / "test_gmmu_and_channel.cpp"
    test_bin = TMP / "test_gmmu_and_channel"
    test_src.write_text(TEST_CPP)

    cxx = "clang++" if subprocess.call(["which", "clang++"], stdout=subprocess.DEVNULL) == 0 else "g++"
    srcs = [
        ROOT / "hal/HalGa10b.cpp",
        ROOT / "hal/HalGspRm.cpp",
        ROOT / "src/NvidiaGmmu.cpp",
        ROOT / "src/NvidiaMemory.cpp",
        ROOT / "src/NvidiaChannel.cpp",
        ROOT / "src/NvidiaClient.cpp",
        ROOT / "src/NvidiaAccelerator.cpp",
        ROOT / "src/NvidiaGpuAddon.cpp",
        test_src,
    ]
    cmd = [
        cxx, "-std=c++17", "-g", "-O1",
        "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-I", str(ROOT / "include"),
        "-I", str(ROOT / "hal"),
        "-I", str(ROOT / "src"),
        *[str(s) for s in srcs],
        "-lz",
        "-o", str(test_bin),
    ]
    rc = subprocess.call(cmd)
    if rc != 0:
        return rc
    return subprocess.call([str(test_bin)])


if __name__ == "__main__":
    sys.exit(main())
