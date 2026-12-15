#include <linux/kthread.h>
#include <linux/spinlock.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/moduleparam.h>
#include <linux/seq_file.h>
#ifdef SOC_MODE
#include <linux/of_irq.h>
#endif

#include "84x6_task.h"
#include "84x6_debug.h"
#include "84x6_irq.h"
#include "84x6_mbox.h"
#include "84x6_shmem.h"

#define MBOX_GP_REG47_STS 0xdc
#define MBOX_GP_REG47_CLR 0xfc
#define MBOX_GP_BIT 1
#define MBOX_GP_SPI 213
#define MBOX_GP_REG46_SET 0xd8
#define MBOX_SCALAR_IRQ_BIT(core) (4 + (core) * 5)

/* PCIe: the C906 app raises GP register 0xD8 bit 25, which the chip routes
 * to INTC line 183; bmdrv_do_irq() dispatches that bit here. The bit is
 * write-1-set and cleared through 0xF8 (same pair the veth doorbell uses
 * for 0xD8 bit 24 / INTC 182). */
#define MBOX_PCIE_GP_CLR 0xf8
#define MBOX_PCIE_GP_BIT (1u << 25)

static unsigned int mbox_job_timeout_ms = 10000;
module_param(mbox_job_timeout_ms, uint, 0644);
MODULE_PARM_DESC(mbox_job_timeout_ms,
		 "84x6 mailbox ack timeout in ms (default 10000, 0 disables)");

static int mbox_pcie_irq_id = BM84X6_MBOX_IRQ_ID;
module_param(mbox_pcie_irq_id, int, 0644);
MODULE_PARM_DESC(mbox_pcie_irq_id,
		 "84x6 PCIe mailbox completion INTC line (default 183, <0 polls)");

/* PCIe only: how long an API call waits for the C906 app to initialize its
 * mailbox before giving up with -EBUSY.  0 keeps the old single-shot
 * behaviour.  The app needs ~29s after probe on the CV84X6 PCIe card. */
static unsigned int mbox_ready_timeout_ms = 30000;
module_param(mbox_ready_timeout_ms, uint, 0644);
MODULE_PARM_DESC(mbox_ready_timeout_ms,
		 "84x6 PCIe: max wait for the C906 app mailbox in ms (default 30000, 0 disables)");

static struct bm84x6_mbox_ctx *bm_mbox(struct bm_device_info *bmdi)
{
	return bmdi ? bmdi->bm84x6_mbox : NULL;
}

static u64 mbox_pack(u32 phy_offset, u32 block_num, u32 group_num,
		     u32 group_idx, u32 start, int hwq)
{
	u64 v = 0;

	v |= 2ULL;
	v |= ((u64)((phy_offset & 0xFFFFFC00) >> 10) & 0x3fffff) << 2;
	v |= ((u64)(group_idx & 0x1f)) << 34;
	v |= ((u64)(hwq & 0x7)) << 39;
	v |= ((u64)(block_num & 0x1f)) << 43;
	v |= ((u64)(group_num & 0x1f)) << 48;
	v |= ((u64)(block_num & 0x1f)) << 53;
	v |= ((u64)(start & 0x1f)) << 58;
	return v;
}

static int mbox_ring_full(struct bm_device_info *bmdi, int core)
{
	struct shared_scaler_info *b;
	u32 seq, ack;

	if (core < 0 || core >= MBOX_CORE_NUM)
		return 1;
	b = bmdev_scaler_info_for(bmdi, core);
	if (!b)
		return 1;
	seq = READ_ONCE(b->mbox_seq);
	ack = READ_ONCE(b->mbox_ack);
	return (seq - ack) >= MBOX_DEPTH;
}

static u32 mbox_pending(struct bm_device_info *bmdi, int core)
{
	struct shared_scaler_info *b;
	u32 seq, ack;

	if (core < 0 || core >= MBOX_CORE_NUM)
		return MBOX_DEPTH;
	b = bmdev_scaler_info_for(bmdi, core);
	if (!b)
		return MBOX_DEPTH;
	seq = READ_ONCE(b->mbox_seq);
	ack = READ_ONCE(b->mbox_ack);
	return seq - ack;
}

