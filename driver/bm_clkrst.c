#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/delay.h>
#include <linux/reset.h>
#include <linux/clk.h>
#include "bm_common.h"
#include "bm_clkrst.h"

static void clk_pm_release_work(struct work_struct *work);


int SGTPUV8_modules_reset_init(struct bm_device_info *bmdi)
{

	struct device *dev = &bmdi->cinfo.pdev->dev;
	struct chip_info *cinfo = &bmdi->cinfo;
	int ret = 0;

	cinfo->tpusys = devm_reset_control_get(dev, "res_tpusys");
	if (IS_ERR(cinfo->tpusys))
	{
		ret = PTR_ERR(cinfo->tpusys);
		dev_err(dev, "failed to retrieve tpusys reset");
		return ret;
	}
	cinfo->tpu = devm_reset_control_get(dev, "res_tpu");
	if (IS_ERR(cinfo->tpu))
	{
		ret = PTR_ERR(cinfo->tpu);
		dev_err(dev, "failed to retrieve tpu0 reset");
		return ret;
	}
	cinfo->gdma = devm_reset_control_get(dev, "res_gdma");
	if (IS_ERR(cinfo->gdma))
	{
		ret = PTR_ERR(cinfo->gdma);
		dev_err(dev, "failed to retrieve gdma0 reset");
		return ret;
	}
	return ret;
}

void SGTPUV8_modules_reset(struct bm_device_info *bmdi)
{
	if (bmdi->cinfo.tpu && bmdi->cinfo.gdma && bmdi->cinfo.tpusys) {
		/* keep all blocks in reset together, like V410 platform_tpu_reset */
		PR_TRACE("bmdrv: tpu reset\n");
		reset_control_assert(bmdi->cinfo.tpusys);
		reset_control_assert(bmdi->cinfo.tpu);
		reset_control_assert(bmdi->cinfo.gdma);
		usleep_range(100, 110);
		reset_control_deassert(bmdi->cinfo.gdma);
		reset_control_deassert(bmdi->cinfo.tpu);
		reset_control_deassert(bmdi->cinfo.tpusys);
	}
}

int SGTPUV8_modules_clk_init(struct bm_device_info *bmdi)
{
	struct device *dev = &bmdi->cinfo.pdev->dev;
	struct chip_info *cinfo = &bmdi->cinfo;
	int ret = 0;

	mutex_init(&cinfo->clk_lock);
	cinfo->clk_on = false;
	cinfo->clk_requested = false;
	cinfo->clk_pm_held = false;
	INIT_DELAYED_WORK(&cinfo->clk_pm_work, clk_pm_release_work);

	cinfo->tpu_clk = devm_clk_get(dev, "clk_tpu");
	if (IS_ERR(cinfo->tpu_clk))
	{
		ret = PTR_ERR(cinfo->tpu_clk);
		dev_err(dev, "failed to retrieve tpu clk");
		return ret;
	}
	cinfo->tpu_sys_clk = devm_clk_get(dev, "clk_tpu_sys");
	if (IS_ERR(cinfo->tpu_sys_clk))
	{
		ret = PTR_ERR(cinfo->tpu_sys_clk);
		dev_err(dev, "failed to retrieve tpu_sys clk");
		return ret;
	}
	cinfo->gdma_clk = devm_clk_get(dev, "clk_tpu_gdma");
	if (IS_ERR(cinfo->gdma_clk))
	{
		ret = PTR_ERR(cinfo->gdma_clk);
		dev_err(dev, "failed to retrieve gdma_clk clk");
		return ret;
	}
	return 0;
}

void SGTPUV8_modules_clk_deinit(struct bm_device_info *bmdi)
{
	struct device *dev = &bmdi->cinfo.pdev->dev;
	struct chip_info *cinfo = &bmdi->cinfo;

	cancel_delayed_work_sync(&cinfo->clk_pm_work);
	/* release a still-held PM hold so remove does not leak the enables */
	mutex_lock(&cinfo->clk_lock);
	if (cinfo->clk_pm_held) {
		clk_disable_unprepare(cinfo->tpu_clk);
		clk_disable_unprepare(cinfo->tpu_sys_clk);
		cinfo->clk_pm_held = false;
	}
	mutex_unlock(&cinfo->clk_lock);
	devm_clk_put(dev, cinfo->tpu_clk);
	devm_clk_put(dev, cinfo->tpu_sys_clk);
	devm_clk_put(dev, cinfo->gdma_clk);
}

void SGTPUV8_modules_clk_enable(struct bm_device_info *bmdi)
{
	if (bmdi->cinfo.tpu_clk && bmdi->cinfo.tpu_sys_clk && bmdi->cinfo.gdma_clk) {
		PR_TRACE("enable tpu clk\n");
		clk_prepare_enable(bmdi->cinfo.tpu_clk);
		clk_prepare_enable(bmdi->cinfo.tpu_sys_clk);
		clk_prepare_enable(bmdi->cinfo.gdma_clk);
	} else {
		PR_TRACE("SGTPUV8 clk is NULL, not need to deinit\n");
	}
}

