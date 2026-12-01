// SPDX-License-Identifier: GPL-2.0-only
//
// Copyright(c) 2026 Intel Corporation
//
// SOF IPC4 Ultrasonic Gesture & Presence Detection Client Driver
//
// Features:
//   - Approach A (Hostless DSP-Autonomous Sensing):
//     Directly opens, configures, and starts the hostless "Ultrasound TX"
//     (playback -> RT722 Speaker BE) and "Ultrasound RX" (Intel DMIC BE -> sink)
//     DPCM streams from kernel space with zero host DMA transfers/IRQs when
//     enabled via /sys/class/misc/sof-ultrasound<N>/enable or automatically on
//     /dev/sof-ultrasound<N> open (auto_enable=1).
//   - Approach B (S0ix Low-Power Support):
//     Sets ignore_suspend on the hostless FE and sensing BE links while active
//     so D0i3 / S0ix suspend preserves the DSP sensing path and IPC4 wake IRQ.
//   - Userspace Event APIs:
//     1. /dev/sof-ultrasound<N> (multi-reader kfifo, read/poll/ioctl)
//     2. Linux input device ("SOF Ultrasound Gesture": EV_MSC/MSC_GESTURE and
//        EV_SW/SW_FRONT_PROXIMITY)
//     3. Sysfs under /sys/class/misc/sof-ultrasound<N>/ (enable, active,
//        auto_enable, stats, last_event)

#include <linux/auxiliary_bus.h>
#include <linux/fs.h>
#include <linux/input.h>
#include <linux/kfifo.h>
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/sof/ipc4/header.h>
#include <uapi/sound/sof/ultrasound.h>
#include "sof-client.h"

#define SOF_ULTRASOUND_FIFO_DEPTH	64
#define SOF_ULTRASOUND_TX_PCM_NAME	"Ultrasound TX"
#define SOF_ULTRASOUND_RX_PCM_NAME	"Ultrasound RX"
#define SOF_ULTRASOUND_RATE		48000
#define SOF_ULTRASOUND_TX_CHANNELS	2
#define SOF_ULTRASOUND_RX_CHANNELS	4
#define SOF_ULTRASOUND_PERIOD_FRAMES	960
#define SOF_ULTRASOUND_PERIODS		4
#define SOF_ULTRASOUND_MAX_SAVED_LINKS	4

static const char *sof_ultrasound_evt_name(u32 event_type)
{
	switch (event_type) {
	case SOF_US_EVT_PUSH:
		return "PUSH";
	case SOF_US_EVT_PULL:
		return "PULL";
	case SOF_US_EVT_TAP:
		return "TAP";
	case SOF_US_EVT_SWIPE_LEFT:
		return "SWIPE_LEFT";
	case SOF_US_EVT_SWIPE_RIGHT:
		return "SWIPE_RIGHT";
	case SOF_US_EVT_PRESENCE_DETECTED:
		return "PRESENCE_DETECTED";
	case SOF_US_EVT_PRESENCE_LOST:
		return "PRESENCE_LOST";
	default:
		return "NONE";
	}
}

struct sof_ultrasound_priv;

struct sof_ultrasound_reader {
	struct sof_ultrasound_priv *priv;
	struct list_head list;
	DECLARE_KFIFO(fifo, struct sof_ultrasound_uapi_event, SOF_ULTRASOUND_FIFO_DEPTH);
};

struct sof_ultrasound_saved_link {
	struct snd_soc_dai_link *dai_link;
	unsigned int orig_ignore_suspend;
};

struct sof_ultrasound_priv {
	struct kref refcount;
	struct sof_client_dev *cdev;
	struct device *dev;
	struct miscdevice miscdev;
	struct input_dev *input;
	char dev_name[32];

	/* Event delivery state */
	spinlock_t lock;
	wait_queue_head_t waitq;
	struct list_head readers;
	bool closing;

	u64 total_events;
	u64 dropped_events;
	u32 active_readers;
	struct sof_ultrasound_uapi_event last_event;

	/* Approach A & B hostless stream lifecycle state */
	struct mutex ctrl_mutex;
	struct file dummy_file;
	struct snd_card *snd_card;
	struct snd_pcm *tx_pcm;
	struct snd_pcm *rx_pcm;
	struct snd_pcm_substream *tx_substream;
	struct snd_pcm_substream *rx_substream;
	struct sof_ultrasound_saved_link saved_links[SOF_ULTRASOUND_MAX_SAVED_LINKS];
	int num_saved_links;
	bool sensing_active;
	bool resume_sensing;
	bool sysfs_enabled;
	bool auto_enable;
};

static const struct file_operations sof_ultrasound_dummy_pcm_fops = {};