static int mbox_claim(struct bm84x6_mbox_ctx *m, struct bm_device_info *bmdi,
		      int lo, int hi, int need, int *start)
{
	int span = hi - lo;
	int nwin, k, best;
	u32 best_load;

	if (need < 1 || span < need)
		return -EINVAL;
	nwin = span - need + 1;
	best = -1;
	best_load = 0;
	for (k = 0; k < nwin; k++) {
		int s = lo + (m->rr + k) % nwin;
		int i;
		u32 peak = 0;
		int full = 0;

		for (i = 0; i < need; i++) {
			u32 p = mbox_pending(bmdi, s + i);

			if (p >= MBOX_DEPTH)
				full = 1;
			else if (p > peak)
				peak = p;
		}
		if (full)
			continue;
		if (best < 0 || peak < best_load) {
			best = s;
			best_load = peak;
		}
	}
	if (best < 0)
		return -EAGAIN;
	*start = best;
	m->rr = (best - lo + 1) % nwin;
	return 0;
}

static int mbox_job_acked(struct bm_device_info *bmdi, struct mbox_job *job)
{
	int i;

	for (i = 0; i < job->ncores; i++) {
		struct shared_scaler_info *b =
			bmdev_scaler_info_for(bmdi, job->start + i);
		u32 ack;

		if (!b)
			return 0;
		ack = READ_ONCE(b->mbox_ack);
		if ((s32)(ack - job->seq[i]) <= 0)
			return 0;
	}
	return 1;
}

static void mbox_kick_core(struct bm_device_info *bmdi, int core)
{
	if (!bmdi || core < 0 || core >= MBOX_CORE_NUM)
		return;
	top_reg_write(bmdi, MBOX_GP_REG46_SET,
		      1u << MBOX_SCALAR_IRQ_BIT(core));
}

static void mbox_post_group(struct bm_device_info *bmdi, struct mbox_job *job,
			    int hwq)
{
	u64 info;
	int i;

	info = mbox_pack(job->phy_offset, job->block_num, job->group_num,
			 job->group_idx, job->start, hwq);
	for (i = 0; i < job->ncores; i++) {
		struct shared_scaler_info *b =
			bmdev_scaler_info_for(bmdi, job->start + i);
		u32 tail;

		tail = READ_ONCE(b->mbox_seq);
		job->seq[i] = tail;
		WRITE_ONCE(b->mbox_slot[tail % MBOX_DEPTH], info);
		wmb();
		WRITE_ONCE(b->mbox_seq, tail + 1);
		wmb();
	}
	job->posted = jiffies;
}

static void mbox_kick_job(struct bm_device_info *bmdi, struct mbox_job *job)
{
	int i;

	for (i = 0; i < job->ncores; i++)
		mbox_kick_core(bmdi, job->start + i);
}

static int mbox_fill_ahead(struct bm_device_info *bmdi, struct mbox_job *job,
			   int hwq)
{
	int posted = 0;

	while (job->group_idx < job->group_num) {
		int full = 0;
		int c;

		for (c = 0; c < job->ncores; c++) {
			if (mbox_ring_full(bmdi, job->start + c))
				full = 1;
		}
		if (full)
			break;
		job->group_idx++;
		mbox_post_group(bmdi, job, hwq);
		posted = 1;
	}
	return posted;
}

static int mbox_start_job(struct bm84x6_mbox_ctx *m,
			  struct bm_device_info *bmdi,
			  struct mbox_job *job, int hwq)
{
	int start = 0;
	int ret;

	if (job->started || job->finished)
		return 0;
	ret = mbox_claim(m, bmdi, job->win_lo, job->win_hi, job->ncores,
			 &start);
	if (ret)
		return ret;
	job->start = (u8)start;
	job->started = 1;
	job->posted = jiffies;
	mbox_post_group(bmdi, job, hwq);
	mbox_fill_ahead(bmdi, job, hwq);
	mbox_kick_job(bmdi, job);
	return 0;
}

