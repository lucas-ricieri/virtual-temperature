#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "vtemp_uapi.h"

#define DEV_PATH    "/dev/vtemp"
#define PROC_STATUS "/proc/vtemp/status"
#define PROC_STATS  "/proc/vtemp/stats"
#define PROC_CONFIG "/proc/vtemp/config"

static void sleep_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000L;
	ts.tv_nsec = (ms % 1000L) * 1000000L;
	nanosleep(&ts, NULL);
}

static int proc_read_u64(const char *path, const char *key, unsigned long long *out_val)
{
	FILE *fp = fopen(path, "r");
	char line[256];
	size_t klen = strlen(key);

	if (!fp)
		return -1;

	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, key, klen) == 0) {
			const char *p = line + klen;

			while (*p == ' ' || *p == '\t' || *p == ':')
				p++;
			if (sscanf(p, "%llu", out_val) == 1) {
				fclose(fp);
				return 0;
			}
		}
	}

	fclose(fp);
	return -1;
}

static int proc_write_kv(const char *str)
{
	int fd = open(PROC_CONFIG, O_WRONLY);
	ssize_t len = (ssize_t)strlen(str);
	ssize_t wr;

	if (fd < 0)
		return -1;

	wr = write(fd, str, (size_t)len);
	close(fd);
	return (wr == len) ? 0 : -1;
}

static int set_interval_ioctl(int fd, __u32 ms)
{
	return ioctl(fd, VTEMP_IOC_SET_INTERVAL, &ms);
}

static int set_limits_ioctl(int fd, __s32 min_mc, __s32 max_mc)
{
	struct vtemp_limits lim = { .min_mc = min_mc, .max_mc = max_mc };

	return ioctl(fd, VTEMP_IOC_SET_LIMITS, &lim);
}

static void restore_defaults(void)
{
	int fd = open(DEV_PATH, O_RDONLY);

	if (fd >= 0) {
		(void)set_interval_ioctl(fd, 1000U);
		(void)set_limits_ioctl(fd, 18000, 30000);
		close(fd);
	}
	(void)proc_write_kv("step_mc=1500\n");
}

/* ==================== Cenario 1: writers ==================== */

struct writer_arg {
	pthread_barrier_t *barrier;
	int                tid;
	unsigned int       errors;
};

static void *writers_worker(void *ptr)
{
	struct writer_arg *arg = ptr;
	static const char *const temps[3] = { "40.0\n", "5.0\n", "24.0\n" };
	int fd;

	fd = open(DEV_PATH, O_WRONLY);
	if (fd < 0) {
		arg->errors++;
		pthread_barrier_wait(arg->barrier);
		return NULL;
	}

	pthread_barrier_wait(arg->barrier);

	for (int i = 0; i < 50; i++) {
		const char *s = temps[i % 3];
		size_t len = strlen(s);

		if (write(fd, s, len) != (ssize_t)len)
			arg->errors++;
	}

	close(fd);
	return NULL;
}

