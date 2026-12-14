/*
 * Funcionalidade: ponto de entrada do módulo vtemp e dispositivo de
 *                 caractere /dev/vtemp. Carrega e descarrega o módulo,
 *                 registra o dispositivo e implementa open, release, read
 *                 e write. A lógica do sensor fica em vtemp_core.c e os
 *                 arquivos de /proc ficam em vtemp_proc.c.
 * Autor(es):      Victor Hugo Brito Silva
 *                 Lucas Ricieri Siquinelli Pereira
 * Data:           14/12/2026
 *
 * Compilar: make
 * Executar: sudo insmod vtemp.ko   (para remover, sudo rmmod vtemp)
 */
#include "vtemp_internal.h"

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

static dev_t vtemp_dev_num;          /* números major e minor do dispositivo */
static struct cdev vtemp_cdev;       /* liga o número do dispositivo a vtemp_fops */
static struct class *vtemp_class;    /* /sys/class/vtemp, necessária para o udev */
static struct device *vtemp_device;  /* faz o udev criar /dev/vtemp */

/*
 * Chamada a cada open() de /dev/vtemp. Cada arquivo aberto recebe o seu
 * próprio contexto, assim processos diferentes não atrapalham um ao outro.
 *
 * Parâmetros
 *   inode  inode do arquivo do dispositivo, usado para conferir o minor
 *   filp   o arquivo aberto, recebe o novo contexto em private_data
 * Retorna 0 em caso de sucesso, ENODEV para um minor desconhecido ou
 * ENOMEM se não for possível alocar o contexto.
 */
static int vtemp_open(struct inode *inode, struct file *filp)
{
	struct vtemp_open_file *ctx;

	/* Só registramos o minor 0 */
	if (iminor(inode) != 0)
		return -ENODEV;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_init(&ctx->lock);
	ctx->stream_mode = VTEMP_STREAM_SNAPSHOT;
	ctx->snapshot_done = false;
	/* Um leitor novo só vê amostras geradas depois que abriu o arquivo */
	ctx->monitor_cursor = (u64)atomic64_read(&vtemp_dev.published_seq);

	filp->private_data = ctx;
	vtemp_count_open();

	return 0;
}

/*
 * Chamada quando o último descritor de um arquivo aberto é fechado.
 * Libera o contexto criado por vtemp_open().
 *
 * Parâmetros
 *   inode  inode do arquivo do dispositivo, não usado
 *   filp   o arquivo que está sendo fechado
 * Retorna 0. Fechar nunca falha.
 */
static int vtemp_release(struct inode *inode, struct file *filp)
{
	struct vtemp_open_file *ctx = filp->private_data;

	(void)inode;

	if (ctx) {
		vtemp_count_release();
		mutex_destroy(&ctx->lock);
		kfree(ctx);
		filp->private_data = NULL;
	}

	return 0;
}

/*
 * Chamada a cada read(). Tem dois comportamentos.
 *
 * No modo SNAPSHOT (o padrão) devolve a amostra atual como uma linha de
 * texto e depois 0, que significa fim de arquivo. Por isso
 * "cat /dev/vtemp" mostra uma linha e termina.
 *
 * Nos modos ALL e ALERTS devolve a próxima amostra que este leitor ainda
 * não viu. Se não houver nenhuma, o processo dorme até chegar uma nova.
 *
 * Parâmetros
 *   filp   o arquivo aberto, o contexto dele diz qual modo está ativo
 *   buf    buffer do usuário que recebe a linha de texto
 *   count  tamanho de buf
 *   ppos   posição no arquivo, não usada porque o dispositivo não tem offset
 * Retorna o número de bytes copiados, 0 no fim de arquivo, EAGAIN se o
 * arquivo for não bloqueante e não houver amostra nova, ERESTARTSYS se
 * um sinal interromper a espera ou EFAULT se buf for inválido.
 */