static void sof_ultrasound_priv_release(struct kref *kref)
{
	struct sof_ultrasound_priv *priv =
		container_of(kref, struct sof_ultrasound_priv, refcount);

	kfree(priv);
}

static bool sof_ultrasound_pcm_matches(struct snd_pcm *pcm, const char *target)
{
	if (!pcm)
		return false;

	return (strstr(pcm->id, target) || strstr(pcm->name, target));
}

static void sof_ultrasound_save_ignore_suspend(struct sof_ultrasound_priv *priv,
					       struct snd_soc_dai_link *dai_link)
{
	int i;

	if (!dai_link)
		return;

	for (i = 0; i < priv->num_saved_links; i++) {
		if (priv->saved_links[i].dai_link == dai_link)
			return;
	}

	if (priv->num_saved_links >= SOF_ULTRASOUND_MAX_SAVED_LINKS)
		return;

	priv->saved_links[priv->num_saved_links].dai_link = dai_link;
	priv->saved_links[priv->num_saved_links].orig_ignore_suspend = dai_link->ignore_suspend;
	priv->num_saved_links++;
	dai_link->ignore_suspend = 1;
}

static void sof_ultrasound_restore_ignore_suspend(struct sof_ultrasound_priv *priv)
{
	int i;

	for (i = 0; i < priv->num_saved_links; i++) {
		if (priv->saved_links[i].dai_link)
			priv->saved_links[i].dai_link->ignore_suspend =
				priv->saved_links[i].orig_ignore_suspend;
	}
	priv->num_saved_links = 0;
}

static int sof_ultrasound_open_and_start_pcm(struct sof_ultrasound_priv *priv,
					     struct snd_pcm *pcm, int dir,
					     unsigned int channels,
					     struct snd_pcm_substream **out_substream)
{
	struct snd_pcm_substream *substream = NULL;
	struct snd_pcm_hw_params *params;
	struct snd_pcm_sw_params *sw_params;
	struct snd_interval *it;
	int err;

	mutex_lock(&pcm->open_mutex);
	err = snd_pcm_open_substream(pcm, dir, &priv->dummy_file, &substream);
	mutex_unlock(&pcm->open_mutex);
	if (err < 0) {
		dev_err(priv->dev, "failed to open hostless PCM %s (dir=%d): %d\n",
			pcm->id, dir, err);
		return err;
	}

	params = kzalloc(sizeof(*params), GFP_KERNEL);
	if (!params) {
		err = -ENOMEM;
		goto err_release;
	}

	_snd_pcm_hw_params_any(params);
	params->flags = SNDRV_PCM_HW_PARAMS_NO_PERIOD_WAKEUP;

	snd_mask_none(hw_param_mask(params, SNDRV_PCM_HW_PARAM_ACCESS));
	snd_mask_set(hw_param_mask(params, SNDRV_PCM_HW_PARAM_ACCESS),
		     SNDRV_PCM_ACCESS_RW_INTERLEAVED);

	snd_mask_none(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT));
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT),
			    SNDRV_PCM_FORMAT_S32_LE);

	it = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	it->min = channels;
	it->max = channels;
	it->integer = 1;

	it = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	it->min = SOF_ULTRASOUND_RATE;
	it->max = SOF_ULTRASOUND_RATE;
	it->integer = 1;

	it = hw_param_interval(params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
	it->min = SOF_ULTRASOUND_PERIOD_FRAMES;
	it->max = SOF_ULTRASOUND_PERIOD_FRAMES;
	it->integer = 1;

	it = hw_param_interval(params, SNDRV_PCM_HW_PARAM_PERIODS);
	it->min = SOF_ULTRASOUND_PERIODS;
	it->max = SOF_ULTRASOUND_PERIODS;
	it->integer = 1;

	err = snd_pcm_kernel_ioctl(substream, SNDRV_PCM_IOCTL_HW_PARAMS, params);
	kfree(params);
	if (err < 0) {
		dev_err(priv->dev, "hostless PCM %s HW_PARAMS failed: %d\n", pcm->id, err);
		goto err_release;
	}

	sw_params = kzalloc(sizeof(*sw_params), GFP_KERNEL);
	if (!sw_params) {
		err = -ENOMEM;
		goto err_release;
	}
	sw_params->tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
	sw_params->period_step = 1;
	sw_params->avail_min = substream->runtime->period_size;
	sw_params->start_threshold = 1;
	sw_params->stop_threshold = substream->runtime->boundary;
	sw_params->boundary = substream->runtime->boundary;

	err = snd_pcm_kernel_ioctl(substream, SNDRV_PCM_IOCTL_SW_PARAMS, sw_params);
	kfree(sw_params);
	if (err < 0) {
		dev_err(priv->dev, "hostless PCM %s SW_PARAMS failed: %d\n", pcm->id, err);
		goto err_release;
	}

	err = snd_pcm_kernel_ioctl(substream, SNDRV_PCM_IOCTL_PREPARE, NULL);
	if (err < 0) {
		dev_err(priv->dev, "hostless PCM %s PREPARE failed: %d\n", pcm->id, err);
		goto err_release;
	}

	/*
	 * ALSA core requires playback appl_ptr > hw_ptr on SNDRV_PCM_IOCTL_START.
	 * No host DMA reads this buffer because the stream is DSP-autonomous hostless.
	 */
	if (dir == SNDRV_PCM_STREAM_PLAYBACK)
		substream->runtime->control->appl_ptr = substream->runtime->buffer_size;

	err = snd_pcm_kernel_ioctl(substream, SNDRV_PCM_IOCTL_START, NULL);
	if (err < 0) {
		dev_err(priv->dev, "hostless PCM %s START failed: %d\n", pcm->id, err);
		goto err_release;
	}

	*out_substream = substream;
	return 0;

err_release:
	mutex_lock(&pcm->open_mutex);
	snd_pcm_release_substream(substream);
	mutex_unlock(&pcm->open_mutex);
	wake_up(&pcm->open_wait);
	return err;
}

