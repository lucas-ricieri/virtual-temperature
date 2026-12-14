/*
 * Funcionalidade: lógica do sensor e comandos ioctl do módulo vtemp. Gera
 *                 as amostras (automáticas e manuais), mantém o histórico
 *                 circular, confere os limites, conta as estatísticas e
 *                 trata os comandos ioctl. Todo acesso a vtemp_dev passa
 *                 por vtemp_dev.state_lock.
 * Autor(es):      Victor Hugo Brito Silva
 *                 Lucas Ricieri Siquinelli Pereira
 * Data:           14/12/2026
 */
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

/* A única instância do sensor */
struct vtemp_dev vtemp_dev;

/*
 * Devolve o texto mostrado para um estado de alerta.
 *
 * Parâmetros
 *   alert  valor de enum vtemp_alert_state
 * Retorna "OK", "ALERT_LOW", "ALERT_HIGH" ou "UNKNOWN".
 */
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

/*
 * Devolve o texto mostrado para a origem de uma amostra.
 *
 * Parâmetros
 *   source  valor de enum vtemp_sample_source
 * Retorna "AUTO", "MANUAL" ou "UNKNOWN".
 */
const char *vtemp_source_to_str(u32 source)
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
 * Escreve um valor em mili-graus como texto, então 24500 vira "24.500 C".
 *
 * Parâmetros
 *   temp_mc  temperatura em mili-graus
 *   buf      buffer de saída
 *   size     tamanho de buf
 * Retorna o número de caracteres escritos ou EINVAL se buf não existir.
 */
int vtemp_format_celsius(s32 temp_mc, char *buf, size_t size)
{
	bool neg = temp_mc < 0;
	u32 abs_mc;

	if (!buf || size == 0)
		return -EINVAL;

	/* Trabalha com o valor absoluto e imprime o sinal separado */
	abs_mc = neg ? (u32)(-(s64)temp_mc) : (u32)temp_mc;
	return scnprintf(buf, size, "%s%u.%03u C",
			 neg ? "-" : "",
			 abs_mc / 1000U,
			 abs_mc % 1000U);
}

/*
 * Escreve uma amostra inteira como uma linha de texto, a mesma linha que
 * read() devolve.
 *
 * Parâmetros
 *   s     amostra a formatar
 *   buf   buffer de saída
 *   size  tamanho de buf
 * Retorna o número de caracteres escritos ou EINVAL se s ou buf não
 * existirem.
 */
