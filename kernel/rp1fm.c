// SPDX-License-Identifier: GPL-2.0
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "rp1fm.h"

#define RP1_PHYS		0x1f00000000ULL
#define CLOCKS_BASE		0x018000
#define DMA_TICK_BASE		0x158000
#define TICKS_BASE		0x174000
#define DMA_BASE		0x188000
#define DMA_CHAN(n)		(0x100 * ((n) + 1))
#define CH_SAR			0x000

#define GPCLK_OE_CTRL		0x000
#define CLK_GP0_CTRL		0x174
#define CLK_GP0_DIV_INT		0x178
#define CLK_GP0_DIV_FRAC	0x17c
#define CLK_CTRL_ENABLE		BIT(11)
#define CLK_CTRL_AUXSRC		GENMASK(9, 5)
#define CLK_CTRL_PLL_SYS	(6 << 5)
#define GP0_OE			BIT(0)

#define DMA0_CTRL		0x24
#define DMA0_CYCLES		0x28
#define DMA0_CYCLES_MAX		511
#define TICK0_EN		0x0
#define TICK0_REQ_SINGLE	3

#define RING_WORDS		65536
#define RING_BYTES		(RING_WORDS * sizeof(u32))
#define RING_OFFSET_WORDS	1
#define RING_ALLOC		(RING_BYTES + PAGE_SIZE)
#define GUARD_WORDS		4096
#define PREFILL_WORDS		(RING_WORDS - 2 * GUARD_WORDS)
#define CHAIN_LOOPS		4096
#define POLL_MS			8

struct rp1fm {
	struct miscdevice misc;
	struct dma_chan *chan;
	struct device *dma_dev;
	void __iomem *clocks, *ticks, *dma_tick, *chan_regs;
	struct sg_table chain;
	struct timer_list poll;
	struct work_struct refill;
	u32 *ring, *mem;
	dma_addr_t ring_dma, mem_dma;
	wait_queue_head_t wait;
	spinlock_t lock;
	struct mutex mutex;
	atomic_t opened;
	struct rp1fm_config config;
	u64 written, played;
	u32 underruns;
	bool configured, running;
};

static void rp1fm_idle(struct rp1fm *fm, u64 from, u32 words)
{
	u32 at = from % RING_WORDS, first = min(words, (u32)RING_WORDS - at);

	memset32(fm->ring + at, fm->config.idle_frac, first);
	memset32(fm->ring, fm->config.idle_frac, words - first);
}

static void rp1fm_poll(struct timer_list *timer)
{
	struct rp1fm *fm = from_timer(fm, timer, poll);
	unsigned long flags;
	u64 offset;
	u32 words;

	spin_lock_irqsave(&fm->lock, flags);
	offset = lo_hi_readq(fm->chan_regs + CH_SAR) - fm->ring_dma;
	if (offset < RING_BYTES) {
		words = (u32)(offset / sizeof(u32) - fm->played) % RING_WORDS;
		rp1fm_idle(fm, fm->played, words);
		fm->played += words;
		if (fm->written < fm->played + GUARD_WORDS) {
			fm->written = fm->played + GUARD_WORDS;
			fm->underruns++;
		}
	}
	spin_unlock_irqrestore(&fm->lock, flags);
	wake_up_interruptible(&fm->wait);
	mod_timer(&fm->poll, jiffies + msecs_to_jiffies(POLL_MS));
}

static void rp1fm_chain_done(void *arg)
{
	struct rp1fm *fm = arg;

	schedule_work(&fm->refill);
}

static int rp1fm_queue_chain(struct rp1fm *fm)
{
	struct dma_async_tx_descriptor *desc;

	desc = dmaengine_prep_slave_sg(fm->chan, fm->chain.sgl, fm->chain.nents,
				       DMA_MEM_TO_DEV, DMA_PREP_INTERRUPT);
	if (!desc)
		return -ENOMEM;
	desc->callback = rp1fm_chain_done;
	desc->callback_param = fm;
	return dma_submit_error(dmaengine_submit(desc));
}

static void rp1fm_refill(struct work_struct *work)
{
	struct rp1fm *fm = container_of(work, struct rp1fm, refill);

	if (rp1fm_queue_chain(fm))
		dev_err(fm->misc.parent, "can't queue the next DMA chain\n");
	dma_async_issue_pending(fm->chan);
}

static void rp1fm_stop(struct rp1fm *fm)
{
	writel(readl(fm->clocks + GPCLK_OE_CTRL) & ~GP0_OE, fm->clocks + GPCLK_OE_CTRL);
	writel(readl(fm->clocks + CLK_GP0_CTRL) & ~CLK_CTRL_ENABLE, fm->clocks + CLK_GP0_CTRL);
	if (!fm->running)
		return;
	timer_delete_sync(&fm->poll);
	dmaengine_terminate_sync(fm->chan);
	cancel_work_sync(&fm->refill);
	dmaengine_terminate_sync(fm->chan);
	writel(0, fm->dma_tick + TICK0_EN);
	writel(0, fm->ticks + DMA0_CTRL);
	fm->running = false;
}

