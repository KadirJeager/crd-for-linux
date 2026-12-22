#include "fifo_yazici.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t simdi_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static void uyu_ms(int ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000,
		.tv_nsec = (long)(ms % 1000) * 1000000L,
	};
	nanosleep(&ts, NULL);
}

static void kare_doldur(uint8_t *buf, size_t kare_sayisi, uint16_t baslangic)
{
	for (size_t i = 0; i < kare_sayisi; i++) {
		uint16_t l = (uint16_t)(baslangic + i);
		uint16_t r = (uint16_t)(~l);
		buf[i * 4 + 0] = (uint8_t)(l & 0xffu);
		buf[i * 4 + 1] = (uint8_t)((l >> 8) & 0xffu);
		buf[i * 4 + 2] = (uint8_t)(r & 0xffu);
		buf[i * 4 + 3] = (uint8_t)((r >> 8) & 0xffu);
	}
}

static int kare_dogrula(const uint8_t *buf, size_t bayt, size_t *kare_sayisi_cikti)
{
	if ((bayt % 4u) != 0u) {
		fprintf(stderr, "hiza bozuldu: %zu bayt 4'ün katı değil\n", bayt);
		return -1;
	}
	size_t kare = bayt / 4u;
	uint16_t onceki = 0;
	for (size_t i = 0; i < kare; i++) {
		uint16_t l = (uint16_t)buf[i * 4 + 0] | ((uint16_t)buf[i * 4 + 1] << 8);
		uint16_t r = (uint16_t)buf[i * 4 + 2] | ((uint16_t)buf[i * 4 + 3] << 8);
		if (r != (uint16_t)(~l)) {
			fprintf(stderr, "çift kanal bozuldu (kare %zu): L=0x%04x R=0x%04x\n",
				i, l, r);
			return -1;
		}
		if (i > 0 && l != (uint16_t)(onceki + 1u)) {
			fprintf(stderr, "sıra atladı (kare %zu): önce=0x%04x şimdi=0x%04x\n",
				i, onceki, l);
			return -1;
		}
		onceki = l;
	}
	*kare_sayisi_cikti = kare;
	return 0;
}

static ssize_t fifo_dren(int rfd, uint8_t *cikti, size_t hedef_min, int timeout_ms)
{
	size_t toplam = 0;
	uint64_t son = simdi_ms() + (uint64_t)timeout_ms;

	while (toplam < hedef_min && simdi_ms() < son) {
		ssize_t r = read(rfd, cikti + toplam, 262144u - toplam);
		if (r > 0) {
			toplam += (size_t)r;
			if (toplam >= 262144u) {
				break;
			}
		} else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			uyu_ms(5);
		} else {
			break;
		}
	}
	return (ssize_t)toplam;
}

