#include "vtemp_internal.h"

#include <linux/capability.h>
#include <linux/ctype.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/printk.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

struct vtemp_dev vtemp_dev;

const char *vtemp_alert_to_str(u32 alert)
{
	switch (alert) {
	case VTEMP_ALERT_NONE:
		return "OK";
	case VTEMP_ALERT_LOW:
		return "ALERT_LOW";
	case VTEMP_ALERT_HIGH:
		return "ALERT_HIGH";
	default:
		return "UNKNOWN";
	}
}

const char *vtemp_source_to_str(u32 source)
{
	switch (source) {
	case VTEMP_SRC_TIMER:
		return "TIMER";
	case VTEMP_SRC_MANUAL:
		return "MANUAL";
	default:
		return "UNKNOWN";
	}
}

int vtemp_format_mc(s32 temp_mc, char *buf, size_t size)
{
	bool neg = temp_mc < 0;
	u32 abs_mc;

	if (!buf || size == 0)
		return -EINVAL;

	abs_mc = neg ? (u32)(-(s64)temp_mc) : (u32)temp_mc;
	return scnprintf(buf, size, "%s%u.%03u C",
			 neg ? "-" : "",
			 abs_mc / 1000U,
			 abs_mc % 1000U);
}

int vtemp_format_sample(const struct vtemp_sample *s, char *buf, size_t size)
{
	char temp_str[24];
	char min_str[24];
	char max_str[24];
	u32 ts_ms = 0;
	u64 ts_s;

	if (!s || !buf || size == 0)
		return -EINVAL;

	ts_s = div_u64_rem(s->timestamp_ms, 1000U, &ts_ms);
	vtemp_format_mc(s->temp_mc, temp_str, sizeof(temp_str));
	vtemp_format_mc(s->min_limit_mc, min_str, sizeof(min_str));
	vtemp_format_mc(s->max_limit_mc, max_str, sizeof(max_str));

	return scnprintf(buf, size,
			 "[#%llu t=%llu.%03us] temp=%s | limits=[%s, %s] | %s | src=%s\n",
			 (unsigned long long)s->seq,
			 (unsigned long long)ts_s,
			 ts_ms,
			 temp_str,
			 min_str,
			 max_str,
			 vtemp_alert_to_str(s->alert),
			 vtemp_source_to_str(s->source));
}

int vtemp_parse_temp_str(const char *str, s32 *out_mc)
{
	const char *p;
	bool neg = false;
	s64 int_part = 0;
	s64 frac_part = 0;
	int int_digits = 0;
	int frac_digits = 0;
	s64 total_mc;

	if (!str || !out_mc)
		return -EINVAL;

	p = str;
	while (*p == ' ' || *p == '\t')
		p++;

	if (*p == '\0')
		return -EINVAL;

	if (*p == '-') {
		neg = true;
		p++;
	} else if (*p == '+') {
		p++;
	}

	while (isdigit((unsigned char)*p)) {
		if (int_digits >= 3)
			return -ERANGE;
		int_part = int_part * 10 + (*p - '0');
		int_digits++;
		p++;
	}

	if (int_digits == 0)
		return -EINVAL;

	if (*p == '.') {
		p++;
		if (!isdigit((unsigned char)*p))
			return -EINVAL;
		while (isdigit((unsigned char)*p)) {
			if (frac_digits >= 3)
				return -EINVAL;
			frac_part = frac_part * 10 + (*p - '0');
			frac_digits++;
			p++;
		}
		while (frac_digits < 3) {
			frac_part *= 10;
			frac_digits++;
		}
	}

	while (*p == ' ' || *p == '\t')
		p++;

	if (*p != '\0')
		return -EINVAL;

	total_mc = int_part * 1000 + frac_part;
	if (neg)
		total_mc = -total_mc;

	if (total_mc < VTEMP_ABS_MIN_MC || total_mc > VTEMP_ABS_MAX_MC)
		return -ERANGE;

	*out_mc = (s32)total_mc;
	return 0;
}

static u32 vtemp_classify_alert(s32 temp_mc, const struct vtemp_config *cfg)
{
	if (temp_mc < cfg->min_limit_mc)
		return VTEMP_ALERT_LOW;
	if (temp_mc > cfg->max_limit_mc)
		return VTEMP_ALERT_HIGH;
	return VTEMP_ALERT_NONE;
}

static void vtemp_emit_alert_log(const struct vtemp_sample *ev)
{
	char temp_str[24];
	char min_str[24];
	char max_str[24];

	if (!ev || ev->alert == VTEMP_ALERT_NONE)
		return;

	vtemp_format_mc(ev->temp_mc, temp_str, sizeof(temp_str));
	vtemp_format_mc(ev->min_limit_mc, min_str, sizeof(min_str));
	vtemp_format_mc(ev->max_limit_mc, max_str, sizeof(max_str));

	pr_warn("ALERTA %s: temp=%s (limites=[%s, %s], seq=#%llu)\n",
		vtemp_alert_to_str(ev->alert),
		temp_str,
		min_str,
		max_str,
		(unsigned long long)ev->seq);
}