static int run_writers(void)
{
	enum { NTHREADS = 8, PER_THREAD = 50 };
	pthread_t threads[NTHREADS];
	struct writer_arg args[NTHREADS];
	pthread_barrier_t barrier;
	unsigned long long manual_samples = 0;
	unsigned long long write_ops = 0;
	unsigned long long alerts_high = 0;
	unsigned long long alerts_low = 0;
	unsigned long long total_samples = 0;
	unsigned long long timer_samples = 0;
	unsigned int total_errors = 0;
	int ctrl_fd;

	printf("\n[Cenario 1: writers] 8 threads x 50 escritas concorrentes (400 amostras)...\n");

	ctrl_fd = open(DEV_PATH, O_RDONLY);
	if (ctrl_fd < 0) {
		perror("open /dev/vtemp");
		return 1;
	}

	if (set_limits_ioctl(ctrl_fd, 18000, 30000) < 0 ||
	    set_interval_ioctl(ctrl_fd, 100U) < 0 ||
	    ioctl(ctrl_fd, VTEMP_IOC_RESET_STATS) < 0) {
		perror("configurando writers");
		close(ctrl_fd);
		return 1;
	}
	close(ctrl_fd);

	pthread_barrier_init(&barrier, NULL, NTHREADS);
	for (int i = 0; i < NTHREADS; i++) {
		args[i].barrier = &barrier;
		args[i].tid = i;
		args[i].errors = 0;
		pthread_create(&threads[i], NULL, writers_worker, &args[i]);
	}

	for (int i = 0; i < NTHREADS; i++) {
		pthread_join(threads[i], NULL);
		total_errors += args[i].errors;
	}
	pthread_barrier_destroy(&barrier);

	if (proc_read_u64(PROC_STATS, "manual_samples:", &manual_samples) != 0 ||
	    proc_read_u64(PROC_STATS, "write_ops:", &write_ops) != 0 ||
	    proc_read_u64(PROC_STATS, "alerts_high:", &alerts_high) != 0 ||
	    proc_read_u64(PROC_STATS, "alerts_low:", &alerts_low) != 0 ||
	    proc_read_u64(PROC_STATS, "total_samples:", &total_samples) != 0 ||
	    proc_read_u64(PROC_STATS, "timer_samples:", &timer_samples) != 0) {
		fprintf(stderr, "FALHA: nao foi possivel ler %s\n", PROC_STATS);
		return 1;
	}

	printf("  errors=%u manual_samples=%llu write_ops=%llu alerts_high=%llu alerts_low=%llu\n",
	       total_errors, manual_samples, write_ops, alerts_high, alerts_low);
	printf("  total_samples=%llu (timer=%llu + manual=%llu)\n",
	       total_samples, timer_samples, manual_samples);

	if (total_errors != 0 ||
	    manual_samples != (unsigned long long)(NTHREADS * PER_THREAD) ||
	    write_ops != (unsigned long long)(NTHREADS * PER_THREAD) ||
	    alerts_high < 136ULL ||
	    alerts_low < 132ULL ||
	    total_samples != timer_samples + manual_samples) {
		fprintf(stderr, "FALHA [writers]: inconsistencia nos contadores!\n");
		return 1;
	}

	printf("PASSOU [writers]\n");
	return 0;
}

/* ==================== Cenario 2: mixed ==================== */

struct mixed_ctx {
	atomic_bool stop;
	atomic_uint errors;
	atomic_uint reads_ok;
	atomic_uint writes_ok;
	atomic_uint reconfigs_ok;
};

static int drain_proc_file(const char *path)
{
	int fd = open(path, O_RDONLY);
	char buf[1024];
	ssize_t n;

	if (fd < 0)
		return -1;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
	}
	close(fd);
	return (n < 0) ? -1 : 0;
}

static void *mixed_reader(void *ptr)
{
	struct mixed_ctx *ctx = ptr;

	while (!atomic_load(&ctx->stop)) {
		int fd = open(DEV_PATH, O_RDONLY);
		char buf[256];
		struct vtemp_reading rd;
		struct vtemp_history_req req;

		if (fd < 0) {
			atomic_fetch_add(&ctx->errors, 1U);
			break;
		}

		if (read(fd, buf, sizeof(buf)) <= 0)
			atomic_fetch_add(&ctx->errors, 1U);

		memset(&rd, 0, sizeof(rd));
		if (ioctl(fd, VTEMP_IOC_GET_CURRENT, &rd) < 0) {
			atomic_fetch_add(&ctx->errors, 1U);
		} else if (rd.sample.min_limit_mc >= rd.sample.max_limit_mc) {
			atomic_fetch_add(&ctx->errors, 1U);
		}

		memset(&req, 0, sizeof(req));
		req.max_entries = VTEMP_HISTORY_SIZE;
		if (ioctl(fd, VTEMP_IOC_GET_HISTORY, &req) < 0) {
			atomic_fetch_add(&ctx->errors, 1U);
		} else {
			for (__u32 i = 1; i < req.count; i++) {
				if (req.entries[i].seq <= req.entries[i - 1].seq) {
					atomic_fetch_add(&ctx->errors, 1U);
					break;
				}
			}
		}

		close(fd);

		if (drain_proc_file(PROC_STATUS) != 0 ||
		    drain_proc_file(PROC_STATS) != 0)
			atomic_fetch_add(&ctx->errors, 1U);

		atomic_fetch_add(&ctx->reads_ok, 1U);
		sleep_ms(5);
	}
	return NULL;
}

