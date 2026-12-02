#include "capture.h"
#include "cikti.h"
#include "cursor_theme.h"

#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "zkde-screencast-unstable-v1-client-protocol.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

/* Üst sınır 30 kare/sn, kasıtlı olarak sabit.
 * Uzak masaüstü görüntüyü saniyede yaklaşık 30 kare taşır. Çıkışın her
 * karesini tam çözünürlükte 10 bit kopyalamak bant genişliğini katlar,
 * uzak görüntüyü iyileştirmez. Aralık çalışma anında değişmez. */
#define CRD_CAPTURE_MAX_FPS 30
#define CRD_CAPTURE_INTERVAL_NS (1000000000L / CRD_CAPTURE_MAX_FPS)

/* Biçim pazarlığının alt ve üst sınırı. Alt sınır, konağın 1×1 teklifini
 * aralık dışında bırakır. Üst sınır 8K'dır; bu makinenin çıkış modu değil. */
#define CRD_CAPTURE_MIN_W 320
#define CRD_CAPTURE_MIN_H 240
#define CRD_CAPTURE_MAX_W 7680
#define CRD_CAPTURE_MAX_H 4320

#define CURSOR_MAX 256
#define MAX_FORMATS 16
#define MAX_OUTPUTS 16
#define MAX_DAMAGE_RECTS 16
#define MAX_BUF_CACHE 8
#define MAX_HOST_PINS (MAX_OUTPUTS * 2)

/* spa 1.6 meta.h bayrağı sayı olarak bırakır. Bit 0 imleci gizler. */
#define CRD_CURSOR_FLAG_HIDDEN (1u << 0)

struct crd_rect {
	int32_t x, y, w, h;
};

struct capture_stream;

struct plane {
	struct capture_stream *owner;
	struct ext_image_copy_capture_session_v1 *session;
	struct ext_image_copy_capture_frame_v1 *frame;
	struct wl_shm_pool *pool;
	struct wl_buffer *buffer;
	uint8_t *map;
	size_t map_size;
	int stride;
	uint32_t width, height;
	uint32_t formats[MAX_FORMATS];
	int nformats;
	uint32_t format;
	int batch_open;
	int have_constraints;
	int busy;
	int stopped;
	int is_cursor;
	int buffer_valid;
	uint32_t transform;
	int64_t pts;
	struct crd_rect dmg[MAX_DAMAGE_RECTS];
	int ndmg;
	int dmg_overflow;
};

struct output_info {
	struct wl_output *output;
	int32_t x, y, width, height, scale, refresh;
	int have_mode;
	char name[128];
};

struct cursor_pub {
	int inside;
	int have_bitmap;
	int32_t x, y, hx, hy;
	uint32_t spa;
	uint32_t serial;
	int w, h, stride;
	uint8_t pixels[CURSOR_MAX * CURSOR_MAX * 4];
};

struct pw_buf_cache {
	const void *buf;
	uint64_t gen;
	int w, h;
	uint32_t fmt;
};

struct capture_stream {
	int index;
	int active;
	struct output_info *chosen;
	char node_name[160];
	char output_name[128];
	char output_desc[256];
	int32_t logical_x, logical_y, logical_w, logical_h;
	int32_t cap_w, cap_h;

	struct ext_image_capture_source_v1 *source;
	struct ext_image_copy_capture_cursor_session_v1 *cursor_session;
	struct zkde_screencast_stream_unstable_v1 *kwin_stream;
	int kwin_state; /* 0 bekliyor, 1 oluştu, -1 başarısız/kapandı */

	struct plane screen;
	struct plane cursor_plane;
	int hot_x, hot_y;

	uint8_t *front;
	uint8_t *back;
	uint8_t cursor_scratch[CURSOR_MAX * CURSOR_MAX * 4];
	struct cursor_pub cursor;
	int have_frame;
	int64_t frame_pts;
	uint64_t frame_gen;
	struct crd_rect pending_dmg[MAX_DAMAGE_RECTS];
	int pending_ndmg;
	int force_full_damage;
	char source_format[32];

	/* İç bellek her zaman BGRx. Akış biçimini konak pazarlıkta seçer. */
	uint32_t spa_format;
	uint32_t out_format;
	/* İstemcinin istediği akış boyutu. Panel modu kalır; kare buna ölçeklenir. */
	uint32_t out_w;
	uint32_t out_h;
	uint32_t buf_w;
	uint32_t buf_h;
	int32_t linked_w;
	int32_t linked_h;

	struct crd_stream_info info;

	struct pw_stream *stream;
	struct spa_hook stream_hook;
	uint32_t pw_node_id;
	char object_serial[32];
	uint32_t frame_seq;
	struct pw_buf_cache buf_cache[MAX_BUF_CACHE];
	int theme_logged;
	int small_logged;

	int lut_src_w;
	int lut_dst_w;
	int *lut_x0;
	int *lut_x1;
	int *lut_wx;
};

struct host_pin {
	uint32_t host_id;
	int stream_idx;
};

static struct {
	int running;
	int fatal;
	const char *fatal_msg;
	int stop;

	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct ext_output_image_capture_source_manager_v1 *src_mgr;
	struct ext_image_copy_capture_manager_v1 *cap_mgr;
	/* KWin yolu: ext-image-copy-capture yoksa zkde_screencast. KWin akışı
	   kendisi yayımlar; bu süreç düğüm açmaz, kare kopyalamaz. */
	struct zkde_screencast_unstable_v1 *kwin_sc;
	int kwin;

	struct output_info outputs[MAX_OUTPUTS];
	int noutputs;
	int output_overflow;

	struct capture_stream *streams[MAX_OUTPUTS];
	int nstreams;
	int nalloc;

	struct pw_thread_loop *pw_loop;
	struct pw_context *pw_context;
	struct pw_core *pw_core;
	struct pw_stream *probe;
	struct spa_hook probe_hook;
	int probe_state;
	char probe_error[160];
	struct pw_registry *reg;
	struct spa_hook reg_hook;
	struct pw_metadata *defmeta;
	struct spa_hook meta_hook;
	struct host_pin pins[MAX_HOST_PINS];
	int npins;

	int timerfd;
	pthread_t thread;
	int thread_started;
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int sync_ready;
	char connected_wl[108];
	unsigned int tick_count;
	int scale_dirty;
} g;

static void (*g_layout_change_cb)(void);

void capture_set_layout_change_cb(void (*cb)(void))
{
	g_layout_change_cb = cb;
}

static void notify_layout_change(void)
{
	if (g_layout_change_cb)
		g_layout_change_cb();
}

static int32_t stream_cap_w(const struct capture_stream *s)
{
	return s->cap_w > 0 ? s->cap_w : s->info.width;
}

static int32_t stream_cap_h(const struct capture_stream *s)
{
	return s->cap_h > 0 ? s->cap_h : s->info.height;
}

static void log_err(const char *msg)
{
	fprintf(stderr, "crd-capture: %s\n", msg);
}

static int wait_all_frames(int timeout_ms)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += timeout_ms / 1000;
	ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	for (;;) {
		int all_ready = g.nstreams > 0;
		for (int i = 0; i < g.nstreams; i++) {
			if (!g.streams[i] || !g.streams[i]->have_frame) {
				all_ready = 0;
				break;
			}
		}
		if (all_ready && !g.fatal)
			return 0;
		if (g.fatal)
			return -1;
		if (pthread_cond_timedwait(&g.cv, &g.mu, &ts) == ETIMEDOUT)
			return -1;
	}
}

static void set_fatal(const char *msg)
{
	pthread_mutex_lock(&g.mu);
	if (!g.fatal_msg)
		g.fatal_msg = msg;
	g.fatal = 1;
	pthread_cond_broadcast(&g.cv);
	pthread_mutex_unlock(&g.mu);
	log_err(msg);
}

static const char *shm_format_name(uint32_t format)
{
	switch (format) {
	case WL_SHM_FORMAT_XBGR2101010: return "XBGR2101010";
	case WL_SHM_FORMAT_ABGR2101010: return "ABGR2101010";
	case WL_SHM_FORMAT_XRGB2101010: return "XRGB2101010";
	case WL_SHM_FORMAT_ARGB2101010: return "ARGB2101010";
	case WL_SHM_FORMAT_ARGB8888: return "ARGB8888";
	case WL_SHM_FORMAT_XRGB8888: return "XRGB8888";
	case WL_SHM_FORMAT_ABGR8888: return "ABGR8888";
	case WL_SHM_FORMAT_XBGR8888: return "XBGR8888";
	default: return NULL;
	}
}

/* XBGR2101010 / ABGR2101010, little-endian sözcük: bit 0-9 R, 10-19 G, 20-29 B.
 * 8 bit, 10 bitin üst bitleridir. */
static void convert_10(const uint8_t *src, int src_stride, uint8_t *dst,
		       int dst_stride, int width, int height, int bgr)
{
	int y, x;

	for (y = 0; y < height; y++) {
		const uint8_t *s = src + (size_t)y * (size_t)src_stride;
		uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
		for (x = 0; x < width; x++) {
			uint32_t p = (uint32_t)s[0] | ((uint32_t)s[1] << 8) |
				     ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24);
			uint8_t r = (uint8_t)((p & 0x3ffu) >> 2);
			uint8_t g8 = (uint8_t)(((p >> 10) & 0x3ffu) >> 2);
			uint8_t b = (uint8_t)(((p >> 20) & 0x3ffu) >> 2);

			if (bgr) {
				d[0] = b;
				d[1] = g8;
				d[2] = r;
			} else {
				d[0] = r;
				d[1] = g8;
				d[2] = b;
			}
			d[3] = 0xff;
			s += 4;
			d += 4;
		}
	}
}

static void copy_rows(const uint8_t *src, int src_stride,
		      uint8_t *dst, int dst_stride,
		      int width, int height)
{
	int y;
	size_t row = (size_t)width * 4;

	for (y = 0; y < height; y++)
		memcpy(dst + (size_t)y * (size_t)dst_stride,
		       src + (size_t)y * (size_t)src_stride, row);
}

/* wl_shm ARGB8888 belleği B,G,R,A'dır; SPA_VIDEO_FORMAT_BGRA ile aynı dizilim. */
static int cursor_spa_format(uint32_t shm, uint32_t *spa, int *tenbit)
{
	*tenbit = 0;
	switch (shm) {
	case WL_SHM_FORMAT_ARGB8888: *spa = SPA_VIDEO_FORMAT_BGRA; return 0;
	case WL_SHM_FORMAT_XRGB8888: *spa = SPA_VIDEO_FORMAT_BGRx; return 0;
	case WL_SHM_FORMAT_ABGR8888: *spa = SPA_VIDEO_FORMAT_RGBA; return 0;
	case WL_SHM_FORMAT_XBGR8888: *spa = SPA_VIDEO_FORMAT_RGBx; return 0;
	case WL_SHM_FORMAT_XBGR2101010:
	case WL_SHM_FORMAT_ABGR2101010:
		*spa = SPA_VIDEO_FORMAT_RGBx;
		*tenbit = 1;
		return 0;
	default:
		return -1;
	}
}

static void plane_note_event(struct plane *p)
{
	if (!p->batch_open) {
		p->batch_open = 1;
		p->nformats = 0;
	}
}

static void plane_add_format(struct plane *p, uint32_t format)
{
	int i;

	plane_note_event(p);
	for (i = 0; i < p->nformats; i++) {
		if (p->formats[i] == format)
			return;
	}
	if (p->nformats < MAX_FORMATS)
		p->formats[p->nformats++] = format;
}

#define FORMAT_NONE 0xffffffffu

static uint32_t pick_screen_format(struct plane *p)
{
	int i;

	for (i = 0; i < p->nformats; i++) {
		if (p->formats[i] == WL_SHM_FORMAT_XBGR2101010)
			return WL_SHM_FORMAT_XBGR2101010;
	}
	for (i = 0; i < p->nformats; i++) {
		if (p->formats[i] == WL_SHM_FORMAT_ABGR2101010)
			return WL_SHM_FORMAT_ABGR2101010;
	}
	for (i = 0; i < p->nformats; i++) {
		if (p->formats[i] == WL_SHM_FORMAT_XRGB8888)
			return WL_SHM_FORMAT_XRGB8888;
	}
	for (i = 0; i < p->nformats; i++) {
		if (p->formats[i] == WL_SHM_FORMAT_ARGB8888)
			return WL_SHM_FORMAT_ARGB8888;
	}
	return FORMAT_NONE;
}

static uint32_t pick_cursor_format(struct plane *p)
{
	static const uint32_t prefer[] = {
		WL_SHM_FORMAT_ARGB8888,
		WL_SHM_FORMAT_XRGB8888,
		WL_SHM_FORMAT_ABGR8888,
		WL_SHM_FORMAT_XBGR8888,
		WL_SHM_FORMAT_XBGR2101010,
		WL_SHM_FORMAT_ABGR2101010,
	};
	size_t n = sizeof prefer / sizeof prefer[0];
	size_t i;
	int j;

	for (i = 0; i < n; i++) {
		for (j = 0; j < p->nformats; j++) {
			if (p->formats[j] == prefer[i])
				return prefer[i];
		}
	}
	return FORMAT_NONE;
}

