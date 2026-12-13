#ifndef VTEMP_INTERNAL_H
#define VTEMP_INTERNAL_H

#ifndef pr_fmt
#define pr_fmt(fmt) "vtemp: " fmt
#endif

#include <linux/atomic.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/version.h>
#include <linux/wait.h>

#include "vtemp_uapi.h"

struct file;

/* Wrappers de compatibilidade entre versoes do kernel Linux (5.15 - 6.18+) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define vtemp_class_create(name) class_create(name)
#else
#define vtemp_class_create(name) class_create(THIS_MODULE, name)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
#define vtemp_timer_delete_sync(t) timer_delete_sync(t)
#else
#define vtemp_timer_delete_sync(t) del_timer_sync(t)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define vtemp_from_timer(var, cb_timer, field) timer_container_of(var, cb_timer, field)
#else
#define vtemp_from_timer(var, cb_timer, field) from_timer(var, cb_timer, field)
#endif

#define VTEMP_DEVICE_NAME       "vtemp"
#define VTEMP_CLASS_NAME        "vtemp"
#define VTEMP_PROC_DIR_NAME     "vtemp"
#define VTEMP_LINE_BUF_SIZE     256

/* Configuracao padrao do sensor virtual */
#define VTEMP_DEF_INTERVAL_MS   1000U
#define VTEMP_DEF_MIN_LIMIT_MC  18000
#define VTEMP_DEF_MAX_LIMIT_MC  30000
#define VTEMP_DEF_STEP_MC       1500U
#define VTEMP_DEF_INIT_TEMP_MC  24000
#define VTEMP_AMBIENT_MC        24000

/* Limite de variacao maxima por tick do timer */
#define VTEMP_MIN_STEP_MC       0U
#define VTEMP_MAX_STEP_MC       10000U

struct vtemp_config {
	u32 interval_ms;
	s32 min_limit_mc;
	s32 max_limit_mc;
	u32 step_mc;
};

struct vtemp_stats {
	u64  total_samples;
	u64  timer_samples;
	u64  manual_samples;
	u64  alerts_total;
	u64  alerts_low;
	u64  alerts_high;
	u64  open_count;
	u64  active_opens;
	u64  read_ops;
	u64  write_ops;
	u64  ioctl_ops;
	s64  sum_temp_mc;
	s32  min_observed_mc;
	s32  max_observed_mc;
	bool has_minmax;
};

struct vtemp_dev {
	spinlock_t          state_lock;
	struct timer_list   sample_timer;
	bool                running;
	bool                shutting_down;
	struct vtemp_config config;
	struct vtemp_stats  stats;
	s32                 current_temp_mc;
	struct vtemp_sample current_sample;
	struct vtemp_sample history[VTEMP_HISTORY_SIZE];
	u64                 next_seq;
	atomic64_t          published_seq;
	wait_queue_head_t   sample_wq;
	unsigned long       init_jiffies;
};

struct vtemp_file_ctx {
	struct mutex lock;
	u32          stream_mode;
	bool         snapshot_done;
	u64          monitor_cursor;
};

extern struct vtemp_dev vtemp_dev;

/* Core (kernel/vtemp_core.c) */
int vtemp_core_init(void);
void vtemp_core_exit(void);
int vtemp_core_inject_temp(s32 temp_mc, struct vtemp_sample *out_sample);
void vtemp_core_get_current(struct vtemp_reading *out_reading);
int vtemp_core_read_next_sample(u64 *cursor, bool alerts_only,
				struct vtemp_sample *out_sample);
long vtemp_core_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
int vtemp_parse_temp_str(const char *str, s32 *out_mc);
int vtemp_format_mc(s32 temp_mc, char *buf, size_t size);
int vtemp_format_sample(const struct vtemp_sample *s, char *buf, size_t size);
const char *vtemp_alert_to_str(u32 alert);
const char *vtemp_source_to_str(u32 source);
void vtemp_core_note_open(void);
void vtemp_core_note_release(void);
void vtemp_core_note_read(void);

/* Procfs (kernel/vtemp_proc.c) */
int vtemp_proc_init(void);
void vtemp_proc_exit(void);

#endif /* VTEMP_INTERNAL_H */
