/*
 * Funcionalidade: arquivos em /proc/vtemp, usados para consultar o estado
 *                 do sensor e mudar a sua configuração.
 * Autor(es):      Victor Hugo Brito Silva
 *                 Lucas Ricieri Siquinelli Pereira
 * Data:           14/12/2026
 *
 * status   só leitura, temperatura atual e configuração
 * stats    só leitura, estatísticas de uso
 * history  só leitura, as últimas amostras, uma por linha
 * config   leitura e escrita, configuração em pares chave=valor (escrita só root)
 *
 * Os arquivos de leitura usam seq_file, o recurso padrão do kernel para
 * gerar texto em /proc sem cuidar de buffer e offset na mão.
 */
#include "vtemp_internal.h"

#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

static struct proc_dir_entry *vtemp_proc_dir;

/*
 * Configurações encontradas em uma escrita em /proc/vtemp/config. Cada
 * campo has_ diz se aquela chave apareceu no texto.
 */
struct vtemp_config_update {
	bool has_interval;
	u32  interval_ms;
	bool has_min;
	s32  min_limit_mc;
	bool has_max;
	s32  max_limit_mc;
	bool has_step;
	u32  step_mc;
};

/*
 * Monta o texto de /proc/vtemp/status. Todas as funções show deste
 * arquivo seguem a convenção do seq_file.
 *
 * Parâmetros
 *   m  seq_file que recebe o texto
 *   v  posição do iterador, não usada em arquivos com single_open
 * Retorna 0.
 */
static int vtemp_proc_status_show(struct seq_file *m, void *v)
{
	struct vtemp_sample cur;
	struct vtemp_config cfg;
	u64 total_seq;
	u64 alerts_total;
	u64 active_opens;
	u32 hist_count;
	char temp_str[24];
	char min_str[24];
	char max_str[24];
	char step_str[24];

	(void)v;

	/* Copia o necessário com o lock e formata depois, sem ele */
	mutex_lock(&vtemp_dev.state_lock);
	cur = vtemp_dev.current_sample;
	cfg = vtemp_dev.config;
	total_seq = vtemp_dev.next_seq;
	alerts_total = vtemp_dev.stats.alerts_total;
	active_opens = vtemp_dev.stats.active_opens;
	mutex_unlock(&vtemp_dev.state_lock);

	hist_count = (total_seq > VTEMP_HISTORY_SIZE) ? VTEMP_HISTORY_SIZE
						      : (u32)total_seq;
	vtemp_format_celsius(cur.temp_mc, temp_str, sizeof(temp_str));
	vtemp_format_celsius(cfg.min_limit_mc, min_str, sizeof(min_str));
	vtemp_format_celsius(cfg.max_limit_mc, max_str, sizeof(max_str));
	vtemp_format_celsius((s32)cfg.step_mc, step_str, sizeof(step_str));

	seq_printf(m, "current_temp:    %s (%d mC)\n", temp_str, cur.temp_mc);
	seq_printf(m, "alert_state:     %s\n", vtemp_alert_to_str(cur.alert));
	seq_printf(m, "last_source:     %s\n", vtemp_source_to_str(cur.source));
	seq_printf(m, "last_seq:        #%llu\n", (unsigned long long)cur.seq);
	seq_printf(m, "interval_ms:     %u\n", cfg.interval_ms);
	seq_printf(m, "min_limit:       %s (%d mC)\n", min_str, cfg.min_limit_mc);
	seq_printf(m, "max_limit:       %s (%d mC)\n", max_str, cfg.max_limit_mc);
	seq_printf(m, "step_mc:         %s (%u mC)\n", step_str, cfg.step_mc);
	seq_printf(m, "history_samples: %u / %u\n", hist_count, VTEMP_HISTORY_SIZE);
	seq_printf(m, "alerts_total:    %llu\n", (unsigned long long)alerts_total);
	seq_printf(m, "active_opens:    %llu\n", (unsigned long long)active_opens);

	return 0;
}

/*
 * Abre /proc/vtemp/status. As outras funções open deste arquivo fazem o
 * mesmo para o seu arquivo. single_open() liga o arquivo à sua função
 * show, que gera o texto inteiro de uma vez.
 *
 * Parâmetros
 *   inode  inode do arquivo em /proc, não usado
 *   file   o arquivo que está sendo aberto
 * Retorna 0 em caso de sucesso ou ENOMEM.
 */