static void plane_destroy_buffer(struct plane *p)
{
	if (p->buffer) {
		wl_buffer_destroy(p->buffer);
		p->buffer = NULL;
	}
	if (p->pool) {
		wl_shm_pool_destroy(p->pool);
		p->pool = NULL;
	}
	if (p->map) {
		munmap(p->map, p->map_size);
		p->map = NULL;
		p->map_size = 0;
	}
	p->buffer_valid = 0;
}

static int plane_build(struct plane *p)
{
	uint32_t format;
	size_t stride, bytes;
	int fd;
	struct capture_stream *s = p->owner;

	if (!p->have_constraints)
		return 0;
	format = p->is_cursor ? pick_cursor_format(p) : pick_screen_format(p);
	if (format == FORMAT_NONE) {
		int i;
		fprintf(stderr, "crd-capture: %s için shm biçimi yok (%d adet)\n",
			p->is_cursor ? "imleç" : "ekran", p->nformats);
		for (i = 0; i < p->nformats; i++) {
			uint32_t f = p->formats[i];
			fprintf(stderr, "crd-capture: biçim 0x%08x %c%c%c%c\n", f,
				(int)(f & 0xff), (int)((f >> 8) & 0xff),
				(int)((f >> 16) & 0xff), (int)((f >> 24) & 0xff));
		}
		fprintf(stderr, "crd-capture: boyut %ux%u\n", p->width, p->height);
		return p->is_cursor ? 0 : -1;
	}
	if (p->width == 0 || p->height == 0)
		return 0;
	if (p->is_cursor && (p->width > CURSOR_MAX || p->height > CURSOR_MAX)) {
		log_err("imleç arabelleği üst sınırın üzerinde, bitmap atlanıyor");
		return 0;
	}
	if (p->buffer && p->format == format &&
	    p->map_size == (size_t)p->stride * p->height &&
	    (uint32_t)(p->stride / 4) == p->width)
		return 0;

	plane_destroy_buffer(p);
	stride = (size_t)p->width * 4;
	bytes = stride * p->height;
	fd = memfd_create(p->is_cursor ? "crd-cursor" : "crd-frame", MFD_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "crd-capture: memfd: %s\n", strerror(errno));
		return -1;
	}
	if (ftruncate(fd, (off_t)bytes) < 0) {
		fprintf(stderr, "crd-capture: ftruncate: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	p->map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p->map == MAP_FAILED) {
		fprintf(stderr, "crd-capture: mmap: %s\n", strerror(errno));
		p->map = NULL;
		close(fd);
		return -1;
	}
	p->map_size = bytes;
	p->stride = (int)stride;
	p->pool = wl_shm_create_pool(g.shm, fd, (int32_t)bytes);
	close(fd);
	if (!p->pool) {
		log_err("wl_shm havuzu kurulamadı");
		return -1;
	}
	p->buffer = wl_shm_pool_create_buffer(p->pool, 0, (int32_t)p->width,
					      (int32_t)p->height, (int32_t)stride, format);
	if (!p->buffer) {
		log_err("wl_buffer kurulamadı");
		return -1;
	}
	p->format = format;
	p->buffer_valid = 0;
	if (!p->is_cursor && s) {
		const char *name = shm_format_name(format);
		snprintf(s->source_format, sizeof s->source_format, "%s",
			 name ? name : "unknown");
		/* Panel 10 bit olsa da iç bellek BGRx kalır. PipeWire biçimini
		   konak seçer; tek Id verilirse konak listeyi tüketir ve akış ölür. */
		s->spa_format = SPA_VIDEO_FORMAT_BGRx;
		fprintf(stderr,
			"crd-capture: [%s] kaynak %s, akış seçenekleri BGRx BGRA RGBx RGBA\n",
			s->output_name[0] ? s->output_name : "?", s->source_format);
	}
	return 0;
}

/* XRGB8888 / ARGB8888 belleği B,G,R,(A|X). Akış BGRx; dolgu baytı 0xff. */
static void copy_bgrx(const uint8_t *src, int src_stride, uint8_t *dst,
		      int dst_stride, int width, int height)
{
	int y, x;

	for (y = 0; y < height; y++) {
		const uint8_t *s = src + (size_t)y * (size_t)src_stride;
		uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
		for (x = 0; x < width; x++) {
			d[0] = s[0];
			d[1] = s[1];
			d[2] = s[2];
			d[3] = 0xff;
			s += 4;
			d += 4;
		}
	}
}

static void merge_rect_into(struct crd_rect *dst, const struct crd_rect *src)
{
	int32_t x0 = dst->x < src->x ? dst->x : src->x;
	int32_t y0 = dst->y < src->y ? dst->y : src->y;
	int32_t rx1 = dst->x + dst->w;
	int32_t sx1 = src->x + src->w;
	int32_t ry1 = dst->y + dst->h;
	int32_t sy1 = src->y + src->h;
	int32_t x1 = rx1 > sx1 ? rx1 : sx1;
	int32_t y1 = ry1 > sy1 ? ry1 : sy1;

	dst->x = x0;
	dst->y = y0;
	dst->w = x1 - x0;
	dst->h = y1 - y0;
}

static void accumulate_damage_locked(struct capture_stream *s, const struct plane *p)
{
	if (p->dmg_overflow || p->ndmg == 0) {
		s->force_full_damage = 1;
		s->pending_ndmg = 0;
		return;
	}
	if (s->force_full_damage)
		return;
	for (int i = 0; i < p->ndmg; i++) {
		if (s->pending_ndmg < MAX_DAMAGE_RECTS) {
			s->pending_dmg[s->pending_ndmg++] = p->dmg[i];
		} else {
			struct crd_rect box = s->pending_dmg[0];
			for (int j = 1; j < s->pending_ndmg; j++)
				merge_rect_into(&box, &s->pending_dmg[j]);
			for (int j = i; j < p->ndmg; j++)
				merge_rect_into(&box, &p->dmg[j]);
			s->pending_dmg[0] = box;
			s->pending_ndmg = 1;
			break;
		}
	}
}

static void publish_screen(struct plane *p)
{
	struct capture_stream *s = p->owner;
	uint8_t *swap;

	if (!s || !s->active)
		return;
	if (p->width != (uint32_t)s->cap_w || p->height != (uint32_t)s->cap_h)
		return;
	if (p->format == WL_SHM_FORMAT_XBGR2101010 ||
	    p->format == WL_SHM_FORMAT_ABGR2101010)
		convert_10(p->map, p->stride, s->back, s->cap_w * 4,
			   s->cap_w, s->cap_h, 1);
	else if (p->format == WL_SHM_FORMAT_XRGB8888 ||
		 p->format == WL_SHM_FORMAT_ARGB8888)
		copy_bgrx(p->map, p->stride, s->back, s->cap_w * 4,
			  s->cap_w, s->cap_h);
	else
		return;
	p->buffer_valid = 1;
	pthread_mutex_lock(&g.mu);
	swap = s->front;
	s->front = s->back;
	s->back = swap;
	s->frame_pts = p->pts;
	s->frame_gen++;
	accumulate_damage_locked(s, p);
	s->have_frame = 1;
	pthread_cond_broadcast(&g.cv);
	pthread_mutex_unlock(&g.mu);
}

static int bytes_all_zero(const uint8_t *px, int stride, int height)
{
	int y, x;

	for (y = 0; y < height; y++) {
		const uint8_t *row = px + (size_t)y * (size_t)stride;
		for (x = 0; x < stride; x++) {
			if (row[x])
				return 0;
		}
	}
	return 1;
}

static void publish_cursor(struct plane *p)
{
	struct capture_stream *s = p->owner;
	uint32_t spa = 0;
	int tenbit = 0;
	int stride;
	int used_hx, used_hy;

	if (!s || !s->active)
		return;
	if (cursor_spa_format(p->format, &spa, &tenbit) < 0)
		return;
	if (p->width == 0 || p->height == 0 ||
	    p->width > CURSOR_MAX || p->height > CURSOR_MAX)
		return;
	stride = (int)p->width * 4;
	if (tenbit)
		convert_10(p->map, p->stride, s->cursor_scratch, stride,
			   (int)p->width, (int)p->height, 0);
	else
		copy_rows(p->map, p->stride, s->cursor_scratch, stride,
			  (int)p->width, (int)p->height);

	used_hx = s->hot_x;
	used_hy = s->hot_y;
	/* Hyprland 0.56 tema imlecinde wl_surface olmadığı için kopyayı
	 * saydam temizler. Boyut ve sıcak nokta dolu kalır. Pikseller
	 * hyprcursor temasındaki aynı şekildedir; eşleşmezse son geçerli
	 * imleç bitmap'i korunur. */
	if (bytes_all_zero(s->cursor_scratch, stride, (int)p->height)) {
		if (cursor_theme_copy((int)p->width, (int)p->height, s->hot_x, s->hot_y,
				      s->cursor_scratch, stride, &used_hx, &used_hy) < 0)
			return;
		spa = SPA_VIDEO_FORMAT_BGRA;
		if (!s->theme_logged) {
			fprintf(stderr,
				"crd-capture: [%s] imleç kopyası saydam; hyprcursor %dx%d sıcak nokta %d,%d\n",
				s->output_name[0] ? s->output_name : "?",
				(int)p->width, (int)p->height, used_hx, used_hy);
			s->theme_logged = 1;
		}
	}

	pthread_mutex_lock(&g.mu);
	memcpy(s->cursor.pixels, s->cursor_scratch, (size_t)stride * p->height);
	s->cursor.w = (int)p->width;
	s->cursor.h = (int)p->height;
	s->cursor.stride = stride;
	s->cursor.spa = spa;
	s->cursor.hx = used_hx;
	s->cursor.hy = used_hy;
	s->cursor.have_bitmap = 1;
	s->cursor.serial++;
	if (s->cursor.serial == 0)
		s->cursor.serial = 1;
	pthread_mutex_unlock(&g.mu);
}

static void on_buffer_size(void *data, struct ext_image_copy_capture_session_v1 *session,
			   uint32_t width, uint32_t height)
{
	struct plane *p = data;
	(void)session;
	plane_note_event(p);
	p->width = width;
	p->height = height;
}

static void on_shm_format(void *data, struct ext_image_copy_capture_session_v1 *session,
			  uint32_t format)
{
	(void)session;
	plane_add_format(data, format);
}

static void on_dmabuf_device(void *data, struct ext_image_copy_capture_session_v1 *session,
			     struct wl_array *device)
{
	(void)session;
	(void)device;
	plane_note_event(data);
}

static void on_dmabuf_format(void *data, struct ext_image_copy_capture_session_v1 *session,
			     uint32_t format, struct wl_array *modifiers)
{
	(void)session;
	(void)format;
	(void)modifiers;
	plane_note_event(data);
}

static void on_session_done(void *data, struct ext_image_copy_capture_session_v1 *session)
{
	struct plane *p = data;
	(void)session;
	p->batch_open = 0;
	p->have_constraints = 1;
	if (!p->is_cursor && p->owner && p->owner->cap_w > 0 &&
	    (p->width != (uint32_t)p->owner->cap_w || p->height != (uint32_t)p->owner->cap_h))
		p->stopped = 1;
	if (p->busy)
		return;
	if (plane_build(p) < 0)
		set_fatal(p->is_cursor ? "imleç arabelleği kurulamadı" :
					 "ekran arabelleği kurulamadı");
}

static void on_session_stopped(void *data, struct ext_image_copy_capture_session_v1 *session)
{
	struct plane *p = data;
	(void)session;
	p->stopped = 1;
	if (!p->is_cursor) {
		if (!g.running)
			set_fatal("yakalama oturumu durdu");
		else
			log_err("yakalama oturumu durdu");
	}
}

static const struct ext_image_copy_capture_session_v1_listener session_listener = {
	.buffer_size = on_buffer_size,
	.shm_format = on_shm_format,
	.dmabuf_device = on_dmabuf_device,
	.dmabuf_format = on_dmabuf_format,
	.done = on_session_done,
	.stopped = on_session_stopped,
};

static void on_transform(void *data, struct ext_image_copy_capture_frame_v1 *frame,
			 uint32_t transform)
{
	struct plane *p = data;
	(void)frame;
	p->transform = transform;
}

static void on_damage(void *data, struct ext_image_copy_capture_frame_v1 *frame,
		      int32_t x, int32_t y, int32_t width, int32_t height)
{
	struct plane *p = data;
	int32_t x1, y1, pw, ph;
	(void)frame;

	if (p->is_cursor || p->dmg_overflow || width <= 0 || height <= 0)
		return;
	pw = (int32_t)p->width;
	ph = (int32_t)p->height;
	if (pw <= 0 || ph <= 0)
		return;
	x1 = x + width;
	y1 = y + height;
	if (x < 0) x = 0;
	if (y < 0) y = 0;
	if (x1 > pw) x1 = pw;
	if (y1 > ph) y1 = ph;
	if (x1 <= x || y1 <= y)
		return;
	if (p->ndmg < MAX_DAMAGE_RECTS) {
		p->dmg[p->ndmg].x = x;
		p->dmg[p->ndmg].y = y;
		p->dmg[p->ndmg].w = x1 - x;
		p->dmg[p->ndmg].h = y1 - y;
		p->ndmg++;
	} else {
		p->dmg_overflow = 1;
	}
}