static void sof_ultrasound_stop_and_release_pcm(struct snd_pcm *pcm,
						struct snd_pcm_substream **substream_p)
{
	struct snd_pcm_substream *substream = *substream_p;

	if (!substream || !pcm)
		return;

	snd_pcm_kernel_ioctl(substream, SNDRV_PCM_IOCTL_DROP, NULL);

	mutex_lock(&pcm->open_mutex);
	snd_pcm_release_substream(substream);
	mutex_unlock(&pcm->open_mutex);
	wake_up(&pcm->open_wait);

	*substream_p = NULL;
}

static void sof_ultrasound_release_card_file_locked(struct sof_ultrasound_priv *priv)
{
	struct snd_card *snd_card = priv->snd_card;

	if (!snd_card)
		return;

	snd_card_file_remove(snd_card, &priv->dummy_file);
	if (priv->dummy_file.f_op &&
	    priv->dummy_file.f_op != &sof_ultrasound_dummy_pcm_fops)
		fops_put(priv->dummy_file.f_op);
	priv->dummy_file.f_op = &sof_ultrasound_dummy_pcm_fops;
	module_put(snd_card->module);
	priv->snd_card = NULL;
}

static int sof_ultrasound_start_sensing_locked(struct sof_ultrasound_priv *priv,
					       bool quiet_notfound)
{
	struct snd_soc_component *scomp;
	struct snd_soc_card *card;
	struct snd_card *snd_card;
	struct snd_soc_pcm_runtime *rtd;
	struct snd_soc_pcm_runtime *tx_rtd = NULL;
	struct snd_soc_pcm_runtime *rx_rtd = NULL;
	struct snd_soc_pcm_runtime *spk_rtd = NULL;
	struct snd_soc_pcm_runtime *dmic_rtd = NULL;
	int err;

	if (priv->sensing_active)
		return 0;

	if (priv->closing)
		return -ENODEV;

	scomp = sof_client_get_component(priv->cdev);
	card = scomp ? scomp->card : NULL;
	snd_card = card ? card->snd_card : NULL;
	if (!snd_card) {
		if (!quiet_notfound)
			dev_warn(priv->dev, "sound card not ready for hostless ultrasound\n");
		return -EAGAIN;
	}

	if (!try_module_get(snd_card->module))
		return -ENODEV;

	priv->dummy_file.f_op = &sof_ultrasound_dummy_pcm_fops;
	err = snd_card_file_add(snd_card, &priv->dummy_file);
	if (err < 0) {
		module_put(snd_card->module);
		return err;
	}
	priv->snd_card = snd_card;

	for_each_card_rtds(card, rtd) {
		if (rtd->pcm && !rtd->dai_link->no_pcm) {
			if (sof_ultrasound_pcm_matches(rtd->pcm, SOF_ULTRASOUND_TX_PCM_NAME))
				tx_rtd = rtd;
			else if (sof_ultrasound_pcm_matches(rtd->pcm, SOF_ULTRASOUND_RX_PCM_NAME))
				rx_rtd = rtd;
		} else if (rtd->dai_link && rtd->dai_link->no_pcm && rtd->dai_link->name) {
			if (!strcmp(rtd->dai_link->name, "dmic01"))
				dmic_rtd = rtd;
			else if (strstr(rtd->dai_link->name, "SmartAmp") ||
				 strstr(rtd->dai_link->name, "SDW1-Playback"))
				spk_rtd = rtd;
		}
	}

	if (!tx_rtd || !rx_rtd) {
		if (!quiet_notfound)
			dev_warn(priv->dev,
				 "hostless ultrasound PCMs not found in active topology (tx=%d rx=%d)\n",
				 !!tx_rtd, !!rx_rtd);
		err = -ENOENT;
		goto err_release_card;
	}

	/* Approach B: mark FE and BE links ignore_suspend while hostless sensing is active */
	sof_ultrasound_save_ignore_suspend(priv, tx_rtd->dai_link);
	sof_ultrasound_save_ignore_suspend(priv, rx_rtd->dai_link);
	if (dmic_rtd)
		sof_ultrasound_save_ignore_suspend(priv, dmic_rtd->dai_link);
	if (spk_rtd)
		sof_ultrasound_save_ignore_suspend(priv, spk_rtd->dai_link);

	/* Start TX first so RT722 speaker + 20 kHz carrier are active before RX warmup finishes */
	err = sof_ultrasound_open_and_start_pcm(priv, tx_rtd->pcm, SNDRV_PCM_STREAM_PLAYBACK,
						SOF_ULTRASOUND_TX_CHANNELS, &priv->tx_substream);
	if (err < 0)
		goto err_restore_links;
	priv->tx_pcm = tx_rtd->pcm;

	err = sof_ultrasound_open_and_start_pcm(priv, rx_rtd->pcm, SNDRV_PCM_STREAM_CAPTURE,
						SOF_ULTRASOUND_RX_CHANNELS, &priv->rx_substream);
	if (err < 0)
		goto err_stop_tx;
	priv->rx_pcm = rx_rtd->pcm;

	priv->sensing_active = true;
	dev_info(priv->dev,
		 "hostless ultrasound sensing started (TX=%s 2ch, RX=%s 4ch, 48kHz S32_LE, zero host DMA)\n",
		 priv->tx_pcm->id, priv->rx_pcm->id);
	return 0;

err_stop_tx:
	sof_ultrasound_stop_and_release_pcm(priv->tx_pcm, &priv->tx_substream);
	priv->tx_pcm = NULL;
err_restore_links:
	sof_ultrasound_restore_ignore_suspend(priv);
err_release_card:
	sof_ultrasound_release_card_file_locked(priv);
	return err;
}