static int vtemp_proc_status_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, vtemp_proc_status_show, NULL);
}

/* seq_read, seq_lseek e single_release já vêm prontas do seq_file */
static const struct proc_ops vtemp_proc_status_ops = {
	.proc_open    = vtemp_proc_status_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/*
 * Monta o texto de /proc/vtemp/stats.
 *
 * Parâmetros
 *   m  seq_file que recebe o texto
 *   v  não usado
 * Retorna 0.
 */
static int vtemp_proc_stats_show(struct seq_file *m, void *v)
{
	struct vtemp_stats st;
	char min_str[24];
	char max_str[24];
	char avg_str[24];

	(void)v;

	/* Copia a struct inteira de uma vez, assim todos os números batem entre si */
	mutex_lock(&vtemp_dev.state_lock);
	st = vtemp_dev.stats;
	mutex_unlock(&vtemp_dev.state_lock);

	seq_printf(m, "total_samples:   %llu\n", (unsigned long long)st.total_samples);
	seq_printf(m, "auto_samples:    %llu\n", (unsigned long long)st.auto_samples);
	seq_printf(m, "manual_samples:  %llu\n", (unsigned long long)st.manual_samples);
	seq_printf(m, "alerts_total:    %llu\n", (unsigned long long)st.alerts_total);
	seq_printf(m, "alerts_low:      %llu\n", (unsigned long long)st.alerts_low);
	seq_printf(m, "alerts_high:     %llu\n", (unsigned long long)st.alerts_high);
	seq_printf(m, "open_count:      %llu\n", (unsigned long long)st.open_count);
	seq_printf(m, "active_opens:    %llu\n", (unsigned long long)st.active_opens);
	seq_printf(m, "read_ops:        %llu\n", (unsigned long long)st.read_ops);
	seq_printf(m, "write_ops:       %llu\n", (unsigned long long)st.write_ops);
	seq_printf(m, "ioctl_ops:       %llu\n", (unsigned long long)st.ioctl_ops);

	if (st.has_minmax && st.total_samples > 0) {
		/* div_s64 faz a divisão de 64 bits de forma portável */
		s32 avg_mc = (s32)div_s64(st.sum_temp_mc, (s32)st.total_samples);

		vtemp_format_celsius(st.min_observed_mc, min_str, sizeof(min_str));
		vtemp_format_celsius(st.max_observed_mc, max_str, sizeof(max_str));
		vtemp_format_celsius(avg_mc, avg_str, sizeof(avg_str));

		seq_printf(m, "min_observed:    %s (%d mC)\n",
			   min_str, st.min_observed_mc);
		seq_printf(m, "max_observed:    %s (%d mC)\n",
			   max_str, st.max_observed_mc);
		seq_printf(m, "avg_observed:    %s (%d mC)\n",
			   avg_str, avg_mc);
	} else {
		seq_puts(m, "min_observed:    N/A\n");
		seq_puts(m, "max_observed:    N/A\n");
		seq_puts(m, "avg_observed:    N/A\n");
	}

	return 0;
}

/* Abre /proc/vtemp/stats. Mesmos parâmetros e retorno de vtemp_proc_status_open(). */
static int vtemp_proc_stats_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, vtemp_proc_stats_show, NULL);
}

static const struct proc_ops vtemp_proc_stats_ops = {
	.proc_open    = vtemp_proc_stats_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/*
 * Monta o texto de /proc/vtemp/history, da amostra mais antiga para a
 * mais nova.
 *
 * Parâmetros
 *   m  seq_file que recebe o texto
 *   v  não usado
 * Retorna 0 em caso de sucesso ou ENOMEM se não for possível alocar o
 * buffer da cópia.
 */
static int vtemp_proc_history_show(struct seq_file *m, void *v)
{
	struct vtemp_sample *snap;
	char line[VTEMP_LINE_BUF_SIZE];
	u64 total;
	u64 start = 0;
	u32 count;
	u32 i;

	(void)v;

	/* Aloca antes de pegar o lock, porque kmalloc pode dormir */
	snap = kmalloc_array(VTEMP_HISTORY_SIZE, sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	/* Copia o histórico com o lock e formata depois */
	mutex_lock(&vtemp_dev.state_lock);
	total = vtemp_dev.next_seq;
	if (total > VTEMP_HISTORY_SIZE) {
		start = total - VTEMP_HISTORY_SIZE;
		count = VTEMP_HISTORY_SIZE;
	} else {
		count = (u32)total;
	}
	for (i = 0; i < count; i++) {
		u32 slot = 0;

		div_u64_rem(start + (u64)i, VTEMP_HISTORY_SIZE, &slot);
		snap[i] = vtemp_dev.history[slot];
	}
	mutex_unlock(&vtemp_dev.state_lock);

	if (count == 0U) {
		seq_puts(m, "(historico vazio)\n");
		kfree(snap);
		return 0;
	}

	for (i = 0; i < count; i++) {
		if (vtemp_format_sample_line(&snap[i], line, sizeof(line)) > 0)
			seq_puts(m, line);
	}

	kfree(snap);
	return 0;
}

/* Abre /proc/vtemp/history. Mesmos parâmetros e retorno de vtemp_proc_status_open(). */
static int vtemp_proc_history_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, vtemp_proc_history_show, NULL);
}

