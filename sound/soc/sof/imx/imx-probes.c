// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
// Copyright 2026 NXP
/*
 * Author: Ștefan Ghețu <stefan.ghetu@nxp.com>
 *
 * Probes support for audio DSP on i.MX
 */

#include <linux/dma-mapping.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/sizes.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <sound/compress_driver.h>
#include <sound/soc.h>
#include "../sof-priv.h"
#include "../sof-client-probes.h"
#include "../sof-client.h"
#include "imx-common.h"

/* must match PROBE_HOST_HDR_SIZE in the firmware */
#define IMX_PROBES_HDR_SIZE	4096
#define IMX_PROBES_POLL_MS	10

struct imx_probes_stream {
	spinlock_t lock;
	struct delayed_work work;
	struct snd_compr_stream *cstream;
	struct device *dev;
	void *vaddr;
	dma_addr_t paddr;
	size_t ring_size;
	u32 sampling_rate;
	u64 dsp_wr;	/* bytes written by the DSP (32-bit counter extended) */
	u64 dsp_rd;	/* bytes consumed from the DSP ring */
	u64 produced;	/* bytes copied to the compress buffer in this run */
	bool retained;	/* ring kept after a failed PROBE_DEINIT, blocks new streams */
};

/* only one probes extraction stream exists */
static struct imx_probes_stream imx_stream;

static void imx_probes_sync_wr(struct imx_probes_stream *s)
{
	/* the DSP counter is 32-bit and wraps */
	s->dsp_wr += (u32)(readl(s->vaddr) - (u32)s->dsp_wr);
}

static void imx_probes_work(struct work_struct *work)
{
	struct imx_probes_stream *s = &imx_stream;
	struct snd_compr_runtime *rtd;
	u8 *ring = s->vaddr + IMX_PROBES_HDR_SIZE;
	u64 pending, used;
	u32 n, src, dst;

	if (!s->cstream || !s->vaddr)
		return;

	rtd = s->cstream->runtime;
	imx_probes_sync_wr(s);

	pending = s->dsp_wr - s->dsp_rd;
	if (pending > s->ring_size) {
		/* the DSP overwrote data we did not read, skip to the oldest valid */
		dev_warn_ratelimited(s->dev, "probes ring overrun, dropped %llu bytes\n",
				     pending - s->ring_size);
		s->dsp_rd = s->dsp_wr - s->ring_size;
		pending = s->ring_size;
	}

	/* never overwrite data the reader has not consumed yet */
	used = s->produced - rtd->total_bytes_transferred;
	n = min_t(u64, pending, rtd->buffer_size - used);
	if (n) {
		bool copied = false;

		/* ring_size is a power of two (checked in set_params) */
		src = s->dsp_rd & (s->ring_size - 1);
		div_u64_rem(s->produced, rtd->buffer_size, &dst);
		/* copy in chunks that do not wrap either buffer */
		while (n) {
			u32 chunk = min3(n, (u32)(s->ring_size - src),
					 (u32)(rtd->buffer_size - dst));

			memcpy(rtd->dma_area + dst, ring + src, chunk);
			s->dsp_rd += chunk;
			spin_lock(&s->lock);
			s->produced += chunk;
			spin_unlock(&s->lock);
			src += chunk;
			if (src == s->ring_size)
				src = 0;
			dst += chunk;
			if (dst == rtd->buffer_size)
				dst = 0;
			n -= chunk;
			copied = true;
		}
		if (copied)
			snd_compr_fragment_elapsed(s->cstream);
	}

	schedule_delayed_work(&s->work, msecs_to_jiffies(IMX_PROBES_POLL_MS));
}

static int imx_probes_compr_startup(struct sof_client_dev *cdev,
				    struct snd_compr_stream *cstream,
				    struct snd_soc_dai *dai, u32 *stream_id)
{
	struct imx_probes_stream *s = &imx_stream;

	/* one stream only: do not touch the active stream's tag */
	if (s->cstream || s->retained)
		return -EBUSY;

	s->cstream = cstream;
	/* real value (buffer address) is set in set_params */
	*stream_id = 0;
	return 0;
}

static void imx_probes_free_buf(struct imx_probes_stream *s)
{
	cancel_delayed_work_sync(&s->work);
	if (s->vaddr)
		dma_free_coherent(s->dev, IMX_PROBES_HDR_SIZE + s->ring_size,
				  s->vaddr, s->paddr);
	s->vaddr = NULL;
}

static int imx_probes_compr_shutdown(struct sof_client_dev *cdev,
				     struct snd_compr_stream *cstream,
				     struct snd_soc_dai *dai)
{
	struct sof_probes_priv *priv = cdev->data;
	struct imx_probes_stream *s = &imx_stream;

	if (s->cstream != cstream)
		return 0;

