/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR BSD-3-Clause) */
/*
 * Sound Open Firmware (SOF) Ultrasonic Gesture & Presence Detection UAPI
 *
 * Copyright(c) 2026 Intel Corporation.
 */

#ifndef __INCLUDE_UAPI_SOUND_SOF_ULTRASOUND_H__
#define __INCLUDE_UAPI_SOUND_SOF_ULTRASOUND_H__

#include <linux/ioctl.h>
#include <linux/types.h>

#define SOF_ULTRASOUND_UAPI_VERSION		1

/* Lower 16 bits of IPC4 module notification event_id */
#define SOF_US_EVENT_SUBTYPE_GESTURE		1
#define SOF_US_EVENT_SUBTYPE_PRESENCE		2

/**
 * enum sof_ultrasound_event_type - Ultrasonic gesture / presence event codes
 */
enum sof_ultrasound_event_type {
	SOF_US_EVT_NONE			= 0,
	SOF_US_EVT_PUSH			= 1,
	SOF_US_EVT_PULL			= 2,
	SOF_US_EVT_TAP			= 3,
	SOF_US_EVT_SWIPE_LEFT		= 4,
	SOF_US_EVT_SWIPE_RIGHT		= 5,
	SOF_US_EVT_PRESENCE_DETECTED	= 6,
	SOF_US_EVT_PRESENCE_LOST	= 7,
};

/**
 * struct sof_ultrasound_dsp_event - Wire format sent by SOF DSP inside
 * struct sof_ipc4_notify_module_data.event_data[]
 */
struct sof_ultrasound_dsp_event {
	__u32 version;
	__u32 event_type;
	__s32 doppler_mhz;
	__s32 velocity_mm_s;
	__u32 confidence;
	__u32 snr_db_q8;
	__u32 carrier_hz;
	__u32 seq;
	__u64 dsp_timestamp_us;
} __attribute__((packed, aligned(4)));

/**
 * struct sof_ultrasound_uapi_event - Event record returned by read() on
 * /dev/sof-ultrasound<N>
 */
struct sof_ultrasound_uapi_event {
	__u32 abi_version;		/* SOF_ULTRASOUND_UAPI_VERSION */
	__u32 event_type;		/* enum sof_ultrasound_event_type */
	__u16 module_id;		/* IPC4 originator module ID */
	__u16 instance_id;		/* IPC4 originator instance ID */
	__u32 subtype;			/* SOF_US_EVENT_SUBTYPE_* */
	__s32 doppler_mhz;		/* signed peak Doppler shift in millihertz */
	__s32 velocity_mm_s;		/* estimated radial velocity in mm/s */
	__u32 confidence;		/* 0..1000 (0.0% .. 100.0%) */
	__u32 snr_db_q8;		/* peak SNR above noise floor in Q24.8 dB */
	__u32 carrier_hz;		/* ultrasonic carrier frequency in Hz */
	__u32 seq;			/* DSP monotonic event sequence number */
	__u64 dsp_timestamp_us;		/* DSP stream timestamp in microseconds */
	__u64 host_ktime_ns;		/* Linux CLOCK_MONOTONIC timestamp in ns */
};

/**
 * struct sof_ultrasound_stats - Diagnostic counters queried via ioctl
 */
struct sof_ultrasound_stats {
	__u64 total_events;
	__u64 dropped_events;
	__u32 active_readers;
	__u32 last_event_type;
};

#define SOF_ULTRASOUND_IOC_MAGIC	'U'
#define SOF_ULTRASOUND_IOC_GET_STATS \
	_IOR(SOF_ULTRASOUND_IOC_MAGIC, 1, struct sof_ultrasound_stats)
#define SOF_ULTRASOUND_IOC_FLUSH	_IO(SOF_ULTRASOUND_IOC_MAGIC, 2)

#endif /* __INCLUDE_UAPI_SOUND_SOF_ULTRASOUND_H__ */
