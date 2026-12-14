/*
 * Funcionalidade: definições internas do módulo vtemp. Contém o estado do
 *                 sensor (struct vtemp_dev), o contexto de cada arquivo
 *                 aberto (struct vtemp_open_file) e as funções usadas por
 *                 mais de um arquivo (vtemp_main.c, vtemp_core.c e
 *                 vtemp_proc.c). Só o lado do kernel inclui este arquivo.
 * Autor(es):      Victor Hugo Brito Silva
 *                 Lucas Ricieri Siquinelli Pereira
 * Data:           14/12/2026
 */
#ifndef VTEMP_INTERNAL_H
#define VTEMP_INTERNAL_H

/* Toda mensagem de pr_info e pr_warn começa com "vtemp" */
#ifndef pr_fmt
#define pr_fmt(fmt) "vtemp: " fmt
#endif

#include <linux/atomic.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/version.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "vtemp_uapi.h"

struct file;

/* A partir do kernel 6.4, class_create() deixou de receber THIS_MODULE */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define vtemp_class_create(name) class_create(name)
#else
#define vtemp_class_create(name) class_create(THIS_MODULE, name)
#endif

/* Nomes usados em /dev, /sys/class e /proc */
#define VTEMP_DEVICE_NAME       "vtemp"
#define VTEMP_CLASS_NAME        "vtemp"
#define VTEMP_PROC_DIR_NAME     "vtemp"

/* Tamanho do buffer de uma linha de amostra formatada */
#define VTEMP_LINE_BUF_SIZE     256

/* Configuração inicial do sensor. Temperaturas em mili-graus (24000 é 24 °C) */
#define VTEMP_DEF_INTERVAL_MS   1000U
#define VTEMP_DEF_MIN_LIMIT_MC  18000
#define VTEMP_DEF_MAX_LIMIT_MC  30000
#define VTEMP_DEF_STEP_MC       1500U
#define VTEMP_DEF_INIT_TEMP_MC  24000
#define VTEMP_AMBIENT_MC        24000   /* a temperatura tende a voltar para este valor */

/* Maior variação aleatória permitida em uma amostra automática */
#define VTEMP_MAX_STEP_MC       10000U

/* Configurações que o usuário pode mudar por ioctl ou por /proc/vtemp/config */
struct vtemp_config {
	u32 interval_ms;    /* tempo entre amostras automáticas */
	s32 min_limit_mc;   /* abaixo disso a amostra é ALERT_LOW */
	s32 max_limit_mc;   /* acima disso a amostra é ALERT_HIGH */
	u32 step_mc;        /* maior variação aleatória por amostra */
};

/* Estatísticas de uso, mostradas em /proc/vtemp/stats */
struct vtemp_stats {
	u64  total_samples;     /* auto_samples mais manual_samples */
	u64  auto_samples;      /* geradas pela workqueue */
	u64  manual_samples;    /* injetadas com write() */
	u64  alerts_total;
	u64  alerts_low;
	u64  alerts_high;
	u64  open_count;        /* chamadas de open() desde o carregamento */
	u64  active_opens;      /* arquivos abertos neste momento */
	u64  read_ops;
	u64  write_ops;
	u64  ioctl_ops;
	s64  sum_temp_mc;       /* soma de todas as amostras, usada na média */
	s32  min_observed_mc;
	s32  max_observed_mc;
	bool has_minmax;        /* false até existir a primeira amostra */
};

/* Estado global do sensor. Existe uma única instância, chamada vtemp_dev */
struct vtemp_dev {
	/*
	 * Protege todos os campos abaixo, menos published_seq e sample_wq.
	 * Todo acesso acontece em contexto de processo (chamadas de sistema e
	 * a workqueue), onde é permitido dormir, então um mutex é suficiente.
	 */
	struct mutex        state_lock;
	struct delayed_work sample_work;    /* gera a próxima amostra automática */
	unsigned long       last_tick;      /* jiffies da última amostra automática */
	bool                running;
	bool                shutting_down;  /* ligado enquanto o módulo é removido */
	struct vtemp_config config;
	struct vtemp_stats  stats;
	s32                 current_temp_mc;
	struct vtemp_sample current_sample; /* última amostra, automática ou manual */

	/*
	 * Histórico circular. A amostra de número seq fica na posição
	 * (seq - 1) % VTEMP_HISTORY_SIZE. Quando o buffer enche, a amostra
	 * mais antiga é sobrescrita.
	 */
	struct vtemp_sample history[VTEMP_HISTORY_SIZE];
	u64                 next_seq;       /* quantas amostras já foram geradas */

	/*
	 * Cópia de next_seq que pode ser lida sem o mutex. A condição da wait
	 * queue usa este valor para saber se chegou uma amostra nova.
	 */
	atomic64_t          published_seq;
	wait_queue_head_t   sample_wq;      /* leitores esperando uma amostra nova */
	unsigned long       init_jiffies;   /* momento do carregamento, base dos timestamps */
};

/*
 * Contexto de cada open() em /dev/vtemp, guardado em filp->private_data.
 * Cada processo que abre o dispositivo recebe a sua própria cópia.
 */
struct vtemp_open_file {
	struct mutex lock;           /* caso duas threads usem o mesmo descritor */
	u32          stream_mode;    /* SNAPSHOT, ALL ou ALERTS, ver vtemp_uapi.h */
	bool         snapshot_done;  /* no modo SNAPSHOT, a linha já foi lida */
	u64          monitor_cursor; /* próxima amostra a entregar no modo streaming */
};

extern struct vtemp_dev vtemp_dev;

/* vtemp_core.c tem a lógica do sensor e o tratamento de ioctl */
int vtemp_sensor_init(void);
void vtemp_sensor_exit(void);
int vtemp_inject_temperature(s32 temp_mc, struct vtemp_sample *out_sample);
void vtemp_get_current_reading(struct vtemp_reading *out_reading);
int vtemp_next_sample_for_reader(u64 *cursor, bool alerts_only,
				 struct vtemp_sample *out_sample);
long vtemp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
int vtemp_parse_celsius(const char *str, s32 *out_mc);
int vtemp_format_celsius(s32 temp_mc, char *buf, size_t size);
int vtemp_format_sample_line(const struct vtemp_sample *s, char *buf, size_t size);
const char *vtemp_alert_to_str(u32 alert);
const char *vtemp_source_to_str(u32 source);
void vtemp_count_open(void);
void vtemp_count_release(void);
void vtemp_count_read(void);
void vtemp_schedule_next_sample_locked(void);

/* vtemp_proc.c tem os arquivos em /proc/vtemp */
int vtemp_proc_init(void);
void vtemp_proc_exit(void);

#endif /* VTEMP_INTERNAL_H */
