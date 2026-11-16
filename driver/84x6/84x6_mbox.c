#include <linux/kthread.h>
#include <linux/spinlock.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/io.h>
#ifdef SOC_MODE
#include <linux/of_irq.h>
#endif

#include "84x6_task.h"
#include "84x6_debug.h"
#include "84x6_mbox.h"

#define MBOX_CORE_NUM 4
#define MBOX_Q 64

struct mbox_job {
	u32 seq[MBOX_CORE_NUM];
	u32 phy_offset;
	u32 block_num;
	u8 start;
	u8 ncores;
	u8 group_idx;
	u8 group_num;
	u8 finished;
};

#define MBOX_GP_REG47_STS 0xdc
#define MBOX_GP_REG47_CLR 0xfc
#define MBOX_GP_BIT 1
#define MBOX_GP_SPI 213
#define MBOX_GP_REG46_SET 0xd8
#define MBOX_SCALAR_IRQ_BIT(core) (4 + (core) * 5)

static struct task_struct *mbox_thread;
static int mbox_irq;
static struct bm_device_info *mbox_bmdi;
static DEFINE_SPINLOCK(mbox_lock);
static struct mbox_job mbox_q[NUM_HWQS][MBOX_Q];
static unsigned int mbox_h[NUM_HWQS];
static unsigned int mbox_t[NUM_HWQS];
static unsigned int mbox_n[NUM_HWQS];
static unsigned int mbox_rr;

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

static int mbox_ring_full(int core)
{
	struct shared_scaler_info *b;
	u32 seq, ack;

	if (core < 0 || core >= MBOX_CORE_NUM)
		return 1;
	b = bmdev_scaler_info(core);
	if (!b)
		return 1;
	seq = READ_ONCE(b->mbox_seq);
	ack = READ_ONCE(b->mbox_ack);
	return (seq - ack) >= MBOX_DEPTH;
}

static u32 mbox_pending(int core)
{
	struct shared_scaler_info *b;
	u32 seq, ack;

	if (core < 0 || core >= MBOX_CORE_NUM)
		return MBOX_DEPTH;
	b = bmdev_scaler_info(core);
	if (!b)
		return MBOX_DEPTH;
	seq = READ_ONCE(b->mbox_seq);
	ack = READ_ONCE(b->mbox_ack);
	return seq - ack;
}

static int mbox_claim(int lo, int hi, int need, int *start)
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
		int s = lo + (mbox_rr + k) % nwin;
		int i;
		u32 peak = 0;
		int full = 0;

		for (i = 0; i < need; i++) {
			u32 p = mbox_pending(s + i);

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
	mbox_rr = (best - lo + 1) % nwin;
	return 0;
}

static int mbox_job_acked(struct mbox_job *job)
{
	int i;

	for (i = 0; i < job->ncores; i++) {
		struct shared_scaler_info *b = bmdev_scaler_info(job->start + i);
		u32 ack;

		if (!b)
			return 0;
		ack = READ_ONCE(b->mbox_ack);
		if ((s32)(ack - job->seq[i]) <= 0)
			return 0;
	}
	return 1;
}

static void mbox_kick_core(int core)
{
	if (!mbox_bmdi || core < 0 || core >= MBOX_CORE_NUM)
		return;
	top_reg_write(mbox_bmdi, MBOX_GP_REG46_SET,
		      1u << MBOX_SCALAR_IRQ_BIT(core));
}

static void mbox_post_group(struct mbox_job *job, int hwq)
{
	u64 info;
	int i;

	info = mbox_pack(job->phy_offset, job->block_num, job->group_num,
			 job->group_idx, job->start, hwq);
	for (i = 0; i < job->ncores; i++) {
		struct shared_scaler_info *b = bmdev_scaler_info(job->start + i);
		u32 tail;

		tail = READ_ONCE(b->mbox_seq);
		job->seq[i] = tail;
		WRITE_ONCE(b->mbox_slot[tail % MBOX_DEPTH], info);
		wmb();
		WRITE_ONCE(b->mbox_seq, tail + 1);
		wmb();
	}
}

static void mbox_kick_job(struct mbox_job *job)
{
	int i;

	for (i = 0; i < job->ncores; i++)
		mbox_kick_core(job->start + i);
}

static int mbox_fill_ahead(struct mbox_job *job, int hwq)
{
	int posted = 0;

	while (job->group_idx < job->group_num) {
		int full = 0;
		int c;

		for (c = 0; c < job->ncores; c++) {
			if (mbox_ring_full(job->start + c))
				full = 1;
		}
		if (full)
			break;
		job->group_idx++;
		mbox_post_group(job, hwq);
		posted = 1;
	}
	return posted;
}

static void mbox_queue_pending(void)
{
	int hwq;

	for (hwq = 0; hwq < NUM_HWQS; hwq++) {
		unsigned int idx = mbox_h[hwq];
		unsigned int n;

		for (n = 0; n < mbox_n[hwq]; n++) {
			struct mbox_job *job = &mbox_q[hwq][idx];

			if (!job->finished && mbox_fill_ahead(job, hwq))
				mbox_kick_job(job);
			idx = (idx + 1) % MBOX_Q;
		}
	}
}

