/*
 * Funcionalidade: definições compartilhadas entre o módulo vtemp e os
 *                 programas de usuário (vtemp_cli e vtemp_stress). Os dois
 *                 lados incluem este arquivo, então concordam no formato
 *                 das structs e nos números dos comandos ioctl. As
 *                 temperaturas são sempre inteiros em mili-graus Celsius
 *                 (mC), então 24500 é 24,5 °C, porque o kernel evita
 *                 ponto flutuante.
 * Autor(es):      Victor Hugo Brito Silva
 *                 Lucas Ricieri Siquinelli Pereira
 * Data:           14/12/2026
 */
#ifndef VTEMP_UAPI_H
#define VTEMP_UAPI_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <linux/types.h>
#include <sys/ioctl.h>
#endif

#define VTEMP_IOC_MAGIC        'T'      /* identifica os comandos ioctl deste driver */
#define VTEMP_HISTORY_SIZE     64U      /* amostras guardadas no histórico */
#define VTEMP_ABS_MIN_MC       (-50000) /* faixa aceita vai de -50 °C */
#define VTEMP_ABS_MAX_MC       150000   /* até 150 °C */
#define VTEMP_MIN_INTERVAL_MS  100U     /* intervalo de coleta vai de 100 ms */
#define VTEMP_MAX_INTERVAL_MS  60000U   /* até 60 s */

/* Situação de uma amostra em relação aos limites */
enum vtemp_alert_state {
	VTEMP_ALERT_NONE = 0,   /* dentro de [min, max] */
	VTEMP_ALERT_LOW  = 1,   /* abaixo do mínimo */
	VTEMP_ALERT_HIGH = 2,   /* acima do máximo */
};

/* Origem de uma amostra */
enum vtemp_sample_source {
	VTEMP_SRC_AUTO   = 0,   /* gerada periodicamente pelo próprio sensor */
	VTEMP_SRC_MANUAL = 1,   /* injetada pelo usuário com write() */
};

/* O que read() devolve, escolhido com VTEMP_IOC_SET_STREAM */
enum vtemp_stream_mode {
	VTEMP_STREAM_SNAPSHOT = 0,  /* a amostra atual uma vez e depois fim de arquivo (padrão) */
	VTEMP_STREAM_ALL      = 1,  /* espera e devolve cada amostra nova */
	VTEMP_STREAM_ALERTS   = 2,  /* espera e devolve só amostras com alerta */
};

/* Argumento de VTEMP_IOC_SET_LIMITS */
struct vtemp_limits {
	__s32 min_mc;
	__s32 max_mc;
};

/* Uma amostra do sensor */
struct vtemp_sample {
	__u64 seq;            /* número sequencial, começa em 1 */
	__u64 timestamp_ms;   /* milissegundos desde o carregamento do módulo */
	__s32 temp_mc;
	__s32 min_limit_mc;   /* limites em vigor quando a amostra foi gerada */
	__s32 max_limit_mc;
	__u32 alert;          /* valor de enum vtemp_alert_state */
	__u32 source;         /* valor de enum vtemp_sample_source */
	__u32 reserved;       /* sem uso, mantém o tamanho da struct alinhado */
};

/* Resposta de VTEMP_IOC_GET_CURRENT */
struct vtemp_reading {
	struct vtemp_sample sample;
	__u32 interval_ms;
	__u32 history_count;  /* amostras que existem no histórico agora */
};

/* Argumento de VTEMP_IOC_GET_HISTORY, preenchido nos dois sentidos */
struct vtemp_history_req {
	__u32 max_entries;    /* entrada, quantas amostras o programa quer */
	__u32 count;          /* saída, quantas o kernel preencheu */
	struct vtemp_sample entries[VTEMP_HISTORY_SIZE];  /* da mais antiga para a mais nova */
};

/*
 * Comandos ioctl. As macros codificam o sentido do dado, o número mágico,
 * o número do comando e o tamanho do argumento. _IOW quer dizer que o
 * programa envia dados, _IOR que ele recebe, _IOWR os dois e _IO nenhum.
 */
#define VTEMP_IOC_SET_INTERVAL _IOW(VTEMP_IOC_MAGIC,  1, __u32)   /* só root */
#define VTEMP_IOC_SET_LIMITS   _IOW(VTEMP_IOC_MAGIC,  2, struct vtemp_limits) /* só root */
#define VTEMP_IOC_GET_CURRENT  _IOR(VTEMP_IOC_MAGIC,  3, struct vtemp_reading)
#define VTEMP_IOC_GET_HISTORY  _IOWR(VTEMP_IOC_MAGIC, 4, struct vtemp_history_req)
#define VTEMP_IOC_SET_STREAM   _IOW(VTEMP_IOC_MAGIC,  5, __u32)
#define VTEMP_IOC_RESET_STATS  _IO(VTEMP_IOC_MAGIC,   6)          /* só root */

#endif /* VTEMP_UAPI_H */