static bool mbox_thread_blocked(struct bm84x6_mbox_ctx *m, int hwq,
				const struct mbox_job *job)
{
	unsigned int idx = m->h[hwq];
	unsigned int n;

	for (n = 0; n < m->n[hwq]; n++) {
		struct mbox_job *prev = &m->q[hwq][idx];

		if (prev == job)
			return false;
		if (!prev->finished && prev->tid == job->tid)
			return true;
		idx = (idx + 1) % MBOX_Q;
	}
	return false;
}

static void mbox_pump_hwq(struct bm84x6_mbox_ctx *m,
			  struct bm_device_info *bmdi, int hwq)
{
	unsigned int idx = m->h[hwq];
	unsigned int n;

	for (n = 0; n < m->n[hwq]; n++) {
		struct mbox_job *job = &m->q[hwq][idx];

		if (!job->finished) {
			if (job->started) {
				if (mbox_fill_ahead(bmdi, job, hwq))
					mbox_kick_job(bmdi, job);
			} else if (!mbox_thread_blocked(m, hwq, job)) {
				mbox_start_job(m, bmdi, job, hwq);
			}
		}
		idx = (idx + 1) % MBOX_Q;
	}
}

static void mbox_queue_pending(struct bm84x6_mbox_ctx *m,
			       struct bm_device_info *bmdi)
{
	int hwq;

	for (hwq = 0; hwq < NUM_HWQS; hwq++)
		mbox_pump_hwq(m, bmdi, hwq);
}

/* Best-effort: stamp the shared API header's result field so a job that
 * never ran is not silently completed as success. */
static void mbox_mark_failed(struct bm_device_info *bmdi,
			     const struct mbox_job *job, int err)
{
	u32 rp = job->phy_offset / sizeof(u32) +
		 offsetof(bm_kapi_header_t, result) / sizeof(u32);

	bm84x6_shmem_reg_write(bmdi, rp, (u32)err);
}

static void mbox_drain(struct bm_device_info *bmdi)
{
	struct bm84x6_mbox_ctx *m = bm_mbox(bmdi);
	unsigned long timeout = msecs_to_jiffies(mbox_job_timeout_ms);
	bool degrade = false;
	int hwq;

	if (!m)
		return;
	for (hwq = 0; hwq < NUM_HWQS; hwq++) {
		int ncomplete = 0;
		unsigned int idx, n;
		unsigned long flags;

		spin_lock_irqsave(&m->lock, flags);
		idx = m->h[hwq];
		for (n = 0; n < m->n[hwq]; n++) {
			struct mbox_job *job = &m->q[hwq][idx];

			if (!job->finished && job->started) {
				if (job->group_idx >= job->group_num &&
				    mbox_job_acked(bmdi, job)) {
					m->fails = 0;
					job->finished = 1;
				} else if (timeout &&
					   time_after(jiffies, job->posted + timeout)) {
					pr_err("bm-sophon%d: mbox job timeout hwq %d offset 0x%x (ack %u/%u), failing it\n",
					       bmdi->dev_index, hwq, job->phy_offset,
					       job->seq[0], job->group_idx);
					mbox_mark_failed(bmdi, job, -ETIMEDOUT);
					job->finished = 1;
					if (++m->fails >= MBOX_FAIL_THRESHOLD) {
						degrade = true;
						pr_err("bm-sophon%d: mailbox degraded after %u consecutive timeouts\n",
						       bmdi->dev_index, m->fails);
					}
				}
			}
			idx = (idx + 1) % MBOX_Q;
		}
		/* On degrade release every remaining job: no ack will ever be
		 * observed and the send path refuses new work from now on. */
		if (degrade) {
			unsigned int k = m->h[hwq];

			for (n = 0; n < m->n[hwq]; n++) {
				if (!m->q[hwq][k].finished &&
				    !m->q[hwq][k].started)
					mbox_mark_failed(bmdi, &m->q[hwq][k],
							 -ETIMEDOUT);
				m->q[hwq][k].finished = 1;
				k = (k + 1) % MBOX_Q;
			}
		}
		while (m->n[hwq] && m->q[hwq][m->h[hwq]].finished) {
			m->h[hwq] = (m->h[hwq] + 1) % MBOX_Q;
			m->n[hwq]--;
			ncomplete++;
		}
		if (!degrade)
			mbox_pump_hwq(m, bmdi, hwq);
		spin_unlock_irqrestore(&m->lock, flags);
		while (ncomplete--)
			bmdev_mbox_complete_hwq(bmdi, hwq);
	}

	if (degrade) {
		/* Release any job left in hwqs scanned before the threshold
		 * was crossed. */
		for (hwq = 0; hwq < NUM_HWQS; hwq++) {
			int ncomplete = 0;
			unsigned long flags;
			unsigned int k, i;

			spin_lock_irqsave(&m->lock, flags);
			k = m->h[hwq];
			for (i = 0; i < m->n[hwq]; i++) {
				if (!m->q[hwq][k].finished &&
				    !m->q[hwq][k].started)
					mbox_mark_failed(bmdi, &m->q[hwq][k],
							 -ETIMEDOUT);
				m->q[hwq][k].finished = 1;
				k = (k + 1) % MBOX_Q;
			}
			while (m->n[hwq]) {
				m->h[hwq] = (m->h[hwq] + 1) % MBOX_Q;
				m->n[hwq]--;
				ncomplete++;
			}
			spin_unlock_irqrestore(&m->lock, flags);
			while (ncomplete--)
				bmdev_mbox_complete_hwq(bmdi, hwq);
		}
		WRITE_ONCE(m->started, 0);
		WRITE_ONCE(m->degraded, 1);
		bmdev_mbox_take_completion(bmdi, 0);
	}
}