static void mbox_drain(struct bm_device_info *bmdi)
{
	int hwq;

	for (hwq = 0; hwq < NUM_HWQS; hwq++) {
		int ncomplete = 0;
		unsigned int idx, n;
		unsigned long flags;

		spin_lock_irqsave(&mbox_lock, flags);
		idx = mbox_h[hwq];
		for (n = 0; n < mbox_n[hwq]; n++) {
			struct mbox_job *job = &mbox_q[hwq][idx];

			if (!job->finished) {
				if (mbox_fill_ahead(job, hwq))
					mbox_kick_job(job);
				if (job->group_idx >= job->group_num && mbox_job_acked(job))
					job->finished = 1;
			}
			idx = (idx + 1) % MBOX_Q;
		}
		while (mbox_n[hwq] && mbox_q[hwq][mbox_h[hwq]].finished) {
			mbox_h[hwq] = (mbox_h[hwq] + 1) % MBOX_Q;
			mbox_n[hwq]--;
			ncomplete++;
		}
		spin_unlock_irqrestore(&mbox_lock, flags);
		while (ncomplete--)
			bmdev_mbox_complete_hwq(bmdi, hwq);
	}
}

static int mbox_thread_fn(void *data)
{
	struct bm_device_info *bmdi = data;

	while (!kthread_should_stop()) {
		mbox_drain(bmdi);
		if (READ_ONCE(mbox_irq) > 0)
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
#endif

int bmdev_mbox_ready(void)
{
	return (mbox_irq > 0 || mbox_thread) && bmdev_scaler_info(0);
}

void bmdev_mbox_start(struct bm_device_info *bmdi)
{
	int i;

	if (mbox_irq > 0 || mbox_thread)
		return;
	for (i = 0; i < MBOX_CORE_NUM && i < bmdi->cinfo.tpu_core_num; i++) {
		struct shared_scaler_info *b = bmdev_scaler_info(i);
		int s;

		if (!b)
			return;
		WRITE_ONCE(b->mbox_seq, 0);
		WRITE_ONCE(b->mbox_ack, 0);
		WRITE_ONCE(b->mbox_info, 0);
		for (s = 0; s < MBOX_DEPTH; s++)
			WRITE_ONCE(b->mbox_slot[s], 0);
	}
	memset(mbox_h, 0, sizeof(mbox_h));
	memset(mbox_t, 0, sizeof(mbox_t));
	memset(mbox_n, 0, sizeof(mbox_n));
	mbox_bmdi = bmdi;
	bmdev_mbox_take_completion(1);
#ifdef SOC_MODE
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
				mbox_irq = virq;
				pr_info("mbox gp irq %d\n", virq);
			} else {
				pr_err("mbox gp irq request %d failed %d\n", virq, ret);
			}
		} else {
			pr_err("mbox gp irq map failed %d\n", virq);
		}
	}
#endif
	mbox_thread = kthread_run(mbox_thread_fn, bmdi, "bm_mbox");
	if (IS_ERR(mbox_thread)) {
		pr_err("mbox thread start failed\n");
		mbox_thread = NULL;
		if (mbox_irq <= 0)
			bmdev_mbox_take_completion(0);
	}
}

void bmdev_mbox_stop(void)
{
	if (mbox_irq > 0) {
		free_irq(mbox_irq, mbox_bmdi);
		mbox_irq = 0;
	}
	if (mbox_thread) {
		kthread_stop(mbox_thread);
		mbox_thread = NULL;
	}
	bmdev_mbox_take_completion(0);
}

int bmdev_mbox_submit(struct bm_device_info *bmdi, int hwq_idx, u32 phy_offset,
		      u32 block_num, u32 group_num, int core_start, int core_num,
		      u64 *info_out)
{
	int need = (int)block_num + 1;
	int nmax;
	int lo, hi;
	int start = 0;
	u64 info;
	unsigned long flags;
	unsigned long timeout;
	unsigned int ms;

	if (!bmdi || hwq_idx < 0 || hwq_idx >= NUM_HWQS)
		return -EINVAL;
	if (group_num > 0x1f)
		return -EINVAL;
	if (!bmdev_mbox_ready())
		return -ENODEV;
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

		spin_lock_irqsave(&mbox_lock, flags);
		if (mbox_n[hwq_idx] >= MBOX_Q) {
			spin_unlock_irqrestore(&mbox_lock, flags);
			ret = -EAGAIN;
		} else {
			mbox_queue_pending();
			ret = mbox_claim(lo, hi, need, &start);
			if (!ret) {
				struct mbox_job *job = &mbox_q[hwq_idx][mbox_t[hwq_idx]];

				job->phy_offset = phy_offset;
				job->block_num = block_num;
				job->start = (u8)start;
				job->ncores = (u8)need;
				job->group_idx = 0;
				job->group_num = (u8)group_num;
				job->finished = 0;
				mbox_post_group(job, hwq_idx);
				mbox_fill_ahead(job, hwq_idx);
				mbox_kick_job(job);
				info = mbox_pack(phy_offset, block_num, group_num,
						 0, start, hwq_idx);
				mbox_t[hwq_idx] = (mbox_t[hwq_idx] + 1) % MBOX_Q;
				mbox_n[hwq_idx]++;
				if (info_out)
					*info_out = info;
			}
			spin_unlock_irqrestore(&mbox_lock, flags);
		}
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