static int rp1fm_start(struct rp1fm *fm)
{
	struct dma_slave_config cfg = {
		.direction = DMA_MEM_TO_DEV,
		.dst_addr = RP1_PHYS + CLOCKS_BASE + CLK_GP0_DIV_FRAC,
		.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES,
		.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES,
		.dst_maxburst = 1,
		.src_maxburst = 1,
	};
	u32 ctrl;
	int ret;

	ret = dmaengine_slave_config(fm->chan, &cfg);
	if (!ret)
		ret = rp1fm_queue_chain(fm);
	if (!ret)
		ret = rp1fm_queue_chain(fm);
	if (ret) {
		dmaengine_terminate_sync(fm->chan);
		return ret;
	}

	writel(fm->config.div_int, fm->clocks + CLK_GP0_DIV_INT);
	writel(fm->config.idle_frac, fm->clocks + CLK_GP0_DIV_FRAC);
	fm->running = true;
	dma_async_issue_pending(fm->chan);
	writel(fm->config.cycles, fm->ticks + DMA0_CYCLES);
	writel(TICK0_REQ_SINGLE, fm->dma_tick + TICK0_EN);
	writel(1, fm->ticks + DMA0_CTRL);
	mod_timer(&fm->poll, jiffies + msecs_to_jiffies(POLL_MS));

	if (fm->config.carrier) {
		ctrl = readl(fm->clocks + CLK_GP0_CTRL) & ~CLK_CTRL_AUXSRC;
		writel(ctrl | CLK_CTRL_PLL_SYS | CLK_CTRL_ENABLE, fm->clocks + CLK_GP0_CTRL);
		writel(readl(fm->clocks + GPCLK_OE_CTRL) | GP0_OE, fm->clocks + GPCLK_OE_CTRL);
	}
	return 0;
}

static u32 rp1fm_space(struct rp1fm *fm)
{
	unsigned long flags;
	u32 space;

	spin_lock_irqsave(&fm->lock, flags);
	space = RING_WORDS - GUARD_WORDS - (u32)(fm->written - fm->played);
	spin_unlock_irqrestore(&fm->lock, flags);
	return space;
}

static ssize_t rp1fm_write(struct file *file, const char __user *buf, size_t len, loff_t *pos)
{
	struct rp1fm *fm = file->private_data;
	size_t words = len / sizeof(u32), sent = 0;
	unsigned long flags;
	int ret = 0;

	if (!words || len % sizeof(u32))
		return -EINVAL;
	if (mutex_lock_interruptible(&fm->mutex))
		return -ERESTARTSYS;
	if (!fm->configured)
		ret = -EINVAL;

	while (!ret && sent < words) {
		u32 at, n, space = rp1fm_space(fm);

		if ((s32)space <= 0) {
			ret = wait_event_interruptible_timeout(fm->wait,
							       (s32)rp1fm_space(fm) > 0, HZ);
			ret = ret > 0 ? 0 : ret ? ret : -ETIMEDOUT;
			continue;
		}
		div_u64_rem(fm->written, RING_WORDS, &at);
		n = min3((u32)min_t(size_t, words - sent, RING_WORDS), space, (u32)RING_WORDS - at);
		if (copy_from_user(fm->ring + at, buf + sent * sizeof(u32), n * sizeof(u32))) {
			ret = -EFAULT;
			break;
		}
		spin_lock_irqsave(&fm->lock, flags);
		fm->written += n;
		spin_unlock_irqrestore(&fm->lock, flags);
		sent += n;
		if (!fm->running && fm->written >= PREFILL_WORDS)
			ret = rp1fm_start(fm);
	}
	mutex_unlock(&fm->mutex);
	return sent ? sent * sizeof(u32) : ret;
}

static long rp1fm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct rp1fm *fm = file->private_data;
	struct rp1fm_config cfg;
	long ret = 0;

	switch (cmd) {
	case RP1FM_CONFIGURE:
		if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
			return -EFAULT;
		if (cfg.cycles < 50 || cfg.cycles > DMA0_CYCLES_MAX ||
		    cfg.div_int < 1 || cfg.div_int > 100 || (cfg.idle_frac & 0xffff))
			return -EINVAL;
		mutex_lock(&fm->mutex);
		if (fm->configured) {
			ret = -EBUSY;
		} else {
			fm->config = cfg;
			memset32(fm->ring, cfg.idle_frac, RING_WORDS);
			fm->configured = true;
		}
		mutex_unlock(&fm->mutex);
		return ret;
	case RP1FM_UNDERRUNS:
		return put_user(READ_ONCE(fm->underruns), (u32 __user *)arg);
	}
	return -ENOTTY;
}