#ifndef SOC_MODE
/* PCIe: bmdrv_do_irq() dispatches the INTC bit to this handler. Clear the
 * source before draining so a completion arriving during the drain re-raises
 * the line instead of being lost. */
static void mbox_pcie_irq_adapter(struct bm_device_info *bmdi)
{
	struct bm84x6_mbox_ctx *m = bm_mbox(bmdi);

	if (m)
		WRITE_ONCE(m->irqs, READ_ONCE(m->irqs) + 1);
	top_reg_write(bmdi, MBOX_PCIE_GP_CLR, MBOX_PCIE_GP_BIT);
	mbox_drain(bmdi);
}
#endif

static int mbox_thread_fn(void *data)
{
	struct bm_device_info *bmdi = data;
	struct bm84x6_mbox_ctx *m = bm_mbox(bmdi);

	while (!kthread_should_stop()) {
		mbox_drain(bmdi);
		if (m && READ_ONCE(m->degraded))
			break;
		if (m && (READ_ONCE(m->irq) > 0 ||
			  READ_ONCE(m->submodule_irq) >= 0))
			usleep_range(2000, 4000);
		else
			usleep_range(100, 200);
	}
	return 0;
}

#ifdef SOC_MODE
static irqreturn_t mbox_gp_thread(int irq, void *data)
{
	struct bm_device_info *bmdi = data;
	int i;

	(void)irq;
	for (i = 0; i < 4; i++) {
		mbox_drain(bmdi);
		top_reg_write(bmdi, MBOX_GP_REG47_CLR, MBOX_GP_BIT);
		mbox_drain(bmdi);
		if (!(top_reg_read(bmdi, MBOX_GP_REG47_STS) & MBOX_GP_BIT))
			break;
	}
	return IRQ_HANDLED;
}

static int mbox_map_gp_irq(struct bm_device_info *bmdi)
{
	struct device_node *np;
	struct device_node *parent;
	struct of_phandle_args oirq;
	int virq;

	if (!bmdi->cinfo.pdev)
		return -ENODEV;
	np = bmdi->cinfo.pdev->dev.of_node;
	if (!np)
		return -ENODEV;
	parent = of_irq_find_parent(np);
	if (!parent)
		return -ENODEV;
	oirq.np = parent;
	oirq.args_count = 3;
	oirq.args[0] = 0;
	oirq.args[1] = MBOX_GP_SPI;
	oirq.args[2] = IRQ_TYPE_LEVEL_HIGH;
	virq = irq_create_of_mapping(&oirq);
	of_node_put(parent);
	if (!virq)
		return -EINVAL;
	return virq;
}