/* Deve ser chamada com vtemp_dev.state_lock adquirido */
static void vtemp_record_sample_locked(s32 temp_mc, u32 source,
				       struct vtemp_sample *out_sample)
{
	struct vtemp_sample ev;
	u64 seq_idx = vtemp_dev.next_seq;
	u32 slot = 0;

	memset(&ev, 0, sizeof(ev));
	ev.seq = seq_idx + 1ULL;
	ev.timestamp_ms = (u64)jiffies_to_msecs(jiffies - vtemp_dev.init_jiffies);
	ev.temp_mc = temp_mc;
	ev.min_limit_mc = vtemp_dev.config.min_limit_mc;
	ev.max_limit_mc = vtemp_dev.config.max_limit_mc;
	ev.alert = vtemp_classify_alert(temp_mc, &vtemp_dev.config);
	ev.source = source;
	ev.reserved = 0U;

	div_u64_rem(seq_idx, VTEMP_HISTORY_SIZE, &slot);
	vtemp_dev.history[slot] = ev;
	vtemp_dev.next_seq = seq_idx + 1ULL;
	vtemp_dev.current_temp_mc = temp_mc;
	vtemp_dev.current_sample = ev;

	vtemp_dev.stats.total_samples++;
	if (source == VTEMP_SRC_TIMER)
		vtemp_dev.stats.timer_samples++;
	else
		vtemp_dev.stats.manual_samples++;

	if (ev.alert == VTEMP_ALERT_LOW) {
		vtemp_dev.stats.alerts_total++;
		vtemp_dev.stats.alerts_low++;
	} else if (ev.alert == VTEMP_ALERT_HIGH) {
		vtemp_dev.stats.alerts_total++;
		vtemp_dev.stats.alerts_high++;
	}

	vtemp_dev.stats.sum_temp_mc += (s64)temp_mc;
	if (!vtemp_dev.stats.has_minmax) {
		vtemp_dev.stats.min_observed_mc = temp_mc;
		vtemp_dev.stats.max_observed_mc = temp_mc;
		vtemp_dev.stats.has_minmax = true;
	} else {
		if (temp_mc < vtemp_dev.stats.min_observed_mc)
			vtemp_dev.stats.min_observed_mc = temp_mc;
		if (temp_mc > vtemp_dev.stats.max_observed_mc)
			vtemp_dev.stats.max_observed_mc = temp_mc;
	}

	atomic64_set(&vtemp_dev.published_seq, (s64)vtemp_dev.next_seq);
	wake_up_interruptible(&vtemp_dev.sample_wq);

	if (out_sample)
		*out_sample = ev;
}

static void vtemp_sample_timer_cb(struct timer_list *t)
{
	struct vtemp_dev *dev = vtemp_from_timer(dev, t, sample_timer);
	struct vtemp_sample ev;
	u32 rnd = get_random_u32();
	u32 step;
	s32 delta = 0;
	s32 drift;
	s32 next_temp;

	memset(&ev, 0, sizeof(ev));

	/* Contexto softirq: nunca dormir aqui */
	spin_lock(&dev->state_lock);
	if (dev->shutting_down || !dev->running) {
		spin_unlock(&dev->state_lock);
		return;
	}

	step = dev->config.step_mc;
	if (step > 0U)
		delta = (s32)(rnd % (2U * step + 1U)) - (s32)step;

	drift = (VTEMP_AMBIENT_MC - dev->current_temp_mc) / 16;
	next_temp = dev->current_temp_mc + delta + drift;
	if (next_temp < VTEMP_ABS_MIN_MC)
		next_temp = VTEMP_ABS_MIN_MC;
	else if (next_temp > VTEMP_ABS_MAX_MC)
		next_temp = VTEMP_ABS_MAX_MC;

	vtemp_record_sample_locked(next_temp, VTEMP_SRC_TIMER, &ev);
	mod_timer(&dev->sample_timer,
		  jiffies + msecs_to_jiffies(dev->config.interval_ms));
	spin_unlock(&dev->state_lock);

	vtemp_emit_alert_log(&ev);
}

int vtemp_core_inject_temp(s32 temp_mc, struct vtemp_sample *out_sample)
{
	struct vtemp_sample ev;

	if (temp_mc < VTEMP_ABS_MIN_MC || temp_mc > VTEMP_ABS_MAX_MC)
		return -ERANGE;

	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.write_ops++;
	vtemp_record_sample_locked(temp_mc, VTEMP_SRC_MANUAL, &ev);
	spin_unlock_bh(&vtemp_dev.state_lock);

	vtemp_emit_alert_log(&ev);

	if (out_sample)
		*out_sample = ev;

	return 0;
}