static const struct proc_ops vtemp_proc_history_ops = {
	.proc_open    = vtemp_proc_history_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/*
 * Monta o texto de /proc/vtemp/config, no mesmo formato que ele aceita.
 *
 * Parâmetros
 *   m  seq_file que recebe o texto
 *   v  não usado
 * Retorna 0.
 */
static int vtemp_proc_config_show(struct seq_file *m, void *v)
{
	struct vtemp_config cfg;

	(void)v;

	mutex_lock(&vtemp_dev.state_lock);
	cfg = vtemp_dev.config;
	mutex_unlock(&vtemp_dev.state_lock);

	seq_printf(m, "interval_ms=%u\n", cfg.interval_ms);
	seq_printf(m, "min_limit_mc=%d\n", cfg.min_limit_mc);
	seq_printf(m, "max_limit_mc=%d\n", cfg.max_limit_mc);
	seq_printf(m, "step_mc=%u\n", cfg.step_mc);

	return 0;
}

/*
 * Lê um par chave=valor e guarda em update. Cada valor é conferido contra
 * a sua faixa permitida. Chaves desconhecidas são recusadas.
 *
 * Parâmetros
 *   update  recebe o valor e o seu campo has_
 *   key     texto antes do sinal de igual
 *   val     texto depois do sinal de igual
 * Retorna 0 em caso de sucesso ou EINVAL para chave desconhecida ou
 * valor inválido.
 */
static int vtemp_parse_config_pair(struct vtemp_config_update *update,
				   const char *key, const char *val)
{
	u32 v32;
	s32 s32_val;

	if (!key || !val || val[0] == '\0')
		return -EINVAL;

	if (strcmp(key, "interval_ms") == 0) {
		if (kstrtou32(val, 10, &v32) ||
		    v32 < VTEMP_MIN_INTERVAL_MS ||
		    v32 > VTEMP_MAX_INTERVAL_MS)
			return -EINVAL;
		update->has_interval = true;
		update->interval_ms = v32;
	} else if (strcmp(key, "min_limit_mc") == 0) {
		if (kstrtos32(val, 10, &s32_val) ||
		    s32_val < VTEMP_ABS_MIN_MC ||
		    s32_val > VTEMP_ABS_MAX_MC)
			return -EINVAL;
		update->has_min = true;
		update->min_limit_mc = s32_val;
	} else if (strcmp(key, "max_limit_mc") == 0) {
		if (kstrtos32(val, 10, &s32_val) ||
		    s32_val < VTEMP_ABS_MIN_MC ||
		    s32_val > VTEMP_ABS_MAX_MC)
			return -EINVAL;
		update->has_max = true;
		update->max_limit_mc = s32_val;
	} else if (strcmp(key, "step_mc") == 0) {
		if (kstrtou32(val, 10, &v32) || v32 > VTEMP_MAX_STEP_MC)
			return -EINVAL;
		update->has_step = true;
		update->step_mc = v32;
	} else {
		return -EINVAL;
	}

	return 0;
}

/*
 * Trata uma escrita em /proc/vtemp/config, por exemplo
 * "interval_ms=500 min_limit_mc=17000".
 * Todos os pares são conferidos primeiro e aplicados juntos no final. Se
 * qualquer par for inválido, nada muda.
 *
 * Parâmetros
 *   file   o arquivo em /proc, não usado
 *   ubuf   buffer do usuário com o texto
 *   count  número de bytes em ubuf, no máximo 256
 *   ppos   posição no arquivo, não usada
 * Retorna count em caso de sucesso, EPERM sem root, EFAULT se ubuf for
 * inválido ou EINVAL para qualquer par inválido.
 */
static ssize_t vtemp_proc_config_write(struct file *file, const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	char kbuf[257];
	struct vtemp_config_update update;
	struct vtemp_config new_cfg;
	char *cursor;
	char *tok;
	int parsed = 0;

	(void)file;
	(void)ppos;

	/* A permissão do arquivo é 0644, mas a capacidade também é conferida */
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (count == 0 || count > sizeof(kbuf) - 1)
		return -EINVAL;

	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;

	kbuf[count] = '\0';
	if (memchr(kbuf, '\0', count) != NULL)
		return -EINVAL;

	/* Separa o texto em espaços e quebras de linha e lê cada par */
	memset(&update, 0, sizeof(update));
	cursor = kbuf;
	while ((tok = strsep(&cursor, " \t\r\n")) != NULL) {
		char *eq;

		if (*tok == '\0')
			continue;

		eq = strchr(tok, '=');
		if (!eq)
			return -EINVAL;

		*eq = '\0';
		if (vtemp_parse_config_pair(&update, tok, eq + 1))
			return -EINVAL;

		parsed++;
	}

	if (parsed == 0)
		return -EINVAL;

	/* Monta a nova configuração numa cópia e confere antes de aplicar */
	mutex_lock(&vtemp_dev.state_lock);
	new_cfg = vtemp_dev.config;
	if (update.has_interval)
		new_cfg.interval_ms = update.interval_ms;
	if (update.has_min)
		new_cfg.min_limit_mc = update.min_limit_mc;
	if (update.has_max)
		new_cfg.max_limit_mc = update.max_limit_mc;
	if (update.has_step)
		new_cfg.step_mc = update.step_mc;

	if (new_cfg.min_limit_mc >= new_cfg.max_limit_mc) {
		mutex_unlock(&vtemp_dev.state_lock);
		return -EINVAL;
	}

	vtemp_dev.config = new_cfg;
	if (update.has_interval)
		vtemp_schedule_next_sample_locked();
	mutex_unlock(&vtemp_dev.state_lock);

	return (ssize_t)count;
}

/* Abre /proc/vtemp/config. Mesmos parâmetros e retorno de vtemp_proc_status_open(). */
static int vtemp_proc_config_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, vtemp_proc_config_show, NULL);
}