/* Platform-bus mailbox interrupt setup. The C906 app raises SPI 213 by
 * setting the TPU GP register 47 bit 1. */
static void mbox_request_gp_irq(struct bm_device_info *bmdi,
				struct bm84x6_mbox_ctx *m)
{
	int virq, ret;

	top_reg_write(bmdi, MBOX_GP_REG47_CLR, MBOX_GP_BIT);
	virq = mbox_map_gp_irq(bmdi);
	if (virq > 0) {
		irq_set_irq_type(virq, IRQ_TYPE_LEVEL_HIGH);
		ret = request_threaded_irq(virq, NULL, mbox_gp_thread,
					   IRQF_TRIGGER_HIGH | IRQF_ONESHOT,
					   "mbox", bmdi);
		if (!ret) {
			m->irq = virq;
			pr_info("mbox gp irq %d\n", virq);
		} else {
			pr_err("mbox gp irq request %d failed %d\n", virq, ret);
		}
	} else {
		pr_err("mbox gp irq map failed %d\n", virq);
	}
}
#endif /* SOC_MODE */

static bool mbox_header_plausible(struct bm_device_info *bmdi, int core)
{
	struct shared_scaler_info *b = bmdev_scaler_info_for(bmdi, core);
	u32 core_id, buf;

	if (!b)
		return false;
	/* A PCIe card whose C906 app has not initialized the header reads
	 * back raw DDR patterns here; without this check every API would
	 * wait out the sync timeout. */
	core_id = READ_ONCE(b->core_id);
	buf = READ_ONCE(b->buffer_size);
	if (core_id >= MBOX_CORE_NUM || buf == 0 || buf > 0x200000)
		return false;
	return true;
}

/* Firmware handshake (app/bmcpu/bmcpu.c:150-154): the C906 app runs
 * init_shared_memory() and only then shm_set_running_flag(0xAA550001),
 * immediately before entering msgfifo_scan().  So 0xAA550001 is the exact
 * "mailbox loop is up" value.  While processing, the app rewrites the flag
 * with progress values (0xAA55D001 / 0xAA55D002, cv84x6_process.c:655/664)
 * and 0xAA55DEAD on a crash, so this equality test is only valid before
 * the mailbox is started.  The driver resets the flag before releasing the
 * firmware (bm84x6_scaler_info_reset_mbox()) so a stale value from the
 * previous load can never qualify. */
#ifndef SOC_MODE
#define MBOX_APP_RUNNING_FLAG 0xaa550001u

static bool mbox_app_ready(struct bm_device_info *bmdi, int core)
{
	struct shared_scaler_info *b = bmdev_scaler_info_for(bmdi, core);

	return b && READ_ONCE(b->running_flag) == MBOX_APP_RUNNING_FLAG;
}
#endif /* !SOC_MODE */

/* The API call sites all run in process context (see the ioctl paths in
 * bm_api.c), so this wait may sleep.  It replaces the old immediate -EBUSY
 * with a bounded retry; without it the first API after insmod was posted
 * before the C906 app existed and died on the 10s job timeout. */
#ifndef SOC_MODE
#define MBOX_READY_POLL_MS 100

static int mbox_pcie_wait_ready(struct bm_device_info *bmdi,
				struct bm84x6_mbox_ctx *m)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(mbox_ready_timeout_ms);
	bool logged = false;

	for (;;) {
		if (READ_ONCE(m->degraded))
			return 0;
		if (!READ_ONCE(m->started))
			bmdev_mbox_start(bmdi);
		if (READ_ONCE(m->started))
			return mbox_header_plausible(bmdi, 0);
		if (!mbox_ready_timeout_ms ||
		    !time_before(jiffies, deadline)) {
			pr_warn_ratelimited("bm-sophon%d: C906 app mailbox not ready after %u ms\n",
					    bmdi->dev_index, mbox_ready_timeout_ms);
			return 0;
		}
		if (!logged) {
			pr_info_ratelimited("bm-sophon%d: waiting for the C906 app mailbox (up to %u ms)\n",
					    bmdi->dev_index, mbox_ready_timeout_ms);
			logged = true;
		}
		msleep(MBOX_READY_POLL_MS);
	}
}
#endif /* !SOC_MODE */