static void on_presentation_time(void *data, struct ext_image_copy_capture_frame_v1 *frame,
				 uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec)
{
	struct plane *p = data;
	(void)frame;
	p->pts = (int64_t)((((uint64_t)tv_sec_hi << 32) | tv_sec_lo) * 1000000000ull + tv_nsec);
}

static void finish_frame(struct plane *p, struct ext_image_copy_capture_frame_v1 *frame)
{
	ext_image_copy_capture_frame_v1_destroy(frame);
	if (p->frame == frame)
		p->frame = NULL;
	p->busy = 0;
	if (p->have_constraints)
		plane_build(p);
}

static void on_frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *frame)
{
	struct plane *p = data;

	if (p->transform != WL_OUTPUT_TRANSFORM_NORMAL) {
		p->buffer_valid = 0;
		finish_frame(p, frame);
		if (!p->is_cursor)
			set_fatal("ekran dönüşümü normal değil");
		return;
	}
	if (p->is_cursor)
		publish_cursor(p);
	else
		publish_screen(p);
	finish_frame(p, frame);
}

static void on_frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *frame,
			    uint32_t reason)
{
	struct plane *p = data;

	p->buffer_valid = 0;
	finish_frame(p, frame);
	if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED ||
	    reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
		if (!p->is_cursor) {
			p->stopped = 1;
			if (!g.running)
				set_fatal("kare kopyası başarısız");
			else
				log_err("kare kopyası başarısız, yeniden bağlanılacak");
		}
	}
}

static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
	.transform = on_transform,
	.damage = on_damage,
	.presentation_time = on_presentation_time,
	.ready = on_frame_ready,
	.failed = on_frame_failed,
};

static void on_cursor_enter(void *data, struct ext_image_copy_capture_cursor_session_v1 *session)
{
	struct capture_stream *s = data;
	(void)session;
	pthread_mutex_lock(&g.mu);
	s->cursor.inside = 1;
	pthread_mutex_unlock(&g.mu);
}

static void on_cursor_leave(void *data, struct ext_image_copy_capture_cursor_session_v1 *session)
{
	struct capture_stream *s = data;
	(void)session;
	pthread_mutex_lock(&g.mu);
	s->cursor.inside = 0;
	pthread_mutex_unlock(&g.mu);
}

static void on_cursor_position(void *data, struct ext_image_copy_capture_cursor_session_v1 *session,
			       int32_t x, int32_t y)
{
	struct capture_stream *s = data;
	(void)session;
	pthread_mutex_lock(&g.mu);
	s->cursor.inside = 1;
	s->cursor.x = x;
	s->cursor.y = y;
	pthread_mutex_unlock(&g.mu);
}

static void on_cursor_hotspot(void *data, struct ext_image_copy_capture_cursor_session_v1 *session,
			      int32_t x, int32_t y)
{
	struct capture_stream *s = data;
	(void)session;
	/* Protokol: sıcak nokta sonraki ready ile geçerlidir. */
	s->hot_x = x;
	s->hot_y = y;
}

static const struct ext_image_copy_capture_cursor_session_v1_listener cursor_listener = {
	.enter = on_cursor_enter,
	.leave = on_cursor_leave,
	.position = on_cursor_position,
	.hotspot = on_cursor_hotspot,
};

static void on_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
			int32_t phys_w, int32_t phys_h, int32_t subpixel,
			const char *make, const char *model, int32_t transform)
{
	struct output_info *o = data;
	(void)output;
	(void)phys_w;
	(void)phys_h;
	(void)subpixel;
	(void)make;
	(void)model;
	(void)transform;
	o->x = x;
	o->y = y;
}

static void on_mode(void *data, struct wl_output *output, uint32_t flags,
		    int32_t width, int32_t height, int32_t refresh)
{
	struct output_info *o = data;
	(void)output;
	if (flags & WL_OUTPUT_MODE_CURRENT) {
		o->width = width;
		o->height = height;
		o->refresh = refresh;
		o->have_mode = 1;
	}
}

static void on_output_done(void *data, struct wl_output *output)
{
	(void)data;
	(void)output;
}

static void on_scale(void *data, struct wl_output *output, int32_t scale)
{
	struct output_info *o = data;
	(void)output;
	if (o->scale != scale) {
		o->scale = scale;
		g.scale_dirty = 1;
	}
}

static void on_name(void *data, struct wl_output *output, const char *name)
{
	struct output_info *o = data;
	(void)output;
	snprintf(o->name, sizeof o->name, "%s", name ? name : "");
}

static void on_description(void *data, struct wl_output *output, const char *description)
{
	(void)data;
	(void)output;
	(void)description;
}

static const struct wl_output_listener output_listener = {
	.geometry = on_geometry,
	.mode = on_mode,
	.done = on_output_done,
	.scale = on_scale,
	.name = on_name,
	.description = on_description,
};

static void on_pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
			     struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
	(void)data;
	(void)pointer;
	(void)serial;
	(void)surface;
	(void)x;
	(void)y;
	/* Yüzey yok. set_cursor yok: imleç, klavye ve odak değişmez. */
}

static void on_pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
			     struct wl_surface *surface)
{
	(void)data;
	(void)pointer;
	(void)serial;
	(void)surface;
}

static void on_pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
			      wl_fixed_t x, wl_fixed_t y)
{
	(void)data;
	(void)pointer;
	(void)time;
	(void)x;
	(void)y;
}

static void on_pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
			      uint32_t time, uint32_t button, uint32_t state)
{
	(void)data;
	(void)pointer;
	(void)serial;
	(void)time;
	(void)button;
	(void)state;
}

static void on_pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
			    uint32_t axis, wl_fixed_t value)
{
	(void)data;
	(void)pointer;
	(void)time;
	(void)axis;
	(void)value;
}

static void on_pointer_frame(void *data, struct wl_pointer *pointer)
{
	(void)data;
	(void)pointer;
}

static void on_pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t source)
{
	(void)data;
	(void)pointer;
	(void)source;
}

static void on_pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time,
				 uint32_t axis)
{
	(void)data;
	(void)pointer;
	(void)time;
	(void)axis;
}

static void on_pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis,
				     int32_t discrete)
{
	(void)data;
	(void)pointer;
	(void)axis;
	(void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = on_pointer_enter,
	.leave = on_pointer_leave,
	.motion = on_pointer_motion,
	.button = on_pointer_button,
	.axis = on_pointer_axis,
	.frame = on_pointer_frame,
	.axis_source = on_pointer_axis_source,
	.axis_stop = on_pointer_axis_stop,
	.axis_discrete = on_pointer_axis_discrete,
};

static int setup_cursor_session_for(struct capture_stream *s)
{
	if (!s || !s->active || g.kwin || s->cursor_session || !g.cap_mgr ||
	    !s->source || !g.pointer)
		return 0;
	s->cursor_plane.is_cursor = 1;
	s->cursor_plane.owner = s;
	s->cursor_session = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(
		g.cap_mgr, s->source, g.pointer);
	if (!s->cursor_session) {
		log_err("imleç oturumu kurulamadı");
		return -1;
	}
	ext_image_copy_capture_cursor_session_v1_add_listener(
		s->cursor_session, &cursor_listener, s);
	s->cursor_plane.session = ext_image_copy_capture_cursor_session_v1_get_capture_session(
		s->cursor_session);
	if (!s->cursor_plane.session) {
		log_err("imleç kare oturumu kurulamadı");
		return -1;
	}
	ext_image_copy_capture_session_v1_add_listener(
		s->cursor_plane.session, &session_listener, &s->cursor_plane);
	return 0;
}

static void on_seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
	(void)data;
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g.pointer) {
		g.pointer = wl_seat_get_pointer(seat);
		if (g.pointer) {
			int opened = 0;
			wl_pointer_add_listener(g.pointer, &pointer_listener, NULL);
			for (int i = 0; i < g.nstreams; i++) {
				struct capture_stream *s = g.streams[i];
				if (s && s->source && g.cap_mgr && !s->cursor_session) {
					if (setup_cursor_session_for(s) == 0)
						opened = 1;
				}
			}
			if (opened) {
				fprintf(stderr, "crd-capture: işaretçi geldi, imleç oturumu açıldı\n");
				if (g.display)
					wl_display_flush(g.display);
			}
		}
	}
}

static void on_seat_name(void *data, struct wl_seat *seat, const char *name)
{
	(void)data;
	(void)seat;
	(void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = on_seat_caps,
	.name = on_seat_name,
};

static void on_global(void *data, struct wl_registry *registry, uint32_t name,
		      const char *interface, uint32_t version)
{
	(void)data;
	if (strcmp(interface, wl_shm_interface.name) == 0) {
		g.shm = wl_registry_bind(registry, name, &wl_shm_interface, version < 1 ? version : 1);
	} else if (strcmp(interface, wl_output_interface.name) == 0) {
		struct output_info *o;
		uint32_t v = version < 4 ? version : 4;

		if (g.noutputs >= MAX_OUTPUTS) {
			g.output_overflow = 1;
			return;
		}
		o = &g.outputs[g.noutputs++];
		memset(o, 0, sizeof *o);
		o->scale = 1;
		o->output = wl_registry_bind(registry, name, &wl_output_interface, v);
		wl_output_add_listener(o->output, &output_listener, o);
	} else if (strcmp(interface, wl_seat_interface.name) == 0 && !g.seat) {
		uint32_t v = version < 5 ? version : 5;
		g.seat = wl_registry_bind(registry, name, &wl_seat_interface, v);
		wl_seat_add_listener(g.seat, &seat_listener, NULL);
	} else if (strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name) == 0) {
		g.src_mgr = wl_registry_bind(registry, name,
					     &ext_output_image_capture_source_manager_v1_interface, 1);
	} else if (strcmp(interface, zkde_screencast_unstable_v1_interface.name) == 0 && !g.kwin_sc) {
		/* v5: created olayı düğüm kimliğini verir (v6'da serial'a taşındı). */
		g.kwin_sc = wl_registry_bind(registry, name, &zkde_screencast_unstable_v1_interface,
					     version < 5 ? version : 5);
	} else if (strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) == 0) {
		g.cap_mgr = wl_registry_bind(registry, name,
					     &ext_image_copy_capture_manager_v1_interface, 1);
	}
}

static void on_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
	(void)data;
	(void)registry;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = on_global,
	.global_remove = on_global_remove,
};

static int plane_capture(struct plane *p)
{
	if (g.stop || p->busy || p->stopped || !p->session || !p->buffer)
		return -1;
	p->ndmg = 0;
	p->dmg_overflow = 0;
	p->frame = ext_image_copy_capture_session_v1_create_frame(p->session);
	if (!p->frame)
		return -1;
	ext_image_copy_capture_frame_v1_add_listener(p->frame, &frame_listener, p);
	ext_image_copy_capture_frame_v1_attach_buffer(p->frame, p->buffer);
	if (!p->buffer_valid || p->is_cursor) {
		ext_image_copy_capture_frame_v1_damage_buffer(p->frame, 0, 0,
							      (int32_t)p->width,
							      (int32_t)p->height);
	}
	ext_image_copy_capture_frame_v1_capture(p->frame);
	p->busy = 1;
	return 0;
}

static void on_tick(void)
{
	if (g.stop)
		return;
	for (int i = 0; i < g.nstreams; i++) {
		struct capture_stream *s = g.streams[i];
		int have = 0;
		enum pw_stream_state st;

		if (!s || !s->active)
			continue;
		plane_capture(&s->screen);
		plane_capture(&s->cursor_plane);
		if (!s->stream)
			continue;
		pthread_mutex_lock(&g.mu);
		have = s->have_frame;
		pthread_mutex_unlock(&g.mu);
		st = pw_stream_get_state(s->stream, NULL);
		if (have && st == PW_STREAM_STATE_STREAMING)
			pw_stream_trigger_process(s->stream);
	}
	wl_display_flush(g.display);
}

static int setup_wayland(const char *wl_display);
static int start_pipewire_stream(struct capture_stream *s);

static void release_wayland_client(void)
{
	for (int i = 0; i < g.nalloc; i++) {
		struct capture_stream *s = g.streams[i];
		if (!s)
			continue;
		plane_destroy_buffer(&s->screen);
		plane_destroy_buffer(&s->cursor_plane);
	}
	if (g.display)
		wl_display_disconnect(g.display);
	g.display = NULL;
	g.connected_wl[0] = '\0';
	g.scale_dirty = 0;
	g.registry = NULL;
	g.shm = NULL;
	g.seat = NULL;
	g.pointer = NULL;
	g.src_mgr = NULL;
	g.cap_mgr = NULL;
	g.kwin_sc = NULL;
	g.noutputs = 0;
	g.output_overflow = 0;
	memset(g.outputs, 0, sizeof g.outputs);
	for (int i = 0; i < g.nalloc; i++) {
		struct capture_stream *s = g.streams[i];
		if (!s)
			continue;
		s->chosen = NULL;
		s->source = NULL;
		s->cursor_session = NULL;
		s->kwin_stream = NULL;
		memset(&s->screen, 0, sizeof s->screen);
		memset(&s->cursor_plane, 0, sizeof s->cursor_plane);
		s->screen.owner = s;
		s->cursor_plane.owner = s;
		s->cursor_plane.is_cursor = 1;
		s->cursor.have_bitmap = 0;
		s->cursor.inside = 0;
	}
}

