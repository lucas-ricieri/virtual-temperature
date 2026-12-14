/*
 * Funcionalidade: cliente de linha de comando para /dev/vtemp. Cada
 *                 comando abre o dispositivo, faz um read, write ou ioctl
 *                 e mostra o resultado.
 * Autor(es):      Victor Hugo Brito Silva
 *                 Lucas Ricieri Siquinelli Pereira
 * Data:           14/12/2026
 *
 * Compilar: make user
 * Executar: ./user/vtemp_cli <comando> [argumentos]   (sem argumentos lista os comandos)
 */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <unistd.h>

#include "vtemp_uapi.h"

#define DEV_PATH     "/dev/vtemp"

/* Cores do terminal usadas para destacar o estado de alerta */
#define ANSI_RESET   "\033[0m"
#define ANSI_GREEN   "\033[32m"
#define ANSI_CYAN    "\033[36m"
#define ANSI_RED     "\033[31m"
#define ANSI_YELLOW  "\033[33m"

/* Zerada pelo Ctrl+C para parar o laço do monitor */
static volatile sig_atomic_t keep_running = 1;

/*
 * Tratador de sinal para SIGINT e SIGTERM. Só zera keep_running.
 *
 * Parâmetros
 *   sig  número do sinal, não usado
 * Sem retorno.
 */
static void on_signal(int sig)
{
	(void)sig;
	keep_running = 0;
}

/*
 * Instala o tratador para Ctrl+C e kill. SA_RESTART fica de fora de
 * propósito. Sem ele, um read() dormindo no driver retorna EINTR quando
 * o sinal chega, e o laço do monitor consegue parar.
 *
 * Sem parâmetros e sem retorno.
 */
static void install_signal_handlers(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;

	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
}

/*
 * Escreve um valor em mili-graus como texto, então 24500 vira "24.500 C".
 *
 * Parâmetros
 *   temp_mc  temperatura em mili-graus
 *   buf      buffer de saída
 *   size     tamanho de buf
 * Sem retorno.
 */
static void format_celsius(__s32 temp_mc, char *buf, size_t size)
{
	bool neg = temp_mc < 0;
	uint32_t abs_mc = neg ? (uint32_t)(-(int64_t)temp_mc) : (uint32_t)temp_mc;

	snprintf(buf, size, "%s%u.%03u C",
		 neg ? "-" : "",
		 abs_mc / 1000U,
		 abs_mc % 1000U);
}

/*
 * Devolve o texto mostrado para um estado de alerta.
 *
 * Parâmetros
 *   alert  valor de enum vtemp_alert_state
 * Retorna "OK", "ALERT_LOW", "ALERT_HIGH" ou "UNKNOWN".
 */
static const char *alert_to_str(__u32 alert)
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

/*
 * Devolve a cor do terminal para um estado de alerta.
 *
 * Parâmetros
 *   alert  valor de enum vtemp_alert_state
 * Retorna um código de cor ANSI.
 */
static const char *alert_to_color(__u32 alert)
{
	switch (alert) {
	case VTEMP_ALERT_NONE:
		return ANSI_GREEN;
	case VTEMP_ALERT_LOW:
		return ANSI_CYAN;
	case VTEMP_ALERT_HIGH:
		return ANSI_RED;
	default:
		return ANSI_YELLOW;
	}
}

/*
 * Devolve o texto mostrado para a origem de uma amostra.
 *
 * Parâmetros
 *   source  valor de enum vtemp_sample_source
 * Retorna "AUTO", "MANUAL" ou "UNKNOWN".
 */
static const char *source_to_str(__u32 source)
{
	switch (source) {
	case VTEMP_SRC_AUTO:
		return "AUTO";
	case VTEMP_SRC_MANUAL:
		return "MANUAL";
	default:
		return "UNKNOWN";
	}
}

/*
 * Converte um texto em Celsius, como "38.5", para mili-graus. Aceita
 * também vírgula como separador decimal. A conferência da faixa fica com
 * o driver, assim o usuário vê o erro do kernel.
 *
 * Parâmetros
 *   str     texto a converter
 *   out_mc  recebe o valor em mili-graus
 * Retorna 0 em caso de sucesso ou -1 para formato inválido.
 */
