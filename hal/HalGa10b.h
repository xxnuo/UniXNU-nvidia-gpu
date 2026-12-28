// SPDX-License-Identifier: BSD-2-Clause-Patent
// Orin GA10B (0x17b, SM87) bare-metal HAL derived from nv-tegra jetson_39.2.2_GA
// linux-nvgpu (`hw_*_ga10b.h`, `fb_ga10b_fusa.c`, `acr_sw_ga10b.c`,
// `nvgpu_acr_interface_v2.h`), tegra234-soc-overlay.dtsi, and TegraBpmp.h.

#ifndef UNIXNU_HAL_GA10B_H
#define UNIXNU_HAL_GA10B_H

#include "NvidiaHal.h"

namespace unixnu::nv {

constexpr uint32_t GA10B_SMCARB_TIMESTAMP_CTRL = 0x0000cc8cU;
constexpr uint64_t GA10B_BAR2_VA_START = 0x0000000000010000ULL;
constexpr uint64_t GA10B_BAR2_VA_END   = 0x0000000020000000ULL;
constexpr uint64_t GA10B_BAR2_ENG_METHOD_VA_BASE = 0x0000000000100000ULL;
constexpr uint32_t GA10B_ENG_METHOD_BUF_BYTES    = 16384U;
constexpr uint64_t GA10B_BAR2_FAULT_BUF_VA       = 0x0000000000300000ULL;
constexpr uint32_t GA10B_FAULT_BUF_BYTES         = 16384U;

// Verified live Orin DT `gpu@17000000` MMIO ranges (`tegra234-soc-overlay.dtsi:363-387`).
constexpr uint64_t GA10B_BAR0_PHYS       = 0x17000000ULL;
constexpr uint64_t GA10B_BAR0_SIZE       = 0x01000000ULL;
constexpr uint64_t GA10B_BAR1_PHYS       = 0x18000000ULL;
constexpr uint64_t GA10B_BAR1_SIZE       = 0x01000000ULL;
constexpr uint64_t GA10B_CTRL_PHYS       = 0x03b41000ULL;
constexpr uint64_t GA10B_CTRL_SIZE       = 0x00001000ULL;

// Verified live Orin DT GICv3 SPIs (`tegra234-soc-overlay.dtsi:369-373`).
constexpr uint32_t GA10B_IRQ_STALL0      = 0x44U; // 68
constexpr uint32_t GA10B_IRQ_STALL1      = 0x46U; // 70
constexpr uint32_t GA10B_IRQ_STALL2      = 0x47U; // 71
constexpr uint32_t GA10B_IRQ_NONSTALL    = 0x43U; // 67

// Verified Orin GA10B hardware register offsets (`hw_*_ga10b.h`).
constexpr uint32_t GA10B_MC_BOOT_0                  = 0x00000000U;
constexpr uint32_t GA10B_MC_ENABLE                  = 0x00000200U;
constexpr uint32_t GA10B_MC_ELPG_ENABLE             = 0x0000020cU;
constexpr uint32_t GA10B_MC_DEVICE_ENABLE(uint32_t i) { return 0x00000600U + i * 4U; }
constexpr uint32_t GA10B_BUS_INTR_0                 = 0x00001100U;
constexpr uint32_t GA10B_BUS_BIND_STATUS            = 0x00001710U;
constexpr uint32_t GA10B_BUS_BAR2_BLOCK             = 0x00001714U;
constexpr uint32_t GA10B_TIMER_PRI_TIMEOUT_SAVE_0   = 0x00009084U;
constexpr uint32_t GA10B_TIMER_PRI_TIMEOUT_SAVE_1   = 0x00009088U;
constexpr uint32_t GA10B_TIMER_TIME_0               = 0x00009400U;
constexpr uint32_t GA10B_TIMER_TIME_1               = 0x00009410U;
constexpr uint32_t GA10B_TOP_NUM_GPCS               = 0x00022430U;
constexpr uint32_t GA10B_TOP_NUM_LTCS               = 0x00022454U;
constexpr uint32_t GA10B_TOP_DEVICE_INFO_CFG        = 0x000224fcU;
constexpr uint32_t GA10B_TOP_DEVICE_INFO2(uint32_t i) { return 0x00022800U + i * 4U; }
constexpr uint32_t GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(uint32_t i) { return 0x00004c20U + i * 8192U; }
constexpr uint32_t GA10B_FB_HSHUB_PRG_CONFIG(uint32_t i)      { return 0x00004c7cU + i * 8192U; }
constexpr uint32_t GA10B_FB_FBHUB_NUM_ACTIVE_LTCS   = 0x00100800U;
constexpr uint32_t GA10B_FB_NISO_FLUSH_SYSMEM_ADDR  = 0x00100c10U;
constexpr uint32_t GA10B_FB_MMU_CTRL                = 0x00100c80U;
constexpr uint32_t GA10B_FB_MMU_INVALIDATE_PDB      = 0x00100cb8U;
constexpr uint32_t GA10B_FB_MMU_INVALIDATE          = 0x00100cbcU;
constexpr uint32_t GA10B_FB_MMU_DEBUG_CTRL          = 0x00100cc4U;
constexpr uint32_t GA10B_FB_MMU_DEBUG_WR            = 0x00100cc8U;
constexpr uint32_t GA10B_FB_MMU_DEBUG_RD            = 0x00100cccU;
constexpr uint32_t GA10B_FB_PRIV_MMU_PHY_SECURE     = 0x00100ce4U;
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_LO(uint32_t i)   { return 0x00100e24U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_HI(uint32_t i)   { return 0x00100e28U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_GET(uint32_t i)  { return 0x00100e2cU + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_PUT(uint32_t i)  { return 0x00100e30U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_SIZE(uint32_t i) { return 0x00100e34U + i * 20U; }
// Verified against `hw_fb_ga10b.h:214-256`.
constexpr uint32_t GA10B_FB_MMU_FAULT_ADDR_LO       = 0x00100e4cU;
constexpr uint32_t GA10B_FB_MMU_FAULT_ADDR_HI       = 0x00100e50U;
constexpr uint32_t GA10B_FB_MMU_FAULT_INST_LO       = 0x00100e54U;
constexpr uint32_t GA10B_FB_MMU_FAULT_INST_HI       = 0x00100e58U;
constexpr uint32_t GA10B_FB_MMU_FAULT_INFO          = 0x00100e5cU;
constexpr uint32_t GA10B_FB_MMU_FAULT_STATUS        = 0x00100e60U;
constexpr uint32_t GA10B_FLUSH_FB_FLUSH               = 0x00070000U;
constexpr uint32_t GA10B_FLUSH_L2_SYSTEM_INVALIDATE = 0x00070004U;
constexpr uint32_t GA10B_FLUSH_L2_CLEAN_COMPTAGS    = 0x0007000cU;
constexpr uint32_t GA10B_FLUSH_L2_FLUSH_DIRTY       = 0x00070010U;
constexpr uint32_t GA10B_FB_MMU_NUM_ACTIVE_LTCS     = 0x00100ec0U;
constexpr uint32_t GA10B_FB_MMU_CBC_BASE            = 0x00100ec4U;
constexpr uint32_t GA10B_FB_MMU_CBC_TOP             = 0x00100ec8U;
constexpr uint32_t GA10B_FB_MMU_CBC_MAX             = 0x00100eccU;
constexpr uint32_t GA10B_FB_MMU_CBC_MAX_SAFE        = 0x80000000U;
constexpr uint32_t GA10B_CE_LCE_INTR_EN(uint32_t i)          { return 0x0010440cU + i * 128U; }
constexpr uint32_t GA10B_CE_INTR_STATUS(uint32_t i)          { return 0x00104410U + i * 128U; }
constexpr uint32_t GA10B_CE_LCE_INTR_NOTIFY_CTRL(uint32_t i) { return 0x00104424U + i * 128U; }
constexpr uint32_t GA10B_CE_LCE_INTR_CTRL(uint32_t i)        { return 0x0010442cU + i * 128U; }
constexpr uint32_t GA10B_PPWR_FALCON_BASE           = 0x0010a000U;
constexpr uint32_t GA10B_PPWR_FALCON_IRQSCLR        = 0x0010a004U;
constexpr uint32_t GA10B_PPWR_FALCON_IRQSTAT        = 0x0010a008U;
constexpr uint32_t GA10B_PPWR_FALCON_IRQSTAT_SWGEN0 = 0x00000040U;
constexpr uint32_t GA10B_PPWR_FALCON_ENGINE         = 0x0010a3c0U;
constexpr uint32_t GA10B_PPWR_PMU_MAILBOX(uint32_t i) { return 0x0010a450U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_NEW_INSTBLK       = 0x0010a480U;
constexpr uint32_t GA10B_PPWR_PMU_MSGQ_HEAD         = 0x0010a4c8U;
constexpr uint32_t GA10B_PPWR_PMU_MSGQ_TAIL         = 0x0010a4ccU;
constexpr uint32_t GA10B_PPWR_PMU_DEBUG(uint32_t i) { return 0x0010a5c0U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_BAR0_ERR_STATUS   = 0x0010a7b0U;
constexpr uint32_t GA10B_PPWR_PMU_QUEUE_HEAD(uint32_t i) { return 0x0010a800U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_QUEUE_TAIL(uint32_t i) { return 0x0010a820U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_BAR0_FECS_ERROR   = 0x0010a988U;
constexpr uint32_t GA10B_PPWR_PMU_BAR0_HOST_ERROR   = 0x0010a990U;
constexpr uint32_t GA10B_PPWR_FALCON2_BASE          = 0x0010b000U;
constexpr uint32_t GA10B_PPWR_PMU_IDLE_MASK(uint32_t i)   { return 0x0010be40U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_IDLE_MASK_1(uint32_t i) { return 0x0010be80U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_IDLE_MASK_2(uint32_t i) { return 0x0010bec0U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_IDLE_COUNT(uint32_t i)  { return 0x0010bf80U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_IDLE_CTRL(uint32_t i)   { return 0x0010bfc0U + i * 4U; }
constexpr uint32_t GA10B_PPWR_PMU_IDLE_MASK_GR           = 0x00000001U;
constexpr uint32_t GA10B_PPWR_PMU_IDLE_MASK_CE2          = 0x00200000U;
constexpr uint32_t GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK  = 0x7FFFFFFFU;
constexpr uint32_t GA10B_PPWR_PMU_IDLE_COUNT_RESET       = (1U << 31U);
constexpr uint32_t GA10B_PPWR_PMU_IDLE_CTRL_VALUE_MASK   = 0x00000003U;
constexpr uint32_t GA10B_PPWR_PMU_IDLE_CTRL_VALUE_BUSY   = 0x00000002U;
constexpr uint32_t GA10B_PPWR_PMU_IDLE_CTRL_VALUE_ALWAYS = 0x00000003U;
constexpr uint32_t GA10B_PPWR_PMU_IDLE_CTRL_FILTER_MASK  = 0x00000004U;
constexpr uint32_t GA10B_PGSP_FALCON_BASE           = 0x00110000U;
constexpr uint32_t GA10B_PGSP_FALCON_ENGINE         = 0x001103c0U;
constexpr uint32_t GA10B_PGSP_FBIF_TRANSCFG(uint32_t i) { return 0x00110600U + i * 4U; }
constexpr uint32_t GA10B_PGSP_FALCON2_BASE          = 0x00111000U;
constexpr uint32_t GA10B_PRI_RINGMASTER_CMD         = 0x0012004cU;
constexpr uint32_t GA10B_PRI_RINGMASTER_START_RESULTS = 0x00120050U;
constexpr uint32_t GA10B_PRI_RINGMASTER_INTR_STATUS0  = 0x00120058U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_ADR       = 0x00122120U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_WRDAT     = 0x00122124U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_INFO      = 0x00122128U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_CODE      = 0x0012212cU;
constexpr uint32_t GA10B_LTC0_LTS0_CBC_CTRL1        = 0x0014046cU;
constexpr uint32_t GA10B_LTC_STRIDE                 = 0x00002000U;
constexpr uint32_t GA10B_LTS_STRIDE                 = 0x00000200U;
constexpr uint32_t GA10B_LTC_CBC_CTRL1              = 0x0017e26cU;
constexpr uint32_t GA10B_LTC_CBC_CTRL2              = 0x0017e270U;
constexpr uint32_t GA10B_LTC_CBC_CTRL3              = 0x0017e274U;
constexpr uint32_t GA10B_LTC_CBC_BASE               = 0x0017e278U;
constexpr uint32_t GA10B_LTC_CBC_PARAM2             = 0x0017e3f4U;
constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_2        = 0x0017e2b0U;
constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_2_L2_BYPASS = 0x10000000U;
constexpr uint32_t GA10B_GR_FECS_BASE               = 0x00409000U;
constexpr uint32_t GA10B_GR_GPCCS_BASE              = 0x0041a000U;
constexpr uint32_t GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL = 0x0041a610U;
constexpr uint32_t GA10B_GR_GPC0_GPCCS_ENGINE_RESET_CTL = 0x00502610U;

constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_0        = 0x0017e2acU;
constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_SHIFT   = 16U;
constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_MASK    = (0x1FU << 16U);
constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_DEFAULT = 16U;
constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_1        = 0x0017e39cU;
constexpr uint32_t GA10B_LTC_TSTG_SET_MGMT_3        = 0x0017e2b4U;
constexpr uint32_t GA10B_LTC_DSTG_ZBC_INDEX         = 0x0017e338U;
constexpr uint32_t GA10B_LTC_DSTG_ZBC_COLOR(uint32_t i) { return 0x0017e33cU + i * 4U; }
constexpr uint32_t GA10B_GR_ROPS_CROP_ZBC_INDEX     = 0x0041bcb4U;
constexpr uint32_t GA10B_GR_ROPS_CROP_ZBC_COLOR(uint32_t i) { return 0x0041bcecU + i * 4U; }

// GR0 / FECS / GPCCS / SCC / SWDX / CWD / GPC0 registers (`hw_gr_ga10b.h`, `hw_proj_ga10b.h`).
constexpr uint32_t GA10B_GR_DEBUG_0                 = 0x00400080U;
constexpr uint32_t GA10B_GR_DEBUG_2                 = 0x00400088U;
constexpr uint32_t GA10B_GR_INTR                    = 0x00400100U;
constexpr uint32_t GA10B_GR_EXCEPTION               = 0x00400108U;
constexpr uint32_t GA10B_GR_EXCEPTION1              = 0x00400118U;
constexpr uint32_t GA10B_GR_EXCEPTION1_EN           = 0x00400130U;
constexpr uint32_t GA10B_GR_EXCEPTION_EN            = 0x00400138U;
constexpr uint32_t GA10B_GR_INTR_EN                 = 0x0040013cU;
constexpr uint32_t GA10B_GR_INTR_RETRIGGER          = 0x00400158U;
constexpr uint32_t GA10B_GR_INTR_NOTIFY_CTRL        = 0x00400160U;
constexpr uint32_t GA10B_GR_PIPE_BUNDLE_ADDRESS     = 0x00400200U;
constexpr uint32_t GA10B_GR_PIPE_BUNDLE_DATA        = 0x00400204U;
constexpr uint32_t GA10B_GR_PIPE_BUNDLE_CONFIG      = 0x00400208U;
constexpr uint32_t GA10B_GR_PIPE_BUNDLE_DATA_HI     = 0x0040020cU;
constexpr uint32_t GA10B_GR_GPFIFO_CTL              = 0x00400500U;
constexpr uint32_t GA10B_GR_ENGINE_CONFIG           = 0x00400614U;
constexpr uint32_t GA10B_GR_STATUS                  = 0x00400700U;
constexpr uint32_t GA10B_GR_FE_HWW_ESR              = 0x00404000U;
constexpr uint32_t GA10B_GR_FE_GO_IDLE_TIMEOUT      = 0x00404154U;
constexpr uint32_t GA10B_GR_FE_COMPUTE_GO_IDLE_TIMEOUT = 0x00404160U;
constexpr uint32_t GA10B_GR_FE_PWR_MODE             = 0x00404170U;
constexpr uint32_t GA10B_GR_FE_GFXP_WFI_TIMEOUT     = 0x004041c0U;
constexpr uint32_t GA10B_GR_MME_SHADOW_RAM_INDEX    = 0x00404488U;
constexpr uint32_t GA10B_GR_MME_SHADOW_RAM_DATA     = 0x0040448cU;
constexpr uint32_t GA10B_GR_MME_HWW_ESR             = 0x00404490U;
constexpr uint32_t GA10B_GR_MEMFMT_HWW_ESR          = 0x00404600U;
constexpr uint32_t GA10B_GR_DS_TGA_CONSTRAINT_BETA  = 0x00405830U;
constexpr uint32_t GA10B_GR_DS_HWW_ESR              = 0x00405840U;
constexpr uint32_t GA10B_GR_DS_TGA_CONSTRAINT_ALPHA = 0x0040585cU;
constexpr uint32_t GA10B_GR_DS_NUM_TPC_PER_GPC(uint32_t i) { return 0x00405870U + i * 4U; }
constexpr uint32_t GA10B_GR_SSYNC_HWW_ESR           = 0x00405a14U;
constexpr uint32_t GA10B_GR_CWD_FS                  = 0x00405b00U;
constexpr uint32_t GA10B_GR_CWD_GPC_TPC_ID(uint32_t i) { return 0x00405b60U + i * 4U; }
constexpr uint32_t GA10B_GR_CWD_SM_ID(uint32_t i)      { return 0x00405ba0U + i * 4U; }
constexpr uint32_t GA10B_GR_PD_HWW_ESR              = 0x00406018U;
constexpr uint32_t GA10B_GR_PD_NUM_TPC_PER_GPC(uint32_t i) { return 0x00406028U + i * 4U; }
constexpr uint32_t GA10B_GR_PD_AB_DIST_CFG0         = 0x004064c0U;
constexpr uint32_t GA10B_GR_PD_AB_DIST_CFG1         = 0x004064c4U;
constexpr uint32_t GA10B_GR_PD_AB_DIST_CFG2         = 0x004064c8U;
constexpr uint32_t GA10B_GR_PD_DIST_SKIP_TABLE(uint32_t i) { return 0x004064d0U + i * 4U; }
constexpr uint32_t GA10B_GR_RSTR2D_GPC_MAP(uint32_t i)     { return 0x0040780cU + i * 4U; }
constexpr uint32_t GA10B_GR_RSTR2D_MAP_TABLE_CFG           = 0x004078bcU;
constexpr uint32_t GA10B_GR_SCC_BUNDLE_CB_BASE      = 0x00408004U;
constexpr uint32_t GA10B_GR_SCC_BUNDLE_CB_SIZE      = 0x00408008U;
constexpr uint32_t GA10B_GR_SCC_PAGEPOOL_BASE       = 0x0040800cU;
constexpr uint32_t GA10B_GR_SCC_PAGEPOOL            = 0x00408010U;
constexpr uint32_t GA10B_GR_SCC_HWW_ESR             = 0x00408030U;
constexpr uint32_t GA10B_GR_SCC_RM_RTV_CB_BASE      = 0x00408070U;
constexpr uint32_t GA10B_GR_SCC_RM_RTV_CB_SIZE      = 0x00408074U;
constexpr uint32_t GA10B_GR_SCC_RM_GFXP_RESERVE     = 0x00408078U;
constexpr uint32_t GA10B_GR_FECS_CPUCTL_ALIAS       = 0x00409130U;
constexpr uint32_t GA10B_GR_FECS_CTXSW_STATUS_1     = 0x00409400U;
constexpr uint32_t GA10B_GR_FECS_CTXSW_IDLESTATE    = 0x00409420U;
constexpr uint32_t GA10B_GR_FECS_METHOD_DATA        = 0x00409500U;
constexpr uint32_t GA10B_GR_FECS_METHOD_PUSH        = 0x00409504U;
constexpr uint32_t GA10B_GR_FECS_METHOD_DISCOVER_PREEMPTION_IMAGE_SIZE = 0x1aU;
constexpr uint32_t GA10B_GR_FECS_CTX_STATE_STORE_MAJOR_REV_ID = 0x0040960cU;
constexpr uint32_t GA10B_GR_FECS_CTXSW_RESET_CTL    = 0x00409614U;
constexpr uint32_t GA10B_GR_FECS_CFG                = 0x00409620U;
constexpr uint32_t GA10B_GR_FECS_CTXSW_MAILBOX(uint32_t i) { return 0x00409800U + i * 4U; }
constexpr uint32_t GA10B_GR_FECS_CTXSW_FUNC_TRACING_MAILBOX(uint32_t i) { return 0x004098c0U + i * 4U; }
constexpr uint32_t GA10B_GR_FECS_CURRENT_CTX        = 0x00409b00U;
constexpr uint32_t GA10B_GR_FECS_CTXSW_STATUS_FE_0  = 0x00409c00U;
constexpr uint32_t GA10B_GR_FECS_HOST_INT_STATUS    = 0x00409c18U;
constexpr uint32_t GA10B_GR_FECS_HOST_INT_ENABLE    = 0x00409c24U;
constexpr uint32_t GA10B_GR_GPCS_SETUP_ATTRIB_CB_BASE = 0x00418810U;
constexpr uint32_t GA10B_GR_GPCS_PRI_MMU_CTRL       = 0x00418880U;
constexpr uint32_t GA10B_GR_GPCS_PRI_MMU_PM_UNIT_MASK = 0x00418890U;
constexpr uint32_t GA10B_GR_GPCS_PRI_MMU_PM_REQ_MASK  = 0x00418894U;
constexpr uint32_t GA10B_GR_GPCS_MMU_NUM_ACTIVE_LTCS  = 0x004188acU;
constexpr uint32_t GA10B_GR_GPCS_PRI_MMU_DEBUG_CTRL = 0x004188b0U;
constexpr uint32_t GA10B_GR_GPCS_PRI_MMU_DEBUG_WR   = 0x004188b4U;
constexpr uint32_t GA10B_GR_GPCS_PRI_MMU_DEBUG_RD   = 0x004188b8U;
constexpr uint32_t GA10B_GR_CRSTR_GPC_MAP(uint32_t i) { return 0x00418b08U + i * 4U; }
constexpr uint32_t GA10B_GR_CRSTR_MAP_TABLE_CFG     = 0x00418bb8U;
constexpr uint32_t GA10B_GR_GPCS_SWDX_BUNDLE_CB_BASE = 0x00418e24U;
constexpr uint32_t GA10B_GR_GPCS_SWDX_BUNDLE_CB_SIZE = 0x00418e28U;
constexpr uint32_t GA10B_GR_GPCS_SWDX_TC_BETA_CB_SIZE(uint32_t i) { return 0x00418ea0U + i * 4U; }
constexpr uint32_t GA10B_GR_GPCS_GCC_PAGEPOOL_BASE  = 0x00419004U;
constexpr uint32_t GA10B_GR_GPCS_GCC_PAGEPOOL       = 0x00419008U;
constexpr uint32_t GA10B_GR_GPCS_GCC_RM_RTV_CB_BASE = 0x00419034U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_PE_VAF        = 0x0041980cU;
constexpr uint32_t GA10B_GR_GPCS_TPCS_PE_PIN_CB_GLOBAL_BASE = 0x00419848U;
constexpr uint32_t GA10B_GR_GPC0_TPC0_SM_DISP_CTRL  = 0x005043a4U;
constexpr uint32_t GA10B_GR_GPC0_TPC0_SM_L1TAG_CTRL = 0x005043f0U;
constexpr uint32_t GA10B_GR_GPC0_TPC0_SM0_HWW_WARP_ESR_REPORT_MASK = 0x00504728U;
constexpr uint32_t GA10B_GR_GPCS_SETUP_DEBUG        = 0x00418800U;
constexpr uint32_t GA10B_GR_GPCS_ZCULL_SM_IN_GPC_NUMBER_MAP(uint32_t i) { return 0x00418980U + i * 4U; }
constexpr uint32_t GA10B_GR_GPCS_TPCS_TEX_LOD_DBG   = 0x00419a04U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_SM_DISP_CTRL  = 0x00419ba4U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_SM_L1TAG_CTRL = 0x00419bf0U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_SMS_HWW_WARP_ESR_REPORT_MASK = 0x00419ea8U;
constexpr uint32_t GA10B_GR_GPCS_PPCS_WWDX_SM_NUM_RCP = 0x0041bfd4U;
constexpr uint32_t GA10B_GR_GPC0_ZCULL_FS           = 0x00500910U;
constexpr uint32_t GA10B_GR_GPC0_ZCULL_RAM_ADDR     = 0x00500914U;
constexpr uint32_t GA10B_GR_GPC0_ZCULL_SM_NUM_RCP   = 0x00500918U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_SM_TEXIO_CTRL = 0x00419bd8U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_MPC_PIX_DEBUG = 0x00419c04U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_MPC_VTG_CB_GLOBAL_BASE = 0x00419c2cU;
constexpr uint32_t GA10B_GR_GPCS_TPCS_TEX_RM_CB_0   = 0x00419e00U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_TEX_RM_CB_1   = 0x00419e04U;
constexpr uint32_t GA10B_GR_GPCS_TPCS_TPCCS_TPC_EXCEPTION_EN = 0x00419d0cU;
constexpr uint32_t GA10B_GR_GPCS_TPCS_SMS_HWW_GLOBAL_ESR = 0x00419eb4U;
constexpr uint32_t GA10B_GR_GPCCS_CPUCTL_ALIAS      = 0x0041a130U;
constexpr uint32_t GA10B_GR_GPCCS_CTXSW_RESET_CTL   = 0x0041a614U;
constexpr uint32_t GA10B_GR_GPCS_GPCCS_GPC_EXCEPTION_EN = 0x0041ac94U;
constexpr uint32_t GA10B_GR_GPCS_ROPS_ZROP_HWW_ESR  = 0x0041bc38U;
constexpr uint32_t GA10B_GR_GPCS_ROPS_CROP_HWW_ESR  = 0x0041bcbcU;
constexpr uint32_t GA10B_GR_GPCS_TPCS_PES_VSC_VPC   = 0x0041be08U;
constexpr uint32_t GA10B_GR_PPCS_WWDX_MAP_GPC_MAP(uint32_t i) { return 0x0041bf00U + i * 4U; }
constexpr uint32_t GA10B_GR_PPCS_WWDX_MAP_TABLE_CFG_COEFF(uint32_t i) { return 0x0041bfb0U + i * 4U; }
constexpr uint32_t GA10B_GR_PPCS_WWDX_MAP_TABLE_CFG = 0x0041bfd0U;
constexpr uint32_t GA10B_GR_GPC0_SWDX_PES_MASK      = 0x005001d0U;
constexpr uint32_t GA10B_GR_GPC0_SWDX_RM_SPILL_BUFFER_ADDR = 0x005001d8U;
constexpr uint32_t GA10B_GR_GPC0_SWDX_RM_SPILL_BUFFER_SIZE = 0x005001dcU;
constexpr uint32_t GA10B_GR_GPCS_SWDX_BETA_CB_CTRL  = 0x004181e4U;
constexpr uint32_t GA10B_GR_GPCS_PPCS_CBM_BETA_CB_CTRL = 0x0041befcU;
constexpr uint32_t GA10B_GR_GPC0_GPM_PD_SM_ID(uint32_t i) { return 0x00500c10U + i * 4U; }
constexpr uint32_t GA10B_GR_GPC0_GPM_PD_PES_TPC_ID_MASK(uint32_t i) { return 0x00500c30U + i * 4U; }
constexpr uint32_t GA10B_GR_GPC0_GPM_PD_LIVE_PHYSICAL_PES = 0x00500c50U;
constexpr uint32_t GA10B_GR_GPC0_GPCCS_CTXSW_STATUS_1 = 0x00502400U;
constexpr uint32_t GA10B_GR_GPC0_GPCCS_CTXSW_IDLESTATE = 0x00502420U;
constexpr uint32_t GA10B_GR_GPC0_FS_GPC             = 0x00502608U;
constexpr uint32_t GA10B_GR_GPC0_CFG                = 0x00502620U;
constexpr uint32_t GA10B_GR_GPC0_GPCCS_CTXSW_MAILBOX(uint32_t i) { return 0x00502800U + i * 4U; }
constexpr uint32_t GA10B_GR_GPC0_GPCCS_CTXSW_FUNC_TRACING_MAILBOX(uint32_t i) { return 0x005028c0U + i * 4U; }
constexpr uint32_t GA10B_GR_GPC0_GPCCS_CTXSW_STATUS_GPC_0 = 0x00502c04U;
constexpr uint32_t GA10B_GR_GPC0_GPCCS_GPC_EXCEPTION = 0x00502c90U;
constexpr uint32_t GA10B_GR_GPC0_PPC0_PES_VSC_STREM             = 0x00503018U;
constexpr uint32_t GA10B_GR_GPC0_PPC0_CBM_BETA_CB_SIZE         = 0x005030c0U;
constexpr uint32_t GA10B_GR_GPC0_PPC0_CBM_ALPHA_CB_SIZE        = 0x005030e4U;
constexpr uint32_t GA10B_GR_GPC0_PPC0_CBM_BETA_STEADY_CB_SIZE  = 0x005030f0U;
constexpr uint32_t GA10B_GR_GPC0_PPC0_CBM_BETA_CB_OFFSET       = 0x005030f4U;
constexpr uint32_t GA10B_GR_GPC0_PPC0_CBM_ALPHA_CB_OFFSET      = 0x005030f8U;
constexpr uint32_t GA10B_GR_GPC0_TPC0_SM_CFG        = 0x00504608U;
constexpr uint32_t GA10B_GR_GPC_STRIDE              = 0x00008000U;
constexpr uint32_t GA10B_GR_PPC_IN_GPC_STRIDE       = 0x00000200U;
constexpr uint32_t GA10B_GR_TPC_IN_GPC_STRIDE       = 0x00000800U;
constexpr uint32_t GA10B_GR_GO_IDLE_BUNDLE          = 0x0000e100U;
constexpr uint32_t GA10B_GR_PRIV_ACCESS_MAP_SIZE    = 512U * 1024U;
constexpr uint32_t GA10B_GR_BUNDLE_CB_SIZE          = 0x30U * 256U;   // 12 KiB
constexpr uint32_t GA10B_GR_PAGEPOOL_CB_SIZE        = 0x200U * 256U;  // 128 KiB
constexpr uint32_t GA10B_GR_ATTRIB_CB_SIZE          = 0x800U * 32U * 8U * 2U; // 1 MiB (8 TPCs, alpha+beta)
constexpr uint32_t GA10B_GR_RTV_CB_SIZE             = 0x800U * 256U;  // 512 KiB
// Verified GA10B GFXP preemption buffer sizes (`gr_init_ga10b.c`, `gr_init_tu104.c`, `gr_init_gp10b_fusa.c`).
constexpr uint32_t GA10B_GR_GFXP_SPILL_BYTES        = 0x2e0U * 256U;  // 188416 B (184 KiB)
constexpr uint32_t GA10B_GR_GFXP_PAGEPOOL_BYTES     = 0x200U * 256U;  // 131072 B (128 KiB)
constexpr uint32_t GA10B_GR_GFXP_BETA_CB_SIZE       = 0x1100U;
constexpr uint32_t GA10B_GR_GFXP_ALPHA_CB_SIZE      = 0x800U;
constexpr uint32_t GA10B_GR_GFXP_ATTRIB_CB_BYTES    = (GA10B_GR_GFXP_BETA_CB_SIZE + GA10B_GR_GFXP_ALPHA_CB_SIZE) * 32U * 8U; // 1638400 B
constexpr uint32_t GA10B_GR_GFXP_RTV_CB_DIV_256B    = 0x820U;         // default(0x800) + db_adder(0) + gfxp_adder(0x20)
constexpr uint32_t GA10B_GR_GFXP_RTV_CB_ADDER_DIV_256B = 0x20U;
constexpr uint32_t GA10B_GR_GFXP_RTV_CB_BYTES       = GA10B_GR_GFXP_RTV_CB_DIV_256B * 256U; // 532480 B
constexpr uint32_t GA10B_GR_GFXP_CBES_RESERVE       = 0x100U;
constexpr uint32_t GA10B_GR_GFXP_WFI_TIMEOUT_US     = 100U;

// NVC797 subchannel and report semaphore methods (`clc797.h`).
constexpr uint32_t GA10B_SUBCH_3D                   = 0U;
constexpr uint32_t GA10B_3D_SET_OBJECT              = 0x0000U;
constexpr uint32_t GA10B_3D_SET_REPORT_SEM_PAYLOAD_LO = 0x0158U;
constexpr uint32_t GA10B_FB_MMU_WPR_ALLOW_READ      = 0x001fa814U;
constexpr uint32_t GA10B_FB_MMU_WPR_ALLOW_WRITE     = 0x001fa818U;
constexpr uint32_t GA10B_FB_MMU_WPR1_ADDR_LO        = 0x001fa81cU;
constexpr uint32_t GA10B_FB_MMU_WPR1_ADDR_HI        = 0x001fa820U;
constexpr uint32_t GA10B_FB_MMU_WPR2_ADDR_LO        = 0x001fa824U;
constexpr uint32_t GA10B_FB_MMU_WPR2_ADDR_HI        = 0x001fa828U;
constexpr uint32_t GA10B_CTRL_DOORBELL(uint32_t i)  { return 0x00b64000U + i * 8U; }
constexpr uint32_t GA10B_CTRL_LEGACY_ENGINE_STALL_INTR_BASE_VECTORID    = 0x00b66880U;
constexpr uint32_t GA10B_CTRL_LEGACY_ENGINE_NONSTALL_INTR_BASE_VECTORID = 0x00b66884U;
// Actual GA10B usermode doorbell (`hal_ga10b.c:1359` -> `tu104_usermode_ring_doorbell`):
// `BAR0 + func_full_phys_offset_v(0x00b80000) + func_doorbell_r(0x00030090)` (`hw_func_ga10b.h:44-48`).
constexpr uint32_t GA10B_FUNC_DOORBELL_BAR0         = 0x00bb0090U;
constexpr uint32_t GA10B_FUNC_PRIV_INTR_LEAF(uint32_t i)          { return 0x00b81000U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_LEAF_EN_SET(uint32_t i)   { return 0x00b81200U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_LEAF_EN_CLEAR(uint32_t i) { return 0x00b81400U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_TOP(uint32_t i)           { return 0x00b81600U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_TOP_EN_SET(uint32_t i)    { return 0x00b81608U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(uint32_t i)  { return 0x00b81610U + i * 4U; }
// GPFIFO host methods (`clc56f.h`).
constexpr uint32_t GA10B_HOST_NON_STALL_INTERRUPT   = 0x00000020U;
constexpr uint32_t GA10B_HOST_WFI                   = 0x00000078U;
constexpr uint32_t GA10B_HOST_WFI_SCOPE_ALL         = 0x00000001U;

// Falcon offsets relative to falcon base (`hw_falcon_ga10b.h`).
constexpr uint32_t GA10B_FALCON_IRQSTAT             = 0x00000008U;
constexpr uint32_t GA10B_FALCON_MAILBOX0            = 0x00000040U;
constexpr uint32_t GA10B_FALCON_MAILBOX1            = 0x00000044U;
constexpr uint32_t GA10B_FALCON_OS                  = 0x00000080U;
constexpr uint32_t GA10B_FALCON_DEBUGINFO           = 0x00000094U;
constexpr uint32_t GA10B_FALCON_HWCFG2              = 0x000000f4U;
constexpr uint32_t GA10B_FALCON_CPUCTL              = 0x00000100U;
constexpr uint32_t GA10B_FALCON_BOOTVEC             = 0x00000104U;
constexpr uint32_t GA10B_FALCON_HWCFG               = 0x00000108U;
constexpr uint32_t GA10B_FALCON_DMACTL              = 0x0000010cU;
constexpr uint32_t GA10B_FALCON_DMATRFBASE          = 0x00000110U;
constexpr uint32_t GA10B_FALCON_DMATRFMOFFS         = 0x00000114U;
constexpr uint32_t GA10B_FALCON_DMATRFCMD           = 0x00000118U;
constexpr uint32_t GA10B_FALCON_DMATRFFBOFFS        = 0x0000011cU;
constexpr uint32_t GA10B_FALCON_IMSTAT              = 0x00000144U;
constexpr uint32_t GA10B_FALCON_TRACEIDX            = 0x00000148U;
constexpr uint32_t GA10B_FALCON_TRACEPC             = 0x0000014cU;
constexpr uint32_t GA10B_FALCON_SCTL                = 0x00000240U;
constexpr uint32_t GA10B_GR_GPC0_GPCCS_BASE         = 0x00502000U;
constexpr uint32_t GA10B_GR_GPC1_GPCCS_BASE         = 0x0050a000U;
constexpr uint32_t GA10B_FALCON_IMEMC(uint32_t p)   { return 0x00000180U + p * 16U; }
constexpr uint32_t GA10B_FALCON_IMEMD(uint32_t p)   { return 0x00000184U + p * 16U; }
constexpr uint32_t GA10B_FALCON_IMEMT(uint32_t p)   { return 0x00000188U + p * 16U; }
constexpr uint32_t GA10B_FALCON_IMEM_PLM            = 0x00000190U;
constexpr uint32_t GA10B_FALCON_DMEMC(uint32_t p)   { return 0x000001c0U + p * 8U; }
constexpr uint32_t GA10B_FALCON_DMEMD(uint32_t p)   { return 0x000001c4U + p * 8U; }
constexpr uint32_t GA10B_FALCON_DMEM_PLM            = 0x000001f4U;
constexpr uint32_t GA10B_FALCON_IRQTMR_PLM          = 0x00000290U;
constexpr uint32_t GA10B_FALCON_MTHDCTX_PLM         = 0x00000294U;

// PRISCV offsets relative to falcon/GSP base (`hw_priscv_ga10b.h`).
constexpr uint32_t GA10B_PRISCV_BOOT_VEC_LO         = 0x00000380U;
constexpr uint32_t GA10B_PRISCV_BOOT_VEC_HI         = 0x00000384U;
constexpr uint32_t GA10B_PRISCV_CPUCTL              = 0x00000388U;
constexpr uint32_t GA10B_PRISCV_IRQMASK             = 0x00000528U;
constexpr uint32_t GA10B_PRISCV_IRQDEST             = 0x0000052cU;
constexpr uint32_t GA10B_PRISCV_BR_RETCODE          = 0x0000065cU;
constexpr uint32_t GA10B_PRISCV_BCR_CTRL            = 0x00000668U;
constexpr uint32_t GA10B_PRISCV_BCR_DMACFG          = 0x0000066cU;
constexpr uint32_t GA10B_PRISCV_BCR_PKCPARAM_LO     = 0x00000670U;
constexpr uint32_t GA10B_PRISCV_BCR_PKCPARAM_HI     = 0x00000674U;
constexpr uint32_t GA10B_PRISCV_BCR_FMCCODE_LO      = 0x00000678U;
constexpr uint32_t GA10B_PRISCV_BCR_FMCCODE_HI      = 0x0000067cU;
constexpr uint32_t GA10B_PRISCV_BCR_FMCDATA_LO      = 0x00000680U;
constexpr uint32_t GA10B_PRISCV_BCR_FMCDATA_HI      = 0x00000684U;

// Runlist registers relative to runlist PRI base (`hw_runlist_ga10b.h`).
constexpr uint32_t GA10B_RUNLIST_CH_CONFIG          = 0x00000004U;
constexpr uint32_t GA10B_RUNLIST_DB_CONFIG          = 0x00000008U;
constexpr uint32_t GA10B_RUNLIST_PBDMA_CONFIG(uint32_t i) { return 0x00000010U + i * 4U; }
constexpr uint32_t GA10B_RUNLIST_USERD_WRITEBACK    = 0x00000028U;
constexpr uint32_t GA10B_RUNLIST_ENGINE_STATUS1(uint32_t i) { return 0x00000038U + i * 8U; }
constexpr uint32_t GA10B_RUNLIST_SUBMIT_BASE_LO     = 0x00000080U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT_BASE_HI     = 0x00000084U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT             = 0x00000088U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT_INFO        = 0x0000008cU;
constexpr uint32_t GA10B_RUNLIST_SUBMIT_INFO_PENDING = 0x00008000U;
constexpr uint32_t GA10B_RUNLIST_SCHED_DISABLE      = 0x00000094U;
constexpr uint32_t GA10B_RUNLIST_PREEMPT            = 0x00000098U;
constexpr uint32_t GA10B_RUNLIST_PREEMPT_PENDING_MASK = 0x00300000U;
constexpr uint32_t GA10B_RUNLIST_PREEMPT_TYPE_RUNLIST = 0x00000000U;
constexpr uint32_t GA10B_RUNLIST_PREEMPT_TYPE_TSG     = 0x01000000U;
constexpr uint32_t GA10B_RUNLIST_INTR_0             = 0x00000100U;
constexpr uint32_t GA10B_RUNLIST_INTR_0_EN_SET_TREE(uint32_t i) { return 0x00000120U + i * 8U; }
constexpr uint32_t GA10B_RUNLIST_ENGINE_STATUS0(uint32_t i) { return 0x00000200U + i * 64U; }
constexpr uint32_t GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(uint32_t i) { return 0x00000300U + i * 4U; }

// PBDMA registers relative to `pbdma_bar0_offset` (`hw_pbdma_ga10b.h`).
constexpr uint32_t GA10B_PBDMA_GP_PUT               = 0x00000000U;
constexpr uint32_t GA10B_PBDMA_GP_GET               = 0x00000014U;
constexpr uint32_t GA10B_PBDMA_GP_FETCH             = 0x00000050U;
constexpr uint32_t GA10B_PBDMA_PB_HEADER            = 0x00000084U;
constexpr uint32_t GA10B_PBDMA_METHOD0              = 0x000000c0U;
constexpr uint32_t GA10B_PBDMA_INTR_0               = 0x00000108U;
constexpr uint32_t GA10B_PBDMA_GP_SHADOW_0          = 0x00000110U;
constexpr uint32_t GA10B_PBDMA_GP_SHADOW_1          = 0x00000114U;
constexpr uint32_t GA10B_PBDMA_INTR_1               = 0x00000148U;
constexpr uint32_t GA10B_PBDMA_STATUS_SCHED         = 0x0000015cU;

// Channel RAM offsets relative to CHRAM BAR0 base (`hw_runlist_ga10b.h:84-121`).
constexpr uint32_t GA10B_CHRAM_CHANNEL(uint32_t i)  { return i * 4U; }
constexpr uint32_t GA10B_CHRAM_UPDATE_ENABLE        = 0x00000002U;
constexpr uint32_t GA10B_CHRAM_UPDATE_DISABLE       = 0x00000003U;
constexpr uint32_t GA10B_CHRAM_UPDATE_FORCE_CTX_RELOAD = 0x00000200U;
constexpr uint32_t GA10B_CHRAM_CTX_RELOAD           = (1U << 9U);
constexpr uint32_t GA10B_CHRAM_ACTIVE_MASK          = (1U << 3U) | (1U << 6U) | (1U << 7U) | (1U << 10U) | (1U << 11U);
constexpr uint32_t GA10B_CHRAM_UPDATE_CLEAR         = 0xFFFFFFFFU;

// Device type enums (`nvgpu/device.h`).
constexpr uint32_t GA10B_DEVTYPE_GRAPHICS           = 0U;
constexpr uint32_t GA10B_DEVTYPE_LCE                = 19U;

// Subchannel and NVC7B5 copy engine method IDs (verified in `pushbuf-nvidia/src/lib.rs`).
constexpr uint32_t GA10B_SUBCH_COPY                 = 4U;
constexpr uint32_t GA10B_CE_SET_OBJECT              = 0x0000U;
constexpr uint32_t GA10B_CE_SET_SEMAPHORE_A         = 0x0240U;
constexpr uint32_t GA10B_CE_LAUNCH_DMA              = 0x0300U;
constexpr uint32_t GA10B_CE_OFFSET_IN_UPPER         = 0x0400U;
constexpr uint32_t GA10B_CE_XFER_NONE               = 0U;
constexpr uint32_t GA10B_CE_XFER_NON_PIPELINED      = 2U;
constexpr uint32_t GA10B_CE_FLUSH_ENABLE            = 1U << 2U;
constexpr uint32_t GA10B_CE_SEM_RELEASE_ONE_WORD    = 1U << 3U;
constexpr uint32_t GA10B_CE_SRC_PITCH               = 1U << 7U;
constexpr uint32_t GA10B_CE_DST_PITCH               = 1U << 8U;

// Parsed `top_device_info2` entry (`top_ga10b_fusa.c`).
struct Ga10bTopDevice {
	uint32_t typeEnum;
	uint32_t instId;
	uint32_t faultId;
	uint32_t resetId;
	uint32_t priBase;
	uint32_t rlPriBase;
	uint32_t rlengId;
	uint32_t runlistId;
	uint32_t chramBar0Offset;
	uint32_t intrId;
	bool isEngine;
};

// LSF WPR header wrapper (`nvgpu_acr_interface.h` + `nvgpu_acr_interface_v2.h`).
constexpr uint32_t GA10B_WPR_HDR_ID_LSF_WPR_HDR     = 2U;
constexpr uint32_t GA10B_LSF_WPR_HDR_VER_2          = 2U;
constexpr uint32_t GA10B_LSF_IMAGE_STATUS_COPY      = 1U;
// Falcon IDs verified verbatim from `include/nvgpu/falcon.h:102-134`.
constexpr uint32_t GA10B_FALCON_ID_GSPLITE          = 1U;
constexpr uint32_t GA10B_FALCON_ID_FECS             = 2U;
constexpr uint32_t GA10B_FALCON_ID_GPCCS            = 3U;
constexpr uint32_t GA10B_FALCON_ID_PMU_NEXT_CORE    = 13U;
constexpr uint32_t GA10B_FALCON_ID_PMU_RISCV_EB     = 26U;

struct Ga10bLsfWprHeader {
	uint32_t falconId;
	uint32_t lsbOffset;
	uint32_t bootstrapOwner;
	uint32_t lazyBootstrap;
	uint32_t binVersion;
	uint32_t status;
};

struct Ga10bLsfWprHeaderWrapper {
	uint16_t identifier;
	uint16_t version;
	uint32_t size;
	Ga10bLsfWprHeader hdr;
};
static_assert(sizeof(Ga10bLsfWprHeaderWrapper) == 32, "LSF_WPR_HEADER_WRAPPER must be 32 bytes");

struct Ga10bLsfBlobItem {
	uint32_t falconId;
	uint32_t binVersion;
	const uint8_t *image;
	uint32_t imageSize;
	const uint8_t *sig;
	uint32_t sigSize;
	uint32_t lazyBootstrap;
};

// Non-safety `acr-gsp.*.prod` structs (`nvgpu_acr_interface.h`, `acr_blob_construct.c`).
constexpr uint32_t GA10B_LSF_UCODE_DESC_WRAPPER_B = 2248U;
constexpr uint32_t GA10B_LSF_FLAG_FORCE_PRIV_LOAD = (1U << 3U);

struct Ga10bCtxswBlDesc {
	uint32_t startOffset;
	uint32_t size;
	uint32_t imemOffset;
	uint32_t entryPoint;
};
static_assert(sizeof(Ga10bCtxswBlDesc) == 16, "nvgpu_ctxsw_bootloader_desc must be 16 bytes");

struct Ga10bLsfLsbHeaderV1 {
	uint8_t signature[GA10B_LSF_UCODE_DESC_WRAPPER_B];
	uint32_t ucodeOff;
	uint32_t ucodeSize;
	uint32_t dataSize;
	uint32_t blCodeSize;
	uint32_t blImemOff;
	uint32_t blDataOff;
	uint32_t blDataSize;
	uint32_t appCodeOff;
	uint32_t appCodeSize;
	uint32_t appDataOff;
	uint32_t appDataSize;
	uint32_t flags;
};
static_assert(sizeof(Ga10bLsfLsbHeaderV1) == 2296, "lsf_lsb_header_v1 must be 2296 bytes");

struct Ga10bFlcnBlDmemDesc {
	uint32_t reserved[4];
	uint32_t signature[4];
	uint32_t ctxDma;
	uint32_t codeDmaBaseLo;
	uint32_t codeDmaBaseHi;
	uint32_t nonSecCodeOff;
	uint32_t nonSecCodeSize;
	uint32_t secCodeOff;
	uint32_t secCodeSize;
	uint32_t codeEntryPoint;
	uint32_t dataDmaBaseLo;
	uint32_t dataDmaBaseHi;
	uint32_t dataSize;
	uint32_t argc;
	uint32_t argv;
};
static_assert(sizeof(Ga10bFlcnBlDmemDesc) == 84, "flcn_bl_dmem_desc must be 84 bytes");

struct Ga10bFlcnAcrRegionProp {
	uint32_t startAddr;
	uint32_t endAddr;
	uint32_t regionId;
	uint32_t readMask;
	uint32_t writeMask;
	uint32_t clientMask;
	uint32_t shadowMemStartAddress;
};
static_assert(sizeof(Ga10bFlcnAcrRegionProp) == 28, "flcn_acr_region_prop must be 28 bytes");

struct Ga10bFlcnAcrRegions {
	uint32_t noRegions;
	Ga10bFlcnAcrRegionProp regionProps[2];
};

struct Ga10bFlcn2AcrDesc {
	uint32_t wprRegionId;
	uint32_t wprOffset;
	Ga10bFlcnAcrRegions regions;
	uint32_t nonWprUcodeBlobSize;
	uint64_t nonWprUcodeBlobStart;
	uint64_t lsPmuDesc;
	uint32_t gpuMode;
};
static_assert(sizeof(Ga10bFlcn2AcrDesc) == 96, "flcn2_acr_desc must be 96 bytes");

struct Ga10bNetlistAv {
	uint32_t addr;
	uint32_t value;
};
static_assert(sizeof(Ga10bNetlistAv) == 8, "netlist_av must be 8 bytes");

struct Ga10bNetlistAiv {
	uint32_t addr;
	uint32_t index;
	uint32_t value;
};
static_assert(sizeof(Ga10bNetlistAiv) == 12, "netlist_aiv must be 12 bytes");

struct Ga10bNetlistAv64 {
	uint32_t addr;
	uint32_t valueLo;
	uint32_t valueHi;
};
static_assert(sizeof(Ga10bNetlistAv64) == 12, "netlist_av64 must be 12 bytes");

struct Ga10bNetlistCtxswSegments {
	const uint8_t *fecsCode;
	uint32_t fecsCodeSize;
	const uint8_t *fecsData;
	uint32_t fecsDataSize;
	const uint8_t *gpccsCode;
	uint32_t gpccsCodeSize;
	const uint8_t *gpccsData;
	uint32_t gpccsDataSize;
};

struct Ga10bNetlistRegions {
	Ga10bNetlistCtxswSegments ucode;
	const uint8_t *swBundleInit;
	uint32_t swBundleInitCount;
	const uint8_t *swCtxLoad;
	uint32_t swCtxLoadCount;
	const uint8_t *swMethodInit;
	uint32_t swMethodInitCount;
	const uint8_t *swVeidBundleInit;
	uint32_t swVeidBundleInitCount;
	const uint8_t *swBundle64Init;
	uint32_t swBundle64InitCount;
	const uint8_t *swNonCtxLocalCompute;
	uint32_t swNonCtxLocalComputeCount;
	const uint8_t *swNonCtxLocalGfx;
	uint32_t swNonCtxLocalGfxCount;
	const uint8_t *swNonCtxGlobalCompute;
	uint32_t swNonCtxGlobalComputeCount;
	const uint8_t *swNonCtxGlobalGfx;
	uint32_t swNonCtxGlobalGfxCount;
};

struct Ga10bGrGlobalCtx {
	uint64_t circularVa;
	uint32_t circularSize;
	uint64_t pagepoolVa;
	uint32_t pagepoolSize;
	uint64_t attribVa;
	uint32_t attribSize;
	uint64_t rtvVa;
	uint32_t rtvSize;
	uint64_t privAccessMapVa;
	uint64_t goldenRaminPhys;
	uint64_t goldenCtxHeaderVa;
	uint64_t goldenGrCtxVa;
	uint32_t goldenGrCtxBytes;
};

// LS-PMU NVRISCV and PTCB Super-Surface constants & structs (`nv-tegra/drivers/linux-nvgpu`).
constexpr uint32_t GA10B_PMU_NVRISCV_WPR_RSVD_BYTES = 0x00008000U;
constexpr uint64_t GA10B_PMU_AMAP_EXTMEM2_START     = 0x8060000000000000ULL;
constexpr uint64_t GA10B_PMU_AMAP_EXTMEM3_START     = 0xA000000000000000ULL;
constexpr uint64_t GA10B_PMU_VA_START               = 0x0000000000010000ULL;
constexpr uint64_t GA10B_PMU_VA_END                 = 0x0000000020000000ULL;
constexpr uint64_t GA10B_PMU_TRACE_BUF_VA           = 0x0000000000010000ULL;
constexpr uint32_t GA10B_PMU_TRACE_BUF_BYTES        = 0x00004000U;
constexpr uint64_t GA10B_PMU_SUPER_SURFACE_VA       = 0x0000000000100000ULL;
constexpr uint32_t GA10B_PMU_SUPER_SURFACE_BYTES    = 1050112U; // 0x100600U
constexpr uint32_t GA10B_PMU_SUPER_SURFACE_DMA_BYTES = 0x00104000U; // 16 KiB aligned (>= 0x100600U)
constexpr uint32_t GA10B_PMU_SS_PTCB_CMDQ_OFF       = 0x00000800U; // fbq.cmd_queues.queue[0]
constexpr uint32_t GA10B_PMU_SS_PTCB_MSGQ_OFF       = 0x00008800U; // fbq.cmd_queues.queue[1]
constexpr uint32_t GA10B_PMU_SS_HDR_ADDR_OFF        = 0x00010C00U; // hdr.data.address.lo
constexpr uint32_t GA10B_PMU_FBQ_NUM_ELEMENTS       = 16U;
constexpr uint32_t GA10B_PMU_FBQ_ELEMENT_BYTES      = 2048U;
constexpr uint32_t GA10B_PMU_CORE_DUMP_BYTES        = 8192U;
constexpr uint32_t GA10B_PMU_BOOT_TYPE_NVRM         = 0x4E56524DU; // 'NVRM'
constexpr uint32_t GA10B_PMU_BOOT_VERSION           = 1U;
constexpr uint32_t GA10B_PMU_CPU_FREQ_HZ            = 204000000U;
constexpr uint32_t GA10B_PMU_DMAIDX_VIRT_FLAG       = (1U << 29U);
constexpr uint32_t GA10B_PMU_UNIT_ACR               = 0x0AU;
constexpr uint32_t GA10B_PMU_UNIT_INIT_DGPU         = 0x0FU;
constexpr uint32_t GA10B_PMU_RPC_ACR_INIT_WPR       = 0x00U;
constexpr uint32_t GA10B_PMU_RPC_ACR_BOOT_GR        = 0x03U;
constexpr uint32_t GA10B_PMU_RPC_TASK_ID_ACR        = 0x19U;
constexpr uint32_t GA10B_PMU_RPC_FLAG_RESPONSE      = 0x04U;

struct Ga10bFalconNextCoreUcodeDesc {
	uint32_t version;
	uint32_t bootloaderOffset;
	uint32_t bootloaderSize;
	uint32_t bootloaderParamOffset;
	uint32_t bootloaderParamSize;
	uint32_t nextCoreElfOffset;
	uint32_t nextCoreElfSize;
	uint32_t appVersion;
	uint32_t manifestOffset;
	uint32_t manifestSize;
	uint32_t monitorDataOffset;
	uint32_t monitorDataSize;
	uint32_t monitorCodeOffset;
	uint32_t monitorCodeSize;
	uint8_t isMonitorEnabled;
	uint8_t pad[3];
};
static_assert(sizeof(Ga10bFalconNextCoreUcodeDesc) == 60, "falcon_next_core_ucode_desc must be 60 bytes");

struct Ga10bFlcnMemDescV0 {
	uint32_t lo;
	uint32_t hi;
	uint32_t params;
};
static_assert(sizeof(Ga10bFlcnMemDescV0) == 12, "flcn_mem_desc_v0 must be 12 bytes");

struct Ga10bPmuBootParams {
	struct {
		uint32_t bootType;
		uint16_t size;
		uint8_t version;
		uint8_t pad;
	} bl;
	struct {
		uint64_t coreDumpPhys;
		uint32_t coreDumpSize;
		uint32_t pad;
	} rtos;
	uint32_t dummy[24];
	struct {
		uint32_t cpuFreqHz;
		Ga10bFlcnMemDescV0 gc6Ctx; // Shares offset 124 with `pmu_cmdline_args_v5.nvgpu_trace_buf` in `pmu->fw` union.
		Ga10bFlcnMemDescV0 gc6BsodCtx;
		Ga10bFlcnMemDescV0 superSurface;
		uint32_t flags;
		uint32_t ctxBindAddr;
	} cmdLineArgs;
};
static_assert(sizeof(Ga10bPmuBootParams) == 168, "nv_pmu_boot_params must be 168 bytes");
static_assert(offsetof(Ga10bPmuBootParams, rtos) == 8, "rtos offset must be 8");
static_assert(offsetof(Ga10bPmuBootParams, dummy) == 24, "dummy offset must be 24");
static_assert(offsetof(Ga10bPmuBootParams, cmdLineArgs) == 120, "cmdLineArgs offset must be 120");
static_assert(offsetof(Ga10bPmuBootParams, cmdLineArgs.gc6Ctx) == 124, "gc6Ctx/nvgpu_trace_buf offset must be 124");
static_assert(offsetof(Ga10bPmuBootParams, cmdLineArgs.superSurface) == 148, "superSurface offset must be 148");
static_assert(offsetof(Ga10bPmuBootParams, cmdLineArgs.ctxBindAddr) == 164, "ctxBindAddr offset must be 164");

struct Ga10bPmuRpcHeader {
	uint8_t flags;
	uint8_t unitId;
	uint8_t function;
	uint8_t seqNumId;
	uint8_t taskId;
	uint8_t flcnStatus;
	uint16_t rpcSize;
	uint16_t seqNumber;
	uint16_t checkSum;
	uint32_t execPmuNs;
};
static_assert(sizeof(Ga10bPmuRpcHeader) == 16, "nv_pmu_rpc_header must be 16 bytes");

struct Ga10bPmuRpcAcrInitWprRegion {
	Ga10bPmuRpcHeader hdr;
	uint32_t wprRegionId;
	uint32_t wprOffset;
	uint32_t scratch;
};
static_assert(sizeof(Ga10bPmuRpcAcrInitWprRegion) == 28, "acr_init_wpr_region must be 28 bytes");

struct Ga10bPmuRpcAcrBootstrapGrFalcons {
	Ga10bPmuRpcHeader hdr;
	uint32_t falconIdMask;
	uint32_t flags;
	uint32_t falconVaMask;
	uint32_t wprBaseVirtLo;
	uint32_t wprBaseVirtHi;
	uint32_t scratch;
};
static_assert(sizeof(Ga10bPmuRpcAcrBootstrapGrFalcons) == 40, "acr_bootstrap_gr_falcons must be 40 bytes");

struct Ga10bPmuPtcbDiag {
	uint32_t initMsgHead;
	uint32_t initMsgTail;
	uint32_t popCount;
	uint32_t popTail[4];
	uint32_t popHead[4];
	Ga10bPmuRpcHeader popHdr[4];
};

struct Ga10bNonSafetyLsfItem {
	uint32_t falconId;
	bool isPrivLoad;
	bool lazyBootstrap;
	const uint8_t *blFw;      // *_encrypt_prod.bin (16B desc + BL code)
	uint32_t blFwSize;
	const uint8_t *code;      // NETC region *_INST
	uint32_t codeSize;
	const uint8_t *data;      // NETC region *_DATA
	uint32_t dataSize;
	const uint8_t *sigFw;     // *_pkc_sig_encrypt.bin (2248B lsf_ucode_desc_wrapper)
	uint32_t sigFwSize;
	bool isNextCore = false;
	const uint8_t *nextCoreDesc = nullptr;
	uint32_t nextCoreDescSize = 0U;
	const uint8_t *nextCoreImage = nullptr;
	uint32_t nextCoreImageSize = 0U;
};

// Tegra234 BPMP power-domain, reset, and clock IDs (`TegraBpmp.h`).
constexpr uint32_t GA10B_BPMP_PD_GPU                = 0x23U;
constexpr uint32_t GA10B_BPMP_RESET_GPU             = 0x13U;
constexpr uint32_t GA10B_BPMP_CLK_FUSE              = 0x28U;
constexpr uint32_t GA10B_BPMP_CLK_GPU_SYS           = 0x130U;
constexpr uint32_t GA10B_BPMP_CLK_GPU_GPC0          = 0x29U;
constexpr uint32_t GA10B_BPMP_CLK_GPU_GPC1          = 0xecU;
constexpr int64_t  GA10B_BPMP_DEFAULT_CLK_HZ        = 1300500000LL;

// Tegra234 BPMP MRQ_CLK subcommands & flags (`include/soc/tegra/bpmp-abi.h:1098-1126`).
constexpr uint32_t GA10B_BPMP_CMD_CLK_ROUND_RATE         = 3U;
constexpr uint32_t GA10B_BPMP_CMD_CLK_GET_ALL_INFO       = 14U;
constexpr uint32_t GA10B_BPMP_CLK_HAS_SET_RATE           = (1U << 1U);
constexpr uint32_t GA10B_BPMP_CLK_RATE_PARENT_CHG_DENIED = (1U << 30U);

// GA10B NAFLL candidate DVFS OPPs on Jetson AGX Orin (`{306, 510, 714, 918, 1122, 1300.5}` MHz).
constexpr size_t   GA10B_DVFS_MAX_OPPS              = 8U;
constexpr size_t   GA10B_DVFS_DEFAULT_OPP_COUNT     = 6U;
constexpr uint64_t GA10B_DVFS_OPP_306_MHZ           = 306000000ULL;
constexpr uint64_t GA10B_DVFS_OPP_510_MHZ           = 510000000ULL;
constexpr uint64_t GA10B_DVFS_OPP_714_MHZ           = 714000000ULL;
constexpr uint64_t GA10B_DVFS_OPP_918_MHZ           = 918000000ULL;
constexpr uint64_t GA10B_DVFS_OPP_1122_MHZ          = 1122000000ULL;
constexpr uint64_t GA10B_DVFS_OPP_1300P5_MHZ        = 1300500000ULL;

// ACR generic header & RISC-V descriptor wrapper (`nvgpu_acr_interface_v2.h`).
constexpr uint32_t GA10B_WPR_HDR_ID_ACR_DESC        = 5U;
constexpr uint32_t GA10B_ACR_DESC_HDR_VER_1         = 1U;

struct Ga10bAcrGenericHeader {
	uint16_t identifier;
	uint16_t version;
	uint32_t size;
};
static_assert(sizeof(Ga10bAcrGenericHeader) == 8, "acr_generic_header must be 8 bytes");

struct Ga10bRmRiscvAcrRegionDesc {
	uint32_t regionId;
	uint32_t startAddress;
	uint32_t endAddress;
	uint64_t nonWprBlobStart;
	uint32_t nonWprBlobSize;
	uint32_t reserved[4];
};

struct Ga10bRmRiscvAcrDescV1 {
	Ga10bRmRiscvAcrRegionDesc regionDesc[2];
	uint32_t mode;
	uint32_t reserved[16];
};

struct Ga10bRmRiscvAcrDescWrapper {
	Ga10bAcrGenericHeader genericHdr;
	Ga10bRmRiscvAcrDescV1 riscvAcrDescV1;
};
static_assert(sizeof(Ga10bRmRiscvAcrDescWrapper) == 176, "RM_RISCV_ACR_DESC_WRAPPER must be 176 bytes");

struct Ga10bBpmpOps {
	void *ctx = nullptr;
	int (*pgSetState)(void *ctx, uint32_t pdId, uint32_t state) = nullptr;
	int (*resetAssert)(void *ctx, uint32_t resetId) = nullptr;
	int (*resetDeassert)(void *ctx, uint32_t resetId) = nullptr;
	int (*clkEnable)(void *ctx, uint32_t clkId) = nullptr;
	int (*clkSetRate)(void *ctx, uint32_t clkId, int64_t rateHz, int64_t *actualHz) = nullptr;
	int (*clkGetRate)(void *ctx, uint32_t clkId, int64_t *rateHz) = nullptr;
	int (*clkRoundRate)(void *ctx, uint32_t clkId, int64_t rateHz, int64_t *roundedHz) = nullptr;
	int (*clkGetFlags)(void *ctx, uint32_t clkId, uint32_t *flagsOut) = nullptr;
};

// Golden ctxsw firmware image metadata descriptors (populated from NET{A,B,C,D}).
struct Ga10bCtxswImages {
	uint64_t fecsCodePa;
	uint32_t fecsCodeSize;
	uint64_t gpccsCodePa;
	uint32_t gpccsCodeSize;
	uint64_t netBundlePa;
	uint32_t netBundleSize;
};

class HalGa10b final : public NvidiaHal {
public:
	explicit HalGa10b(const Ga10bBpmpOps *bpmp = nullptr);

	const char *name() const override { return "ga10b"; }
	const NativeNvidiaCaps &caps() const override { return caps_; }
	// Live Orin DT `/proc/device-tree/bus@0/gpu@17000000/dma-coherent` is set.
	bool isIoCoherent() const override { return true; }
	uint32_t pageTableLevels() const override { return 5U; }

	uint32_t barCount() const override { return 3U; }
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

	// Build ACR RISC-V descriptor wrapper for WPR1 authentication (`acr_sw_ga10b.c:135`).
	static void buildAcrDesc(
		Ga10bRmRiscvAcrDescWrapper *out,
		uint64_t nonWprBlobPhys,
		uint32_t nonWprBlobSize,
		uint32_t regionId = 1U);

	// Build non-safety `flcn2_acr_desc` for `acr-gsp.*.prod` (`acr_sw_ga10b.c:205-350`).
	static void buildFlcn2AcrDesc(
		Ga10bFlcn2AcrDesc *out,
		uint64_t nonWprBlobPhys,
		uint32_t nonWprBlobSize,
		uint64_t lsPmuDescPhys = 0ULL);

	// Parse FECS/GPCCS encrypted code+data slices from `NETC_img_prod_encrypted.bin`.
	static int parseNetlistCtxswSegments(
		const uint8_t *netData,
		size_t netSize,
		Ga10bNetlistCtxswSegments *out);

	// Parse full GR0 initialization regions from `NETC_img_prod_encrypted.bin`.
	static int parseNetlistRegions(
		const uint8_t *netData,
		size_t netSize,
		Ga10bNetlistRegions *out);

	// Populate the 512 KiB GR priv access map bitmap (`gr_init_ga10b.c:111-148`).
	static void buildPrivAccessMap(uint32_t *outWords, size_t byteSize);

	// Initialize per-VEID ctxsw_prog header (`hw_ctxsw_prog_ga10b.h`, `subctx.c:143-158`).
	static void initGrCtxHeader(
		uint32_t *hdrW,
		uint64_t grCtxVa,
		uint64_t patchCtxVa,
		uint64_t privAccessMapVa,
		uint64_t preemptCtxswVa = 0ULL);

	// Set main GR image zcull mode to no_ctxsw right before GOLDEN_IMAGE_SAVE (`ctx.c:656-664`).
	static void initMainGrCtxHeaderPreSave(uint32_t *mainImgW);

	// Patch main GR image header control fields without overwriting FECS magic/layout words (`ctx.c:426-477`).
	static void initMainGrCtxHeaderFields(
		uint32_t *mainImgW,
		uint64_t patchCtxVa,
		uint64_t privAccessMapVa,
		uint32_t patchCount = 0U,
		bool enableGfxp = false,
		uint64_t preemptCtxswVa = 0ULL);

	// Populate GA10B GFXP preemption buffer register patches into `patchCtxW` (`obj_ctx.c:337-368`).
	// Returns number of (addr, data) entries written, or 0 on invalid/overflowing arguments.
	static uint32_t buildGfxpPatchList(
		uint32_t *patchCtxW,
		size_t patchCtxBytes,
		uint64_t spillVa,
		uint32_t spillBytes,
		uint64_t pagepoolVa,
		uint32_t pagepoolBytes,
		uint64_t betacbVa,
		uint32_t betacbBytes,
		uint64_t rtvCbVa);

	// Point RAMIN engine_wfi_ptr (`raminW[132..133]`) at a virtual ctx_header GPU VA.
	static void setRaminGrPtr(uint32_t *raminW, uint64_t ctxHeaderVa);

	// Point RAMIN eng_method_buffer_addr (`raminW[136..137]`) at a BAR2 GPU VA (`ramin_gv11b_fusa.c:122-132`).
	static void setRaminEngMethodBuffer(uint32_t *raminW, uint64_t engMethodBufGpuVa);

	// Bind BAR2 VM instance block to GA10B_BUS_BAR2_BLOCK and wait for idle (`bus_gp10b_fusa.c:15-48`).
	int bindBar2Block(const NvidiaMmioOps &mmio, uint64_t bar2InstBlkPhys) const;

	// Program pre-ACR non-GR SLCG/BLCG `.prod` tables (`ga10b_gating_reglist.c`) and smcarb timestamp ctrl.
	int loadEarlyClockGatingProd(
		const NvidiaMmioOps &mmio,
		const Ga10bTopDevice *devs,
		size_t devCount) const;

	// Program FB NISO flush and MMU debug WR/RD buffers (`fb_gm20b_fusa.c:23-53`, `fb_ga10b_fusa.c:149`).
	int initFbHw(
		const NvidiaMmioOps &mmio,
		uint64_t sysmemFlushPhys,
		uint64_t mmuDebugWrPhys,
		uint64_t mmuDebugRdPhys) const;

	// Post-ACR LTC mgmt3 (`ltc_ga10b_fusa.c:79-95`) and FB sysmem flush page (`fb_gm20b_fusa.c:48`).
	int postAcrLtcAndFlushInit(const NvidiaMmioOps &mmio, uint64_t sysmemFlushPhys) const;

	// Program GA10B PMU/GR SLCG & BLCG `.prod` registers (`ga10b_gating_reglist.c`).
	int loadPmuClockGatingProd(const NvidiaMmioOps &mmio) const;
	int loadGrClockGatingProd(const NvidiaMmioOps &mmio) const;

	// Program and sample GA10B PMU hardware busy/total cycle counters (counters 1/2/3,
	// matching `pmu_ga10b.c:ga10b_pmu_init_perfmon_counter`).
	void initIdleCounters(const NvidiaMmioOps &mmio) const;
	bool sampleIdleCounters(
		const NvidiaMmioOps &mmio,
		uint32_t *devBusyOut,
		uint32_t *grBusyOut,
		uint32_t *totalOut) const;

	// Populate NVRISCV LS-PMU boot parameters and super-surface header VA.
	static void buildPmuBootParams(
		Ga10bPmuBootParams *out,
		uint64_t coreDumpPhys,
		uint32_t coreDumpSize,
		uint64_t superSurfaceGpuVa,
		uint32_t superSurfaceBytes,
		uint64_t pmuInstBlkPhys,
		uint8_t *superSurfaceCpu,
		uint64_t traceBufGpuVa = 0ULL,
		uint32_t traceBufBytes = 0U);

	// Boot LS-PMU NVRISCV and send PTCB ACR_INIT_WPR_REGION + ACR_BOOTSTRAP_GR_FALCONS RPCs.
	int bootstrapLsPmuAndGrFalcons(
		const NvidiaMmioOps &mmio,
		uint64_t bootArgsPhys,
		uint8_t *superSurfaceCpu,
		uint32_t timeoutMs,
		uint32_t *pmuBrOut = nullptr,
		uint32_t *lastRpcStatusOut = nullptr,
		uint32_t *failSubstepOut = nullptr,
		Ga10bPmuPtcbDiag *diagOut = nullptr) const;

	// Pre-ACR GR0 preparation matching `nvgpu_init.c:975` (`gr_cg`, `gr_intr_en`, `gr_gpfifo_ctl`, `sw_non_ctx_*`).
	int prepareGrPreAcr(
		const NvidiaMmioOps &mmio,
		const Ga10bNetlistRegions &net) const;

	// Post-ACR GR0 phase 1: configure early SM ID/GPC MMU/intr, start GPCCS+FECS, discover ctx sizes.
	int startFecsAndDiscoverGrCtxSize(
		const NvidiaMmioOps &mmio,
		const Ga10bNetlistRegions &net,
		uint32_t *goldenSizeOut,
		uint32_t *zcullSizeOut = nullptr,
		uint32_t *fecsMb0Out = nullptr,
		bool skipPreNonCtx = false,
		uint32_t *preemptSizeOut = nullptr) const;

	// Post-ACR GR0 phase 2: bind golden instblk, load sw_ctx/bundles/methods, save golden GR context.
	int buildAndSaveGoldenGrCtx(
		const NvidiaMmioOps &mmio,
		const Ga10bNetlistRegions &net,
		const Ga10bGrGlobalCtx &gctx,
		uint32_t *fecsMb0Out = nullptr) const;

	// Encode NVC797 SET_OBJECT + two 32-bit SET_REPORT_SEMAPHORE releases (`clc797.h`).
	static int build3dSem64Pushbuf(
		uint32_t *outWords,
		size_t maxWords,
		uint64_t semVa,
		uint64_t semValue,
		uint32_t *wordsOut);

	// Encode NVC797 pitch-linear CLEAR_SURFACE + 64-bit semaphore release for Stage 2B CROP check.
	static int build3dClearAndSem64Pushbuf(
		uint32_t *outWords,
		size_t maxWords,
		uint64_t rtVa,
		uint32_t pitchBytes,
		uint32_t width,
		uint32_t height,
		const uint32_t clearRgbaBits[4],
		uint64_t semVa,
		uint64_t semValue,
		uint32_t *wordsOut);

	// Flush FB hub (`flush_fb_flush_r`) and L2 cache (`gv11b_mm_l2_flush` + `gk20a_mm_l2_flush`).
	int flushFb(const NvidiaMmioOps &mmio) const;
	int flushL2(const NvidiaMmioOps &mmio, bool invalidate) const;

	// Configure GA10B CBC backing store and clear comptags (`fb_ga10b.c:20-85`, `cbc_gp10b.c:115-185`).
	int configureCbc(
		const NvidiaMmioOps &mmio,
		uint64_t cbcStorePhys64K,
		uint32_t cbcStoreBytes,
		uint32_t maxComptagLines,
		uint32_t *cbcMaxReadbackOut = nullptr) const;

	// Build exact non-safety LSF WPR blob (`acr_blob_construct.c`: lsf_wpr_header + lsf_lsb_header_v1 + bl_dmem_desc).
	static int buildNonSafetyLsfWprBlob(
		uint64_t wprBase,
		const Ga10bNonSafetyLsfItem *items,
		size_t itemCount,
		uint8_t *outBuf,
		size_t outCapacity,
		uint32_t *outSize);

	// Submit a runlist base/count via runlist PRI base (`hw_runlist_ga10b.h`).
	int submitRunlist(
		const NvidiaMmioOps &mmio,
		uint32_t runlistPriBase,
		uint64_t runlistPhys,
		uint32_t numEntries);

	// RMW NV_PMC_ENABLE (`mc_ga10b_fusa.c:142-157`) with readback verification.
	int setMcEnableMask(const NvidiaMmioOps &mmio, uint32_t unitMask, bool enable);

	// Enumerate & start PRIV ring with completion poll + connectivity check (`priv_ring_gm20b_fusa.c:68-95`).
	int enablePrivRing(
		const NvidiaMmioOps &mmio,
		uint32_t *startResultsOut = nullptr,
		uint32_t *intrStatus0Out = nullptr);

	// Bring GR (with GPCS reset) and LCE engines out of reset via NV_PMC_DEVICE_ENABLE(0)
	// (`gr.c:637-657`, `gr_init_ga10b_fusa.c:427-444`, `mc_ga10b_fusa.c:181-258`).
	int enableEngines(
		const NvidiaMmioOps &mmio,
		const Ga10bTopDevice *devs,
		size_t devCount,
		uint32_t *devEnReadbackOut = nullptr) const;

	// Parse `top_device_info2` 3-row table (`top_ga10b_fusa.c`).
	int parseTopDevices(
		const NvidiaMmioOps &mmio,
		Ga10bTopDevice *out,
		size_t maxCount,
		size_t *countOut) const;

	// Program FB_MMU_CTRL + FBHUB/HSHUB atomic RMW mode (`fb_ga10b_fusa.c:19-72`).
	int configureFbAtomicMode(const NvidiaMmioOps &mmio) const;

	// Trigger MMU TLB invalidate for all VAs + PDB (`hw_fb_ga10b.h:59-68`).
	int invalidateMmuTlb(const NvidiaMmioOps &mmio, uint64_t pdbPhys) const;

	// Configure CE stall/nonstall interrupts, usermode virtual_channel_cfg, and runlist scheduling.
	int initCeAndRunlistHw(
		const NvidiaMmioOps &mmio,
		const Ga10bTopDevice *devs,
		size_t devCount) const;

	// Enable GR0 + LCE non-stall interrupts through HOST2SOC_0 subtree (TOP[0] bit 0, LEAF[0..1]).
	// Must be called AFTER ACR / GR0 golden context init (do not write GR_INTR_NOTIFY_CTRL pre-ACR).
	int enableNonStallInterrupts(
		const NvidiaMmioOps &mmio,
		const Ga10bTopDevice *devs,
		size_t devCount,
		uint64_t *subtreeMaskOut,
		uint32_t *baseVectorOut = nullptr,
		uint32_t *grVectorOut = nullptr,
		uint64_t *ceMaskOut = nullptr) const;

	// Mask HOST2SOC_0 non-stall subtree at top & leaf enable registers.
	void disableNonStallInterrupts(
		const NvidiaMmioOps &mmio,
		uint64_t subtreeMask) const;

	// Ack pending HOST2SOC_0 non-stall leaf bits; optionally re-arms TOP_EN_SET(0) bit 0.
	// Returns true if TOP[0] bit 0 was pending; *ackedLeafMaskOut receives cleared leaf0|leaf1 bits.
	static bool ackNonStallInterrupts(
		const NvidiaMmioOps &mmio,
		bool rearmTop,
		uint64_t *ackedLeafMaskOut);

	// Enable/disable/clear a channel slot via CHRAM BAR0 offset (`channel_ga10b_fusa.c:43-59`).
	int enableChannel(
		const NvidiaMmioOps &mmio,
		uint32_t chramBar0Offset,
		uint32_t chid,
		bool enable) const;

	// Disable, preempt TSG/runlist, drain stalled PBDMA intrs, and clear CHRAM (`channel_ga10b_fusa.c:83-131`).
	int teardownChannelHw(
		const NvidiaMmioOps &mmio,
		uint32_t rlPriBase,
		uint32_t chramBar0Offset,
		uint32_t chid,
		bool *hadCtxReloadOut = nullptr) const;

	// Pack LSF WPR header wrappers + aligned image/signature payloads into non-WPR sysmem.
	static int buildLsfWprBlob(
		const Ga10bLsfBlobItem *items,
		size_t itemCount,
		uint8_t *outBuf,
		size_t outCapacity,
		uint32_t *outSize);

	// Reset GSP RISC-V Falcon2, load IMEM/DMEM + manifest, start CPU, poll BROM & halt (`riscv.c:42-102`).
	int bootstrapGspRiscvAcr(
		const NvidiaMmioOps &mmio,
		const void *manifest,
		uint32_t manifestSize,
		const void *code,
		uint32_t codeSize,
		const void *data,
		uint32_t dataSize,
		uint64_t acrDescPhys,
		uint32_t timeoutMs,
		uint32_t *bromRetcodeOut = nullptr,
		uint32_t *mailbox0Out = nullptr,
		uint32_t *mailbox1Out = nullptr) const;

	// Populate GA10B RAMFC fields matching `ramfc_ga10b_fusa.c:46-112` + `hw_pbdma_ga10b.h`.
	static void setupGa10bRamfc(
		uint32_t *raminW,
		uint64_t gpfifoVa,
		uint32_t gpfifoEntries,
		uint32_t chid,
		uint32_t subctxId,
		uint32_t rlengId,
		uint32_t engIntrVector,
		bool privileged);

	// Encode NVC7B5 SET_OBJECT + linear copy + 64-bit semaphore release (matching `pushbuf-nvidia`).
	static int buildCeCopyAndSem64Pushbuf(
		uint32_t *outWords,
		size_t maxWords,
		uint64_t srcVa,
		uint64_t dstVa,
		uint32_t lenBytes,
		uint64_t semVa,
		uint64_t semValue,
		uint32_t *wordsOut);

	// Ordered runtime NAFLL clock scaling via Tegra234 BPMP (`platform_ga10b_tegra.c`):
	//   Scale UP:   GPU_SYS (0x130) -> GPU_GPC0 (0x29) -> GPU_GPC1 (0xec)
	//   Scale DOWN: GPU_GPC1 (0xec) -> GPU_GPC0 (0x29) -> GPU_SYS (0x130)
	// Caller MUST NOT hold submitLock_ or execute from interrupt context.
	int setGpuClockRateHz(uint64_t rateHz, uint64_t *appliedHzOut = nullptr);
	uint64_t currentClockRateHz() const { return currentClkHz_; }
	void seedCurrentClockRateHz(uint64_t rateHz) { currentClkHz_ = rateHz; }

	// Validate and clamp `{306, 510, 714, 918, 1122, 1300.5}` MHz against BPMP at boot.
	// Returns validated OPP count (sorted ascending), or 0 if BPMP clock query fails.
	size_t buildValidatedOppTable(
		uint64_t *outOppsHz,
		size_t maxOpps,
		uint64_t *bootRateHzOut = nullptr) const;

	uint32_t activeLtcs() const { return activeLtcs_; }
	uint32_t mcBoot0() const { return mcBoot0_; }
	uint32_t priStartResults() const { return priStartResults_; }
	uint32_t priIntrStatus0() const { return priIntrStatus0_; }
	const char *lastStep() const { return lastStep_; }
	int lastRc() const { return lastRc_; }
	uint32_t lastReg() const { return lastReg_; }

private:
	void recordStep(const char *step, int rc, uint32_t reg) {
		lastStep_ = step;
		lastRc_   = rc;
		lastReg_  = reg;
	}

	NativeNvidiaCaps caps_{};
	Ga10bBpmpOps bpmp_{};
	bool hasBpmp_ = false;
	uint64_t currentClkHz_ = 0ULL;
	uint32_t activeLtcs_ = 0U;
	uint32_t mcBoot0_ = 0U;
	uint32_t priStartResults_ = 0U;
	uint32_t priIntrStatus0_ = 0U;
	const char *lastStep_ = "init";
	int lastRc_ = 0;
	uint32_t lastReg_ = 0U;
};

} // namespace unixnu::nv

#endif /* UNIXNU_HAL_GA10B_H */