static void *mixed_writer(void *ptr)
{
	struct mixed_ctx *ctx = ptr;
	int fd = open(DEV_PATH, O_WRONLY);
	int idx = 0;

	if (fd < 0) {
		atomic_fetch_add(&ctx->errors, 1U);
		return NULL;
	}

	while (!atomic_load(&ctx->stop)) {
		const char *val = (idx++ % 2 == 0) ? "22.5\n" : "26.5\n";

		if (write(fd, val, strlen(val)) != (ssize_t)strlen(val))
			atomic_fetch_add(&ctx->errors, 1U);
		else
			atomic_fetch_add(&ctx->writes_ok, 1U);
		sleep_ms(5);
	}

	close(fd);
	return NULL;
}

static void *mixed_reconfig(void *ptr)
{
	struct mixed_ctx *ctx = ptr;
	int fd = open(DEV_PATH, O_RDONLY);
	int step = 0;

	if (fd < 0) {
		atomic_fetch_add(&ctx->errors, 1U);
		return NULL;
	}

	while (!atomic_load(&ctx->stop)) {
		int toggle = step++ % 2;

		if (set_interval_ioctl(fd, toggle ? 100U : 250U) < 0 ||
		    set_limits_ioctl(fd, toggle ? 15000 : 20000,
				     toggle ? 35000 : 28000) < 0) {
			atomic_fetch_add(&ctx->errors, 1U);
		} else {
			atomic_fetch_add(&ctx->reconfigs_ok, 1U);
		}
		sleep_ms(10);
	}

	close(fd);
	return NULL;
}

static int run_mixed(void)
{
	struct mixed_ctx ctx;
	pthread_t readers[4];
	pthread_t writers[2];
	pthread_t reconfigs[2];

	printf("\n[Cenario 2: mixed] 4 leitoras + 2 escritoras + 2 reconfiguradoras por 2s...\n");

	atomic_init(&ctx.stop, false);
	atomic_init(&ctx.errors, 0U);
	atomic_init(&ctx.reads_ok, 0U);
	atomic_init(&ctx.writes_ok, 0U);
	atomic_init(&ctx.reconfigs_ok, 0U);

	for (int i = 0; i < 4; i++)
		pthread_create(&readers[i], NULL, mixed_reader, &ctx);
	for (int i = 0; i < 2; i++)
		pthread_create(&writers[i], NULL, mixed_writer, &ctx);
	for (int i = 0; i < 2; i++)
		pthread_create(&reconfigs[i], NULL, mixed_reconfig, &ctx);

	sleep_ms(2000);
	atomic_store(&ctx.stop, true);

	for (int i = 0; i < 4; i++)
		pthread_join(readers[i], NULL);
	for (int i = 0; i < 2; i++)
		pthread_join(writers[i], NULL);
	for (int i = 0; i < 2; i++)
		pthread_join(reconfigs[i], NULL);

	printf("  reads_ok=%u writes_ok=%u reconfigs_ok=%u errors=%u\n",
	       atomic_load(&ctx.reads_ok),
	       atomic_load(&ctx.writes_ok),
	       atomic_load(&ctx.reconfigs_ok),
	       atomic_load(&ctx.errors));

	if (atomic_load(&ctx.errors) != 0U ||
	    atomic_load(&ctx.reads_ok) == 0U ||
	    atomic_load(&ctx.writes_ok) == 0U ||
	    atomic_load(&ctx.reconfigs_ok) == 0U) {
		fprintf(stderr, "FALHA [mixed]: erro detectado durante operacao mista!\n");
		return 1;
	}

	printf("PASSOU [mixed]\n");
	return 0;
}

/* ==================== Cenario 3: monitors ==================== */

struct monitor_arg {
	pthread_barrier_t *barrier;
	__u32              mode;
	int                expected;
	int                received;
	unsigned int       errors;
};