/*
 * May sleep: when the mailbox has not been started yet (PCIe C906 app not
 * initialized at probe time, or reloaded through the load-fw ioctl) this
 * retries the start.  On PCIe it keeps retrying until the app publishes its
 * running flag or mbox_ready_timeout_ms expires; SoC keeps the old
 * single-shot behaviour.
 */
int bmdev_mbox_ready(struct bm_device_info *bmdi)
{
	struct bm84x6_mbox_ctx *m = bm_mbox(bmdi);

	if (!m)
		return 0;
	if (READ_ONCE(m->degraded))
		return 0;
#ifdef SOC_MODE
	if (!READ_ONCE(m->started)) {
		bmdev_mbox_start(bmdi);
		if (!READ_ONCE(m->started))
			return 0;
	}
	if (!bmdev_scaler_info_for(bmdi, 0))
		return 0;
	return 1;
#else
	return mbox_pcie_wait_ready(bmdi, m);
#endif
}

void bmdev_mbox_start(struct bm_device_info *bmdi)
{
	struct bm84x6_mbox_ctx *m;
	int i;

	if (!bmdi)
		return;
	m = bm_mbox(bmdi);
	if (!m) {
		m = kzalloc(sizeof(*m), GFP_KERNEL);
		if (!m) {
			pr_err("bm-sophon%d: mbox state alloc failed\n",
			       bmdi->dev_index);
			return;
		}
		spin_lock_init(&m->lock);
		mutex_init(&m->start_lock);
		m->submodule_irq = -1;
		bmdi->bm84x6_mbox = m;
		m->bmdi = bmdi;
	}
	if (READ_ONCE(m->degraded))
		return;
	if (!mutex_trylock(&m->start_lock))
		return;
	if (READ_ONCE(m->started)) {
		mutex_unlock(&m->start_lock);
		return;
	}

	/* Every core we may dispatch to must be addressable, and on PCIe the
	 * C906 app must have initialized the shared header and published its
	 * running flag first.  Leave the mailbox object allocated but not
	 * started when either is missing so a later bmdev_mbox_ready() can
	 * retry. */
	for (i = 0; i < MBOX_CORE_NUM && i < bmdi->cinfo.tpu_core_num; i++) {
		struct shared_scaler_info *b = bmdev_scaler_info_for(bmdi, i);

		if (!b) {
			if (!m->deferred)
				pr_warn("bm-sophon%d: mbox unavailable, core %d shared window not mapped (multi-function mode?)\n",
					bmdi->dev_index, i);
			m->deferred = 1;
			mutex_unlock(&m->start_lock);
			return;
		}
#ifndef SOC_MODE
		if (!mbox_header_plausible(bmdi, i) ||
		    !mbox_app_ready(bmdi, i)) {
			if (!m->deferred)
				pr_info("bm-sophon%d: mbox deferred until the C906 app is ready (core %d running=0x%x)\n",
					bmdi->dev_index, i,
					READ_ONCE(b->running_flag));
			m->deferred = 1;
			mutex_unlock(&m->start_lock);
			return;
		}
#endif
	}
	m->deferred = 0;

	for (i = 0; i < MBOX_CORE_NUM && i < bmdi->cinfo.tpu_core_num; i++) {
		struct shared_scaler_info *b = bmdev_scaler_info_for(bmdi, i);
		int s;

		WRITE_ONCE(b->mbox_seq, 0);
		WRITE_ONCE(b->mbox_ack, 0);
		WRITE_ONCE(b->mbox_info, 0);
		for (s = 0; s < MBOX_DEPTH; s++)
			WRITE_ONCE(b->mbox_slot[s], 0);
	}
	memset(m->h, 0, sizeof(m->h));
	memset(m->t, 0, sizeof(m->t));
	memset(m->n, 0, sizeof(m->n));
	m->rr = 0;
	m->fails = 0;
#ifdef SOC_MODE
	/* The GP-register interrupt only exists on the platform bus. */
	if (m->irq <= 0)
		mbox_request_gp_irq(bmdi, m);
#else
	/* PCIe: register the INTC bit the firmware raises for mailbox
	 * completion, forwarded to the host through the single MSI. */
	if (mbox_pcie_irq_id >= 0 && mbox_pcie_irq_id < 192 &&
	    m->submodule_irq < 0) {
		bmdrv_submodule_request_irq(bmdi, mbox_pcie_irq_id,
					    mbox_pcie_irq_adapter);
		m->submodule_irq = mbox_pcie_irq_id;
		pr_info("bm-sophon%d: mbox intc irq %d\n", bmdi->dev_index,
			m->submodule_irq);
	}
#endif
	m->thread = kthread_run(mbox_thread_fn, bmdi, "bm_mbox%d",
				bmdi->dev_index);
	if (IS_ERR(m->thread)) {
		pr_err("bm-sophon%d: mbox thread start failed\n", bmdi->dev_index);
		m->thread = NULL;
		mutex_unlock(&m->start_lock);
		return;
	}
#ifdef SOC_MODE
	/* On SoC the TSH IRQ tasklet exists and must not also reap this
	 * device; on PCIe no TSH IRQ is wired, so the ownership is taken on
	 * the first successful submit instead. */
	bmdev_mbox_take_completion(bmdi, 1);
#endif
	WRITE_ONCE(m->started, 1);
	mutex_unlock(&m->start_lock);
}

