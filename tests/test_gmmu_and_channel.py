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

#include "NativeNvidiaABI.h"
#include "HalGa10b.h"
#include "HalGspRm.h"
#include "NvidiaAccelerator.h"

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
    uint64_t timer = 0x0000000100001234ULL;
    int bpmpCalls = 0;

    static uint32_t rd(void *ctx, uint32_t, uint32_t off) {
        auto *m = static_cast<MockMmio *>(ctx);
        if (off == GA10B_TIMER_TIME_0) return static_cast<uint32_t>(m->timer);
        if (off == GA10B_TIMER_TIME_1) return static_cast<uint32_t>(m->timer >> 32);
        auto it = m->regs.find(off);
        return it == m->regs.end() ? 0U : it->second;
    }
    static void wr(void *ctx, uint32_t, uint32_t off, uint32_t val) {
        auto *m = static_cast<MockMmio *>(ctx);
        m->regs[off] = val;
        if (off == GA10B_CTRL_DOORBELL(0)) {
            m->lastDoorbell = val;
            m->doorbellCount++;
        }
    }
    static void delay(void *, uint32_t) {}
    static int pg(void *ctx, uint32_t, uint32_t) { ++static_cast<MockMmio *>(ctx)->bpmpCalls; return 0; }
    static int rst(void *ctx, uint32_t) { ++static_cast<MockMmio *>(ctx)->bpmpCalls; return 0; }
    static int clk(void *ctx, uint32_t) { ++static_cast<MockMmio *>(ctx)->bpmpCalls; return 0; }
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

    // 8. Fault buffer decode
    uint32_t fw[8] = {0x00123000U, 0x00000001U, 0x00456000U, 0x00000002U, 0x5566U, 0x77U, 0x40U, 0x80000202U};
    auto fi = NvidiaGmmu::decodeFaultEntry(fw);
    assert(fi.valid && fi.instPtr == 0x100123000ULL && fi.faultAddr == 0x200456000ULL);
    assert(fi.engineId == 0x40U && fi.faultType == 2U && fi.clientId == 2U);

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
    Ga10bBpmpOps bpmp{&mmioState, MockMmio::pg, MockMmio::rst, MockMmio::rst, MockMmio::clk};

    HalGa10b ga(&bpmp);
    assert(ga.isIoCoherent());
    assert(ga.firmwareCount() == 17U);
    assert(ga.barRegion(0).physBase == 0x17000000ULL);
    assert(ga.barRegion(1).physBase == 0x18000000ULL);
    assert(ga.barRegion(2).physBase == 0x03b41000ULL);
    assert(ga.irqInfo().stall0Spi == 0x44U && ga.irqInfo().nonStallSpi == 0x43U);
    assert(ga.powerAndReset(mmio) == NNV_OK && mmioState.bpmpCalls == 6);
    assert(ga.mcBoot0() == 0x17b000a1U);

    uint64_t wBase = 0, wSize = 0;
    assert(ga.readWprWindow(mmio, &wBase, &wSize) == NNV_OK);
    assert(wBase == 0x10000000ULL && wSize == 0x08000000ULL);
    assert(ga.initFaultBuffer(mmio, 0x80000000ULL, 4096U) == NNV_OK);
    assert(ga.initMemoryAndRings(mmio) == NNV_OK && ga.activeLtcs() == 2U);
    assert(mmioState.regs[GA10B_PRI_RINGMASTER_CMD] == 0x00000004U);
    assert(ga.setMcEnableMask(mmio, 1U << 28U, true) == NNV_ERR_INVALID_ARG); // perfmon bit guarded
    assert(ga.setMcEnableMask(mmio, 0x00000002U, true) == NNV_OK);
    assert((mmioState.regs[GA10B_MC_ENABLE] & 0x00000002U) == 0x00000002U);
    assert(ga.submitRunlist(mmio, 0x00800000U, 0x0000000212345000ULL, 4U) == NNV_OK);
    assert(mmioState.regs[0x00800000U + GA10B_RUNLIST_SUBMIT_BASE_LO] == (0x12345000U | 0x2U));
    assert(mmioState.regs[0x00800000U + GA10B_RUNLIST_SUBMIT_BASE_HI] == 0x2U);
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
    NativeNvidiaUnmapBoReq uReq{{NATIVE_NV_ABI_VERSION, NNV_SEL_UNMAP_BO, sizeof(NativeNvidiaUnmapBoReq), 0}, mResp.gpuVa, 16384};
    assert(core.client().dispatch(NNV_SEL_UNMAP_BO, &uReq, sizeof(uReq), nullptr, nullptr) == NNV_OK);
    assert(core.client().dispatch(NNV_SEL_FREE_BO, &fReq, sizeof(fReq), nullptr, nullptr) == NNV_OK);

    core.detach();
    assert(mem.pages.empty());
    std::printf("[PASS] test_end_to_end_client_and_channel\n");
}

int main() {
    testGmmu5Level();
    testHalGa10bAndGspRm();
    testEndToEndClientAndChannel();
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
        "-o", str(test_bin),
    ]
    rc = subprocess.call(cmd)
    if rc != 0:
        return rc
    return subprocess.call([str(test_bin)])


if __name__ == "__main__":
    sys.exit(main())