static int read_ekran_path(char *path, size_t cap)
{
	FILE *file;
	size_t n;

	file = fopen("/run/crd-for-linux/ekran", "r");
	if (!file)
		return -1;
	if (!fgets(path, (int)cap, file)) {
		fclose(file);
		return -1;
	}
	fclose(file);
	n = strlen(path);
	while (n > 0 && (path[n - 1] == '\n' || path[n - 1] == '\r'))
		path[--n] = '\0';
	if (path[0] != '/')
		return -1;
	return 0;
}

static int reconnect_wayland(void)
{
	release_wayland_client();
	/* Kopan oturumun fatal bayrağı kapanış değil. Yeni soket gelene kadar
	   beklenir. g.stop, ya da bu bekleme sırasında gelen g.fatal, çıkar. */
	pthread_mutex_lock(&g.mu);
	if (g.stop) {
		pthread_mutex_unlock(&g.mu);
		return -1;
	}
	g.fatal = 0;
	g.fatal_msg = NULL;
	pthread_mutex_unlock(&g.mu);

	for (;;) {
		char path[108];
		const char *use_wl = NULL;

		pthread_mutex_lock(&g.mu);
		if (g.stop || g.fatal) {
			pthread_mutex_unlock(&g.mu);
			return -1;
		}
		pthread_mutex_unlock(&g.mu);
		if (read_ekran_path(path, sizeof path) == 0)
			use_wl = path;
		if (setup_wayland(use_wl) == 0) {
			const char *wl = g.connected_wl[0] ? g.connected_wl : getenv("WAYLAND_DISPLAY");
			if (!g.kwin && g.pw_loop) {
				for (int i = 0; i < g.nstreams; i++) {
					struct capture_stream *s = g.streams[i];
					if (s && s->active && !s->stream) {
						if (start_pipewire_stream(s) < 0)
							log_err("yeni çıkış PipeWire düğümü kurulamadı");
					}
				}
			}
			pthread_mutex_lock(&g.mu);
			g.fatal = 0;
			g.fatal_msg = NULL;
			pthread_mutex_unlock(&g.mu);
			g.scale_dirty = 0;
			notify_layout_change();
			fprintf(stderr, "crd-capture: ekran yeniden bağlandı %s (%d akış)\n",
				wl ? wl : "(varsayılan)", g.nstreams);
			return 0;
		}
		release_wayland_client();
		pthread_mutex_lock(&g.mu);
		if (g.stop) {
			pthread_mutex_unlock(&g.mu);
			return -1;
		}
		g.fatal = 0;
		g.fatal_msg = NULL;
		pthread_mutex_unlock(&g.mu);
		usleep(250000);
	}
}

static void refresh_output_layout(void)
{
	struct crd_cikti wants[MAX_OUTPUTS];
	int nwant;
	int changed = 0;

	g.scale_dirty = 0;
	if (!g.connected_wl[0])
		return;
	nwant = crd_cikti_listele_at(g.connected_wl, wants, MAX_OUTPUTS);
	if (nwant <= 0)
		return;

	pthread_mutex_lock(&g.mu);
	for (int i = 0; i < g.nstreams; i++) {
		struct capture_stream *s = g.streams[i];

		if (!s || !s->active)
			continue;
		for (int k = 0; k < nwant; k++) {
			if (strcmp(s->output_name, wants[k].name) != 0)
				continue;
			if (s->info.x != wants[k].x || s->info.y != wants[k].y ||
			    s->info.width != wants[k].width ||
			    s->info.height != wants[k].height) {
				s->logical_x = wants[k].x;
				s->logical_y = wants[k].y;
				s->logical_w = wants[k].width;
				s->logical_h = wants[k].height;
				s->info.x = wants[k].x;
				s->info.y = wants[k].y;
				s->info.width = wants[k].width;
				s->info.height = wants[k].height;
				s->force_full_damage = 1;
				changed = 1;
			}
			break;
		}
	}
	pthread_mutex_unlock(&g.mu);
	if (changed)
		notify_layout_change();
}

static void *wayland_thread(void *arg)
{
	(void)arg;
	while (!g.stop) {
		struct pollfd pf[2];
		int timeout_flush;
		int any_stopped = 0;

		while (wl_display_prepare_read(g.display) != 0) {
			if (wl_display_dispatch_pending(g.display) < 0) {
				log_err("wayland olayları okunamadı");
				if (reconnect_wayland() != 0)
					return NULL;
				continue;
			}
		}
		timeout_flush = wl_display_flush(g.display);
		if (timeout_flush < 0 && errno != EAGAIN) {
			wl_display_cancel_read(g.display);
			log_err("wayland flush başarısız");
			if (reconnect_wayland() != 0)
				return NULL;
			continue;
		}
		pf[0].fd = wl_display_get_fd(g.display);
		pf[0].events = POLLIN;
		if (timeout_flush < 0)
			pf[0].events = (short)(pf[0].events | POLLOUT);
		pf[1].fd = g.timerfd;
		pf[1].events = POLLIN;
		if (poll(pf, 2, -1) < 0) {
			wl_display_cancel_read(g.display);
			if (errno == EINTR)
				continue;
			set_fatal("bekleme başarısız");
			return NULL;
		}
		if (pf[0].revents & (POLLIN | POLLHUP)) {
			if (wl_display_read_events(g.display) < 0) {
				log_err("wayland bağlantısı koptu");
				if (reconnect_wayland() != 0)
					return NULL;
				continue;
			}
		} else {
			wl_display_cancel_read(g.display);
		}
		if (wl_display_dispatch_pending(g.display) < 0) {
			log_err("wayland olayları işlenemedi");
			if (reconnect_wayland() != 0)
				return NULL;
			continue;
		}
		if (g.scale_dirty)
			refresh_output_layout();
		for (int i = 0; i < g.nstreams; i++) {
			if (g.streams[i] && g.streams[i]->active && g.streams[i]->screen.stopped) {
				any_stopped = 1;
				break;
			}
		}
		if (any_stopped) {
			log_err("ekran yakalama oturumu durdu, yeniden bağlanılıyor");
			if (reconnect_wayland() != 0)
				return NULL;
			continue;
		}
		if (pf[1].revents & POLLIN) {
			uint64_t expirations = 0;
			ssize_t n = read(g.timerfd, &expirations, sizeof expirations);
			(void)n;
			on_tick();
			if ((++g.tick_count % 15u) == 0u) {
				char path[108];

				if (read_ekran_path(path, sizeof path) == 0 &&
				    g.connected_wl[0] != '\0' &&
				    strcmp(path, g.connected_wl) != 0) {
					log_err("ekran yolu değişti, yeniden bağlanılıyor");
					if (reconnect_wayland() != 0)
						return NULL;
					continue;
				}
			}
		}
	}
	return NULL;
}

/* Kaynak çıktı koordinatını pazarlık edilen PipeWire akış boyutuna ölçekler.
 * CRD Wayland yolu (RemoteInputFilter) yerel yankı eşleşmesinde akış
 * koordinatında <2 piksel tolerans bekler; ölçeklenmezse her harekette
 * uzak girişi 2 sn kilitler. */
static int32_t scale_cursor_coord(int32_t pos, int src, int dst)
{
	int64_t v;

	if (src <= 0 || dst <= 0 || src == dst)
		return pos;
	if (pos < 0)
		return 0;
	v = ((int64_t)pos * dst + src / 2) / src;
	if (v >= dst)
		v = dst - 1;
	return (int32_t)v;
}

static void fill_cursor_meta(struct capture_stream *s, struct spa_buffer *buf,
			     int dst_w, int dst_h)
{
	struct spa_meta *meta;
	struct spa_meta_cursor *c;
	struct spa_meta_bitmap *bm;
	size_t need;
	int inside, have_bitmap, w, h, stride, hx, hy, x, y, src_w, src_h;
	uint32_t spa, serial;

	meta = spa_buffer_find_meta(buf, SPA_META_Cursor);
	if (!meta || !meta->data || meta->size < sizeof(struct spa_meta_cursor))
		return;

	pthread_mutex_lock(&g.mu);
	inside = s->cursor.inside;
	have_bitmap = s->cursor.have_bitmap;
	x = s->cursor.x;
	y = s->cursor.y;
	hx = s->cursor.hx;
	hy = s->cursor.hy;
	w = s->cursor.w;
	h = s->cursor.h;
	stride = s->cursor.stride;
	spa = s->cursor.spa;
	serial = s->cursor.serial;
	src_w = stream_cap_w(s);
	src_h = stream_cap_h(s);
	c = meta->data;
	memset(c, 0, sizeof *c);
	if (!inside) {
		c->id = 0;
		c->flags = CRD_CURSOR_FLAG_HIDDEN;
		pthread_mutex_unlock(&g.mu);
		return;
	}
	c->id = serial ? serial : 1;
	c->position.x = scale_cursor_coord(x, src_w, dst_w);
	c->position.y = scale_cursor_coord(y, src_h, dst_h);
	c->hotspot.x = hx;
	c->hotspot.y = hy;
	c->bitmap_offset = 0;
	if (!have_bitmap) {
		c->flags = CRD_CURSOR_FLAG_HIDDEN;
		pthread_mutex_unlock(&g.mu);
		return;
	}
	need = sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) +
	       (size_t)stride * (size_t)h;
	if (meta->size < need) {
		c->flags = 0;
		pthread_mutex_unlock(&g.mu);
		return;
	}
	c->flags = 0;
	c->bitmap_offset = sizeof(struct spa_meta_cursor);
	bm = SPA_PTROFF(c, c->bitmap_offset, struct spa_meta_bitmap);
	bm->format = spa;
	bm->size.width = (uint32_t)w;
	bm->size.height = (uint32_t)h;
	bm->stride = stride;
	bm->offset = sizeof(struct spa_meta_bitmap);
	memcpy(SPA_PTROFF(bm, bm->offset, uint8_t), s->cursor.pixels,
	       (size_t)stride * (size_t)h);
	pthread_mutex_unlock(&g.mu);
}

static void scale_damage_rect(const struct crd_rect *in, int src_w, int src_h,
			      int dst_w, int dst_h, struct spa_meta_region *out)
{
	int32_t x0 = (int32_t)(((int64_t)in->x * dst_w) / src_w);
	int32_t y0 = (int32_t)(((int64_t)in->y * dst_h) / src_h);
	int32_t x1 = (int32_t)(((int64_t)(in->x + in->w) * dst_w + src_w - 1) / src_w);
	int32_t y1 = (int32_t)(((int64_t)(in->y + in->h) * dst_h + src_h - 1) / src_h);

	if (src_w != dst_w) {
		x0 -= 1;
		x1 += 1;
	}
	if (src_h != dst_h) {
		y0 -= 1;
		y1 += 1;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > dst_w) x1 = dst_w;
	if (y1 > dst_h) y1 = dst_h;
	if (x1 <= x0 || y1 <= y0) {
		out->region.position.x = 0;
		out->region.position.y = 0;
		out->region.size.width = (uint32_t)dst_w;
		out->region.size.height = (uint32_t)dst_h;
		return;
	}
	out->region.position.x = x0;
	out->region.position.y = y0;
	out->region.size.width = (uint32_t)(x1 - x0);
	out->region.size.height = (uint32_t)(y1 - y0);
}

static void fill_video_damage_meta(struct capture_stream *s, struct spa_buffer *buf,
				   int src_w, int src_h, int dst_w, int dst_h)
{
	struct spa_meta *meta;
	struct spa_meta_region *r;
	size_t max_rects;

	if (src_w < 1 || src_h < 1 || dst_w < 1 || dst_h < 1)
		return;
	meta = spa_buffer_find_meta(buf, SPA_META_VideoDamage);
	if (!meta || !meta->data ||
	    meta->size < 2 * sizeof(struct spa_meta_region))
		return;
	memset(meta->data, 0, meta->size);
	r = meta->data;
	max_rects = meta->size / sizeof(struct spa_meta_region) - 1u;

	pthread_mutex_lock(&g.mu);
	if (s->force_full_damage) {
		r[0].region.position.x = 0;
		r[0].region.position.y = 0;
		r[0].region.size.width = (uint32_t)dst_w;
		r[0].region.size.height = (uint32_t)dst_h;
		s->force_full_damage = 0;
		s->pending_ndmg = 0;
	} else if (s->pending_ndmg > 0) {
		int count = s->pending_ndmg;
		if ((size_t)count > max_rects) {
			struct crd_rect box = s->pending_dmg[0];
			for (int i = 1; i < count; i++)
				merge_rect_into(&box, &s->pending_dmg[i]);
			scale_damage_rect(&box, src_w, src_h, dst_w, dst_h, &r[0]);
		} else {
			for (int i = 0; i < count; i++)
				scale_damage_rect(&s->pending_dmg[i], src_w, src_h,
						  dst_w, dst_h, &r[i]);
		}
		s->pending_ndmg = 0;
	}
	/* pending_ndmg == 0 ve force_full_damage == 0 ise r[0] sıfır boyutlu
	 * kalır; değişmeyen karede konak piksel yeniden kodlamaz. */
	pthread_mutex_unlock(&g.mu);
}

static int format_swaps_red_blue(uint32_t fmt)
{
	return fmt == SPA_VIDEO_FORMAT_RGBx || fmt == SPA_VIDEO_FORMAT_RGBA;
}