void SGTPUV8_modules_clk_disable(struct bm_device_info *bmdi)
{
	if (bmdi->cinfo.tpu_clk && bmdi->cinfo.tpu_sys_clk && bmdi->cinfo.gdma_clk) {
		PR_TRACE("SGTPUV8 clk is gating\n");
		clk_disable_unprepare(bmdi->cinfo.tpu_clk);
		clk_disable_unprepare(bmdi->cinfo.tpu_sys_clk);
		clk_disable_unprepare(bmdi->cinfo.gdma_clk);
	} else {
		PR_TRACE("SGTPUV8 clk is NULL, not need to deinit\n");
	}
}


/* caller must hold cinfo->clk_lock */
static void __clk_apply(struct bm_device_info *bmdi, bool on)
{
	if (on == bmdi->cinfo.clk_on)
		return;

	if (on)
		SGTPUV8_modules_clk_enable(bmdi);
	else
		SGTPUV8_modules_clk_disable(bmdi);

	bmdi->cinfo.clk_on = on;
}

void SGTPUV8_modules_clk_request(struct bm_device_info *bmdi, bool on)
{
	struct chip_info *cinfo = &bmdi->cinfo;

	mutex_lock(&cinfo->clk_lock);
	cinfo->clk_requested = on;
	__clk_apply(bmdi, on);
	mutex_unlock(&cinfo->clk_lock);
}

void SGTPUV8_modules_clk_pm_suspend(struct bm_device_info *bmdi)
{
	/*
	 * Cancel outside clk_lock: the work takes the same lock. If it already
	 * ran, clk_pm_held is false and the hold is taken again below; if not,
	 * the hold is still up and gating the clk here would corrupt the
	 * snapshot taken at syscore suspend.
	 */
	cancel_delayed_work_sync(&bmdi->cinfo.clk_pm_work);
	mutex_lock(&bmdi->cinfo.clk_lock);
	/*
	 * Keep clk_tpu_sys/clk_tpu running across STR:
	 * - ATF maps its suspend code into TPU SRAM (PM_SRAM_BASE);
	 * - the clk driver snapshots CLK_EN at syscore suspend and
	 *   restores it on resume, so the gates must read as on then,
	 *   otherwise early kernel resume accesses to the TPU hang.
	 * clk_tpu_gdma is not needed. The hold is dropped by a delayed
	 * work 100ms after resume; it is one reference on top of the
	 * users', so idle gating (open/close) is unaffected.
	 */
	if (!bmdi->cinfo.clk_on && !bmdi->cinfo.clk_pm_held &&
	    bmdi->cinfo.tpu_sys_clk && bmdi->cinfo.tpu_clk) {
		PR_TRACE("pm hold: tpu_sys_clk/tpu_clk on\n");
		clk_prepare_enable(bmdi->cinfo.tpu_sys_clk);
		clk_prepare_enable(bmdi->cinfo.tpu_clk);
		bmdi->cinfo.clk_pm_held = true;
	}
	mutex_unlock(&bmdi->cinfo.clk_lock);
}

static void clk_pm_release_work(struct work_struct *work)
{
	struct chip_info *cinfo =
		container_of(to_delayed_work(work), struct chip_info, clk_pm_work);

	mutex_lock(&cinfo->clk_lock);
	/*
	 * The hold is one clk enable_count reference on top of the users':
	 * dropping it here only gates the clk when no user holds the device.
	 * This also closes the post-resume window - the gate is never toggled
	 * by a user open inside it.
	 */
	if (cinfo->clk_pm_held) {
		PR_TRACE("pm release: tpu_clk/tpu_sys_clk off\n");
		clk_disable_unprepare(cinfo->tpu_clk);
		clk_disable_unprepare(cinfo->tpu_sys_clk);
		cinfo->clk_pm_held = false;
	}
	mutex_unlock(&cinfo->clk_lock);
}

void SGTPUV8_modules_clk_pm_resume(struct bm_device_info *bmdi)
{
	struct chip_info *cinfo = &bmdi->cinfo;

	mutex_lock(&cinfo->clk_lock);
	if (cinfo->clk_pm_held) {
		/*
		 * Gating right in the resume callback stalls the system: the
		 * TPU clock domain needs roughly 50ms after STR resume before
		 * clk_tpu_sys can be gated. Release the hold later with 2x
		 * margin.
		 */
		schedule_delayed_work(&cinfo->clk_pm_work,
				      msecs_to_jiffies(100));
	}
	__clk_apply(bmdi, cinfo->clk_requested);
	mutex_unlock(&cinfo->clk_lock);
}