/* Igual aos outros arquivos, mais o proc_write */
static const struct proc_ops vtemp_proc_config_ops = {
	.proc_open    = vtemp_proc_config_open,
	.proc_read    = seq_read,
	.proc_write   = vtemp_proc_config_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/*
 * Cria /proc/vtemp e os seus quatro arquivos.
 *
 * Sem parâmetros.
 * Retorna 0 em caso de sucesso ou ENOMEM. Em caso de falha nada fica
 * para trás.
 */
int vtemp_proc_init(void)
{
	struct proc_dir_entry *entry;

	vtemp_proc_dir = proc_mkdir(VTEMP_PROC_DIR_NAME, NULL);
	if (!vtemp_proc_dir)
		return -ENOMEM;

	/* 0444 é só leitura para todos, 0644 deixa o root escrever */
	entry = proc_create("status", 0444, vtemp_proc_dir, &vtemp_proc_status_ops);
	if (!entry)
		goto err_clean;

	entry = proc_create("stats", 0444, vtemp_proc_dir, &vtemp_proc_stats_ops);
	if (!entry)
		goto err_clean;

	entry = proc_create("history", 0444, vtemp_proc_dir, &vtemp_proc_history_ops);
	if (!entry)
		goto err_clean;

	entry = proc_create("config", 0644, vtemp_proc_dir, &vtemp_proc_config_ops);
	if (!entry)
		goto err_clean;

	return 0;

err_clean:
	/* Remove o diretório e qualquer arquivo já criado dentro dele */
	remove_proc_subtree(VTEMP_PROC_DIR_NAME, NULL);
	vtemp_proc_dir = NULL;
	return -ENOMEM;
}

/*
 * Remove /proc/vtemp e tudo o que está dentro.
 *
 * Sem parâmetros e sem retorno.
 */
void vtemp_proc_exit(void)
{
	if (vtemp_proc_dir) {
		remove_proc_subtree(VTEMP_PROC_DIR_NAME, NULL);
		vtemp_proc_dir = NULL;
	}
}