static int format_supported(uint32_t fmt)
{
	return fmt == SPA_VIDEO_FORMAT_BGRx || fmt == SPA_VIDEO_FORMAT_BGRA ||
	       format_swaps_red_blue(fmt);
}

static const char *spa_format_name(uint32_t fmt)
{
	switch (fmt) {
	case SPA_VIDEO_FORMAT_BGRx: return "BGRx";
	case SPA_VIDEO_FORMAT_BGRA: return "BGRA";
	case SPA_VIDEO_FORMAT_RGBx: return "RGBx";
	case SPA_VIDEO_FORMAT_RGBA: return "RGBA";
	default: return "bilinmeyen";
	}
}

static int ensure_x_lut(struct capture_stream *s, int src_w, int dst_w)
{
	int *x0, *x1, *wx;

	if (s->lut_src_w == src_w && s->lut_dst_w == dst_w &&
	    s->lut_x0 && s->lut_x1 && s->lut_wx)
		return 0;
	x0 = malloc((size_t)dst_w * sizeof(int));
	x1 = malloc((size_t)dst_w * sizeof(int));
	wx = malloc((size_t)dst_w * sizeof(int));
	if (!x0 || !x1 || !wx) {
		free(x0);
		free(x1);
		free(wx);
		return -1;
	}
	for (int x = 0; x < dst_w; x++) {
		int64_t fx = ((int64_t)(2 * x + 1) * src_w * 256) / (2 * dst_w) - 128;
		int64_t max_fx = (int64_t)(src_w - 1) * 256;
		int ix0;

		if (fx < 0)
			fx = 0;
		if (fx > max_fx)
			fx = max_fx;
		ix0 = (int)(fx >> 8);
		x0[x] = ix0 * 4;
		x1[x] = (ix0 + 1 < src_w ? ix0 + 1 : ix0) * 4;
		wx[x] = (int)(fx & 255);
	}
	free(s->lut_x0);
	free(s->lut_x1);
	free(s->lut_wx);
	s->lut_x0 = x0;
	s->lut_x1 = x1;
	s->lut_wx = wx;
	s->lut_src_w = src_w;
	s->lut_dst_w = dst_w;
	return 0;
}

/* Kaynak bellek B,G,R,x. Seçilen biçim RGBx/RGBA ise kırmızı ile mavi yer değiştirir.
 * Boyut farkında sabit noktalı bilineer süzme uygular. */
static void scale_bgrx(struct capture_stream *s, const uint8_t *src, int src_w, int src_h,
		       uint8_t *dst, int dst_w, int dst_h, int swap_rb)
{
	int y;

	if (src_w == dst_w && src_h == dst_h && !swap_rb) {
		memcpy(dst, src, (size_t)src_w * 4u * (size_t)src_h);
		return;
	}
	if (src_w == dst_w && src_h == dst_h) {
		size_t count = (size_t)src_w * (size_t)src_h;
		for (size_t i = 0; i < count; i++) {
			dst[0] = src[2];
			dst[1] = src[1];
			dst[2] = src[0];
			dst[3] = 0xff;
			src += 4;
			dst += 4;
		}
		return;
	}

	if (s && ensure_x_lut(s, src_w, dst_w) == 0) {
		const int *lx0 = s->lut_x0;
		const int *lx1 = s->lut_x1;
		const int *lwx = s->lut_wx;
		size_t sstride = (size_t)src_w * 4u;

		for (y = 0; y < dst_h; y++) {
			int64_t fy = ((int64_t)(2 * y + 1) * src_h * 256) / (2 * dst_h) - 128;
			int64_t max_fy = (int64_t)(src_h - 1) * 256;
			int y0, y1, wy, inv_wy;
			const uint8_t *row0, *row1;
			uint8_t *dp = dst + (size_t)y * (size_t)dst_w * 4u;

			if (fy < 0)
				fy = 0;
			if (fy > max_fy)
				fy = max_fy;
			y0 = (int)(fy >> 8);
			y1 = y0 + 1 < src_h ? y0 + 1 : y0;
			wy = (int)(fy & 255);
			inv_wy = 256 - wy;
			row0 = src + (size_t)y0 * sstride;
			row1 = src + (size_t)y1 * sstride;

			for (int x = 0; x < dst_w; x++) {
				int o0 = lx0[x];
				int o1 = lx1[x];
				int wx = lwx[x];
				int inv_wx = 256 - wx;
				const uint8_t *p00 = row0 + o0;
				const uint8_t *p10 = row0 + o1;
				const uint8_t *p01 = row1 + o0;
				const uint8_t *p11 = row1 + o1;
				uint8_t c0 = (uint8_t)((((p00[0] * inv_wx + p10[0] * wx) * inv_wy) +
							((p01[0] * inv_wx + p11[0] * wx) * wy) + 32768) >> 16);
				uint8_t c1 = (uint8_t)((((p00[1] * inv_wx + p10[1] * wx) * inv_wy) +
							((p01[1] * inv_wx + p11[1] * wx) * wy) + 32768) >> 16);
				uint8_t c2 = (uint8_t)((((p00[2] * inv_wx + p10[2] * wx) * inv_wy) +
							((p01[2] * inv_wx + p11[2] * wx) * wy) + 32768) >> 16);

				if (swap_rb) {
					dp[0] = c2;
					dp[1] = c1;
					dp[2] = c0;
				} else {
					dp[0] = c0;
					dp[1] = c1;
					dp[2] = c2;
				}
				dp[3] = 0xff;
				dp += 4;
			}
		}
		return;
	}

	/* Bellek yedeği: LUT ayrılamazsa en yakın komşu. */
	for (y = 0; y < dst_h; y++) {
		int sy = (int)(((int64_t)y * src_h) / dst_h);
		const uint8_t *srow;
		uint8_t *drow = dst + (size_t)y * (size_t)dst_w * 4u;

		if (sy >= src_h)
			sy = src_h - 1;
		srow = src + (size_t)sy * (size_t)src_w * 4u;
		for (int x = 0; x < dst_w; x++) {
			int sx = (int)(((int64_t)x * src_w) / dst_w);
			const uint8_t *sp;
			uint8_t *dp;

			if (sx >= src_w)
				sx = src_w - 1;
			sp = srow + (size_t)sx * 4u;
			dp = drow + (size_t)x * 4u;
			if (swap_rb) {
				dp[0] = sp[2];
				dp[1] = sp[1];
				dp[2] = sp[0];
			} else {
				dp[0] = sp[0];
				dp[1] = sp[1];
				dp[2] = sp[2];
			}
			dp[3] = 0xff;
		}
	}
}

static void clear_buf_cache(struct capture_stream *s)
{
	memset(s->buf_cache, 0, sizeof s->buf_cache);
}

static int buf_cache_hit(const struct capture_stream *s, const void *buf,
			 uint64_t gen, int w, int h, uint32_t fmt)
{
	for (int i = 0; i < MAX_BUF_CACHE; i++) {
		if (s->buf_cache[i].buf == buf) {
			return s->buf_cache[i].gen == gen &&
			       s->buf_cache[i].w == w &&
			       s->buf_cache[i].h == h &&
			       s->buf_cache[i].fmt == fmt;
		}
	}
	return 0;
}

static void buf_cache_put(struct capture_stream *s, const void *buf,
			  uint64_t gen, int w, int h, uint32_t fmt)
{
	int free_idx = -1;

	for (int i = 0; i < MAX_BUF_CACHE; i++) {
		if (s->buf_cache[i].buf == buf) {
			s->buf_cache[i].gen = gen;
			s->buf_cache[i].w = w;
			s->buf_cache[i].h = h;
			s->buf_cache[i].fmt = fmt;
			return;
		}
		if (free_idx < 0 && s->buf_cache[i].buf == NULL)
			free_idx = i;
	}
	if (free_idx < 0)
		free_idx = 0;
	s->buf_cache[free_idx].buf = buf;
	s->buf_cache[free_idx].gen = gen;
	s->buf_cache[free_idx].w = w;
	s->buf_cache[free_idx].h = h;
	s->buf_cache[free_idx].fmt = fmt;
}

static void on_pw_process(void *data)
{
	struct capture_stream *s = data;
	struct pw_buffer *b;
	struct spa_data *d;
	struct spa_meta_header *header;
	size_t nbytes;
	int stride;
	int src_w, src_h;
	int dst_w, dst_h;
	int64_t pts = 0;
	uint32_t fmt;
	int swap;
	uint64_t gen;
	int force_full;

	if (!s || !s->stream)
		return;
	b = pw_stream_dequeue_buffer(s->stream);
	if (!b)
		return;
	if (!s->active) {
		pw_stream_return_buffer(s->stream, b);
		return;
	}
	d = &b->buffer->datas[0];
	dst_w = s->out_w ? (int)s->out_w : stream_cap_w(s);
	dst_h = s->out_h ? (int)s->out_h : stream_cap_h(s);
	if (dst_w < 1 || dst_h < 1) {
		pw_stream_return_buffer(s->stream, b);
		return;
	}
	stride = dst_w * 4;
	nbytes = (size_t)stride * (size_t)dst_h;
	if (!d->data || d->maxsize < nbytes) {
		if (!s->small_logged) {
			fprintf(stderr,
				"crd-capture: [%s] tampon küçük max=%u gerek=%zu %dx%d\n",
				s->output_name[0] ? s->output_name : "?",
				d->maxsize, nbytes, dst_w, dst_h);
			s->small_logged = 1;
		}
		pw_stream_return_buffer(s->stream, b);
		return;
	}

	pthread_mutex_lock(&g.mu);
	if (!s->have_frame || s->cap_w < 1 || s->cap_h < 1 || !s->front) {
		pthread_mutex_unlock(&g.mu);
		pw_stream_return_buffer(s->stream, b);
		return;
	}
	fmt = s->out_format ? s->out_format : SPA_VIDEO_FORMAT_BGRx;
	swap = format_swaps_red_blue(fmt);
	if (!format_supported(fmt)) {
		pthread_mutex_unlock(&g.mu);
		pw_stream_return_buffer(s->stream, b);
		return;
	}
	src_w = s->cap_w;
	src_h = s->cap_h;
	gen = s->frame_gen;
	force_full = s->force_full_damage;
	if (force_full || !buf_cache_hit(s, b->buffer, gen, dst_w, dst_h, fmt)) {
		scale_bgrx(s, s->front, src_w, src_h, d->data, dst_w, dst_h, swap);
		buf_cache_put(s, b->buffer, gen, dst_w, dst_h, fmt);
	}
	pts = s->frame_pts;
	pthread_mutex_unlock(&g.mu);

	d->chunk->offset = 0;
	d->chunk->stride = stride;
	d->chunk->size = (uint32_t)nbytes;
	header = spa_buffer_find_meta_data(b->buffer, SPA_META_Header, sizeof *header);
	if (header) {
		header->seq = ++s->frame_seq;
		header->flags = 0;
		header->pts = pts;
		header->dts_offset = 0;
	}
	fill_cursor_meta(s, b->buffer, dst_w, dst_h);
	fill_video_damage_meta(s, b->buffer, src_w, src_h, dst_w, dst_h);
	pw_stream_queue_buffer(s->stream, b);
}

static void on_pw_state(void *data, enum pw_stream_state old, enum pw_stream_state state,
			const char *error)
{
	struct capture_stream *s = data;
	uint32_t id;
	(void)old;
	if (!s || !s->stream)
		return;
	if (state == PW_STREAM_STATE_ERROR) {
		fprintf(stderr, "crd-capture: [%s] pipewire: %s\n",
			s->output_name[0] ? s->output_name : "?",
			error ? error : "hata");
		return;
	}
	if (state != PW_STREAM_STATE_PAUSED && state != PW_STREAM_STATE_STREAMING)
		return;
	id = pw_stream_get_node_id(s->stream);
	if (id == 0 || id == SPA_ID_INVALID)
		return;
	pthread_mutex_lock(&g.mu);
	if (s->pw_node_id == 0) {
		s->pw_node_id = id;
		pthread_cond_broadcast(&g.cv);
	}
	pthread_mutex_unlock(&g.mu);
}