static int parse_celsius_to_mc(const char *str, __s32 *out_mc)
{
	const char *p = str;
	bool neg = false;
	int64_t int_part = 0;
	int64_t frac_part = 0;
	int int_digits = 0;
	int frac_digits = 0;
	int64_t total_mc;

	if (!str || *str == '\0' || !out_mc)
		return -1;

	while (*p == ' ' || *p == '\t')
		p++;

	if (*p == '-') {
		neg = true;
		p++;
	} else if (*p == '+') {
		p++;
	}

	while (isdigit((unsigned char)*p)) {
		if (int_digits >= 4)
			return -1;
		int_part = int_part * 10 + (*p - '0');
		int_digits++;
		p++;
	}

	if (int_digits == 0)
		return -1;

	if (*p == '.' || *p == ',') {
		p++;
		if (!isdigit((unsigned char)*p))
			return -1;
		while (isdigit((unsigned char)*p)) {
			if (frac_digits >= 3)
				return -1;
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
		return -1;

	total_mc = int_part * 1000 + frac_part;
	if (neg)
		total_mc = -total_mc;

	if (total_mc < INT32_MIN || total_mc > INT32_MAX)
		return -1;

	*out_mc = (__s32)total_mc;
	return 0;
}

/*
 * Lê um argumento inteiro positivo.
 *
 * Parâmetros
 *   str      texto a converter
 *   out_val  recebe o número
 * Retorna 0 em caso de sucesso ou -1 se str não for um número válido de
 * 32 bits.
 */
static int parse_u32_arg(const char *str, __u32 *out_val)
{
	char *end = NULL;
	unsigned long v;

	if (!str || *str == '\0' || *str == '-' || !out_val)
		return -1;

	errno = 0;
	v = strtoul(str, &end, 10);
	if (errno != 0 || end == str || *end != '\0' || v > UINT32_MAX)
		return -1;

	*out_val = (__u32)v;
	return 0;
}

/*
 * Explica em português os valores de errno que o driver devolve.
 *
 * Parâmetros
 *   err  um valor de errno
 * Retorna uma mensagem constante.
 */
static const char *error_message(int err)
{
	switch (err) {
	case EPERM:
		return "operacao requer privilegios de administrador (sudo/CAP_SYS_ADMIN)";
	case EINVAL:
		return "parametro ou formato invalido";
	case ERANGE:
		return "temperatura fora da faixa permitida (-50.000 C a 150.000 C)";
	case EACCES:
		return "acesso negado";
	case EFAULT:
		return "ponteiro invalido na comunicacao com o kernel";
	case ENOTTY:
		return "comando ioctl desconhecido";
	case EAGAIN:
		return "nenhuma amostra nova disponivel no momento";
	case ENOENT:
		return "dispositivo /dev/vtemp nao encontrado (modulo carregado?)";
	default:
		return strerror(err);
	}
}

/*
 * Abre /dev/vtemp e mostra uma mensagem clara se falhar.
 *
 * Parâmetros
 *   flags  flags do open, como O_RDONLY
 * Retorna o descritor de arquivo ou -1 em caso de erro.
 */
static int open_device(int flags)
{
	int fd = open(DEV_PATH, flags);

	if (fd < 0) {
		fprintf(stderr, "Erro ao abrir %s: %s\n",
			DEV_PATH, error_message(errno));
		return -1;
	}
	return fd;
}

/*
 * Mostra a resposta de VTEMP_IOC_GET_CURRENT, um campo por linha.
 *
 * Parâmetros
 *   rd  a leitura a mostrar
 * Sem retorno.
 */
static void print_reading(const struct vtemp_reading *rd)
{
	char temp_str[24];
	char min_str[24];
	char max_str[24];
	unsigned long long ts_s = (unsigned long long)(rd->sample.timestamp_ms / 1000ULL);
	unsigned int ts_ms = (unsigned int)(rd->sample.timestamp_ms % 1000ULL);
	const char *color = alert_to_color(rd->sample.alert);

	format_celsius(rd->sample.temp_mc, temp_str, sizeof(temp_str));
	format_celsius(rd->sample.min_limit_mc, min_str, sizeof(min_str));
	format_celsius(rd->sample.max_limit_mc, max_str, sizeof(max_str));

	printf("Sequencia:  #%llu (t=%llu.%03us)\n",
	       (unsigned long long)rd->sample.seq, ts_s, ts_ms);
	printf("Temperatura:%s %s (%d mC)%s\n",
	       color, temp_str, rd->sample.temp_mc, ANSI_RESET);
	printf("Limites:    [%s, %s]\n", min_str, max_str);
	printf("Estado:     %s%s%s\n",
	       color, alert_to_str(rd->sample.alert), ANSI_RESET);
	printf("Origem:     %s\n", source_to_str(rd->sample.source));
	printf("Intervalo:  %u ms | Historico: %u / %u\n",
	       rd->interval_ms, rd->history_count, VTEMP_HISTORY_SIZE);
}

/*
 * Cada função cmd_ implementa um comando e retorna o código de saída do
 * programa, 0 em caso de sucesso e 1 em qualquer erro.
 *
 * "read" chama read() uma vez no modo padrão SNAPSHOT.
 * Sem parâmetros.
 */
static int cmd_read(void)
{
	char buf[256];
	ssize_t n;
	int fd = open_device(O_RDONLY);

	if (fd < 0)
		return 1;

	n = read(fd, buf, sizeof(buf) - 1);
	if (n < 0) {
		fprintf(stderr, "Erro em read(%s): %s\n",
			DEV_PATH, error_message(errno));
		close(fd);
		return 1;
	}
	buf[n] = '\0';
	printf("%s", buf);

	close(fd);
	return 0;
}

/*
 * "current" obtém os mesmos dados de "read", mas como struct via ioctl.
 * Sem parâmetros. Retorna 0 ou 1.
 */
static int cmd_current(void)
{
	struct vtemp_reading rd;
	int fd = open_device(O_RDONLY);

	if (fd < 0)
		return 1;

	memset(&rd, 0, sizeof(rd));
	if (ioctl(fd, VTEMP_IOC_GET_CURRENT, &rd) < 0) {
		fprintf(stderr, "Erro em VTEMP_IOC_GET_CURRENT: %s\n",
			error_message(errno));
		close(fd);
		return 1;
	}

	print_reading(&rd);
	close(fd);
	return 0;
}

/*
 * "history N" pede ao driver as últimas N amostras e mostra uma tabela.
 *
 * Parâmetros
 *   limit_arg  N como texto, ou NULL para todas as amostras
 * Retorna 0 ou 1.
 */
static int cmd_history(const char *limit_arg)
{
	struct vtemp_history_req req;
	__u32 max_entries = VTEMP_HISTORY_SIZE;
	int fd;

	if (limit_arg != NULL) {
		if (parse_u32_arg(limit_arg, &max_entries) != 0 ||
		    max_entries == 0U || max_entries > VTEMP_HISTORY_SIZE) {
			fprintf(stderr,
				"Erro: quantidade de amostras deve estar entre 1 e %u.\n",
				VTEMP_HISTORY_SIZE);
			return 1;
		}
	}

	fd = open_device(O_RDONLY);
	if (fd < 0)
		return 1;

	memset(&req, 0, sizeof(req));
	req.max_entries = max_entries;

	if (ioctl(fd, VTEMP_IOC_GET_HISTORY, &req) < 0) {
		fprintf(stderr, "Erro em VTEMP_IOC_GET_HISTORY: %s\n",
			error_message(errno));
		close(fd);
		return 1;
	}
	close(fd);

	if (req.count == 0U) {
		printf("(historico vazio)\n");
		return 0;
	}

	printf("%-6s %-11s %-12s %-23s %-11s %-8s\n",
	       "SEQ", "TEMPO", "TEMP", "LIMITES", "ESTADO", "ORIGEM");
	for (__u32 i = 0; i < req.count; i++) {
		const struct vtemp_sample *s = &req.entries[i];
		char temp_str[24];
		char min_str[24];
		char max_str[24];
		char limits_str[52];
		unsigned long long ts_s = (unsigned long long)(s->timestamp_ms / 1000ULL);
		unsigned int ts_ms = (unsigned int)(s->timestamp_ms % 1000ULL);

		format_celsius(s->temp_mc, temp_str, sizeof(temp_str));
		format_celsius(s->min_limit_mc, min_str, sizeof(min_str));
		format_celsius(s->max_limit_mc, max_str, sizeof(max_str));
		snprintf(limits_str, sizeof(limits_str), "[%s, %s]", min_str, max_str);

		printf("#%-5llu %4llu.%03us  %-12s %-23s %s%-11s%s %-8s\n",
		       (unsigned long long)s->seq,
		       ts_s,
		       ts_ms,
		       temp_str,
		       limits_str,
		       alert_to_color(s->alert),
		       alert_to_str(s->alert),
		       ANSI_RESET,
		       source_to_str(s->source));
	}

	return 0;
}

/*
 * "inject T" escreve uma temperatura no dispositivo com write(). O valor
 * é normalizado para 3 casas decimais antes do envio, e depois a nova
 * leitura é mostrada.
 *
 * Parâmetros
 *   temp_str  temperatura em Celsius como texto
 * Retorna 0 ou 1.
 */
static int cmd_inject(const char *temp_str)
{
	__s32 temp_mc = 0;
	bool neg;
	uint32_t abs_mc;
	char payload[32];
	struct vtemp_reading rd;
	int len;
	int fd;

	if (parse_celsius_to_mc(temp_str, &temp_mc) != 0) {
		fprintf(stderr,
			"Erro: temperatura invalida '%s' (ex: 25.5 ou -10.25).\n",
			temp_str);
		return 1;
	}

	neg = temp_mc < 0;
	abs_mc = neg ? (uint32_t)(-(int64_t)temp_mc) : (uint32_t)temp_mc;
	len = snprintf(payload, sizeof(payload), "%s%u.%03u\n",
		       neg ? "-" : "", abs_mc / 1000U, abs_mc % 1000U);

	fd = open_device(O_RDWR);
	if (fd < 0)
		return 1;

	if (write(fd, payload, (size_t)len) < 0) {
		fprintf(stderr, "Erro em write(%s): %s\n",
			DEV_PATH, error_message(errno));
		close(fd);
		return 1;
	}

	memset(&rd, 0, sizeof(rd));
	if (ioctl(fd, VTEMP_IOC_GET_CURRENT, &rd) == 0)
		print_reading(&rd);

	close(fd);
	return 0;
}

/*
 * "interval MS" muda o intervalo de coleta. Exige root.
 *
 * Parâmetros
 *   ms_str  intervalo em milissegundos como texto
 * Retorna 0 ou 1.
 */
static int cmd_interval(const char *ms_str)
{
	__u32 interval_ms = 0;
	int fd;

	if (parse_u32_arg(ms_str, &interval_ms) != 0) {
		fprintf(stderr, "Erro: intervalo invalido '%s'.\n", ms_str);
		return 1;
	}

	fd = open_device(O_RDONLY);
	if (fd < 0)
		return 1;

	if (ioctl(fd, VTEMP_IOC_SET_INTERVAL, &interval_ms) < 0) {
		fprintf(stderr, "Erro em VTEMP_IOC_SET_INTERVAL: %s\n",
			error_message(errno));
		close(fd);
		return 1;
	}

	close(fd);
	printf("Intervalo de coleta configurado para %u ms.\n", interval_ms);
	return 0;
}

/*
 * "limits MIN MAX" muda os limites de alerta. Exige root.
 *
 * Parâmetros
 *   min_arg  limite inferior em Celsius como texto
 *   max_arg  limite superior em Celsius como texto
 * Retorna 0 ou 1.
 */
static int cmd_limits(const char *min_arg, const char *max_arg)
{
	struct vtemp_limits lim;
	char min_str[24];
	char max_str[24];
	int fd;

	memset(&lim, 0, sizeof(lim));
	if (parse_celsius_to_mc(min_arg, &lim.min_mc) != 0) {
		fprintf(stderr, "Erro: limite minimo invalido '%s'.\n", min_arg);
		return 1;
	}
	if (parse_celsius_to_mc(max_arg, &lim.max_mc) != 0) {
		fprintf(stderr, "Erro: limite maximo invalido '%s'.\n", max_arg);
		return 1;
	}

	fd = open_device(O_RDONLY);
	if (fd < 0)
		return 1;

	if (ioctl(fd, VTEMP_IOC_SET_LIMITS, &lim) < 0) {
		fprintf(stderr, "Erro em VTEMP_IOC_SET_LIMITS: %s\n",
			error_message(errno));
		close(fd);
		return 1;
	}

	close(fd);
	format_celsius(lim.min_mc, min_str, sizeof(min_str));
	format_celsius(lim.max_mc, max_str, sizeof(max_str));
	printf("Limites configurados: [%s, %s].\n", min_str, max_str);
	return 0;
}

/*
 * "reset-stats" zera as estatísticas. Exige root.
 * Sem parâmetros. Retorna 0 ou 1.
 */
static int cmd_reset_stats(void)
{
	int fd = open_device(O_RDONLY);

	if (fd < 0)
		return 1;

	if (ioctl(fd, VTEMP_IOC_RESET_STATS) < 0) {
		fprintf(stderr, "Erro em VTEMP_IOC_RESET_STATS: %s\n",
			error_message(errno));
		close(fd);
		return 1;
	}

	close(fd);
	printf("Estatisticas do sensor resetadas.\n");
	return 0;
}

/*
 * "monitor" e "alerts" colocam este arquivo aberto em modo streaming e
 * chamam read() em laço. Cada read() dorme no driver até chegar uma
 * amostra nova. O Ctrl+C faz o read() falhar com EINTR e encerra o laço.
 *
 * Parâmetros
 *   mode  VTEMP_STREAM_ALL ou VTEMP_STREAM_ALERTS
 * Retorna 0 ou 1.
 */
static int cmd_monitor(__u32 mode)
{
	int fd;
	char buf[256];

	keep_running = 1;
	install_signal_handlers();

	fd = open_device(O_RDONLY);
	if (fd < 0)
		return 1;

	if (ioctl(fd, VTEMP_IOC_SET_STREAM, &mode) < 0) {
		fprintf(stderr, "Erro em VTEMP_IOC_SET_STREAM: %s\n",
			error_message(errno));
		close(fd);
		return 1;
	}

	printf("Monitoramento %s ativo em %s (Ctrl+C para sair)...\n",
	       (mode == VTEMP_STREAM_ALERTS) ? "DE ALERTAS" : "CONTINUO",
	       DEV_PATH);
	fflush(stdout);

	while (keep_running) {
		ssize_t n = read(fd, buf, sizeof(buf) - 1);

		if (n < 0) {
			if (errno == EINTR)
				break;
			fprintf(stderr, "Erro em read(%s): %s\n",
				DEV_PATH, error_message(errno));
			close(fd);
			return 1;
		}
		if (n == 0)
			break;

		buf[n] = '\0';
		if (strstr(buf, "ALERT_HIGH") != NULL)
			printf("%s%s%s", ANSI_RED, buf, ANSI_RESET);
		else if (strstr(buf, "ALERT_LOW") != NULL)
			printf("%s%s%s", ANSI_CYAN, buf, ANSI_RESET);
		else
			printf("%s%s%s", ANSI_GREEN, buf, ANSI_RESET);
		fflush(stdout);
	}

	close(fd);
	printf("\nMonitoramento encerrado.\n");
	return 0;
}

/*
 * Remove a quebra de linha que o fgets mantém no fim da linha.
 *
 * Parâmetros
 *   s  a string, alterada no próprio lugar
 * Sem retorno.
 */
static void strip_newline(char *s)
{
	size_t len = strlen(s);

	while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r'))
		s[--len] = '\0';
}

/*
 * "menu" oferece os mesmos comandos num laço interativo até o usuário
 * escolher 0 ou fechar a entrada.
 * Sem parâmetros. Retorna 0.
 */
static int cmd_menu(void)
{
	char line[64];

	for (;;) {
		printf("\n=== Sensor Virtual de Temperatura (/dev/vtemp) ===\n");
		printf("1. Ler snapshot via read()\n");
		printf("2. Consultar temperatura atual via ioctl\n");
		printf("3. Ver historico via ioctl\n");
		printf("4. Injetar temperatura via write()\n");
		printf("5. Configurar intervalo (ms)\n");
		printf("6. Configurar limites (min e max C)\n");
		printf("7. Monitor ao vivo (todas as amostras)\n");
		printf("8. Monitor ao vivo (apenas alertas)\n");
		printf("9. Resetar estatisticas\n");
		printf("0. Sair\n");
		printf("Escolha: ");
		fflush(stdout);

		if (!fgets(line, sizeof(line), stdin))
			break;
		strip_newline(line);

		if (strcmp(line, "0") == 0) {
			break;
		} else if (strcmp(line, "1") == 0) {
			cmd_read();
		} else if (strcmp(line, "2") == 0) {
			cmd_current();
		} else if (strcmp(line, "3") == 0) {
			cmd_history(NULL);
		} else if (strcmp(line, "4") == 0) {
			char val[32];

			printf("Temperatura em C (ex: 38.5): ");
			fflush(stdout);
			if (fgets(val, sizeof(val), stdin)) {
				strip_newline(val);
				cmd_inject(val);
			}
		} else if (strcmp(line, "5") == 0) {
			char val[32];

			printf("Intervalo em ms (100 a 60000): ");
			fflush(stdout);
			if (fgets(val, sizeof(val), stdin)) {
				strip_newline(val);
				cmd_interval(val);
			}
		} else if (strcmp(line, "6") == 0) {
			char vmin[32];
			char vmax[32];

			printf("Limite minimo em C: ");
			fflush(stdout);
			if (!fgets(vmin, sizeof(vmin), stdin))
				continue;
			strip_newline(vmin);
			printf("Limite maximo em C: ");
			fflush(stdout);
			if (!fgets(vmax, sizeof(vmax), stdin))
				continue;
			strip_newline(vmax);
			cmd_limits(vmin, vmax);
		} else if (strcmp(line, "7") == 0) {
			cmd_monitor(VTEMP_STREAM_ALL);
		} else if (strcmp(line, "8") == 0) {
			cmd_monitor(VTEMP_STREAM_ALERTS);
		} else if (strcmp(line, "9") == 0) {
			cmd_reset_stats();
		} else {
			printf("Opcao invalida.\n");
		}
	}

	return 0;
}

/*
 * Mostra a lista de comandos.
 *
 * Parâmetros
 *   prog  nome do programa, vindo de argv[0]
 * Sem retorno.
 */
static void print_usage(const char *prog)
{
	fprintf(stderr,
		"Uso: %s <comando> [argumentos]\n"
		"Comandos:\n"
		"  read                    Le snapshot atual via read(/dev/vtemp)\n"
		"  current                 Consulta leitura atual via ioctl\n"
		"  history [N]             Lista ultimas N amostras (max %u)\n"
		"  inject <temp_C>         Injeta leitura manual via write(/dev/vtemp)\n"
		"  interval <ms>           Define intervalo de coleta (root)\n"
		"  limits <min_C> <max_C>  Define limites minimo e maximo (root)\n"
		"  reset-stats             Zera estatisticas acumuladas (root)\n"
		"  monitor                 Monitora todas as leituras em tempo real\n"
		"  alerts                  Monitora apenas alertas em tempo real\n"
		"  menu                    Menu interativo\n",
		prog, VTEMP_HISTORY_SIZE);
}

/*
 * Escolhe o comando a partir do primeiro argumento.
 *
 * Parâmetros
 *   argc  número de argumentos
 *   argv  os argumentos, argv[1] é o comando
 * Retorna 0 em caso de sucesso e 1 em caso de erro ou comando
 * desconhecido.
 */
int main(int argc, char **argv)
{
	if (argc < 2) {
		print_usage(argv[0]);
		return 1;
	}

	if (strcmp(argv[1], "read") == 0 && argc == 2)
		return cmd_read();
	if (strcmp(argv[1], "current") == 0 && argc == 2)
		return cmd_current();
	if (strcmp(argv[1], "history") == 0 && (argc == 2 || argc == 3))
		return cmd_history(argc == 3 ? argv[2] : NULL);
	if (strcmp(argv[1], "inject") == 0 && argc == 3)
		return cmd_inject(argv[2]);
	if (strcmp(argv[1], "interval") == 0 && argc == 3)
		return cmd_interval(argv[2]);
	if (strcmp(argv[1], "limits") == 0 && argc == 4)
		return cmd_limits(argv[2], argv[3]);
	if (strcmp(argv[1], "reset-stats") == 0 && argc == 2)
		return cmd_reset_stats();
	if (strcmp(argv[1], "monitor") == 0 && argc == 2)
		return cmd_monitor(VTEMP_STREAM_ALL);
	if (strcmp(argv[1], "alerts") == 0 && argc == 2)
		return cmd_monitor(VTEMP_STREAM_ALERTS);
	if (strcmp(argv[1], "menu") == 0 && argc == 2)
		return cmd_menu();

	print_usage(argv[0]);
	return 1;
}