static void sof_ultrasound_stop_sensing_locked(struct sof_ultrasound_priv *priv)
{
	if (!priv->sensing_active)
		return;

	sof_ultrasound_stop_and_release_pcm(priv->rx_pcm, &priv->rx_substream);
	sof_ultrasound_stop_and_release_pcm(priv->tx_pcm, &priv->tx_substream);
	priv->rx_pcm = NULL;
	priv->tx_pcm = NULL;
	sof_ultrasound_restore_ignore_suspend(priv);
	sof_ultrasound_release_card_file_locked(priv);
	priv->sensing_active = false;

	dev_info(priv->dev, "hostless ultrasound sensing stopped\n");
}

static void sof_ultrasound_card_disconnect(struct sof_client_dev *cdev)
{
	struct sof_ultrasound_priv *priv = cdev->data;

	if (!priv)
		return;

	mutex_lock(&priv->ctrl_mutex);
	priv->resume_sensing = false;
	sof_ultrasound_stop_sensing_locked(priv);
	mutex_unlock(&priv->ctrl_mutex);
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	bool val;

	mutex_lock(&priv->ctrl_mutex);
	val = priv->sysfs_enabled;
	mutex_unlock(&priv->ctrl_mutex);

	return sysfs_emit(buf, "%d\n", val ? 1 : 0);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	bool enable;
	bool has_readers;
	unsigned long flags;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&priv->ctrl_mutex);
	if (enable) {
		ret = sof_ultrasound_start_sensing_locked(priv, false);
		if (ret == 0)
			priv->sysfs_enabled = true;
	} else {
		priv->sysfs_enabled = false;
		spin_lock_irqsave(&priv->lock, flags);
		has_readers = priv->active_readers > 0;
		spin_unlock_irqrestore(&priv->lock, flags);

		if (!has_readers || !priv->auto_enable)
			sof_ultrasound_stop_sensing_locked(priv);
		ret = 0;
	}
	mutex_unlock(&priv->ctrl_mutex);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(enable);

static ssize_t active_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	bool val;

	mutex_lock(&priv->ctrl_mutex);
	val = priv->sensing_active;
	mutex_unlock(&priv->ctrl_mutex);

	return sysfs_emit(buf, "%d\n", val ? 1 : 0);
}
static DEVICE_ATTR_RO(active);

static ssize_t auto_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	bool val;

	mutex_lock(&priv->ctrl_mutex);
	val = priv->auto_enable;
	mutex_unlock(&priv->ctrl_mutex);

	return sysfs_emit(buf, "%d\n", val ? 1 : 0);
}