static void on_pw_param(void *data, uint32_t id, const struct spa_pod *param)
{
	struct capture_stream *s = data;
	struct spa_video_info_raw info;

	if (!s || id != SPA_PARAM_Format || !param)
		return;
	if (spa_format_video_raw_parse(param, &info) < 0)
		return;
	if (info.size.width < CRD_CAPTURE_MIN_W || info.size.height < CRD_CAPTURE_MIN_H ||
	    info.size.width > CRD_CAPTURE_MAX_W || info.size.height > CRD_CAPTURE_MAX_H)
		return;
	if (!format_supported(info.format)) {
		fprintf(stderr, "crd-capture: [%s] konak biçimi yok sayıldı %s\n",
			s->output_name[0] ? s->output_name : "?",
			spa_format_name(info.format));
		return;
	}
	pthread_mutex_lock(&g.mu);
	s->out_format = info.format;
	s->out_w = info.size.width;
	s->out_h = info.size.height;
	s->force_full_damage = 1;
	clear_buf_cache(s);
	pthread_mutex_unlock(&g.mu);
	fprintf(stderr, "crd-capture: [%s] akış %s %ux%u\n",
		s->output_name[0] ? s->output_name : "?",
		spa_format_name(s->out_format), s->out_w, s->out_h);
	/* Tampon, seçilen boyuta göre büyür. Aynı boyutta tekrar pazarlık
	   konağın biçim listesini bitirir ve akış donar. */
	if (s->buf_w == s->out_w && s->buf_h == s->out_h)
		return;
	{
		uint8_t podmem[1024];
		struct spa_pod_builder b;
		const struct spa_pod *params[1];
		int32_t stride = (int32_t)info.size.width * 4;
		int32_t bytes = stride * (int32_t)info.size.height;

		spa_pod_builder_init(&b, podmem, sizeof podmem);
		params[0] = spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
			SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
			SPA_PARAM_BUFFERS_size, SPA_POD_Int(bytes),
			SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
			SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(
				(1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
		if (params[0]) {
			s->buf_w = s->out_w;
			s->buf_h = s->out_h;
			pw_stream_update_params(s->stream, params, 1);
		}
	}
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_pw_state,
	.param_changed = on_pw_param,
	.process = on_pw_process,
};

static struct spa_pod *build_format(struct spa_pod_builder *b, const struct capture_stream *s)
{
	struct spa_rectangle def = SPA_RECTANGLE((uint32_t)stream_cap_w(s),
						 (uint32_t)stream_cap_h(s));
	/* Hostun ilk teklifi 1x1. Aralık 1'den başlarsa PipeWire o varsayılanı
	   seçer ve telefon simsiyah bir piksel alır. 1x1 aralık dışında kalsın;
	   kesişim bu monitörün boyuna düşer. Gerçek telefon boyutu yine sığar. */
	struct spa_rectangle min = SPA_RECTANGLE(CRD_CAPTURE_MIN_W, CRD_CAPTURE_MIN_H);
	struct spa_rectangle max = SPA_RECTANGLE(CRD_CAPTURE_MAX_W, CRD_CAPTURE_MAX_H);
	struct spa_fraction defr = SPA_FRACTION(CRD_CAPTURE_MAX_FPS, 1);
	struct spa_fraction minr = SPA_FRACTION(0, 1);
	struct spa_fraction maxr = SPA_FRACTION(60, 1);

	/* Konak BGRx, BGRA, RGBx veya RGBA seçer. Panelin 10 bit biçimi
	   tek Id olarak verilirse liste biter ve akış donar. */
	return spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
		SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
		SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
		SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5,
			SPA_VIDEO_FORMAT_BGRx,
			SPA_VIDEO_FORMAT_BGRx,
			SPA_VIDEO_FORMAT_BGRA,
			SPA_VIDEO_FORMAT_RGBx,
			SPA_VIDEO_FORMAT_RGBA),
		SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &min, &max),
		SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defr, &minr, &maxr));
}

static void on_probe_state(void *data, enum pw_stream_state old, enum pw_stream_state state,
			  const char *error)
{
	(void)data;
	(void)old;
	if (state != PW_STREAM_STATE_ERROR && state != PW_STREAM_STATE_STREAMING)
		return;
	pthread_mutex_lock(&g.mu);
	if (g.probe_state == 1) {
		if (state == PW_STREAM_STATE_STREAMING)
			g.probe_state = 2;
		else {
			g.probe_state = 3;
			snprintf(g.probe_error, sizeof g.probe_error, "%s",
				 error && error[0] ? error : "bağ kurulamadı");
		}
		pthread_cond_broadcast(&g.cv);
	}
	pthread_mutex_unlock(&g.mu);
}

static void on_probe_param(void *data, uint32_t id, const struct spa_pod *param)
{
	(void)data;
	(void)param;
	if (id != SPA_PARAM_Format)
		return;
	pthread_mutex_lock(&g.mu);
	if (g.probe_state == 1) {
		g.probe_state = 2;
		pthread_cond_broadcast(&g.cv);
	}
	pthread_mutex_unlock(&g.mu);
}

static void on_probe_process(void *data)
{
	struct pw_buffer *b;

	(void)data;
	if (!g.probe)
		return;
	b = pw_stream_dequeue_buffer(g.probe);
	if (b)
		pw_stream_queue_buffer(g.probe, b);
}

static const struct pw_stream_events probe_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_probe_state,
	.param_changed = on_probe_param,
	.process = on_probe_process,
};

/* Konak node.target ile bağlanır ve dont-fallback koymaz. Öğe yoksa
   WirePlumber varsayılan video kaynağına, yani kameraya düşer. */
static int probe_link(uint32_t target, const struct capture_stream *s)
{
	struct pw_properties *props;
	uint8_t mem[4096];
	struct spa_pod_builder b;
	const struct spa_pod *params[4];
	char target_text[16];
	struct timespec ts;
	int state;
	int32_t stride;
	int32_t bytes;

	pthread_mutex_lock(&g.mu);
	g.probe_state = 1;
	g.probe_error[0] = '\0';
	pthread_mutex_unlock(&g.mu);

	pw_thread_loop_lock(g.pw_loop);
	props = pw_properties_new(PW_KEY_MEDIA_CLASS, "Stream/Input/Video",
				  PW_KEY_MEDIA_NAME, "crd-capture-bag",
				  PW_KEY_NODE_NAME, "crd-capture-bag",
				  PW_KEY_NODE_AUTOCONNECT, "true",
				  "node.dont-fallback", "true",
				  NULL);
	if (!props) {
		pw_thread_loop_unlock(g.pw_loop);
		return -1;
	}
	snprintf(target_text, sizeof target_text, "%u", target);
	pw_properties_set(props, "node.target", target_text);
	memset(&g.probe_hook, 0, sizeof g.probe_hook);
	g.probe = pw_stream_new(g.pw_core, "crd-capture-bag", props);
	if (!g.probe) {
		pw_thread_loop_unlock(g.pw_loop);
		return -1;
	}
	pw_stream_add_listener(g.probe, &g.probe_hook, &probe_events, NULL);
	spa_pod_builder_init(&b, mem, sizeof mem);
	params[0] = build_format(&b, s);
	stride = stream_cap_w(s) * 4;
	bytes = stride * stream_cap_h(s);
	params[1] = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
		SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
		SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
		SPA_PARAM_BUFFERS_size, SPA_POD_CHOICE_RANGE_Int(bytes, 64, CRD_CAPTURE_MAX_W * CRD_CAPTURE_MAX_H * 4),
		SPA_PARAM_BUFFERS_stride, SPA_POD_CHOICE_RANGE_Int(stride, 4, CRD_CAPTURE_MAX_W * 4),
		SPA_PARAM_BUFFERS_dataType,
		SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
	if (pw_stream_connect(g.probe, PW_DIRECTION_INPUT, target,
			      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
			      params, 2) < 0) {
		pw_stream_destroy(g.probe);
		g.probe = NULL;
		pw_thread_loop_unlock(g.pw_loop);
		return -1;
	}
	pw_thread_loop_unlock(g.pw_loop);

	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_nsec += 800000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&g.mu);
	while (g.probe_state == 1 && !g.fatal)
		if (pthread_cond_timedwait(&g.cv, &g.mu, &ts) == ETIMEDOUT)
			break;
	state = g.probe_state;
	pthread_mutex_unlock(&g.mu);

	pw_thread_loop_lock(g.pw_loop);
	if (g.probe) {
		pw_stream_destroy(g.probe);
		g.probe = NULL;
	}
	pw_thread_loop_unlock(g.pw_loop);
	return state == 2 ? 0 : -1;
}

static int publish_when_linkable(struct capture_stream *s)
{
	struct timespec ts;
	int attempt;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += 5;
	pthread_mutex_lock(&g.mu);
	while (s->pw_node_id == 0 && !g.fatal)
		if (pthread_cond_timedwait(&g.cv, &g.mu, &ts) == ETIMEDOUT)
			break;
	pthread_mutex_unlock(&g.mu);
	if (s->pw_node_id == 0 || g.fatal)
		return -1;

	for (attempt = 1; attempt <= 15; attempt++) {
		if (probe_link(s->pw_node_id, s) == 0) {
			pthread_mutex_lock(&g.mu);
			s->info.node_id = s->pw_node_id;
			pthread_cond_broadcast(&g.cv);
			pthread_mutex_unlock(&g.mu);
			fprintf(stderr, "crd-capture: [%s] ekran düğümü %u bağlanabilir\n",
				s->output_name[0] ? s->output_name : "?", s->pw_node_id);
			return 0;
		}
		fprintf(stderr, "crd-capture: [%s] ekran düğümü %u henüz bağlanamıyor (%s)\n",
			s->output_name[0] ? s->output_name : "?",
			s->pw_node_id, g.probe_error[0] ? g.probe_error : "zaman aşımı");
		usleep(200000);
	}
	log_err("ekran düğümü oturum yöneticisine bağlanamadı");
	return -1;
}

static int pinning;

static void pin_host(uint32_t host_id, struct capture_stream *s)
{
	if (pinning || !g.defmeta || host_id == 0 || !s || s->object_serial[0] == '\0')
		return;
	pinning = 1;
	if (pw_metadata_set_property(g.defmeta, host_id, "target.object", "Spa:Id",
				     s->object_serial) < 0) {
		pinning = 0;
		fprintf(stderr, "crd-capture: konak hedefi yazılamadı\n");
		return;
	}
	fprintf(stderr, "crd-capture: [%s] konak %u ekrana sabitlendi (%s)\n",
		s->output_name[0] ? s->output_name : "?", host_id, s->object_serial);
	pinning = 0;
}

static int find_pin_stream(uint32_t host_id)
{
	for (int i = 0; i < g.npins; i++) {
		if (g.pins[i].host_id == host_id)
			return g.pins[i].stream_idx;
	}
	return -1;
}

static void record_pin_stream(uint32_t host_id, int stream_idx)
{
	for (int i = 0; i < g.npins; i++) {
		if (g.pins[i].host_id == host_id) {
			g.pins[i].stream_idx = stream_idx;
			return;
		}
	}
	if (g.npins < MAX_HOST_PINS) {
		g.pins[g.npins].host_id = host_id;
		g.pins[g.npins].stream_idx = stream_idx;
		g.npins++;
	}
}

static int on_meta_property(void *data, uint32_t subject, const char *key, const char *type,
			    const char *value)
{
	int idx;
	struct capture_stream *s;

	(void)data;
	(void)type;
	if (subject == 0 || !key || strcmp(key, "target.object") != 0)
		return 0;
	idx = find_pin_stream(subject);
	if (idx < 0 || idx >= g.nstreams)
		return 0;
	s = g.streams[idx];
	if (!s || s->object_serial[0] == '\0')
		return 0;
	if (value && strcmp(value, s->object_serial) == 0)
		return 0;
	pin_host(subject, s);
	return 0;
}

static const struct pw_metadata_events meta_events = {
	PW_VERSION_METADATA_EVENTS,
	.property = on_meta_property,
};

static int match_host_target_stream(const struct spa_dict *props)
{
	const char *target = spa_dict_lookup(props, "target.object");
	const char *ntarget = spa_dict_lookup(props, "node.target");

	for (int i = 0; i < g.nstreams; i++) {
		struct capture_stream *s = g.streams[i];
		char id_buf[32];

		if (!s || !s->active)
			continue;
		if (target && s->object_serial[0] && strcmp(target, s->object_serial) == 0)
			return i;
		if (s->pw_node_id != 0) {
			snprintf(id_buf, sizeof id_buf, "%u", s->pw_node_id);
			if ((ntarget && strcmp(ntarget, id_buf) == 0) ||
			    (target && strcmp(target, id_buf) == 0))
				return i;
		}
	}
	return g.nstreams == 1 ? 0 : -1;
}

static void on_reg_global(void *data, uint32_t id, uint32_t perms, const char *type,
			  uint32_t version, const struct spa_dict *props)
{
	const char *name;
	const char *serial;

	(void)data;
	(void)perms;
	if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
		name = props ? spa_dict_lookup(props, "metadata.name") : NULL;
		if (!g.defmeta && name && strcmp(name, "default") == 0) {
			g.defmeta = pw_registry_bind(g.reg, id, type, version, 0);
			if (g.defmeta)
				pw_metadata_add_listener(g.defmeta, &g.meta_hook, &meta_events, NULL);
		}
		return;
	}
	if (strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props)
		return;
	name = spa_dict_lookup(props, "node.name");
	serial = spa_dict_lookup(props, "object.serial");
	if (!name)
		return;
	for (int i = 0; i < g.nalloc; i++) {
		struct capture_stream *s = g.streams[i];
		if (!s)
			continue;
		if (s->node_name[0] != '\0' && strcmp(name, s->node_name) == 0 && serial &&
		    strcmp(serial, s->object_serial) != 0) {
			snprintf(s->object_serial, sizeof s->object_serial, "%s", serial);
			for (int p = 0; p < g.npins; p++) {
				if (g.pins[p].stream_idx == i)
					pin_host(g.pins[p].host_id, s);
			}
			return;
		}
	}
	if (strcmp(name, "chrome-remote-desktop-host") == 0) {
		int idx = match_host_target_stream(props);
		if (idx >= 0 && idx < g.nstreams && g.streams[idx]) {
			record_pin_stream(id, idx);
			pin_host(id, g.streams[idx]);
		}
	}
}

static const struct pw_registry_events reg_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_reg_global,
};