int vtemp_format_sample_line(const struct vtemp_sample *s, char *buf, size_t size)
{
	char temp_str[24];
	char min_str[24];
	char max_str[24];
	u32 ts_ms = 0;
	u64 ts_s;

	if (!s || !buf || size == 0)
		return -EINVAL;

	/* Divisão de 64 bits usa div_u64_rem para funcionar também em kernels de 32 bits */
	ts_s = div_u64_rem(s->timestamp_ms, 1000U, &ts_ms);
	vtemp_format_celsius(s->temp_mc, temp_str, sizeof(temp_str));
	vtemp_format_celsius(s->min_limit_mc, min_str, sizeof(min_str));
	vtemp_format_celsius(s->max_limit_mc, max_str, sizeof(max_str));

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

/*
 * Converte um texto em Celsius, como "38.5" ou "-10.25", para mili-graus.
 * Aceita até 3 dígitos inteiros e até 3 casas decimais.
 *
 * Parâmetros
 *   str     texto a converter
 *   out_mc  recebe o valor em mili-graus
 * Retorna 0 em caso de sucesso, EINVAL para formato inválido ou ERANGE
 * para valor fora da faixa permitida.
 */
int vtemp_parse_celsius(const char *str, s32 *out_mc)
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

	/* Pula os espaços do início */
	p = str;
	while (*p == ' ' || *p == '\t')
		p++;

	if (*p == '\0')
		return -EINVAL;

	/* Sinal opcional */
	if (*p == '-') {
		neg = true;
		p++;
	} else if (*p == '+') {
		p++;
	}

	/* Parte inteira */
	while (isdigit((unsigned char)*p)) {
		if (int_digits >= 3)
			return -ERANGE;
		int_part = int_part * 10 + (*p - '0');
		int_digits++;
		p++;
	}

	if (int_digits == 0)
		return -EINVAL;

	/* Parte decimal opcional, completada até 3 dígitos, então "38.5" dá 500 */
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

	/* Depois do número só podem vir espaços */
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

/*
 * Compara uma temperatura com os limites configurados.
 *
 * Parâmetros
 *   temp_mc  temperatura em mili-graus
 *   cfg      configuração que contém os limites
 * Retorna VTEMP_ALERT_LOW, VTEMP_ALERT_HIGH ou VTEMP_ALERT_NONE.
 */
static u32 vtemp_classify_alert(s32 temp_mc, const struct vtemp_config *cfg)
{
	if (temp_mc < cfg->min_limit_mc)
		return VTEMP_ALERT_LOW;
	if (temp_mc > cfg->max_limit_mc)
		return VTEMP_ALERT_HIGH;
	return VTEMP_ALERT_NONE;
}

/*
 * Escreve um aviso no log do kernel (dmesg) quando a amostra tem alerta.
 * Quem chama faz isso depois de soltar o mutex, para não segurar o lock
 * enquanto imprime.
 *
 * Parâmetros
 *   ev  a amostra, nada é impresso se ela não tiver alerta
 * Sem retorno.
 */
static void vtemp_log_alert(const struct vtemp_sample *ev)
{
	char temp_str[24];
	char min_str[24];
	char max_str[24];

	if (!ev || ev->alert == VTEMP_ALERT_NONE)
		return;

	vtemp_format_celsius(ev->temp_mc, temp_str, sizeof(temp_str));
	vtemp_format_celsius(ev->min_limit_mc, min_str, sizeof(min_str));
	vtemp_format_celsius(ev->max_limit_mc, max_str, sizeof(max_str));

	pr_warn("ALERTA %s: temp=%s (limites=[%s, %s], seq=#%llu)\n",
		vtemp_alert_to_str(ev->alert),
		temp_str,
		min_str,
		max_str,
		(unsigned long long)ev->seq);
}

/*
 * Guarda uma amostra nova. Preenche a amostra, coloca no histórico,
 * atualiza as estatísticas e acorda os leitores que estão esperando.
 * Quem chama precisa estar segurando vtemp_dev.state_lock.
 *
 * Parâmetros
 *   temp_mc     temperatura em mili-graus
 *   source      VTEMP_SRC_AUTO ou VTEMP_SRC_MANUAL
 *   out_sample  se não for NULL, recebe uma cópia da amostra guardada
 * Sem retorno.
 */
static void vtemp_store_sample_locked(s32 temp_mc, u32 source,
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

	/* Histórico circular. A posição é o índice da amostra módulo o tamanho. */
	div_u64_rem(seq_idx, VTEMP_HISTORY_SIZE, &slot);
	vtemp_dev.history[slot] = ev;
	vtemp_dev.next_seq = seq_idx + 1ULL;
	vtemp_dev.current_temp_mc = temp_mc;
	vtemp_dev.current_sample = ev;

	vtemp_dev.stats.total_samples++;
	if (source == VTEMP_SRC_AUTO)
		vtemp_dev.stats.auto_samples++;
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

	/* Publica a nova contagem e acorda todo leitor dormindo em read() */
	atomic64_set(&vtemp_dev.published_seq, (s64)vtemp_dev.next_seq);
	wake_up_interruptible(&vtemp_dev.sample_wq);

	if (out_sample)
		*out_sample = ev;
}

/*
 * Agenda a próxima amostra automática para last_tick mais o intervalo.
 * O prazo é contado a partir da última amostra e não do momento atual.
 * Do contrário, mudar o intervalo várias vezes seguidas empurraria a
 * próxima amostra para frente e nenhuma amostra seria gerada.
 * Quem chama precisa estar segurando vtemp_dev.state_lock.
 *
 * Sem parâmetros e sem retorno.
 */
void vtemp_schedule_next_sample_locked(void)
{
	unsigned long next = vtemp_dev.last_tick +
			     msecs_to_jiffies(vtemp_dev.config.interval_ms);
	unsigned long delay = time_after(next, jiffies) ? next - jiffies : 0;

	/* mod_delayed_work substitui o prazo pendente, se houver um */
	if (vtemp_dev.running && !vtemp_dev.shutting_down)
		mod_delayed_work(system_wq, &vtemp_dev.sample_work, delay);
}

/*
 * Gera uma amostra automática. Roda numa kernel thread da workqueue, que
 * é contexto de processo, então pode dormir e pegar o mutex. No final
 * agenda a si mesma de novo.
 *
 * Parâmetros
 *   work  o item de trabalho, não usado porque o estado é global
 * Sem retorno.
 */
static void vtemp_generate_sample_work(struct work_struct *work)
{
	struct vtemp_dev *dev = &vtemp_dev;
	struct vtemp_sample ev;
	u32 rnd = get_random_u32();
	u32 step;
	s32 delta = 0;
	s32 drift;
	s32 next_temp;

	(void)work;
	memset(&ev, 0, sizeof(ev));

	mutex_lock(&dev->state_lock);
	if (dev->shutting_down || !dev->running) {
		mutex_unlock(&dev->state_lock);
		return;
	}

	/* Variação aleatória entre -step e +step */
	step = dev->config.step_mc;
	if (step > 0U)
		delta = (s32)(rnd % (2U * step + 1U)) - (s32)step;

	/* Puxa a temperatura um pouco de volta para o valor ambiente */
	drift = (VTEMP_AMBIENT_MC - dev->current_temp_mc) / 16;
	next_temp = dev->current_temp_mc + delta + drift;
	if (next_temp < VTEMP_ABS_MIN_MC)
		next_temp = VTEMP_ABS_MIN_MC;
	else if (next_temp > VTEMP_ABS_MAX_MC)
		next_temp = VTEMP_ABS_MAX_MC;

	vtemp_store_sample_locked(next_temp, VTEMP_SRC_AUTO, &ev);
	dev->last_tick = jiffies;
	vtemp_schedule_next_sample_locked();
	mutex_unlock(&dev->state_lock);

	vtemp_log_alert(&ev);
}

/*
 * Guarda uma amostra escrita pelo usuário. Chamada por vtemp_write().
 *
 * Parâmetros
 *   temp_mc     temperatura em mili-graus
 *   out_sample  se não for NULL, recebe uma cópia da amostra guardada
 * Retorna 0 em caso de sucesso ou ERANGE para valor fora da faixa.
 */
int vtemp_inject_temperature(s32 temp_mc, struct vtemp_sample *out_sample)
{
	struct vtemp_sample ev;

	if (temp_mc < VTEMP_ABS_MIN_MC || temp_mc > VTEMP_ABS_MAX_MC)
		return -ERANGE;

	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.write_ops++;
	vtemp_store_sample_locked(temp_mc, VTEMP_SRC_MANUAL, &ev);
	mutex_unlock(&vtemp_dev.state_lock);

	vtemp_log_alert(&ev);

	if (out_sample)
		*out_sample = ev;

	return 0;
}

/*
 * Copia a amostra atual e a configuração segurando o mutex.
 *
 * Parâmetros
 *   out_reading  recebe a amostra, o intervalo e o tamanho do histórico
 * Sem retorno.
 */
void vtemp_get_current_reading(struct vtemp_reading *out_reading)
{
	if (!out_reading)
		return;

	mutex_lock(&vtemp_dev.state_lock);
	out_reading->sample = vtemp_dev.current_sample;
	out_reading->interval_ms = vtemp_dev.config.interval_ms;
	out_reading->history_count = (vtemp_dev.next_seq > VTEMP_HISTORY_SIZE)
				     ? VTEMP_HISTORY_SIZE
				     : (u32)vtemp_dev.next_seq;
	mutex_unlock(&vtemp_dev.state_lock);
}

/*
 * Procura a próxima amostra que um leitor em modo streaming ainda não viu.
 *
 * Parâmetros
 *   cursor       índice da próxima amostra desse leitor, avança conforme
 *                as amostras são entregues
 *   alerts_only  se for true, amostras sem alerta são puladas
 *   out_sample   recebe a amostra encontrada
 * Retorna 1 se encontrou uma amostra, 0 se ainda não há nenhuma ou
 * EINVAL se faltar um ponteiro.
 */
int vtemp_next_sample_for_reader(u64 *cursor, bool alerts_only,
				 struct vtemp_sample *out_sample)
{
	u64 oldest = 0;
	int found = 0;

	if (!cursor || !out_sample)
		return -EINVAL;

	mutex_lock(&vtemp_dev.state_lock);

	/* Só as últimas VTEMP_HISTORY_SIZE amostras ainda existem */
	if (vtemp_dev.next_seq > VTEMP_HISTORY_SIZE)
		oldest = vtemp_dev.next_seq - VTEMP_HISTORY_SIZE;

	/* Um leitor que ficou muito para trás pula para a mais antiga que restou */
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
	mutex_unlock(&vtemp_dev.state_lock);

	return found;
}

/*
 * Atualiza os contadores no open(). Esta função e as duas seguintes pegam
 * o mutex enquanto mudam as estatísticas.
 *
 * Sem parâmetros e sem retorno.
 */
void vtemp_count_open(void)
{
	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.open_count++;
	vtemp_dev.stats.active_opens++;
	mutex_unlock(&vtemp_dev.state_lock);
}

/* Atualiza o contador no release(). Sem parâmetros e sem retorno. */
void vtemp_count_release(void)
{
	mutex_lock(&vtemp_dev.state_lock);
	if (vtemp_dev.stats.active_opens > 0)
		vtemp_dev.stats.active_opens--;
	mutex_unlock(&vtemp_dev.state_lock);
}

/* Atualiza o contador no read(). Sem parâmetros e sem retorno. */
void vtemp_count_read(void)
{
	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.read_ops++;
	mutex_unlock(&vtemp_dev.state_lock);
}

/*
 * VTEMP_IOC_SET_INTERVAL muda o tempo entre amostras automáticas.
 *
 * Parâmetros
 *   arg  ponteiro do usuário para um __u32 com o intervalo em ms
 * Retorna 0 em caso de sucesso, EFAULT se arg for inválido ou EINVAL se
 * o intervalo estiver fora de 100 a 60000 ms.
 */
static long vtemp_ioctl_set_interval(unsigned long arg)
{
	__u32 interval_ms;

	if (copy_from_user(&interval_ms, (void __user *)arg, sizeof(interval_ms)))
		return -EFAULT;

	/* Valida antes de pegar o lock, assim nada muda em caso de erro */
	if (interval_ms < VTEMP_MIN_INTERVAL_MS || interval_ms > VTEMP_MAX_INTERVAL_MS)
		return -EINVAL;

	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	vtemp_dev.config.interval_ms = interval_ms;
	vtemp_schedule_next_sample_locked();
	mutex_unlock(&vtemp_dev.state_lock);

	return 0;
}

/*
 * VTEMP_IOC_SET_LIMITS muda os limites de alerta.
 *
 * Parâmetros
 *   arg  ponteiro do usuário para uma struct vtemp_limits
 * Retorna 0 em caso de sucesso, EFAULT se arg for inválido ou EINVAL se
 * um limite estiver fora da faixa ou se o mínimo não for menor que o
 * máximo.
 */
static long vtemp_ioctl_set_limits(unsigned long arg)
{
	struct vtemp_limits lim;

	if (copy_from_user(&lim, (void __user *)arg, sizeof(lim)))
		return -EFAULT;

	/* Os dois limites precisam estar na faixa e o mínimo abaixo do máximo */
	if (lim.min_mc < VTEMP_ABS_MIN_MC || lim.max_mc > VTEMP_ABS_MAX_MC ||
	    lim.min_mc >= lim.max_mc)
		return -EINVAL;

	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	vtemp_dev.config.min_limit_mc = lim.min_mc;
	vtemp_dev.config.max_limit_mc = lim.max_mc;
	mutex_unlock(&vtemp_dev.state_lock);

	return 0;
}

/*
 * VTEMP_IOC_GET_CURRENT devolve a última amostra e o intervalo.
 *
 * Parâmetros
 *   arg  ponteiro do usuário para uma struct vtemp_reading que recebe os dados
 * Retorna 0 em caso de sucesso ou EFAULT se arg for inválido.
 */
static long vtemp_ioctl_get_current(unsigned long arg)
{
	struct vtemp_reading rd;

	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	rd.sample = vtemp_dev.current_sample;
	rd.interval_ms = vtemp_dev.config.interval_ms;
	rd.history_count = (vtemp_dev.next_seq > VTEMP_HISTORY_SIZE)
			   ? VTEMP_HISTORY_SIZE
			   : (u32)vtemp_dev.next_seq;
	mutex_unlock(&vtemp_dev.state_lock);

	/* Só copia para o usuário depois de soltar o lock */
	if (copy_to_user((void __user *)arg, &rd, sizeof(rd)))
		return -EFAULT;

	return 0;
}

/*
 * VTEMP_IOC_GET_HISTORY devolve as últimas N amostras, da mais antiga
 * para a mais nova.
 *
 * Parâmetros
 *   arg  ponteiro do usuário para uma struct vtemp_history_req. O campo
 *        max_entries é lido dela, e count e entries são escritos de volta.
 * Retorna 0 em caso de sucesso, ENOMEM se não for possível alocar o
 * buffer ou EFAULT se arg for inválido.
 */
static long vtemp_ioctl_get_history(unsigned long arg)
{
	struct vtemp_history_req *req;
	u32 wanted;
	u64 total;
	u64 avail;
	u64 start;
	u32 i;
	int ret = 0;

	/*
	 * A struct tem cerca de 2,6 KB. A pilha do kernel é pequena, então
	 * ela é alocada no heap.
	 */
	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	/* Só max_entries vem do usuário */
	if (copy_from_user(&req->max_entries, (void __user *)arg,
			   sizeof(req->max_entries))) {
		kfree(req);
		return -EFAULT;
	}

	wanted = req->max_entries;
	if (wanted == 0U || wanted > VTEMP_HISTORY_SIZE)
		wanted = VTEMP_HISTORY_SIZE;

	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	total = vtemp_dev.next_seq;
	avail = (total > VTEMP_HISTORY_SIZE) ? VTEMP_HISTORY_SIZE : total;
	if ((u64)wanted < avail)
		avail = (u64)wanted;

	/* Copia as últimas avail amostras, da mais antiga para a mais nova */
	start = total - avail;
	req->count = (u32)avail;
	for (i = 0; i < req->count; i++) {
		u32 slot = 0;

		div_u64_rem(start + (u64)i, VTEMP_HISTORY_SIZE, &slot);
		req->entries[i] = vtemp_dev.history[slot];
	}
	mutex_unlock(&vtemp_dev.state_lock);

	if (copy_to_user((void __user *)arg, req, sizeof(*req)))
		ret = -EFAULT;

	kfree(req);
	return ret;
}

/*
 * VTEMP_IOC_SET_STREAM escolhe o que read() devolve para este arquivo
 * aberto. Só muda o contexto deste arquivo, não o estado global do sensor.
 *
 * Parâmetros
 *   filp  o arquivo aberto cujo modo muda
 *   arg   ponteiro do usuário para um __u32 com um valor de
 *         enum vtemp_stream_mode
 * Retorna 0 em caso de sucesso, EFAULT se arg for inválido ou EINVAL
 * para modo desconhecido.
 */
static long vtemp_ioctl_set_stream(struct file *filp, unsigned long arg)
{
	struct vtemp_open_file *ctx = filp->private_data;
	__u32 mode;

	if (copy_from_user(&mode, (void __user *)arg, sizeof(mode)))
		return -EFAULT;

	if (mode > VTEMP_STREAM_ALERTS)
		return -EINVAL;

	/* Começa da amostra atual e ignora as mais antigas */
	mutex_lock(&ctx->lock);
	ctx->stream_mode = mode;
	ctx->snapshot_done = false;
	ctx->monitor_cursor = (u64)atomic64_read(&vtemp_dev.published_seq);
	mutex_unlock(&ctx->lock);

	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.stats.ioctl_ops++;
	mutex_unlock(&vtemp_dev.state_lock);

	return 0;
}

/*
 * VTEMP_IOC_RESET_STATS zera as estatísticas.
 *
 * Sem parâmetros.
 * Retorna 0. Não tem como falhar.
 */
static long vtemp_ioctl_reset_stats(void)
{
	u64 active_opens;

	mutex_lock(&vtemp_dev.state_lock);
	/* active_opens descreve arquivos que continuam abertos, então é mantido */
	active_opens = vtemp_dev.stats.active_opens;
	memset(&vtemp_dev.stats, 0, sizeof(vtemp_dev.stats));
	vtemp_dev.stats.active_opens = active_opens;
	mutex_unlock(&vtemp_dev.state_lock);

	return 0;
}

/*
 * Ponto de entrada de todo ioctl() em /dev/vtemp. Comandos que mudam o
 * sensor exigem CAP_SYS_ADMIN (root). Comando desconhecido recebe ENOTTY,
 * que é a resposta padrão para ioctl não suportado.
 *
 * Parâmetros
 *   filp  o arquivo aberto
 *   cmd   o comando, uma das macros VTEMP_IOC_
 *   arg   o argumento, normalmente um ponteiro para memória do usuário
 * Retorna o resultado do comando, EPERM sem permissão ou ENOTTY para
 * comando desconhecido.
 */
long vtemp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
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

/*
 * Prepara o sensor no insmod. Define os valores padrão, guarda a primeira
 * amostra e agenda a primeira amostra automática.
 *
 * Sem parâmetros.
 * Retorna 0. Não tem como falhar.
 */
int vtemp_sensor_init(void)
{
	memset(&vtemp_dev, 0, sizeof(vtemp_dev));

	mutex_init(&vtemp_dev.state_lock);
	init_waitqueue_head(&vtemp_dev.sample_wq);
	atomic64_set(&vtemp_dev.published_seq, 0);
	vtemp_dev.init_jiffies = jiffies;

	vtemp_dev.config.interval_ms = VTEMP_DEF_INTERVAL_MS;
	vtemp_dev.config.min_limit_mc = VTEMP_DEF_MIN_LIMIT_MC;
	vtemp_dev.config.max_limit_mc = VTEMP_DEF_MAX_LIMIT_MC;
	vtemp_dev.config.step_mc = VTEMP_DEF_STEP_MC;

	/* Diz à workqueue qual função gera as amostras */
	INIT_DELAYED_WORK(&vtemp_dev.sample_work, vtemp_generate_sample_work);

	mutex_lock(&vtemp_dev.state_lock);
	vtemp_store_sample_locked(VTEMP_DEF_INIT_TEMP_MC, VTEMP_SRC_AUTO, NULL);
	vtemp_dev.last_tick = jiffies;
	vtemp_dev.running = true;
	vtemp_dev.shutting_down = false;
	vtemp_schedule_next_sample_locked();
	mutex_unlock(&vtemp_dev.state_lock);

	return 0;
}

/*
 * Para o sensor no rmmod, ou quando o insmod falha depois de
 * vtemp_sensor_init().
 *
 * Sem parâmetros e sem retorno.
 */
void vtemp_sensor_exit(void)
{
	/* A partir daqui a função do work não se agenda mais */
	mutex_lock(&vtemp_dev.state_lock);
	vtemp_dev.shutting_down = true;
	vtemp_dev.running = false;
	mutex_unlock(&vtemp_dev.state_lock);

	/*
	 * Cancela a amostra pendente e espera por ela se estiver rodando.
	 * Isso precisa acontecer fora de state_lock. A função do work também
	 * pega esse mutex, então esperar por ela segurando o lock causaria
	 * deadlock.
	 */
	cancel_delayed_work_sync(&vtemp_dev.sample_work);
	mutex_destroy(&vtemp_dev.state_lock);
}