static ssize_t auto_enable_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	mutex_lock(&priv->ctrl_mutex);
	priv->auto_enable = val;
	mutex_unlock(&priv->ctrl_mutex);

	return count;
}
static DEVICE_ATTR_RW(auto_enable);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	u64 total, dropped;
	u32 readers;
	unsigned long flags;

	spin_lock_irqsave(&priv->lock, flags);
	total = priv->total_events;
	dropped = priv->dropped_events;
	readers = priv->active_readers;
	spin_unlock_irqrestore(&priv->lock, flags);

	return sysfs_emit(buf, "total_events=%llu dropped_events=%llu active_readers=%u\n",
			  total, dropped, readers);
}
static DEVICE_ATTR_RO(stats);

static ssize_t last_event_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	struct sof_ultrasound_uapi_event ev;
	unsigned long flags;

	spin_lock_irqsave(&priv->lock, flags);
	ev = priv->last_event;
	spin_unlock_irqrestore(&priv->lock, flags);

	if (!ev.seq)
		return sysfs_emit(buf, "none\n");

	return sysfs_emit(buf,
			  "seq=%u type=%s(%u) doppler_mhz=%d vel_mm_s=%d snr=%u.%02udB conf=%u carrier_hz=%u mod=%u inst=%u dsp_us=%llu ktime_ns=%llu\n",
			  ev.seq, sof_ultrasound_evt_name(ev.event_type), ev.event_type,
			  ev.doppler_mhz, ev.velocity_mm_s,
			  ev.snr_db_q8 >> 8, ((ev.snr_db_q8 & 0xFFU) * 100U) >> 8,
			  ev.confidence, ev.carrier_hz, ev.module_id, ev.instance_id,
			  ev.dsp_timestamp_us, ev.host_ktime_ns);
}
static DEVICE_ATTR_RO(last_event);

static struct attribute *sof_ultrasound_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_active.attr,
	&dev_attr_auto_enable.attr,
	&dev_attr_stats.attr,
	&dev_attr_last_event.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sof_ultrasound);

static void sof_ultrasound_rx_callback(struct sof_client_dev *cdev, void *msg_buf)
{
	struct sof_ultrasound_priv *priv = cdev->data;
	struct sof_ipc4_msg *ipc4_msg = msg_buf;
	struct sof_ipc4_notify_module_data *mod_data;
	const struct sof_ultrasound_dsp_event *dsp_ev;
	struct sof_ultrasound_uapi_event ev;
	struct sof_ultrasound_reader *reader;
	unsigned long flags;

	if (!priv || !ipc4_msg || !ipc4_msg->data_ptr)
		return;

	if (ipc4_msg->data_size < sizeof(*mod_data))
		return;

	mod_data = ipc4_msg->data_ptr;
	if ((mod_data->event_id & SOF_IPC4_NOTIFY_MODULE_EVENTID_SOF_MAGIC_MASK) !=
	    SOF_IPC4_NOTIFY_MODULE_EVENTID_GESTURE_MAGIC_VAL)
		return;

	if (mod_data->event_data_size < sizeof(*dsp_ev) ||
	    ipc4_msg->data_size < sizeof(*mod_data) + sizeof(*dsp_ev)) {
		dev_warn_ratelimited(priv->dev,
				     "ultrasound event truncated: data_size=%zu event_data_size=%u\n",
				     ipc4_msg->data_size, mod_data->event_data_size);
		return;
	}

	dsp_ev = (const struct sof_ultrasound_dsp_event *)mod_data->event_data;

	memset(&ev, 0, sizeof(ev));
	ev.abi_version = SOF_ULTRASOUND_UAPI_VERSION;
	ev.event_type = dsp_ev->event_type;
	ev.module_id = mod_data->module_id;
	ev.instance_id = mod_data->instance_id;
	ev.subtype = mod_data->event_id & 0xFFFFU;
	ev.doppler_mhz = dsp_ev->doppler_mhz;
	ev.velocity_mm_s = dsp_ev->velocity_mm_s;
	ev.confidence = dsp_ev->confidence;
	ev.snr_db_q8 = dsp_ev->snr_db_q8;
	ev.carrier_hz = dsp_ev->carrier_hz;
	ev.seq = dsp_ev->seq;
	ev.dsp_timestamp_us = dsp_ev->dsp_timestamp_us;
	ev.host_ktime_ns = ktime_get_ns();

	dev_info(priv->dev,
		 "ultrasound event: %s(%u) seq=%u doppler=%d mHz vel=%d mm/s snr=%u.%02u dB conf=%u mod=%u inst=%u\n",
		 sof_ultrasound_evt_name(ev.event_type), ev.event_type, ev.seq,
		 ev.doppler_mhz, ev.velocity_mm_s,
		 ev.snr_db_q8 >> 8, ((ev.snr_db_q8 & 0xFFU) * 100U) >> 8,
		 ev.confidence, ev.module_id, ev.instance_id);

	spin_lock_irqsave(&priv->lock, flags);
	priv->total_events++;
	priv->last_event = ev;
	list_for_each_entry(reader, &priv->readers, list) {
		if (kfifo_is_full(&reader->fifo)) {
			struct sof_ultrasound_uapi_event dummy;

			if (kfifo_get(&reader->fifo, &dummy))
				priv->dropped_events++;
		}
		kfifo_put(&reader->fifo, ev);
	}
	spin_unlock_irqrestore(&priv->lock, flags);

	wake_up_interruptible(&priv->waitq);

	if (priv->input) {
		input_event(priv->input, EV_MSC, MSC_GESTURE, ev.event_type);
		if (ev.event_type == SOF_US_EVT_PRESENCE_DETECTED)
			input_report_switch(priv->input, SW_FRONT_PROXIMITY, 1);
		else if (ev.event_type == SOF_US_EVT_PRESENCE_LOST)
			input_report_switch(priv->input, SW_FRONT_PROXIMITY, 0);
		input_sync(priv->input);
	}
}

