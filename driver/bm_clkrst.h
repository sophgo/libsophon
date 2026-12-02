#ifndef _SGTPUV8_CLKRST_H_
#define _SGTPUV8_CLKRST_H_
#include "bm_common.h"

void SGTPUV8_modules_reset(struct bm_device_info *bmdi);
int SGTPUV8_modules_reset_init(struct bm_device_info *bmdi);
int SGTPUV8_modules_clk_init(struct bm_device_info *bmdi);
void SGTPUV8_modules_clk_deinit(struct bm_device_info *bmdi);
void SGTPUV8_modules_clk_enable(struct bm_device_info *bmdi);
void SGTPUV8_modules_clk_disable(struct bm_device_info *bmdi);

/*
 * State-aware clock control: clk_request() records the desired state and
 * toggles the hardware only on transitions, so that open/close refcount and
 * system suspend/resume can be layered without unbalanced
 * clk_prepare_enable()/clk_disable_unprepare() calls.
 */
void SGTPUV8_modules_clk_request(struct bm_device_info *bmdi, bool on);
/* Force clk off for system suspend while remembering the requested state. */
void SGTPUV8_modules_clk_pm_suspend(struct bm_device_info *bmdi);
/* Re-apply the requested state after system resume. */
void SGTPUV8_modules_clk_pm_resume(struct bm_device_info *bmdi);

#endif