void vtemp_core_get_current(struct vtemp_reading *out_reading)
{
	if (!out_reading)
		return;

	spin_lock_bh(&vtemp_dev.state_lock);
	out_reading->sample = vtemp_dev.current_sample;
	out_reading->interval_ms = vtemp_dev.config.interval_ms;
	out_reading->history_count = (vtemp_dev.next_seq > VTEMP_HISTORY_SIZE)
					     ? VTEMP_HISTORY_SIZE
					     : (u32)vtemp_dev.next_seq;
	spin_unlock_bh(&vtemp_dev.state_lock);
}

int vtemp_core_read_next_sample(u64 *cursor, bool alerts_only,
				struct vtemp_sample *out_sample)
{
	u64 oldest = 0;
	int found = 0;

	if (!cursor || !out_sample)
		return -EINVAL;

	spin_lock_bh(&vtemp_dev.state_lock);
	if (vtemp_dev.next_seq > VTEMP_HISTORY_SIZE)
		oldest = vtemp_dev.next_seq - VTEMP_HISTORY_SIZE;

	if (*cursor < oldest)
		*cursor = oldest;

	while (*cursor < vtemp_dev.next_seq) {
		u32 slot = 0;
		struct vtemp_sample s;

		div_u64_rem(*cursor, VTEMP_HISTORY_SIZE, &slot);
		s = vtemp_dev.history[slot];
		(*cursor)++;

		if (!alerts_only || s.alert != VTEMP_ALERT_NONE) {
			*out_sample = s;
			found = 1;
			break;
		}
	}
	spin_unlock_bh(&vtemp_dev.state_lock);

	return found;
}

void vtemp_core_note_open(void)
{
	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.open_count++;
	vtemp_dev.stats.active_opens++;
	spin_unlock_bh(&vtemp_dev.state_lock);
}

void vtemp_core_note_release(void)
{
	spin_lock_bh(&vtemp_dev.state_lock);
	if (vtemp_dev.stats.active_opens > 0)
		vtemp_dev.stats.active_opens--;
	spin_unlock_bh(&vtemp_dev.state_lock);
}

void vtemp_core_note_read(void)
{
	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.read_ops++;
	spin_unlock_bh(&vtemp_dev.state_lock);
}

static long vtemp_ioctl_set_interval(unsigned long arg)
{
	__u32 interval_ms;

	if (copy_from_user(&interval_ms, (void __user *)arg, sizeof(interval_ms)))
		return -EFAULT;

	if (interval_ms < VTEMP_MIN_INTERVAL_MS || interval_ms > VTEMP_MAX_INTERVAL_MS)
		return -EINVAL;

	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	vtemp_dev.config.interval_ms = interval_ms;
	if (vtemp_dev.running && !vtemp_dev.shutting_down) {
		mod_timer(&vtemp_dev.sample_timer,
			  jiffies + msecs_to_jiffies(interval_ms));
	}
	spin_unlock_bh(&vtemp_dev.state_lock);

	return 0;
}

static long vtemp_ioctl_set_limits(unsigned long arg)
{
	struct vtemp_limits lim;

	if (copy_from_user(&lim, (void __user *)arg, sizeof(lim)))
		return -EFAULT;

	if (lim.min_mc < VTEMP_ABS_MIN_MC || lim.max_mc > VTEMP_ABS_MAX_MC ||
	    lim.min_mc >= lim.max_mc)
		return -EINVAL;

	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	vtemp_dev.config.min_limit_mc = lim.min_mc;
	vtemp_dev.config.max_limit_mc = lim.max_mc;
	spin_unlock_bh(&vtemp_dev.state_lock);

	return 0;
}

static long vtemp_ioctl_get_current(unsigned long arg)
{
	struct vtemp_reading rd;

	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	rd.sample = vtemp_dev.current_sample;
	rd.interval_ms = vtemp_dev.config.interval_ms;
	rd.history_count = (vtemp_dev.next_seq > VTEMP_HISTORY_SIZE)
				   ? VTEMP_HISTORY_SIZE
				   : (u32)vtemp_dev.next_seq;
	spin_unlock_bh(&vtemp_dev.state_lock);

	if (copy_to_user((void __user *)arg, &rd, sizeof(rd)))
		return -EFAULT;

	return 0;
}