static int sof_ultrasound_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct sof_ultrasound_priv *priv =
		container_of(misc, struct sof_ultrasound_priv, miscdev);
	struct sof_ultrasound_reader *reader;
	unsigned long flags;

	reader = kzalloc_obj(*reader);
	if (!reader)
		return -ENOMEM;

	INIT_KFIFO(reader->fifo);
	reader->priv = priv;
	kref_get(&priv->refcount);

	spin_lock_irqsave(&priv->lock, flags);
	if (priv->closing) {
		spin_unlock_irqrestore(&priv->lock, flags);
		kref_put(&priv->refcount, sof_ultrasound_priv_release);
		kfree(reader);
		return -ENODEV;
	}
	list_add_tail(&reader->list, &priv->readers);
	priv->active_readers++;
	spin_unlock_irqrestore(&priv->lock, flags);

	/* Auto-enable hostless DSP sensing if supported by the loaded topology */
	mutex_lock(&priv->ctrl_mutex);
	if (priv->auto_enable && !priv->sensing_active && !priv->closing)
		sof_ultrasound_start_sensing_locked(priv, true);
	mutex_unlock(&priv->ctrl_mutex);

	file->private_data = reader;
	return 0;
}

static int sof_ultrasound_release(struct inode *inode, struct file *file)
{
	struct sof_ultrasound_reader *reader = file->private_data;
	struct sof_ultrasound_priv *priv = reader->priv;
	bool no_readers;
	unsigned long flags;

	spin_lock_irqsave(&priv->lock, flags);
	list_del(&reader->list);
	if (priv->active_readers)
		priv->active_readers--;
	no_readers = (priv->active_readers == 0);
	spin_unlock_irqrestore(&priv->lock, flags);

	if (no_readers) {
		bool still_empty;

		mutex_lock(&priv->ctrl_mutex);
		spin_lock_irqsave(&priv->lock, flags);
		still_empty = (priv->active_readers == 0);
		spin_unlock_irqrestore(&priv->lock, flags);

		if (still_empty && !priv->sysfs_enabled && priv->sensing_active)
			sof_ultrasound_stop_sensing_locked(priv);
		mutex_unlock(&priv->ctrl_mutex);
	}

	kfree(reader);
	kref_put(&priv->refcount, sof_ultrasound_priv_release);
	return 0;
}

static ssize_t sof_ultrasound_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	struct sof_ultrasound_reader *reader = file->private_data;
	struct sof_ultrasound_priv *priv = reader->priv;
	struct sof_ultrasound_uapi_event ev;
	size_t copied = 0;
	unsigned long flags;
	int ret;

	if (count < sizeof(ev))
		return -EINVAL;

	while (copied + sizeof(ev) <= count) {
		bool got = false;
		bool closing;

		spin_lock_irqsave(&priv->lock, flags);
		got = kfifo_get(&reader->fifo, &ev) > 0;
		closing = priv->closing;
		spin_unlock_irqrestore(&priv->lock, flags);

		if (got) {
			if (copy_to_user(buf + copied, &ev, sizeof(ev)))
				return copied ? copied : -EFAULT;
			copied += sizeof(ev);
			continue;
		}

		if (copied > 0)
			break;

		if (closing)
			return 0;

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(priv->waitq,
					       !kfifo_is_empty(&reader->fifo) ||
					       READ_ONCE(priv->closing));
		if (ret)
			return ret;
	}

	return copied;
}

