#include "fifo_yazici.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

static void eventfd_bosalt(int fd)
{
	uint64_t v;

	while (read(fd, &v, sizeof(v)) == (ssize_t)sizeof(v)) {
		/* Boşalt */
	}
}

static void eventfd_uyandir(int fd)
{
	uint64_t bir = 1;

	if (write(fd, &bir, sizeof(bir)) < 0) {
		/* EAGAIN veya kapanmış fd: RT yolunda yok say */
	}
}

static void tampon_atla_ve_say(fifo_yazici_t *y, size_t t, size_t yeni_t)
{
	atomic_store_explicit(&y->tail, yeni_t, memory_order_release);
	if (yeni_t > t) {
		atomic_fetch_add_explicit(&y->dusurulen_bayt, (uint64_t)(yeni_t - t),
					  memory_order_relaxed);
	}
}

static void *yazici_dongu(void *arg)
{
	fifo_yazici_t *y = arg;
	int fifo_fd = -1;

	while (!atomic_load_explicit(&y->dur, memory_order_acquire)) {
		if (fifo_fd < 0) {
			fifo_fd = open(y->fifo_yolu, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
			if (fifo_fd < 0) {
				size_t t = atomic_load_explicit(&y->tail, memory_order_relaxed);
				size_t h = atomic_load_explicit(&y->head, memory_order_acquire);
				tampon_atla_ve_say(y, t, h);

				struct pollfd pfd = {
					.fd = y->stop_evfd,
					.events = POLLIN,
				};
				(void)poll(&pfd, 1, 100);
				continue;
			}
		}

		eventfd_bosalt(y->evfd);

		size_t t = atomic_load_explicit(&y->tail, memory_order_relaxed);
		size_t h = atomic_load_explicit(&y->head, memory_order_acquire);
		size_t kullanilan = h - t;

		if (kullanilan == 0) {
			struct pollfd pfds[2] = {
				{ .fd = y->evfd, .events = POLLIN },
				{ .fd = y->stop_evfd, .events = POLLIN },
			};
			(void)poll(pfds, 2, 100);
			continue;
		}

		size_t idx = t & FIFO_YAZICI_MASKE;
		size_t n = kullanilan;
		size_t sinir = FIFO_YAZICI_KAPASITE - idx;
		if (n > sinir) {
			n = sinir;
		}
		if (n > FIFO_YAZICI_DILIM_MAX) {
			n = FIFO_YAZICI_DILIM_MAX;
		}

		ssize_t r = write(fifo_fd, y->tampon + idx, n);
		if (r > 0) {
			atomic_store_explicit(&y->tail, t + (size_t)r, memory_order_release);
			atomic_fetch_add_explicit(&y->yazilan_bayt, (uint64_t)r,
						  memory_order_relaxed);
			continue;
		}

		if (r < 0 && errno == EINTR) {
			continue;
		}

		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			/* Okuyucu FIFO'yu açık tutuyor ama tüketmiyor: eski veriyi kırp. */
			h = atomic_load_explicit(&y->head, memory_order_acquire);
			if ((t & 3u) == 0u && (h - t) > FIFO_YAZICI_TASMA_ESIGI) {
				size_t yeni_t = h - FIFO_YAZICI_TAZE_HEDEF;
				tampon_atla_ve_say(y, t, yeni_t);
			}

			struct pollfd pfds[2] = {
				{ .fd = fifo_fd, .events = POLLOUT },
				{ .fd = y->stop_evfd, .events = POLLIN },
			};
			int pr = poll(pfds, 2, 50);
			if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
				close(fifo_fd);
				fifo_fd = -1;
			}
			continue;
		}

		/* EPIPE veya başka bir yazma hatası: kapatıp yeniden açmayı dene. */
		close(fifo_fd);
		fifo_fd = -1;
	}

	if (fifo_fd >= 0) {
		close(fifo_fd);
	}
	return NULL;
}

int fifo_yazici_baslat(fifo_yazici_t *y, const char *fifo_yolu)
{
	if (!y || !fifo_yolu || fifo_yolu[0] == '\0') {
		return -1;
	}
	if (strlen(fifo_yolu) >= sizeof(y->fifo_yolu)) {
		errno = ENAMETOOLONG;
		return -1;
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGPIPE, &sa, NULL) < 0) {
		return -1;
	}

	memset(y, 0, sizeof(*y));
	y->evfd = -1;
	y->stop_evfd = -1;
	atomic_init(&y->head, 0);
	atomic_init(&y->tail, 0);
	atomic_init(&y->dusurulen_bayt, 0);
	atomic_init(&y->yazilan_bayt, 0);
	atomic_init(&y->dur, 0);
	snprintf(y->fifo_yolu, sizeof(y->fifo_yolu), "%s", fifo_yolu);

	y->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (y->evfd < 0) {
		return -1;
	}
	y->stop_evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (y->stop_evfd < 0) {
		close(y->evfd);
		y->evfd = -1;
		return -1;
	}

	int err = pthread_create(&y->isci, NULL, yazici_dongu, y);
	if (err != 0) {
		close(y->stop_evfd);
		close(y->evfd);
		y->stop_evfd = -1;
		y->evfd = -1;
		errno = err;
		return -1;
	}
	y->baslatildi = 1;
	return 0;
}

void fifo_yazici_it(fifo_yazici_t *y, const uint8_t *veri, size_t bayt)
{
	if (!y || !veri) {
		return;
	}
	bayt &= ~(size_t)3u;
	if (bayt == 0) {
		return;
	}

	size_t h = atomic_load_explicit(&y->head, memory_order_relaxed);
	size_t t = atomic_load_explicit(&y->tail, memory_order_acquire);
	size_t kullanilan = h - t;
	if (kullanilan >= FIFO_YAZICI_KAPASITE || (FIFO_YAZICI_KAPASITE - kullanilan) < bayt) {
		atomic_fetch_add_explicit(&y->dusurulen_bayt, (uint64_t)bayt,
					  memory_order_relaxed);
		return;
	}

	size_t idx = h & FIFO_YAZICI_MASKE;
	size_t ilk = FIFO_YAZICI_KAPASITE - idx;
	if (ilk >= bayt) {
		memcpy(y->tampon + idx, veri, bayt);
	} else {
		memcpy(y->tampon + idx, veri, ilk);
		memcpy(y->tampon, veri + ilk, bayt - ilk);
	}

	atomic_store_explicit(&y->head, h + bayt, memory_order_release);
	eventfd_uyandir(y->evfd);
}

void fifo_yazici_durdur(fifo_yazici_t *y)
{
	if (!y) {
		return;
	}
	atomic_store_explicit(&y->dur, 1, memory_order_release);
	if (y->stop_evfd >= 0) {
		eventfd_uyandir(y->stop_evfd);
	}
	if (y->evfd >= 0) {
		eventfd_uyandir(y->evfd);
	}
	if (y->baslatildi) {
		(void)pthread_join(y->isci, NULL);
		y->baslatildi = 0;
	}
	if (y->stop_evfd >= 0) {
		close(y->stop_evfd);
		y->stop_evfd = -1;
	}
	if (y->evfd >= 0) {
		close(y->evfd);
		y->evfd = -1;
	}
}
