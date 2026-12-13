#ifndef VTEMP_UAPI_H
#define VTEMP_UAPI_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <linux/types.h>
#include <sys/ioctl.h>
#endif

#define VTEMP_IOC_MAGIC        'T'
#define VTEMP_HISTORY_SIZE     64U
#define VTEMP_ABS_MIN_MC       (-50000)
#define VTEMP_ABS_MAX_MC       150000
#define VTEMP_MIN_INTERVAL_MS  100U
#define VTEMP_MAX_INTERVAL_MS  60000U

enum vtemp_alert_state {
	VTEMP_ALERT_NONE = 0,
	VTEMP_ALERT_LOW  = 1,
	VTEMP_ALERT_HIGH = 2,
};

enum vtemp_sample_source {
	VTEMP_SRC_TIMER  = 0,
	VTEMP_SRC_MANUAL = 1,
};

enum vtemp_stream_mode {
	VTEMP_STREAM_SNAPSHOT = 0,
	VTEMP_STREAM_ALL      = 1,
	VTEMP_STREAM_ALERTS   = 2,
};

struct vtemp_limits {
	__s32 min_mc;
	__s32 max_mc;
};

struct vtemp_sample {
	__u64 seq;
	__u64 timestamp_ms;
	__s32 temp_mc;
	__s32 min_limit_mc;
	__s32 max_limit_mc;
	__u32 alert;
	__u32 source;
	__u32 reserved;
};

struct vtemp_reading {
	struct vtemp_sample sample;
	__u32 interval_ms;
	__u32 history_count;
};

struct vtemp_history_req {
	__u32 max_entries;
	__u32 count;
	struct vtemp_sample entries[VTEMP_HISTORY_SIZE];
};

#define VTEMP_IOC_SET_INTERVAL _IOW(VTEMP_IOC_MAGIC,  1, __u32)
#define VTEMP_IOC_SET_LIMITS   _IOW(VTEMP_IOC_MAGIC,  2, struct vtemp_limits)
#define VTEMP_IOC_GET_CURRENT  _IOR(VTEMP_IOC_MAGIC,  3, struct vtemp_reading)
#define VTEMP_IOC_GET_HISTORY  _IOWR(VTEMP_IOC_MAGIC, 4, struct vtemp_history_req)
#define VTEMP_IOC_SET_STREAM   _IOW(VTEMP_IOC_MAGIC,  5, __u32)
#define VTEMP_IOC_RESET_STATS  _IO(VTEMP_IOC_MAGIC,   6)

#endif /* VTEMP_UAPI_H */