static ssize_t vtemp_read(struct file *filp, char __user *buf, size_t count,
			  loff_t *ppos)
{
	struct vtemp_open_file *ctx = filp->private_data;
	char kbuf[VTEMP_LINE_BUF_SIZE];
	struct vtemp_sample sample;
	struct vtemp_reading rd;
	size_t copy_len;
	u32 mode;
	int len;

	(void)ppos;

	if (!ctx)
		return -EINVAL;

	if (count == 0)
		return 0;

	mutex_lock(&ctx->lock);
	mode = ctx->stream_mode;
	if (mode == VTEMP_STREAM_SNAPSHOT) {
		/* A linha já foi entregue, então informa fim de arquivo */
		if (ctx->snapshot_done) {
			mutex_unlock(&ctx->lock);
			return 0;
		}
		vtemp_get_current_reading(&rd);
		len = vtemp_format_sample_line(&rd.sample, kbuf, sizeof(kbuf));
		if (len <= 0) {
			mutex_unlock(&ctx->lock);
			return -EIO;
		}
		/* Nunca copia mais do que cabe no buffer do usuário */
		copy_len = min_t(size_t, count, (size_t)len);
		if (copy_to_user(buf, kbuf, copy_len)) {
			mutex_unlock(&ctx->lock);
			return -EFAULT;
		}
		ctx->snapshot_done = true;
		mutex_unlock(&ctx->lock);

		vtemp_count_read();
		return (ssize_t)copy_len;
	}
	mutex_unlock(&ctx->lock);

	/* Modo streaming. Repete até ter uma amostra para entregar. */
	for (;;) {
		int rc;
		u64 cur;

		mutex_lock(&ctx->lock);
		mode = ctx->stream_mode;
		rc = vtemp_next_sample_for_reader(&ctx->monitor_cursor,
						  mode == VTEMP_STREAM_ALERTS,
						  &sample);
		cur = ctx->monitor_cursor;
		mutex_unlock(&ctx->lock);

		if (rc > 0)
			break;
		if (rc < 0)
			return rc;

		/* Nada novo. Um leitor não bloqueante recebe EAGAIN em vez de dormir. */
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		/*
		 * Dorme até published_seq passar do nosso cursor. Quem guarda uma
		 * amostra chama wake_up_interruptible() em sample_wq. Se um sinal
		 * como o Ctrl+C chegar antes, desiste e retorna ERESTARTSYS.
		 */
		if (wait_event_interruptible(
			    vtemp_dev.sample_wq,
			    (u64)atomic64_read(&vtemp_dev.published_seq) > cur)) {
			return -ERESTARTSYS;
		}
	}

	len = vtemp_format_sample_line(&sample, kbuf, sizeof(kbuf));
	if (len <= 0)
		return -EIO;

	copy_len = min_t(size_t, count, (size_t)len);
	if (copy_to_user(buf, kbuf, copy_len))
		return -EFAULT;

	vtemp_count_read();
	return (ssize_t)copy_len;
}

/*
 * Chamada a cada write(). Injeta uma temperatura escrita como texto em
 * Celsius, por exemplo "38.5". Serve para forçar alertas nos testes.
 *
 * Parâmetros
 *   filp   o arquivo aberto
 *   buf    buffer do usuário com o texto
 *   count  número de bytes em buf, no máximo 31
 *   ppos   posição no arquivo, não usada
 * Retorna count em caso de sucesso, EINVAL para entrada inválida, ERANGE
 * para valor fora de -50 °C a 150 °C ou EFAULT se buf for inválido.
 */
static ssize_t vtemp_write(struct file *filp, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct vtemp_open_file *ctx = filp->private_data;
	char kbuf[32];
	size_t len;
	s32 temp_mc = 0;
	int ret;

	(void)ppos;

	if (!ctx)
		return -EINVAL;

	/* Recusa entrada vazia e qualquer coisa que não caiba em kbuf */
	if (count == 0 || count > sizeof(kbuf) - 1)
		return -EINVAL;

	/* O ponteiro do usuário pode ser inválido, copy_from_user confere isso */
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;

	/* Termina a string e recusa entrada com byte zero no meio */
	kbuf[count] = '\0';
	if (memchr(kbuf, '\0', count) != NULL)
		return -EINVAL;

	/* Remove a quebra de linha que o echo coloca no fim */
	len = count;
	while (len > 0 && (kbuf[len - 1] == '\n' || kbuf[len - 1] == '\r'))
		kbuf[--len] = '\0';

	ret = vtemp_parse_celsius(kbuf, &temp_mc);
	if (ret)
		return ret;

	ret = vtemp_inject_temperature(temp_mc, NULL);
	if (ret)
		return ret;

	/* Informa que todos os bytes foram consumidos */
	return (ssize_t)count;
}