void bmdev_mbox_stop(struct bm_device_info *bmdi)
{
	struct bm84x6_mbox_ctx *m = bm_mbox(bmdi);
	int hwq;

	if (!m)
		return;
	if (m->irq > 0) {
		free_irq(m->irq, bmdi);
		m->irq = 0;
	}
#ifndef SOC_MODE
	if (m->submodule_irq >= 0) {
		bmdrv_submodule_free_irq(bmdi, m->submodule_irq);
		m->submodule_irq = -1;
	}
#endif
	if (m->thread) {
		kthread_stop(m->thread);
		m->thread = NULL;
	}
	WRITE_ONCE(m->started, 0);
	bmdev_mbox_take_completion(bmdi, 0);
	/* Release everything still queued so waiters are woken and the hwq
	 * kfifos do not carry stale entries into a later probe. */
	for (hwq = 0; hwq < NUM_HWQS; hwq++) {
		int ncomplete = 0;
		unsigned long flags;

		spin_lock_irqsave(&m->lock, flags);
		while (m->n[hwq]) {
			m->h[hwq] = (m->h[hwq] + 1) % MBOX_Q;
			m->n[hwq]--;
			ncomplete++;
		}
		spin_unlock_irqrestore(&m->lock, flags);
		while (ncomplete--)
			bmdev_mbox_complete_hwq(bmdi, hwq);
	}
	kfree(m);
	bmdi->bm84x6_mbox = NULL;
}