	s->cstream = NULL;
	/* only keep a ring the firmware could have been given */
	if (priv->teardown_failed && s->vaddr) {
		/* firmware may still write the ring: stop polling, keep it until reboot */
		/* shortcut: ring retained until reboot after a failed PROBE_DEINIT, upgrade with a DSP reset hook */
		cancel_delayed_work_sync(&s->work);
		s->retained = true;
		return 0;
	}
	imx_probes_free_buf(s);
	return 0;
}

static int imx_probes_compr_set_params(struct sof_client_dev *cdev,
				       struct snd_compr_stream *cstream,
				       struct snd_compr_params *params,
				       struct snd_soc_dai *dai)
{
	struct sof_probes_priv *priv = cdev->data;
	struct imx_probes_stream *s = &imx_stream;

	/* a ring from a PROBE_INIT that timed out may still be written: close the stream first */
	if (s->vaddr)
		return -EBUSY;

	imx_probes_free_buf(s);

	s->dev = sof_client_get_dma_dev(cdev);
	/* firmware needs a power-of-two ring of at least 8 KiB */
	if (cstream->runtime->dma_bytes < SZ_8K ||
	    !is_power_of_2(cstream->runtime->dma_bytes))
		return -EINVAL;
	s->ring_size = cstream->runtime->dma_bytes;
	s->vaddr = dma_alloc_coherent(s->dev, IMX_PROBES_HDR_SIZE + s->ring_size,
				      &s->paddr, GFP_KERNEL);
	if (!s->vaddr)
		return -ENOMEM;
	/* DSP can only address 32-bit physical addresses */
	if (s->paddr > DMA_BIT_MASK(32)) {
		dma_free_coherent(s->dev, IMX_PROBES_HDR_SIZE + s->ring_size,
				  s->vaddr, s->paddr);
		s->vaddr = NULL;
		return -ENOMEM;
	}

	s->dsp_wr = 0;
	s->dsp_rd = 0;
	s->produced = 0;
	s->sampling_rate = params->codec.sample_rate;

	/* the firmware takes the buffer address from the stream_tag field */
	priv->extractor_stream_tag = (u32)s->paddr;

	return 0;
}

static int imx_probes_compr_trigger(struct sof_client_dev *cdev,
				    struct snd_compr_stream *cstream,
				    int cmd, struct snd_soc_dai *dai)
{
	struct imx_probes_stream *s = &imx_stream;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		/* a new run: the core restarts its counters, skip stale data */
		spin_lock(&s->lock);
		s->produced = 0;
		spin_unlock(&s->lock);
		if (s->vaddr) {
			imx_probes_sync_wr(s);
			s->dsp_rd = s->dsp_wr;
		}
		schedule_delayed_work(&s->work, msecs_to_jiffies(IMX_PROBES_POLL_MS));
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		cancel_delayed_work_sync(&s->work);
		spin_lock(&s->lock);
		s->produced = 0;
		spin_unlock(&s->lock);
		break;
	default:
		/* drain needs snd_compr_drain_notify(), which we never send */
		return -EINVAL;
	}

	return 0;
}

static int imx_probes_compr_pointer(struct sof_client_dev *cdev,
				    struct snd_compr_stream *cstream,
				    struct snd_compr_tstamp64 *tstamp,
				    struct snd_soc_dai *dai)
{
	spin_lock(&imx_stream.lock);
	tstamp->copied_total = imx_stream.produced;
	spin_unlock(&imx_stream.lock);
	tstamp->sampling_rate = imx_stream.sampling_rate;

	return 0;
}

static const struct sof_probes_host_ops imx_probes_ops = {
	.startup = imx_probes_compr_startup,
	.shutdown = imx_probes_compr_shutdown,
	.set_params = imx_probes_compr_set_params,
	.trigger = imx_probes_compr_trigger,
	.pointer = imx_probes_compr_pointer,
};

int imx_probes_register(struct snd_sof_dev *sdev)
{
	spin_lock_init(&imx_stream.lock);
	INIT_DELAYED_WORK(&imx_stream.work, imx_probes_work);

	return sof_client_dev_register(sdev, "imx-probes", 0, &imx_probes_ops,
				       sizeof(imx_probes_ops));
}
EXPORT_SYMBOL_GPL(imx_probes_register);

void imx_probes_unregister(struct snd_sof_dev *sdev)
{
	sof_client_dev_unregister(sdev, "imx-probes", 0);
}
EXPORT_SYMBOL_GPL(imx_probes_unregister);

MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("SOF probes client for i.MX platforms");
MODULE_AUTHOR("Ștefan Ghețu <stefan.ghetu@nxp.com>");
MODULE_IMPORT_NS("SND_SOC_SOF_CLIENT");