static long vtemp_ioctl_get_history(unsigned long arg)
{
	struct vtemp_history_req *req;
	u32 wanted;
	u64 total;
	u64 avail;
	u64 start;
	u32 i;
	int ret = 0;

	/* Aloca no heap para nao estourar a pilha do kernel (>2.5 KB) */
	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	if (copy_from_user(&req->max_entries, (void __user *)arg,
			   sizeof(req->max_entries))) {
		kfree(req);
		return -EFAULT;
	}

	wanted = req->max_entries;
	if (wanted == 0U || wanted > VTEMP_HISTORY_SIZE)
		wanted = VTEMP_HISTORY_SIZE;

	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	total = vtemp_dev.next_seq;
	avail = (total > VTEMP_HISTORY_SIZE) ? VTEMP_HISTORY_SIZE : total;
	if ((u64)wanted < avail)
		avail = (u64)wanted;

	start = total - avail;
	req->count = (u32)avail;
	for (i = 0; i < req->count; i++) {
		u32 slot = 0;

		div_u64_rem(start + (u64)i, VTEMP_HISTORY_SIZE, &slot);
		req->entries[i] = vtemp_dev.history[slot];
	}
	spin_unlock_bh(&vtemp_dev.state_lock);

	if (copy_to_user((void __user *)arg, req, sizeof(*req)))
		ret = -EFAULT;

	kfree(req);
	return ret;
}

static long vtemp_ioctl_set_stream(struct file *filp, unsigned long arg)
{
	struct vtemp_file_ctx *ctx = filp->private_data;
	__u32 mode;

	if (copy_from_user(&mode, (void __user *)arg, sizeof(mode)))
		return -EFAULT;

	if (mode > VTEMP_STREAM_ALERTS)
		return -EINVAL;

	mutex_lock(&ctx->lock);
	ctx->stream_mode = mode;
	ctx->snapshot_done = false;
	ctx->monitor_cursor = (u64)atomic64_read(&vtemp_dev.published_seq);
	mutex_unlock(&ctx->lock);

	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	spin_unlock_bh(&vtemp_dev.state_lock);

	return 0;
}

static long vtemp_ioctl_reset_stats(void)
{
	u64 active_opens;

	spin_lock_bh(&vtemp_dev.state_lock);
	active_opens = vtemp_dev.stats.active_opens;
	memset(&vtemp_dev.stats, 0, sizeof(vtemp_dev.stats));
	vtemp_dev.stats.active_opens = active_opens;
	spin_unlock_bh(&vtemp_dev.state_lock);

	return 0;
}

long vtemp_core_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	if (!filp || !filp->private_data)
		return -EINVAL;

	switch (cmd) {
	case VTEMP_IOC_SET_INTERVAL:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return vtemp_ioctl_set_interval(arg);
	case VTEMP_IOC_SET_LIMITS:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return vtemp_ioctl_set_limits(arg);
	case VTEMP_IOC_GET_CURRENT:
		return vtemp_ioctl_get_current(arg);
	case VTEMP_IOC_GET_HISTORY:
		return vtemp_ioctl_get_history(arg);
	case VTEMP_IOC_SET_STREAM:
		return vtemp_ioctl_set_stream(filp, arg);
	case VTEMP_IOC_RESET_STATS:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return vtemp_ioctl_reset_stats();
	default:
		return -ENOTTY;
	}
}

int vtemp_core_init(void)
{
	memset(&vtemp_dev, 0, sizeof(vtemp_dev));

	spin_lock_init(&vtemp_dev.state_lock);
	init_waitqueue_head(&vtemp_dev.sample_wq);
	atomic64_set(&vtemp_dev.published_seq, 0);
	vtemp_dev.init_jiffies = jiffies;

	vtemp_dev.config.interval_ms = VTEMP_DEF_INTERVAL_MS;
	vtemp_dev.config.min_limit_mc = VTEMP_DEF_MIN_LIMIT_MC;
	vtemp_dev.config.max_limit_mc = VTEMP_DEF_MAX_LIMIT_MC;
	vtemp_dev.config.step_mc = VTEMP_DEF_STEP_MC;

	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_record_sample_locked(VTEMP_DEF_INIT_TEMP_MC, VTEMP_SRC_TIMER, NULL);
	spin_unlock_bh(&vtemp_dev.state_lock);

	timer_setup(&vtemp_dev.sample_timer, vtemp_sample_timer_cb, 0);
	vtemp_dev.running = true;
	vtemp_dev.shutting_down = false;
	mod_timer(&vtemp_dev.sample_timer,
		  jiffies + msecs_to_jiffies(vtemp_dev.config.interval_ms));

	return 0;
}

void vtemp_core_exit(void)
{
	spin_lock_bh(&vtemp_dev.state_lock);
	vtemp_dev.shutting_down = true;
	vtemp_dev.running = false;
	spin_unlock_bh(&vtemp_dev.state_lock);

	/* Sempre cancelar o timer fora de state_lock */
	vtemp_timer_delete_sync(&vtemp_dev.sample_timer);
}