int bmdev_mbox_submit(struct bm_device_info *bmdi, int hwq_idx, u32 phy_offset,
		      u32 block_num, u32 group_num, int core_start, int core_num,
		      pid_t tid, u64 *info_out)
{
	int need = (int)block_num + 1;
	struct bm84x6_mbox_ctx *m;
	int nmax;
	int lo, hi;
	u64 info;
	unsigned long flags;
	unsigned long timeout;
	unsigned int ms;

	if (!bmdi || hwq_idx < 0 || hwq_idx >= NUM_HWQS)
		return -EINVAL;
	if (group_num > 0x1f)
		return -EINVAL;
	if (!bmdev_mbox_ready(bmdi))
		return -ENODEV;
	m = bm_mbox(bmdi);
	nmax = bmdi->cinfo.tpu_core_num;
	if (nmax > MBOX_CORE_NUM)
		nmax = MBOX_CORE_NUM;
	if (need < 1 || need > nmax)
		return -EINVAL;
	lo = 0;
	hi = nmax;
	if (core_num > 0) {
		int alo = core_start;
		int ahi = core_start + core_num;

		if (alo < 0)
			alo = 0;
		if (ahi > nmax)
			ahi = nmax;
		if (ahi - alo >= need) {
			lo = alo;
			hi = ahi;
		}
	}
	ms = bmdi->cinfo.delay_ms ? bmdi->cinfo.delay_ms : 20000;
	timeout = jiffies + msecs_to_jiffies(ms);
	for (;;) {
		int ret;

		spin_lock_irqsave(&m->lock, flags);
		if (m->n[hwq_idx] >= MBOX_Q) {
			ret = -EAGAIN;
		} else {
			struct mbox_job *job;

			mbox_queue_pending(m, bmdi);
			job = &m->q[hwq_idx][m->t[hwq_idx]];
			job->phy_offset = phy_offset;
			job->block_num = block_num;
			job->start = 0;
			job->ncores = (u8)need;
			job->group_idx = 0;
			job->group_num = (u8)group_num;
			job->finished = 0;
			job->started = 0;
			job->win_lo = (u8)lo;
			job->win_hi = (u8)hi;
			job->tid = tid;
			job->posted = 0;
			m->t[hwq_idx] = (m->t[hwq_idx] + 1) % MBOX_Q;
			m->n[hwq_idx]++;
			mbox_pump_hwq(m, bmdi, hwq_idx);
			/* From the first post on, this device's
			 * completions belong to the mailbox. */
			bmdev_mbox_take_completion(bmdi, 1);
			if (job->started)
				info = mbox_pack(phy_offset, block_num,
						 group_num, 0, job->start,
						 hwq_idx);
			else
				info = 0;
			if (info_out)
				*info_out = info;
			ret = 0;
		}
		spin_unlock_irqrestore(&m->lock, flags);
		if (!ret)
			return 0;
		if (ret != -EAGAIN)
			return ret;
		if (time_after(jiffies, timeout)) {
			pr_err("mbox submit timeout hwq %d need %d\n", hwq_idx, need);
			return -ETIMEDOUT;
		}
		usleep_range(200, 400);
	}
}

void bmdev_mbox_show(struct seq_file *s, struct bm_device_info *bmdi)
{
	struct bm84x6_mbox_ctx *m = bm_mbox(bmdi);
	int hwq, core;

	if (!m) {
		seq_puts(s, "mbox: not initialized\n");
		return;
	}
	seq_printf(s, "mbox: started=%d degraded=%d deferred=%d fails=%u irqs=%u irq=%d submodule_irq=%d\n",
		   m->started, m->degraded, m->deferred, m->fails,
		   READ_ONCE(m->irqs), m->irq, m->submodule_irq);
#ifndef SOC_MODE
	if (bmdi->cinfo.bmdrv_get_irq_status) {
		u32 st[6] = {0};

		bmdi->cinfo.bmdrv_get_irq_status(bmdi, st);
		seq_printf(s, "  intc: %08x %08x %08x %08x %08x %08x\n",
			   st[0], st[1], st[2], st[3], st[4], st[5]);
	}
#endif
	for (hwq = 0; hwq < NUM_HWQS; hwq++) {
		if (m->n[hwq])
			seq_printf(s, "  hwq%d: queued=%u head=%u tail=%u\n",
				   hwq, m->n[hwq], m->h[hwq], m->t[hwq]);
	}
	for (core = 0; core < MBOX_CORE_NUM && core < bmdi->cinfo.tpu_core_num;
	     core++) {
		struct shared_scaler_info *b = bmdev_scaler_info_for(bmdi, core);

		if (!b) {
			seq_printf(s, "  core%d: header not mapped\n", core);
			continue;
		}
		seq_printf(s, "  core%d: seq=%u ack=%u core_id=%u buffer_size=%u recv=%u proc=%u running=0x%x api=0x%x result=%d\n",
			   core, READ_ONCE(b->mbox_seq), READ_ONCE(b->mbox_ack),
			   READ_ONCE(b->core_id), READ_ONCE(b->buffer_size),
			   READ_ONCE(b->recvmsg_cnt), READ_ONCE(b->procmsg_cnt),
			   READ_ONCE(b->running_flag), READ_ONCE(b->cur_api_id),
			   (int)READ_ONCE(b->cur_api_result));
	}
}
