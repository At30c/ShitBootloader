// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * ShitBootloader (SM): primeiro processo (/init) da ramdisk do boot.img.
 *
 * O S-Boot da Samsung carrega o boot.img como sempre; o kernel executa este programa no lugar
 * do init do Android. Ele:
 *   1. vibra uma vez (janela de 1,5 s para as teclas);
 *   2. copia os logs do boot anterior (pstore e /proc/last_kmsg) para
 *      /cache/shitbootloader/logs/<n>/, em quatro posições rotativas;
 *   3. conforme as teclas seguradas na janela:
 *        Volume +          reinicia no recovery (TWRP)
 *        Volume -          reinicia no modo Download
 *        nenhuma ou ambas  segue para o Android no mesmo kernel (modo seguro)
 *   4. no modo seguro, desfaz o que montou e executa /init.android (o init original) no
 *      mesmo processo (PID 1), como o kernel teria feito.
 *
 * Não depende da tela nem do botão Power. Sem kexec nesta versão.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/reboot.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define INIT_ANDROID "/init.android"
#define CACHE_MNT "/sbl_cache"
#define PSTORE_MNT "/sbl_pstore"
#define LOG_DIR CACHE_MNT "/shitbootloader/logs"
#define LOG_SLOTS 4
#define LOG_MAX (4 * 1024 * 1024)
#define JANELA_MS 1500
#define SEGURAR_MS 400
#define MAX_EVENTOS 32

enum acao { ANDROID, RECOVERY, DOWNLOAD };

static int kmsg = -1;

static void klog(const char *fmt, ...)
{
	char buf[256];
	int n = snprintf(buf, sizeof(buf), "<6>SBL: ");
	va_list ap;

	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(buf))
		n = sizeof(buf) - 1;
	if (kmsg >= 0)
		write(kmsg, buf, n);
}

static long agora_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_BOOTTIME, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void dormir_ms(long ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&t, &t) && errno == EINTR)
		;
}

static int escrever_texto(const char *caminho, const char *texto)
{
	int fd = open(caminho, O_WRONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, texto, strlen(texto));
	close(fd);
	return n < 0 ? -errno : 0;
}

static void vibrar(int ms)
{
	char v[16];

	snprintf(v, sizeof(v), "%d", ms);
	if (escrever_texto("/sys/class/timed_output/vibrator/enable", v))
		klog("vibrador indisponível\n");
	dormir_ms(ms);
}

/* --- Teclas -------------------------------------------------------------------------------- */

#define BITS_POR_LONG (8 * sizeof(long))
#define BIT_LIGADO(bit, vetor) ((vetor[(bit) / BITS_POR_LONG] >> ((bit) % BITS_POR_LONG)) & 1)

static int teclas[MAX_EVENTOS];
static int n_teclas;

static void abrir_teclas(void)
{
	unsigned long bits[KEY_CNT / BITS_POR_LONG + 1];
	char caminho[32];
	int i, fd;

	for (i = 0; i < MAX_EVENTOS; i++) {
		snprintf(caminho, sizeof(caminho), "/dev/input/event%d", i);
		fd = open(caminho, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			continue;
		memset(bits, 0, sizeof(bits));
		if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) >= 0 &&
		    (BIT_LIGADO(KEY_VOLUMEUP, bits) || BIT_LIGADO(KEY_VOLUMEDOWN, bits))) {
			teclas[n_teclas++] = fd;
			klog("teclas de volume em %s\n", caminho);
		} else {
			close(fd);
		}
	}
}

/* Bit 0: Volume + segurado; bit 1: Volume - segurado. */
static int teclas_seguradas(void)
{
	unsigned long estado[KEY_CNT / BITS_POR_LONG + 1];
	int i, r = 0;

	for (i = 0; i < n_teclas; i++) {
		memset(estado, 0, sizeof(estado));
		if (ioctl(teclas[i], EVIOCGKEY(sizeof(estado)), estado) < 0)
			continue;
		if (BIT_LIGADO(KEY_VOLUMEUP, estado))
			r |= 1;
		if (BIT_LIGADO(KEY_VOLUMEDOWN, estado))
			r |= 2;
	}
	return r;
}

/*
 * Durante a janela, a combinação vale quando fica segurada sem mudar por SEGURAR_MS.
 * Segurar a tecla desde antes da janela também conta.
 */
static enum acao escolher(void)
{
	long fim = agora_ms() + JANELA_MS, desde = 0;
	int atual, anterior = -1, i;

	abrir_teclas();
	if (!n_teclas) {
		klog("nenhuma tecla de volume encontrada; modo seguro\n");
		return ANDROID;
	}
	while (agora_ms() < fim) {
		atual = teclas_seguradas();
		if (atual != anterior) {
			anterior = atual;
			desde = agora_ms();
		} else if (atual && agora_ms() - desde >= SEGURAR_MS) {
			break;
		}
		dormir_ms(20);
	}
	for (i = 0; i < n_teclas; i++)
		close(teclas[i]);
	if (anterior > 0 && agora_ms() - desde < SEGURAR_MS)
		anterior = 0;
	switch (anterior) {
	case 1: return RECOVERY;
	case 2: return DOWNLOAD;
	default: return ANDROID;
	}
}

/* --- Logs ---------------------------------------------------------------------------------- */