/*
 * Tabela que diz ao kernel qual função trata cada chamada de sistema em
 * /dev/vtemp. O campo .owner faz o kernel segurar uma referência ao
 * módulo enquanto o arquivo está aberto, por isso o rmmod falha com
 * "module in use".
 */
static const struct file_operations vtemp_fops = {
	.owner          = THIS_MODULE,
	.open           = vtemp_open,
	.release        = vtemp_release,
	.read           = vtemp_read,
	.write          = vtemp_write,
	.unlocked_ioctl = vtemp_ioctl,
	.llseek         = noop_llseek,
};

/*
 * Executada no insmod. Cada passo depende do anterior. Se um passo
 * falhar, os rótulos no final desfazem os passos já feitos, na ordem
 * inversa.
 *
 * Sem parâmetros.
 * Retorna 0 em caso de sucesso ou o código de erro do passo que falhou.
 * Nesse caso o módulo não é carregado.
 */
static int __init vtemp_module_init(void)
{
	int ret;

	/* 1. Estado do sensor e trabalho periódico de coleta */
	ret = vtemp_sensor_init();
	if (ret)
		return ret;

	/* 2. Pede ao kernel um major livre com um minor */
	ret = alloc_chrdev_region(&vtemp_dev_num, 0, 1, VTEMP_DEVICE_NAME);
	if (ret)
		goto err_core;

	/* 3. Liga esse número às nossas operações de arquivo */
	cdev_init(&vtemp_cdev, &vtemp_fops);
	vtemp_cdev.owner = THIS_MODULE;
	ret = cdev_add(&vtemp_cdev, vtemp_dev_num, 1);
	if (ret)
		goto err_chrdev;

	/* 4. Cria /sys/class/vtemp */
	vtemp_class = vtemp_class_create(VTEMP_CLASS_NAME);
	if (IS_ERR(vtemp_class)) {
		ret = PTR_ERR(vtemp_class);
		vtemp_class = NULL;
		goto err_cdev;
	}

	/* 5. Anuncia o dispositivo para o udev criar /dev/vtemp */
	vtemp_device = device_create(vtemp_class, NULL, vtemp_dev_num, NULL,
				     "%s", VTEMP_DEVICE_NAME);
	if (IS_ERR(vtemp_device)) {
		ret = PTR_ERR(vtemp_device);
		vtemp_device = NULL;
		goto err_class;
	}

	/* 6. Arquivos em /proc/vtemp */
	ret = vtemp_proc_init();
	if (ret)
		goto err_device;

	pr_info("modulo carregado (major=%u, dispositivo=/dev/%s)\n",
		(unsigned int)MAJOR(vtemp_dev_num), VTEMP_DEVICE_NAME);
	return 0;

	/* Caminho de erro, na ordem inversa dos passos acima */
err_device:
	device_destroy(vtemp_class, vtemp_dev_num);
	vtemp_device = NULL;
err_class:
	class_destroy(vtemp_class);
	vtemp_class = NULL;
err_cdev:
	cdev_del(&vtemp_cdev);
err_chrdev:
	unregister_chrdev_region(vtemp_dev_num, 1);
err_core:
	vtemp_sensor_exit();
	return ret;
}

/*
 * Executada no rmmod. Libera tudo na ordem inversa da inicialização.
 *
 * Sem parâmetros e sem retorno.
 */
static void __exit vtemp_module_exit(void)
{
	vtemp_proc_exit();

	if (vtemp_device) {
		device_destroy(vtemp_class, vtemp_dev_num);
		vtemp_device = NULL;
	}

	if (vtemp_class) {
		class_destroy(vtemp_class);
		vtemp_class = NULL;
	}

	cdev_del(&vtemp_cdev);
	unregister_chrdev_region(vtemp_dev_num, 1);
	vtemp_sensor_exit();

	pr_info("modulo descarregado\n");
}

module_init(vtemp_module_init);
module_exit(vtemp_module_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Victor Hugo Brito Silva, Lucas Ricieri Siquinelli Pereira");
MODULE_DESCRIPTION("Driver virtual de sensor de temperatura periodico com alertas");
MODULE_VERSION("1.0");