static int rp1fm_open(struct inode *inode, struct file *file)
{
	struct rp1fm *fm = container_of(file->private_data, struct rp1fm, misc);

	if (atomic_cmpxchg(&fm->opened, 0, 1))
		return -EBUSY;
	fm->written = 0;
	fm->played = 0;
	fm->underruns = 0;
	fm->configured = false;
	file->private_data = fm;
	return 0;
}

static int rp1fm_release(struct inode *inode, struct file *file)
{
	struct rp1fm *fm = file->private_data;

	rp1fm_stop(fm);
	atomic_set(&fm->opened, 0);
	return 0;
}

static const struct file_operations rp1fm_fops = {
	.owner = THIS_MODULE,
	.open = rp1fm_open,
	.release = rp1fm_release,
	.write = rp1fm_write,
	.unlocked_ioctl = rp1fm_ioctl,
};

static void rp1fm_release_dma(void *arg)
{
	dma_release_channel(arg);
}

static void rp1fm_free_chain(void *arg)
{
	sg_free_table(arg);
}

static int rp1fm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct scatterlist *sg;
	struct rp1fm *fm;
	int ret, i;

	fm = devm_kzalloc(dev, sizeof(*fm), GFP_KERNEL);
	if (!fm)
		return -ENOMEM;
	spin_lock_init(&fm->lock);
	mutex_init(&fm->mutex);
	init_waitqueue_head(&fm->wait);
	timer_setup(&fm->poll, rp1fm_poll, 0);
	INIT_WORK(&fm->refill, rp1fm_refill);

	fm->clocks = devm_ioremap(dev, RP1_PHYS + CLOCKS_BASE, 0x1000);
	fm->ticks = devm_ioremap(dev, RP1_PHYS + TICKS_BASE, 0x1000);
	fm->dma_tick = devm_ioremap(dev, RP1_PHYS + DMA_TICK_BASE, 0x1000);
	if (!fm->clocks || !fm->ticks || !fm->dma_tick)
		return -ENOMEM;

	fm->chan = dma_request_chan(dev, "tx");
	if (IS_ERR(fm->chan))
		return dev_err_probe(dev, PTR_ERR(fm->chan), "no DMA channel\n");
	ret = devm_add_action_or_reset(dev, rp1fm_release_dma, fm->chan);
	if (ret)
		return ret;

	fm->chan_regs = devm_ioremap(dev, RP1_PHYS + DMA_BASE + DMA_CHAN(fm->chan->chan_id), 0x100);
	if (!fm->chan_regs)
		return -ENOMEM;

	fm->dma_dev = fm->chan->device->dev;
	fm->mem = dmam_alloc_coherent(fm->dma_dev, RING_ALLOC, &fm->mem_dma, GFP_KERNEL);
	if (!fm->mem)
		return -ENOMEM;
	fm->ring = fm->mem + RING_OFFSET_WORDS;
	fm->ring_dma = fm->mem_dma + RING_OFFSET_WORDS * sizeof(u32);

	ret = sg_alloc_table(&fm->chain, CHAIN_LOOPS, GFP_KERNEL);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, rp1fm_free_chain, &fm->chain);
	if (ret)
		return ret;
	for_each_sg(fm->chain.sgl, sg, CHAIN_LOOPS, i) {
		sg_dma_address(sg) = fm->ring_dma;
		sg_dma_len(sg) = RING_BYTES;
	}

	fm->misc.minor = MISC_DYNAMIC_MINOR;
	fm->misc.name = "rp1fm";
	fm->misc.fops = &rp1fm_fops;
	fm->misc.parent = dev;
	platform_set_drvdata(pdev, fm);
	return misc_register(&fm->misc);
}

static void rp1fm_remove(struct platform_device *pdev)
{
	struct rp1fm *fm = platform_get_drvdata(pdev);

	misc_deregister(&fm->misc);
	rp1fm_stop(fm);
	dmam_free_coherent(fm->dma_dev, RING_ALLOC, fm->mem, fm->mem_dma);
}

static const struct of_device_id rp1fm_of_match[] = {
	{ .compatible = "piwave,rp1fm" },
	{ }
};
MODULE_DEVICE_TABLE(of, rp1fm_of_match);

static struct platform_driver rp1fm_driver = {
	.probe = rp1fm_probe,
	.remove = rp1fm_remove,
	.driver = {
		.name = "rp1fm",
		.of_match_table = rp1fm_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(rp1fm_driver);

MODULE_DESCRIPTION("DMA-paced modulation of the RP1 GPCLK0 divider");
MODULE_LICENSE("GPL");