static void arm_registry(void)
{
	g.reg = pw_core_get_registry(g.pw_core, PW_VERSION_REGISTRY, 0);
	if (!g.reg)
		return;
	memset(&g.reg_hook, 0, sizeof g.reg_hook);
	memset(&g.meta_hook, 0, sizeof g.meta_hook);
	pw_registry_add_listener(g.reg, &g.reg_hook, &reg_events, NULL);
}

static int connect_pipewire_stream_locked(struct capture_stream *s)
{
	struct pw_properties *props;
	uint8_t podmem[8192];
	struct spa_pod_builder builder;
	const struct spa_pod *params[8];
	int n = 0;
	int meta_size;
	int32_t cap_w = stream_cap_w(s);
	int32_t cap_h = stream_cap_h(s);

	/* Video/Source varsayılan kamera adayıdır. Açılışta kamera geç
	   gelirse bu düğüm varsayılan olur, konak "varsayılanı izle" diye
	   işaretlenir, kamera gelince akış oraya taşınır ve biçim uyuşmazlığıyla
	   ölür. Source/Screen listeye girmez; node.target ile bağlanmak sürer. */
	props = pw_properties_new(
		PW_KEY_MEDIA_CLASS, "Video/Source/Screen",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_MEDIA_ROLE, "Screen",
		PW_KEY_MEDIA_TYPE, "Video",
		PW_KEY_NODE_NAME, s->node_name,
		PW_KEY_NODE_DESCRIPTION, s->output_desc[0] ? s->output_desc : s->output_name,
		PW_KEY_MEDIA_NAME, s->output_name,
		PW_KEY_NODE_DRIVER, "true",
		PW_KEY_VIDEO_FORMAT, "BGRx",
		NULL);
	if (!props)
		return -1;
	pw_properties_set(props, "crd.capture.source-format", s->source_format);
	pw_properties_setf(props, PW_KEY_VIDEO_SIZE, "%dx%d", cap_w, cap_h);
	pw_properties_setf(props, PW_KEY_VIDEO_RATE, "%d/1", CRD_CAPTURE_MAX_FPS);
	s->stream = pw_stream_new(g.pw_core, s->output_name, props);
	if (!s->stream)
		return -1;
	memset(&s->stream_hook, 0, sizeof s->stream_hook);
	pw_stream_add_listener(s->stream, &s->stream_hook, &stream_events, s);
	s->out_format = SPA_VIDEO_FORMAT_BGRx;
	s->buf_w = (uint32_t)cap_w;
	s->buf_h = (uint32_t)cap_h;

	spa_pod_builder_init(&builder, podmem, sizeof podmem);
	params[n++] = build_format(&builder, s);
	meta_size = (int)(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) +
			  (size_t)CURSOR_MAX * CURSOR_MAX * 4);
	params[n++] = spa_pod_builder_add_object(&builder,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
		SPA_PARAM_META_size, SPA_POD_Int(meta_size));
	params[n++] = spa_pod_builder_add_object(&builder,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
		SPA_PARAM_META_size, SPA_POD_Int((int)sizeof(struct spa_meta_header)));
	params[n++] = spa_pod_builder_add_object(&builder,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage),
		SPA_PARAM_META_size, SPA_POD_Int((int)((MAX_DAMAGE_RECTS + 1) * sizeof(struct spa_meta_region))));
	{
		int32_t stride = cap_w * 4;
		int32_t bytes = stride * cap_h;
		int32_t max_bytes = CRD_CAPTURE_MAX_W * CRD_CAPTURE_MAX_H * 4;
		params[n++] = spa_pod_builder_add_object(&builder,
			SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
			SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
			SPA_PARAM_BUFFERS_size, SPA_POD_CHOICE_RANGE_Int(bytes, 64, max_bytes),
			SPA_PARAM_BUFFERS_stride, SPA_POD_CHOICE_RANGE_Int(stride, 4, CRD_CAPTURE_MAX_W * 4),
			SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
	}
	if (pw_stream_connect(s->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
			      PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS,
			      params, (uint32_t)n) < 0)
		return -1;
	s->linked_w = cap_w;
	s->linked_h = cap_h;
	return 0;
}

static int start_pipewire_stream(struct capture_stream *s)
{
	pw_thread_loop_lock(g.pw_loop);
	if (connect_pipewire_stream_locked(s) < 0) {
		pw_thread_loop_unlock(g.pw_loop);
		return -1;
	}
	pw_thread_loop_unlock(g.pw_loop);
	return publish_when_linkable(s);
}

static int start_pipewire(void)
{
	pw_init(NULL, NULL);
	g.pw_loop = pw_thread_loop_new("crd-capture", NULL);
	if (!g.pw_loop)
		return -1;
	pw_thread_loop_lock(g.pw_loop);
	g.pw_context = pw_context_new(pw_thread_loop_get_loop(g.pw_loop), NULL, 0);
	if (!g.pw_context) {
		pw_thread_loop_unlock(g.pw_loop);
		return -1;
	}
	g.pw_core = pw_context_connect(g.pw_context, NULL, 0);
	if (!g.pw_core) {
		pw_thread_loop_unlock(g.pw_loop);
		return -1;
	}
	arm_registry();
	for (int i = 0; i < g.nstreams; i++) {
		if (connect_pipewire_stream_locked(g.streams[i]) < 0) {
			pw_thread_loop_unlock(g.pw_loop);
			return -1;
		}
	}
	pw_thread_loop_start(g.pw_loop);
	pw_thread_loop_unlock(g.pw_loop);
	for (int i = 0; i < g.nstreams; i++) {
		if (publish_when_linkable(g.streams[i]) < 0)
			return -1;
	}
	return 0;
}

static int pipewire_socket_path(char *out, size_t n)
{
	const char *remote = getenv("PIPEWIRE_REMOTE");
	const char *dir;

	if (!remote || !remote[0])
		remote = "pipewire-0";
	if (remote[0] == '/') {
		if (strlen(remote) + 1 > n)
			return -1;
		memcpy(out, remote, strlen(remote) + 1);
		return 0;
	}
	dir = getenv("PIPEWIRE_RUNTIME_DIR");
	if (!dir || !dir[0])
		dir = getenv("XDG_RUNTIME_DIR");
	if (!dir || !dir[0])
		return -1;
	if (snprintf(out, n, "%s/%s", dir, remote) >= (int)n)
		return -1;
	return 0;
}

static void arm_timer(void)
{
	struct itimerspec its;

	memset(&its, 0, sizeof its);
	its.it_value.tv_nsec = 1000000L;
	its.it_interval.tv_nsec = CRD_CAPTURE_INTERVAL_NS;
	timerfd_settime(g.timerfd, 0, &its, NULL);
}

static int install_frames(struct capture_stream *s, int32_t x, int32_t y,
			  int32_t logical_w, int32_t logical_h,
			  int32_t cap_w, int32_t cap_h, const char *mapping)
{
	size_t bytes;
	uint8_t *front, *back, *old_front, *old_back;

	if (logical_w < 1 || logical_h < 1 || cap_w < 1 || cap_h < 1)
		return -1;
	bytes = (size_t)cap_w * (size_t)cap_h * 4u;
	front = malloc(bytes);
	back = malloc(bytes);
	if (!front || !back) {
		free(front);
		free(back);
		log_err("kare belleği ayrılamadı");
		return -1;
	}
	memset(front, 0, bytes);
	memset(back, 0, bytes);
	pthread_mutex_lock(&g.mu);
	old_front = s->front;
	old_back = s->back;
	s->front = front;
	s->back = back;
	s->have_frame = 0;
	s->force_full_damage = 1;
	s->pending_ndmg = 0;
	clear_buf_cache(s);
	s->cap_w = cap_w;
	s->cap_h = cap_h;
	s->info.x = x;
	s->info.y = y;
	s->info.width = logical_w;
	s->info.height = logical_h;
	snprintf(s->info.mapping_id, sizeof s->info.mapping_id, "%s",
		 mapping ? mapping : "");
	pthread_mutex_unlock(&g.mu);
	free(old_front);
	free(old_back);
	return 0;
}

static void publish_output_info(struct capture_stream *s, int32_t x, int32_t y,
				int32_t w, int32_t h, const char *mapping)
{
	pthread_mutex_lock(&g.mu);
	s->info.x = x;
	s->info.y = y;
	s->info.width = w;
	s->info.height = h;
	s->force_full_damage = 1;
	snprintf(s->info.mapping_id, sizeof s->info.mapping_id, "%s",
		 mapping ? mapping : "");
	pthread_mutex_unlock(&g.mu);
}

/* Boyut değişince düğüm ve kimlik durur. Tampon tam kare olmalı;
   on_pw_param ile aynı sabit boy, yoksa 8192 baytlık boş kare gelir. */