int main(void)
{
	char tmpdir[] = "/tmp/crd-ses-test-XXXXXX";
	if (!mkdtemp(tmpdir)) {
		perror("mkdtemp");
		return 1;
	}
	char fifo_yolu[512];
	snprintf(fifo_yolu, sizeof(fifo_yolu), "%s/fifo", tmpdir);
	if (mkfifo(fifo_yolu, 0600) < 0) {
		perror("mkfifo");
		rmdir(tmpdir);
		return 1;
	}

	static fifo_yazici_t y;
	if (fifo_yazici_baslat(&y, fifo_yolu) < 0) {
		perror("fifo_yazici_baslat");
		unlink(fifo_yolu);
		rmdir(tmpdir);
		return 1;
	}

	uint8_t blok[4096];
	uint8_t okunan[262144];
	int basarisiz = 0;

	/* 1. Okuyucu yok (ENXIO): 128 KB bas, bloklanmadan ve çökmeden dön. */
	kare_doldur(blok, sizeof(blok) / 4u, 1);
	uint64_t t0 = simdi_ms();
	for (int i = 0; i < 32; i++) {
		fifo_yazici_it(&y, blok, sizeof(blok));
	}
	uint64_t dt = simdi_ms() - t0;
	if (dt >= 50) {
		fprintf(stderr, "FAIL test1 (ENXIO): %lu ms sürdü\n", (unsigned long)dt);
		basarisiz = 1;
	} else {
		printf("PASS test1 (ENXIO bloklanmama): %lu ms\n", (unsigned long)dt);
	}
	uyu_ms(120);

	/* 2. Okuyucu açık ama okumuyor (CRD idle): 512 KB bas, bloklanmadan dön. */
	int rfd = open(fifo_yolu, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (rfd < 0) {
		perror("open rfd test2");
		basarisiz = 1;
		goto cikis;
	}
	t0 = simdi_ms();
	for (int i = 0; i < 128; i++) {
		fifo_yazici_it(&y, blok, sizeof(blok));
	}
	dt = simdi_ms() - t0;
	if (dt >= 50) {
		fprintf(stderr, "FAIL test2 (okumayan okuyucu): %lu ms sürdü\n",
			(unsigned long)dt);
		basarisiz = 1;
	} else {
		printf("PASS test2 (okumayan okuyucu bloklanmama): %lu ms\n",
		       (unsigned long)dt);
	}
	/* FIFO + tampon içindeki eski veriyi boşalt ki test3 temiz başlasın. */
	uyu_ms(120);
	while (read(rfd, okunan, sizeof(okunan)) > 0) {
	}
	close(rfd);
	uyu_ms(150);

	/* 3. Aktif okuyucu: 4-bayt hizalı ardışık stereo kareleri eksiksiz doğrula. */
	rfd = open(fifo_yolu, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (rfd < 0) {
		perror("open rfd test3");
		basarisiz = 1;
		goto cikis;
	}
	uyu_ms(130); /* Yazıcının FIFO'yu açmasını bekle */

	uint16_t sayac = 100;
	size_t beklenen_bayt = 0;
	for (int i = 0; i < 8; i++) {
		kare_doldur(blok, 1024, sayac);
		sayac = (uint16_t)(sayac + 1024u);
		fifo_yazici_it(&y, blok, 4096);
		beklenen_bayt += 4096;
	}
	ssize_t alinan = fifo_dren(rfd, okunan, beklenen_bayt, 1000);
	size_t kare_n = 0;
	if (alinan != (ssize_t)beklenen_bayt || kare_dogrula(okunan, (size_t)alinan, &kare_n) < 0) {
		fprintf(stderr, "FAIL test3 (aktif okuyucu): alinan=%zd beklenen=%zu\n",
			alinan, beklenen_bayt);
		basarisiz = 1;
	} else {
		printf("PASS test3 (aktif okuyucu hiza/sıra): %zu kare doğrulandı\n", kare_n);
	}

	/* 4. EPIPE sonrası toparlanma: okuyucuyu kapat, veri it, yeniden aç ve oku. */
	close(rfd);
	kare_doldur(blok, 1024, 5000);
	for (int i = 0; i < 4; i++) {
		fifo_yazici_it(&y, blok, 4096);
	}
	uyu_ms(150);

	rfd = open(fifo_yolu, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (rfd < 0) {
		perror("open rfd test4");
		basarisiz = 1;
		goto cikis;
	}
	uyu_ms(130);
	while (read(rfd, okunan, sizeof(okunan)) > 0) {
	}

	kare_doldur(blok, 512, 9000);
	fifo_yazici_it(&y, blok, 2048);
	alinan = fifo_dren(rfd, okunan, 2048, 1000);
	if (alinan != 2048 || kare_dogrula(okunan, (size_t)alinan, &kare_n) < 0) {
		fprintf(stderr, "FAIL test4 (EPIPE toparlanma): alinan=%zd beklenen=2048\n",
			alinan);
		basarisiz = 1;
	} else {
		uint16_t ilk_l = (uint16_t)okunan[0] | ((uint16_t)okunan[1] << 8);
		if (ilk_l != 9000) {
			fprintf(stderr, "FAIL test4: ilk kare 9000 değil (%u)\n", ilk_l);
			basarisiz = 1;
		} else {
			printf("PASS test4 (EPIPE sonrası toparlanma): %zu taze kare alındı\n",
			       kare_n);
		}
	}
	close(rfd);

cikis:
	fifo_yazici_durdur(&y);
	unlink(fifo_yolu);
	rmdir(tmpdir);
	return basarisiz ? 1 : 0;
}
