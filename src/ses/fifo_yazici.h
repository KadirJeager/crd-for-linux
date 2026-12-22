#ifndef CRD_SES_FIFO_YAZICI_H
#define CRD_SES_FIFO_YAZICI_H

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

/* 2'nin kuvveti, 4-bayt (s16le stereo) hizalı sabit halka tampon. */
#define FIFO_YAZICI_KAPASITE    262144u
#define FIFO_YAZICI_MASKE       (FIFO_YAZICI_KAPASITE - 1u)
#define FIFO_YAZICI_TASMA_ESIGI 32768u
#define FIFO_YAZICI_TAZE_HEDEF  8192u
#define FIFO_YAZICI_DILIM_MAX   4096u

typedef struct {
	uint8_t tampon[FIFO_YAZICI_KAPASITE];
	_Atomic size_t head;
	_Atomic size_t tail;
	_Atomic uint64_t dusurulen_bayt;
	_Atomic uint64_t yazilan_bayt;
	_Atomic int dur;
	int evfd;
	int stop_evfd;
	int baslatildi;
	pthread_t isci;
	char fifo_yolu[PATH_MAX];
} fifo_yazici_t;

/* Yazıcı iş parçacığını başlatır; başarıda 0, hatada -1 döner. */
int fifo_yazici_baslat(fifo_yazici_t *y, const char *fifo_yolu);

/* RT-güvenli, kilitsiz, bloklamayan veri ekleme (yalnız 4-bayt hizalı tam kareler). */
void fifo_yazici_it(fifo_yazici_t *y, const uint8_t *veri, size_t bayt);

/* Yazıcı iş parçacığını temiz biçimde durdurur ve tanımlayıcıları kapatır. */
void fifo_yazici_durdur(fifo_yazici_t *y);

#endif