static int retarget_stream_size(struct capture_stream *s)
{
	uint8_t podmem[8192];
	struct spa_pod_builder b;
	const struct spa_pod *params[2];
	int32_t w, h, stride, bytes;
	uint32_t old_bw, old_bh, old_ow, old_oh;

	if (!s || !s->stream || !g.pw_loop)
		return 0;
	pthread_mutex_lock(&g.mu);
	w = stream_cap_w(s);
	h = stream_cap_h(s);
	pthread_mutex_unlock(&g.mu);
	if (w < 1 || h < 1)
		return -1;
	stride = w * 4;
	bytes = stride * h;
	pw_thread_loop_lock(g.pw_loop);
	old_bw = s->buf_w;
	old_bh = s->buf_h;
	s->buf_w = (uint32_t)w;
	s->buf_h = (uint32_t)h;
	pthread_mutex_lock(&g.mu);
	old_ow = s->out_w;
	old_oh = s->out_h;
	s->out_w = (uint32_t)w;
	s->out_h = (uint32_t)h;
	pthread_mutex_unlock(&g.mu);
	spa_pod_builder_init(&b, podmem, sizeof podmem);
	params[0] = build_format(&b, s);
	params[1] = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
		SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
		SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
		SPA_PARAM_BUFFERS_size, SPA_POD_Int(bytes),
		SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
		SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(
			(1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
	if (!params[0] || !params[1] ||
	    pw_stream_update_params(s->stream, params, 2) < 0) {
		s->buf_w = old_bw;
		s->buf_h = old_bh;
		pthread_mutex_lock(&g.mu);
		s->out_w = old_ow;
		s->out_h = old_oh;
		pthread_mutex_unlock(&g.mu);
		pw_thread_loop_unlock(g.pw_loop);
		log_err("akış boyutu güncellenemedi");
		return -1;
	}
	s->linked_w = w;
	s->linked_h = h;
	pthread_mutex_lock(&g.mu);
	s->force_full_damage = 1;
	clear_buf_cache(s);
	pthread_mutex_unlock(&g.mu);
	pw_thread_loop_unlock(g.pw_loop);
	fprintf(stderr, "crd-capture: [%s] akış boyutu %dx%d\n",
		s->output_name[0] ? s->output_name : "?", w, h);
	return 0;
}

static struct capture_stream *ensure_stream_slot(int idx)
{
	struct capture_stream *s;

	if (idx < 0 || idx >= MAX_OUTPUTS)
		return NULL;
	if (!g.streams[idx]) {
		s = calloc(1, sizeof *s);
		if (!s)
			return NULL;
		s->index = idx;
		s->screen.owner = s;
		s->cursor_plane.owner = s;
		s->cursor_plane.is_cursor = 1;
		g.streams[idx] = s;
		if (idx >= g.nalloc)
			g.nalloc = idx + 1;
	}
	return g.streams[idx];
}

static int setup_wayland(const char *wl_display)
{
	struct crd_cikti wants[MAX_OUTPUTS];
	int nwant;
	const char *wl;

	wl = (wl_display && wl_display[0]) ? wl_display : getenv("WAYLAND_DISPLAY");
	g.display = wl_display_connect(wl_display && wl_display[0] ? wl_display : NULL);
	if (!g.display) {
		log_err("wayland görüntüsüne bağlanılamadı");
		return -1;
	}
	snprintf(g.connected_wl, sizeof g.connected_wl, "%s", wl ? wl : "");
	g.registry = wl_display_get_registry(g.display);
	wl_registry_add_listener(g.registry, &registry_listener, NULL);
	if (wl_display_roundtrip(g.display) < 0 || wl_display_roundtrip(g.display) < 0) {
		log_err("wayland turu başarısız");
		return -1;
	}
	/* ext-image-copy-capture tam değilse ve KWin akış arayüzü varsa KWin yolu. */
	g.kwin = (!g.src_mgr || !g.cap_mgr) && g.kwin_sc != NULL;
	if (!g.kwin && (!g.shm || !g.src_mgr || !g.cap_mgr)) {
		fprintf(stderr,
			"crd-capture: eksik nesne shm=%d kaynak=%d yakalama=%d koltuk=%d işaretçi=%d çıkış=%d WAYLAND_DISPLAY=%s\n",
			g.shm != NULL, g.src_mgr != NULL, g.cap_mgr != NULL, g.seat != NULL,
			g.pointer != NULL, g.noutputs,
			wl && wl[0] ? wl : "(yok)");
		return -1;
	}
	if (g.output_overflow) {
		log_err("wl_output sayısı sınırı aşıldı");
		return -1;
	}

	nwant = crd_cikti_listele_at(wl, wants, MAX_OUTPUTS);
	if (nwant <= 0) {
		log_err("çıktı seçilemedi");
		return -1;
	}

	pthread_mutex_lock(&g.mu);
	for (int i = 0; i < g.nalloc; i++) {
		if (g.streams[i])
			g.streams[i]->active = 0;
	}
	g.nstreams = 0;
	pthread_mutex_unlock(&g.mu);

	for (int k = 0; k < nwant; k++) {
		struct output_info *matched = NULL;
		struct capture_stream *s;
		char derived[160];
		int32_t prev_w, prev_h, new_w, new_h;
		int size_changed;

		for (int i = 0; i < g.noutputs; i++) {
			if (g.outputs[i].have_mode &&
			    strcmp(g.outputs[i].name, wants[k].name) == 0) {
				matched = &g.outputs[i];
				break;
			}
		}
		if (!matched) {
			fprintf(stderr, "crd-capture: seçilen çıktı %s wl_output listesinde yok\n",
				wants[k].name);
			return -1;
		}
		if (crd_cikti_dugum_adi(wants[k].name, derived, sizeof derived) != 0) {
			log_err("düğüm adı türetilemedi");
			return -1;
		}
		pthread_mutex_lock(&g.mu);
		s = ensure_stream_slot(k);
		if (!s) {
			pthread_mutex_unlock(&g.mu);
			log_err("akış yapısı ayrılamadı");
			return -1;
		}
		s->active = 1;
		s->chosen = matched;
		snprintf(s->output_name, sizeof s->output_name, "%.127s", wants[k].name);
		snprintf(s->output_desc, sizeof s->output_desc, "%.255s", wants[k].description);
		s->logical_x = wants[k].x;
		s->logical_y = wants[k].y;
		s->logical_w = wants[k].width;
		s->logical_h = wants[k].height;
		if (!s->stream) {
			snprintf(s->node_name, sizeof s->node_name, "%s", derived);
		} else if (strcmp(s->node_name, derived) != 0) {
			fprintf(stderr, "crd-capture: çıktı düğümü %s, kurulu düğüm %s duruyor\n",
				derived, s->node_name);
		}
		prev_w = s->info.width;
		prev_h = s->info.height;
		pthread_mutex_unlock(&g.mu);
		fprintf(stderr, "crd-capture: düğüm[%d] %s (%dx%d +%d,%d)\n",
			k, s->node_name, s->logical_w, s->logical_h,
			s->logical_x, s->logical_y);

		new_w = s->logical_w;
		new_h = s->logical_h;
		size_changed = new_w != prev_w || new_h != prev_h;

		if (g.kwin) {
			pthread_mutex_lock(&g.mu);
			s->cap_w = new_w;
			s->cap_h = new_h;
			g.nstreams++;
			pthread_mutex_unlock(&g.mu);
			publish_output_info(s, s->chosen->x, s->chosen->y,
					    new_w, new_h, s->chosen->name);
			continue;
		}
		s->source = ext_output_image_capture_source_manager_v1_create_source(
			g.src_mgr, s->chosen->output);
		if (!s->source) {
			log_err("görüntü kaynağı kurulamadı");
			return -1;
		}
		s->screen.is_cursor = 0;
		s->screen.owner = s;
		s->screen.session = ext_image_copy_capture_manager_v1_create_session(
			g.cap_mgr, s->source, 0);
		if (!s->screen.session) {
			log_err("ekran oturumu kurulamadı");
			return -1;
		}
		ext_image_copy_capture_session_v1_add_listener(
			s->screen.session, &session_listener, &s->screen);

		if (g.pointer) {
			if (setup_cursor_session_for(s) < 0)
				return -1;
		} else if (k == 0) {
			fprintf(stderr, "crd-capture: işaretçi yok, imleç oturumu ertelendi\n");
		}
		pthread_mutex_lock(&g.mu);
		g.nstreams++;
		pthread_mutex_unlock(&g.mu);
		if (prev_w > 0 && size_changed)
			fprintf(stderr, "crd-capture: [%s] ekran %dx%d -> %dx%d\n",
				s->output_name, prev_w, prev_h, new_w, new_h);
	}

	if (g.kwin)
		return 0;

	if (wl_display_roundtrip(g.display) < 0 || g.fatal) {
		log_err(g.fatal_msg ? g.fatal_msg : "kısıt turu başarısız");
		return -1;
	}

	for (int k = 0; k < g.nstreams; k++) {
		struct capture_stream *s = g.streams[k];
		int32_t prev_cap_w, prev_cap_h, new_w, new_h, cap_w, cap_h;
		int cap_changed;

		if (!s->screen.have_constraints || !s->screen.buffer) {
			log_err("ekran kısıtları gelmedi");
			return -1;
		}
		new_w = s->logical_w;
		new_h = s->logical_h;
		cap_w = (int32_t)s->screen.width;
		cap_h = (int32_t)s->screen.height;
		if (cap_w < 1 || cap_h < 1 || new_w < 1 || new_h < 1) {
			log_err("geçersiz ekran boyutu");
			return -1;
		}
		if (cap_w != new_w || cap_h != new_h) {
			fprintf(stderr,
				"crd-capture: [%s] ölçekli çıktı: yakalama %dx%d, xdg mantıksal %dx%d, wl_output modu %dx%d\n",
				s->output_name, cap_w, cap_h,
				s->logical_w, s->logical_h, s->chosen->width, s->chosen->height);
		}
		if (s->spa_format != SPA_VIDEO_FORMAT_RGBx &&
		    s->spa_format != SPA_VIDEO_FORMAT_BGRx) {
			log_err("akış biçimi kurulamadı");
			return -1;
		}
		pthread_mutex_lock(&g.mu);
		prev_cap_w = s->cap_w;
		prev_cap_h = s->cap_h;
		pthread_mutex_unlock(&g.mu);
		cap_changed = cap_w != prev_cap_w || cap_h != prev_cap_h;

		if (!s->front || !s->back || cap_changed) {
			if (install_frames(s, s->logical_x, s->logical_y, new_w, new_h,
					   cap_w, cap_h, s->output_name) < 0)
				return -1;
		} else {
			publish_output_info(s, s->logical_x, s->logical_y, new_w, new_h,
					    s->output_name);
		}
		if (s->stream && (cap_w != s->linked_w || cap_h != s->linked_h)) {
			if (retarget_stream_size(s) < 0)
				return -1;
		}
	}
	return 0;
}

static void on_kwin_created(void *data, struct zkde_screencast_stream_unstable_v1 *ks,
			    uint32_t node)
{
	struct capture_stream *s = data;
	(void)ks;
	pthread_mutex_lock(&g.mu);
	s->info.node_id = node;
	s->kwin_state = 1;
	pthread_cond_broadcast(&g.cv);
	pthread_mutex_unlock(&g.mu);
	fprintf(stderr, "crd-capture: [%s] KWin akışı düğüm %u\n",
		s->output_name[0] ? s->output_name : "?", node);
}

static void on_kwin_failed(void *data, struct zkde_screencast_stream_unstable_v1 *ks,
			   const char *error)
{
	struct capture_stream *s = data;
	(void)ks;
	fprintf(stderr, "crd-capture: [%s] KWin akışı başarısız: %s\n",
		s && s->output_name[0] ? s->output_name : "?", error ? error : "?");
	if (s)
		s->kwin_state = -1;
	set_fatal("KWin akışı başarısız");
}

static void on_kwin_closed(void *data, struct zkde_screencast_stream_unstable_v1 *ks)
{
	struct capture_stream *s = data;
	(void)ks;
	if (s)
		s->kwin_state = -1;
	set_fatal("KWin akışı kapandı");
}

static const struct zkde_screencast_stream_unstable_v1_listener kwin_stream_listener = {
	.closed = on_kwin_closed,
	.created = on_kwin_created,
	.failed = on_kwin_failed,
};

/* KWin olaylarını dağıtır. Bağlantı ya da akış giderse fatal; koltuk
   değişiminde yeniden bağlanma bu yolda yok. Test edilmedi. */
static void *kwin_thread(void *arg)
{
	(void)arg;
	while (!g.stop) {
		struct pollfd pf;

		for (int i = 0; i < g.nstreams; i++) {
			if (g.streams[i] && g.streams[i]->kwin_state < 0)
				return NULL;
		}
		while (wl_display_prepare_read(g.display) != 0)
			if (wl_display_dispatch_pending(g.display) < 0)
				goto lost;
		if (wl_display_flush(g.display) < 0 && errno != EAGAIN) {
			wl_display_cancel_read(g.display);
			goto lost;
		}
		pf.fd = wl_display_get_fd(g.display);
		pf.events = POLLIN;
		if (poll(&pf, 1, 250) > 0) {
			if (wl_display_read_events(g.display) < 0)
				goto lost;
		} else {
			wl_display_cancel_read(g.display);
		}
		if (wl_display_dispatch_pending(g.display) < 0)
			goto lost;
	}
	return NULL;
lost:
	set_fatal("KWin bağlantısı koptu");
	return NULL;
}

static int kwin_start(void)
{
	for (int k = 0; k < g.nstreams; k++) {
		struct capture_stream *s = g.streams[k];
		s->kwin_state = 0;
		s->kwin_stream = zkde_screencast_unstable_v1_stream_output(
			g.kwin_sc, s->chosen->output, ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_METADATA);
		if (!s->kwin_stream) {
			log_err("KWin akışı istenemedi");
			return -1;
		}
		zkde_screencast_stream_unstable_v1_add_listener(
			s->kwin_stream, &kwin_stream_listener, s);
	}
	for (int i = 0; i < 50; i++) {
		int all_created = 1;
		for (int k = 0; k < g.nstreams; k++) {
			if (g.streams[k]->kwin_state == -1) {
				all_created = 0;
				break;
			}
			if (g.streams[k]->kwin_state == 0)
				all_created = 0;
		}
		if (all_created || g.fatal)
			break;
		if (wl_display_roundtrip(g.display) < 0)
			break;
	}
	for (int k = 0; k < g.nstreams; k++) {
		if (g.streams[k]->kwin_state != 1) {
			log_err(g.fatal_msg ? g.fatal_msg : "KWin akış düğümü gelmedi");
			return -1;
		}
	}
	if (pthread_create(&g.thread, NULL, kwin_thread, NULL) != 0) {
		log_err("KWin iş parçacığı başlamadı");
		return -1;
	}
	g.thread_started = 1;
	g.running = 1;
	return 0;
}

int capture_init(void)
{
	pthread_condattr_t attr;

	if (g.running)
		return 0;
	if (g.sync_ready && g.fatal)
		return -1;

	memset(&g, 0, sizeof g);
	pthread_mutex_init(&g.mu, NULL);
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g.cv, &attr);
	pthread_condattr_destroy(&attr);
	g.sync_ready = 1;
	g.timerfd = -1;

	if (setup_wayland(NULL) < 0)
		return -1;
	if (g.kwin)
		return kwin_start();
	if (start_pipewire() < 0) {
		log_err("pipewire düğümü kurulamadı");
		return -1;
	}
	g.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	if (g.timerfd < 0) {
		log_err("zamanlayıcı kurulamadı");
		return -1;
	}
	arm_timer();
	if (pthread_create(&g.thread, NULL, wayland_thread, NULL) != 0) {
		log_err("wayland iş parçacığı başlamadı");
		return -1;
	}
	g.thread_started = 1;

	pthread_mutex_lock(&g.mu);
	if (wait_all_frames(4000) < 0) {
		pthread_mutex_unlock(&g.mu);
		log_err(g.fatal_msg ? g.fatal_msg : "ilk kare gelmedi");
		return -1;
	}
	pthread_mutex_unlock(&g.mu);
	g.running = 1;
	return 0;
}

int capture_stream_count(void)
{
	int count = 0;

	if (!g.running)
		return 0;
	pthread_mutex_lock(&g.mu);
	for (int i = 0; i < g.nstreams; i++) {
		struct capture_stream *s = g.streams[i];
		if (s && s->active && s->info.node_id != 0 &&
		    s->info.width > 0 && s->info.height > 0 &&
		    s->info.mapping_id[0] != '\0')
			count++;
	}
	pthread_mutex_unlock(&g.mu);
	return count;
}

int capture_stream_info_at(int index, struct crd_stream_info *out)
{
	int found = 0;

	if (!out || !g.running || index < 0)
		return -1;
	pthread_mutex_lock(&g.mu);
	for (int i = 0; i < g.nstreams; i++) {
		struct capture_stream *s = g.streams[i];
		if (!s || !s->active || s->info.node_id == 0 ||
		    s->info.width <= 0 || s->info.height <= 0 ||
		    s->info.mapping_id[0] == '\0')
			continue;
		if (found == index) {
			*out = s->info;
			pthread_mutex_unlock(&g.mu);
			return 0;
		}
		found++;
	}
	pthread_mutex_unlock(&g.mu);
	return -1;
}

int capture_stream_info(struct crd_stream_info *out)
{
	return capture_stream_info_at(0, out);
}

int capture_open_pipewire_remote(void)
{
	char path[108];
	struct sockaddr_un addr;
	int fd;

	if (!g.running)
		return -1;
	if (pipewire_socket_path(path, sizeof path) < 0)
		return -1;
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path, path, strlen(path) + 1);
	if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}