static void *monitors_worker(void *ptr)
{
	struct monitor_arg *arg = ptr;
	int fd = open(DEV_PATH, O_RDONLY);
	char buf[256];

	if (fd < 0 || ioctl(fd, VTEMP_IOC_SET_STREAM, &arg->mode) < 0) {
		arg->errors++;
		if (fd >= 0)
			close(fd);
		pthread_barrier_wait(arg->barrier);
		return NULL;
	}

	pthread_barrier_wait(arg->barrier);

	for (int i = 0; i < arg->expected; i++) {
		ssize_t n = read(fd, buf, sizeof(buf) - 1);

		if (n <= 0) {
			arg->errors++;
			break;
		}
		buf[n] = '\0';
		if (arg->mode == VTEMP_STREAM_ALERTS &&
		    strstr(buf, "ALERT_HIGH") == NULL &&
		    strstr(buf, "ALERT_LOW") == NULL) {
			arg->errors++;
		}
		arg->received++;
	}

	close(fd);
	return NULL;
}

static int run_monitors(void)
{
	enum { NMON = 4 };
	pthread_t threads[NMON];
	struct monitor_arg args[NMON];
	pthread_barrier_t barrier;
	int ctrl_fd;
	int wr_fd;

	printf("\n[Cenario 3: monitors] 4 monitores (2 ALL + 2 ALERTS) com wait_queue...\n");

	ctrl_fd = open(DEV_PATH, O_RDONLY);
	if (ctrl_fd < 0) {
		perror("open /dev/vtemp");
		return 1;
	}
	/* Intervalo longo para isolar exatamente as 15 amostras injetadas */
	if (set_limits_ioctl(ctrl_fd, 18000, 30000) < 0 ||
	    set_interval_ioctl(ctrl_fd, 60000U) < 0) {
		perror("configurando monitors");
		close(ctrl_fd);
		return 1;
	}
	close(ctrl_fd);

	pthread_barrier_init(&barrier, NULL, NMON + 1);
	for (int i = 0; i < NMON; i++) {
		args[i].barrier = &barrier;
		args[i].mode = (i < 2) ? VTEMP_STREAM_ALL : VTEMP_STREAM_ALERTS;
		args[i].expected = (i < 2) ? 15 : 10;
		args[i].received = 0;
		args[i].errors = 0;
		pthread_create(&threads[i], NULL, monitors_worker, &args[i]);
	}

	pthread_barrier_wait(&barrier);
	sleep_ms(50); /* garante monitores suspensos em wait_event_interruptible */

	wr_fd = open(DEV_PATH, O_WRONLY);
	if (wr_fd < 0) {
		perror("open O_WRONLY");
		pthread_barrier_destroy(&barrier);
		return 1;
	}

	for (int i = 0; i < 15; i++) {
		const char *val;

		if (i < 5)
			val = "45.0\n";
		else if (i < 10)
			val = "5.0\n";
		else
			val = "24.0\n";

		if (write(wr_fd, val, strlen(val)) != (ssize_t)strlen(val)) {
			perror("write injector");
			close(wr_fd);
			pthread_barrier_destroy(&barrier);
			return 1;
		}
		sleep_ms(5);
	}
	close(wr_fd);

	unsigned int total_errors = 0;
	for (int i = 0; i < NMON; i++) {
		pthread_join(threads[i], NULL);
		printf("  monitor[%d] mode=%s expected=%d received=%d errors=%u\n",
		       i,
		       (args[i].mode == VTEMP_STREAM_ALL) ? "ALL" : "ALERTS",
		       args[i].expected,
		       args[i].received,
		       args[i].errors);
		total_errors += args[i].errors;
		if (args[i].received != args[i].expected)
			total_errors++;
	}
	pthread_barrier_destroy(&barrier);

	if (total_errors != 0U) {
		fprintf(stderr, "FALHA [monitors]: divergencia no streaming/alertas!\n");
		return 1;
	}

	printf("PASSOU [monitors]\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode = (argc >= 2) ? argv[1] : "all";
	int rc = 0;

	if (strcmp(mode, "writers") == 0) {
		rc = run_writers();
	} else if (strcmp(mode, "mixed") == 0) {
		rc = run_mixed();
	} else if (strcmp(mode, "monitors") == 0) {
		rc = run_monitors();
	} else if (strcmp(mode, "all") == 0) {
		rc |= run_writers();
		rc |= run_mixed();
		rc |= run_monitors();
	} else {
		fprintf(stderr, "Uso: %s [writers|mixed|monitors|all]\n", argv[0]);
		return 1;
	}

	restore_defaults();
	return (rc == 0) ? 0 : 1;
}