static __poll_t sof_ultrasound_poll(struct file *file, poll_table *wait)
{
	struct sof_ultrasound_reader *reader = file->private_data;
	struct sof_ultrasound_priv *priv = reader->priv;
	__poll_t mask = 0;
	unsigned long flags;

	poll_wait(file, &priv->waitq, wait);

	spin_lock_irqsave(&priv->lock, flags);
	if (!kfifo_is_empty(&reader->fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (priv->closing)
		mask |= EPOLLHUP;
	spin_unlock_irqrestore(&priv->lock, flags);

	return mask;
}

static long sof_ultrasound_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct sof_ultrasound_reader *reader = file->private_data;
	struct sof_ultrasound_priv *priv = reader->priv;
	unsigned long flags;

	switch (cmd) {
	case SOF_ULTRASOUND_IOC_GET_STATS: {
		struct sof_ultrasound_stats stats;

		spin_lock_irqsave(&priv->lock, flags);
		stats.total_events = priv->total_events;
		stats.dropped_events = priv->dropped_events;
		stats.active_readers = priv->active_readers;
		stats.last_event_type = priv->last_event.event_type;
		spin_unlock_irqrestore(&priv->lock, flags);

		if (copy_to_user((void __user *)arg, &stats, sizeof(stats)))
			return -EFAULT;
		return 0;
	}
	case SOF_ULTRASOUND_IOC_FLUSH:
		spin_lock_irqsave(&priv->lock, flags);
		kfifo_reset(&reader->fifo);
		spin_unlock_irqrestore(&priv->lock, flags);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations sof_ultrasound_fops = {
	.owner		= THIS_MODULE,
	.open		= sof_ultrasound_open,
	.release	= sof_ultrasound_release,
	.read		= sof_ultrasound_read,
	.poll		= sof_ultrasound_poll,
	.unlocked_ioctl	= sof_ultrasound_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

#ifdef CONFIG_PM_SLEEP
static int sof_ultrasound_pm_prepare(struct device *dev)
{
	struct sof_client_dev *cdev = dev_to_sof_client_dev(dev);
	struct sof_ultrasound_priv *priv = cdev->data;

	if (!priv)
		return 0;

	/*
	 * Preserve running hostless streams and ignore_suspend only for S0ix
	 * (retained D0/D0i3). For S3/hibernation (DSP D3), tear down the
	 * kernel-owned PCMs before ASoC/SOF suspend so they can be cleanly
	 * rebuilt upon resume.
	 */
	mutex_lock(&priv->ctrl_mutex);
	if (priv->sensing_active && !sof_client_is_s0ix_suspend(cdev)) {
		priv->resume_sensing = true;
		sof_ultrasound_stop_sensing_locked(priv);
	}
	mutex_unlock(&priv->ctrl_mutex);

	return 0;
}

static void sof_ultrasound_pm_complete(struct device *dev)
{
	struct sof_client_dev *cdev = dev_to_sof_client_dev(dev);
	struct sof_ultrasound_priv *priv = cdev->data;
	unsigned long flags;
	bool want_sensing;

	if (!priv)
		return;

	mutex_lock(&priv->ctrl_mutex);
	if (priv->resume_sensing) {
		priv->resume_sensing = false;
		spin_lock_irqsave(&priv->lock, flags);
		want_sensing = !priv->closing &&
			(priv->sysfs_enabled ||
			 (priv->auto_enable && priv->active_readers > 0));
		spin_unlock_irqrestore(&priv->lock, flags);

		if (want_sensing)
			sof_ultrasound_start_sensing_locked(priv, false);
	}
	mutex_unlock(&priv->ctrl_mutex);
}

static const struct dev_pm_ops sof_ultrasound_pm_ops = {
	.prepare = sof_ultrasound_pm_prepare,
	.complete = sof_ultrasound_pm_complete,
};
#endif

static int sof_ultrasound_probe(struct auxiliary_device *auxdev,
				const struct auxiliary_device_id *id)
{
	struct sof_client_dev *cdev = auxiliary_dev_to_sof_client_dev(auxdev);
	struct sof_ultrasound_priv *priv;
	struct input_dev *input;
	int ret;

	if (sof_client_get_ipc_type(cdev) != SOF_IPC_TYPE_4)
		return -ENODEV;

	priv = kzalloc_obj(*priv);
	if (!priv)
		return -ENOMEM;

	kref_init(&priv->refcount);
	priv->cdev = cdev;
	priv->dev = &auxdev->dev;
	spin_lock_init(&priv->lock);
	mutex_init(&priv->ctrl_mutex);
	init_waitqueue_head(&priv->waitq);
	INIT_LIST_HEAD(&priv->readers);
	priv->dummy_file.f_flags = O_RDWR | O_NONBLOCK;
	priv->dummy_file.f_op = &sof_ultrasound_dummy_pcm_fops;
	priv->auto_enable = true;

	snprintf(priv->dev_name, sizeof(priv->dev_name), "sof-ultrasound%u", auxdev->id);
	priv->miscdev.minor = MISC_DYNAMIC_MINOR;
	priv->miscdev.name = priv->dev_name;
	priv->miscdev.fops = &sof_ultrasound_fops;
	priv->miscdev.groups = sof_ultrasound_groups;
	priv->miscdev.parent = &auxdev->dev;

	input = input_allocate_device();
	if (input) {
		input->name = "SOF Ultrasound Gesture";
		input->phys = priv->dev_name;
		input->dev.parent = &auxdev->dev;
		input->id.bustype = BUS_HOST;
		input_set_capability(input, EV_MSC, MSC_GESTURE);
		input_set_capability(input, EV_SW, SW_FRONT_PROXIMITY);

		ret = input_register_device(input);
		if (ret) {
			dev_warn(&auxdev->dev, "input device registration failed: %d\n", ret);
			input_free_device(input);
		} else {
			priv->input = input;
		}
	}

	cdev->data = priv;

	ret = sof_client_register_ipc_rx_handler(cdev, SOF_IPC4_NOTIFY_MODULE_NOTIFICATION,
						 sof_ultrasound_rx_callback);
	if (ret) {
		dev_err(&auxdev->dev, "failed to register IPC4 rx handler: %d\n", ret);
		goto err_input;
	}

	ret = sof_client_register_card_disconnect_handler(cdev, sof_ultrasound_card_disconnect);
	if (ret) {
		dev_err(&auxdev->dev, "failed to register card disconnect handler: %d\n", ret);
		goto err_rx_handler;
	}

	/* Publish char device & sysfs only after all handlers are armed */
	ret = misc_register(&priv->miscdev);
	if (ret) {
		dev_err(&auxdev->dev, "failed to register /dev/%s: %d\n", priv->dev_name, ret);
		goto err_card_handler;
	}

	dev_info(&auxdev->dev,
		 "SOF ultrasound hostless sensing & event interface ready at /dev/%s\n",
		 priv->dev_name);
	return 0;

err_card_handler:
	sof_client_unregister_card_disconnect_handler(cdev);
err_rx_handler:
	sof_client_unregister_ipc_rx_handler(cdev, SOF_IPC4_NOTIFY_MODULE_NOTIFICATION);
err_input:
	cdev->data = NULL;
	if (priv->input)
		input_unregister_device(priv->input);
	kref_put(&priv->refcount, sof_ultrasound_priv_release);
	return ret;
}

static void sof_ultrasound_remove(struct auxiliary_device *auxdev)
{
	struct sof_client_dev *cdev = auxiliary_dev_to_sof_client_dev(auxdev);
	struct sof_ultrasound_priv *priv = cdev->data;
	unsigned long flags;

	sof_client_unregister_card_disconnect_handler(cdev);
	sof_client_unregister_ipc_rx_handler(cdev, SOF_IPC4_NOTIFY_MODULE_NOTIFICATION);

	spin_lock_irqsave(&priv->lock, flags);
	priv->closing = true;
	spin_unlock_irqrestore(&priv->lock, flags);
	wake_up_interruptible_all(&priv->waitq);

	mutex_lock(&priv->ctrl_mutex);
	priv->sysfs_enabled = false;
	priv->resume_sensing = false;
	sof_ultrasound_stop_sensing_locked(priv);
	mutex_unlock(&priv->ctrl_mutex);

	misc_deregister(&priv->miscdev);
	if (priv->input)
		input_unregister_device(priv->input);

	cdev->data = NULL;
	kref_put(&priv->refcount, sof_ultrasound_priv_release);
}

static const struct auxiliary_device_id sof_ultrasound_client_id_table[] = {
	{ .name = "snd_sof.ultrasound" },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, sof_ultrasound_client_id_table);

static struct auxiliary_driver sof_ultrasound_client_drv = {
	.name = "sof-ultrasound",
	.probe = sof_ultrasound_probe,
	.remove = sof_ultrasound_remove,
	.id_table = sof_ultrasound_client_id_table,
	.driver = {
		.pm = pm_sleep_ptr(&sof_ultrasound_pm_ops),
	},
};

module_auxiliary_driver(sof_ultrasound_client_drv);

MODULE_DESCRIPTION("SOF IPC4 Hostless Ultrasonic Gesture & Presence Client Driver");
MODULE_AUTHOR("Intel Corporation");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("SND_SOC_SOF_CLIENT");