/* Procura a partição CACHE pelo nome da GPT (PARTNAME) e devolve o nó em /dev. */
static int achar_cache(char *no, size_t tam)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *e;
	char caminho[300], linha[128], dev[64];
	int achou = 0;

	if (!d)
		return -errno;
	while (!achou && (e = readdir(d))) {
		FILE *f;

		if (e->d_name[0] == '.')
			continue;
		snprintf(caminho, sizeof(caminho), "/sys/class/block/%s/uevent", e->d_name);
		f = fopen(caminho, "re");
		if (!f)
			continue;
		dev[0] = 0;
		while (fgets(linha, sizeof(linha), f)) {
			if (!strncmp(linha, "DEVNAME=", 8)) {
				snprintf(dev, sizeof(dev), "%s", linha + 8);
				dev[strcspn(dev, "\n")] = 0;
			} else if (!strcmp(linha, "PARTNAME=CACHE\n") || !strcmp(linha, "PARTNAME=cache\n")) {
				achou = 1;
			}
		}
		fclose(f);
		if (achou && dev[0])
			snprintf(no, tam, "/dev/%s", dev);
		else
			achou = 0;
	}
	closedir(d);
	return achou ? 0 : -ENOENT;
}

static void copiar(const char *origem, const char *destino)
{
	char buf[65536];
	ssize_t n;
	long total = 0;
	int in = open(origem, O_RDONLY | O_CLOEXEC), out;

	if (in < 0)
		return;
	out = open(destino, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (out < 0) {
		close(in);
		return;
	}
	while (total < LOG_MAX && (n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, n) != n)
			break;
		total += n;
	}
	fsync(out);
	close(out);
	close(in);
}

static void salvar_logs(void)
{
	char no[80], pasta[160], origem[300], destino[400], texto[16];
	int slot = 0, fd;
	ssize_t n;
	DIR *d;
	struct dirent *e;

	if (achar_cache(no, sizeof(no))) {
		klog("partição CACHE não encontrada; logs não salvos\n");
		return;
	}
	mkdir(CACHE_MNT, 0700);
	if (mount(no, CACHE_MNT, "ext4", MS_NOATIME | MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL)) {
		klog("falha ao montar %s: %d\n", no, errno);
		return;
	}
	mkdir(CACHE_MNT "/shitbootloader", 0700);
	mkdir(LOG_DIR, 0700);
	fd = open(LOG_DIR "/proximo", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, texto, sizeof(texto) - 1);
		close(fd);
		if (n > 0) {
			texto[n] = 0;
			slot = atoi(texto) % LOG_SLOTS;
		}
	}
	snprintf(pasta, sizeof(pasta), LOG_DIR "/%d", slot);
	mkdir(pasta, 0700);
	snprintf(destino, sizeof(destino), "%s/last_kmsg", pasta);
	copiar("/proc/last_kmsg", destino);
	mkdir(PSTORE_MNT, 0700);
	if (!mount("pstore", PSTORE_MNT, "pstore", MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL)) {
		d = opendir(PSTORE_MNT);
		while (d && (e = readdir(d))) {
			if (e->d_name[0] == '.')
				continue;
			snprintf(origem, sizeof(origem), PSTORE_MNT "/%s", e->d_name);
			snprintf(destino, sizeof(destino), "%s/%s", pasta, e->d_name);
			copiar(origem, destino);
		}
		if (d)
			closedir(d);
		umount2(PSTORE_MNT, MNT_DETACH);
	}
	rmdir(PSTORE_MNT);
	fd = open(LOG_DIR "/proximo", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd >= 0) {
		n = snprintf(texto, sizeof(texto), "%d\n", (slot + 1) % LOG_SLOTS);
		write(fd, texto, n);
		fsync(fd);
		close(fd);
	}
	sync();
	umount2(CACHE_MNT, MNT_DETACH);
	rmdir(CACHE_MNT);
	klog("logs do boot anterior em /cache/shitbootloader/logs/%d\n", slot);
}

/* --- Saídas -------------------------------------------------------------------------------- */

static void reiniciar(const char *motivo)
{
	klog("reiniciando: %s\n", motivo);
	vibrar(80);
	dormir_ms(120);
	vibrar(80);
	sync();
	syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART2, motivo);
	klog("reboot falhou: %d\n", errno);
}

int main(int argc, char **argv, char **envp)
{
	char *args[] = { "/init", NULL };
	enum acao a;

	(void)argc;
	(void)argv;
	mkdir("/dev", 0755);
	mkdir("/proc", 0555);
	mkdir("/sys", 0555);
	mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
	mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	klog("ShitBootloader iniciado\n");

	vibrar(60);
	a = escolher();
	salvar_logs();

	if (a == RECOVERY)
		reiniciar("recovery");
	else if (a == DOWNLOAD)
		reiniciar("download");

	klog("modo seguro: %s no mesmo kernel\n", INIT_ANDROID);
	if (kmsg >= 0)
		close(kmsg);
	umount2("/sys", MNT_DETACH);
	umount2("/proc", MNT_DETACH);
	umount2("/dev", MNT_DETACH);
	execve(INIT_ANDROID, args, envp);

	/* Sem init do Android não há boot: volta ao recovery para o usuário poder reparar. */
	mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	klog("execve(%s) falhou: %d\n", INIT_ANDROID, errno);
	reiniciar("recovery");
	for (;;)
		pause();
}
