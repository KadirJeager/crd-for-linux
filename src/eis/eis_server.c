#define _POSIX_C_SOURCE 200809L

#include "eis_server.h"

#include "capture.h"
#include "cikti.h"
#include "eis_keymap.h"

#include <libeis.h>

#include <errno.h>
#include <stdio.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CRD_EIS_SEAT_NAME "crd-seat"
#define CRD_EIS_DEVICE_NAME "crd-virtual-input"
#define CRD_EIS_MAX_REGIONS 16

static int (*g_stream_info)(struct crd_stream_info *out);
static int (*g_stream_count)(void);
static int (*g_stream_info_at)(int index, struct crd_stream_info *out);

void
eis_server_set_capture_info(int (*stream_info)(struct crd_stream_info *out))
{
	g_stream_info = stream_info;
}

void
eis_server_set_capture_streams(
    int (*stream_count)(void),
    int (*stream_info_at)(int index, struct crd_stream_info *out))
{
	g_stream_count = stream_count;
	g_stream_info_at = stream_info_at;
}

struct eis_region_spec {
	char mapping[128];
	int32_t x, y, width, height;
};

/* Portal yakalamayı bağlamışsa onun ölçülerini, yoksa Wayland listesini alır.
 * libeis ofseti işaretsizdir; negatif mantıksal konumlar ortak en küçük köşeye
 * kaydırılır. */
static int
load_regions(struct eis_region_spec *out, int cap)
{
	int count = 0;

	if (cap <= 0)
		return -1;
	if (g_stream_count && g_stream_info_at) {
		int total = g_stream_count();
		if (total > cap)
			total = cap;
		for (int i = 0; i < total; i++) {
			struct crd_stream_info info;
			if (g_stream_info_at(i, &info) != 0 ||
			    info.mapping_id[0] == '\0' || info.width <= 0 || info.height <= 0) {
				fprintf(stderr,
					"crd-eis: yakalama bilgisi[%d] geçersiz (%s %dx%d +%d,%d)\n",
					i, info.mapping_id, info.width, info.height, info.x, info.y);
				continue;
			}
			snprintf(out[count].mapping, sizeof out[count].mapping, "%.127s",
				 info.mapping_id);
			out[count].x = info.x;
			out[count].y = info.y;
			out[count].width = info.width;
			out[count].height = info.height;
			count++;
		}
		if (count > 0)
			return count;
		fprintf(stderr, "crd-eis: capture_stream_info_at boş, Wayland çıktısına bakılıyor\n");
	} else if (g_stream_info) {
		struct crd_stream_info info;
		if (g_stream_info(&info) == 0 && info.mapping_id[0] != '\0' &&
		    info.width > 0 && info.height > 0) {
			snprintf(out[0].mapping, sizeof out[0].mapping, "%s", info.mapping_id);
			out[0].x = info.x;
			out[0].y = info.y;
			out[0].width = info.width;
			out[0].height = info.height;
			return 1;
		}
		fprintf(stderr, "crd-eis: capture_stream_info başarısız, Wayland çıktısına bakılıyor\n");
	}

	{
		struct crd_cikti outputs[CRD_EIS_MAX_REGIONS];
		int nmax = cap < CRD_EIS_MAX_REGIONS ? cap : CRD_EIS_MAX_REGIONS;
		int n = crd_cikti_listele(outputs, nmax);
		if (n <= 0) {
			return -1;
		}
		for (int i = 0; i < n; i++) {
			if (outputs[i].name[0] == '\0' || outputs[i].width <= 0 ||
			    outputs[i].height <= 0)
				continue;
			snprintf(out[count].mapping, sizeof out[count].mapping, "%.127s",
				 outputs[i].name);
			out[count].x = outputs[i].x;
			out[count].y = outputs[i].y;
			out[count].width = outputs[i].width;
			out[count].height = outputs[i].height;
			count++;
		}
		return count > 0 ? count : -1;
	}
}

static struct eis *g_eis;
static int g_client_fd = -1;
static pthread_t g_dispatch_thread;
static pthread_mutex_t g_eis_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool g_dispatch_running;
static atomic_bool g_initialized;

/* Aygıtı olan istemciler; harita kuşağı değişince aygıtları yeniden kurulur. */
#define CRD_EIS_MAX_CLIENTS 8
static struct eis_client *g_bound[CRD_EIS_MAX_CLIENTS];
static unsigned g_device_generation;
static atomic_uint g_regions_generation;
static unsigned g_device_regions_generation;

void
eis_server_notify_regions_changed(void)
{
	atomic_fetch_add(&g_regions_generation, 1);
}

static void
bound_add(struct eis_client *client)
{
	for (size_t i = 0; i < CRD_EIS_MAX_CLIENTS; i++) {
		if (g_bound[i] == client) {
			return;
		}
	}
	for (size_t i = 0; i < CRD_EIS_MAX_CLIENTS; i++) {
		if (!g_bound[i]) {
			g_bound[i] = eis_client_ref(client);
			return;
		}
	}
	fprintf(stderr, "crd-eis: istemci listesi dolu, harita değişimi bu istemciye gitmez\n");
}

static void
bound_remove(struct eis_client *client)
{
	for (size_t i = 0; i < CRD_EIS_MAX_CLIENTS; i++) {
		if (g_bound[i] == client) {
			eis_client_unref(g_bound[i]);
			g_bound[i] = NULL;
		}
	}
}

static bool
seat_bind_wants_device(struct eis_event *event)
{
	static const enum eis_device_capability caps[] = {
	    EIS_DEVICE_CAP_KEYBOARD,
	    EIS_DEVICE_CAP_POINTER,
	    EIS_DEVICE_CAP_POINTER_ABSOLUTE,
	    EIS_DEVICE_CAP_BUTTON,
	    EIS_DEVICE_CAP_SCROLL,
	    EIS_DEVICE_CAP_TEXT,
	};

	for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
		if (eis_event_seat_has_capability(event, caps[i])) {
			return true;
		}
	}
	return false;
}

/* Aygıtı kurar ama eklemez; çağıran eis_device_add ile yayımlar. */
static struct eis_device *
new_bound_device(struct eis_seat *seat, bool with_text)
{
	struct eis_device *device;
	struct eis_region *region;
	int km_ret;

	device = eis_seat_new_device(seat);
	if (!device) {
		return NULL;
	}

	eis_device_configure_type(device, EIS_DEVICE_TYPE_VIRTUAL);
	eis_device_configure_name(device, CRD_EIS_DEVICE_NAME);
	eis_device_configure_capability(device, EIS_DEVICE_CAP_KEYBOARD);
	eis_device_configure_capability(device, EIS_DEVICE_CAP_POINTER);
	eis_device_configure_capability(device, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
	eis_device_configure_capability(device, EIS_DEVICE_CAP_BUTTON);
	eis_device_configure_capability(device, EIS_DEVICE_CAP_SCROLL);
	/* CRD 157 metin tuşunu klavye olayına çevirir ve TEXT bağlamaz.
	   Bağlamayan istemciye bu yeteneği koymak aygıtı reddettirebilir. */
	if (with_text) {
		eis_device_configure_capability(device, EIS_DEVICE_CAP_TEXT);
	}

	{
		struct eis_region_spec specs[CRD_EIS_MAX_REGIONS];
		int nreg = load_regions(specs, CRD_EIS_MAX_REGIONS);
		int32_t min_x = 0, min_y = 0;

		if (nreg <= 0) {
			fprintf(stderr, "crd-eis: bölge yok, aygıt eklenmedi\n");
			eis_device_unref(device);
			return NULL;
		}
		for (int i = 0; i < nreg; i++) {
			if (specs[i].x < min_x)
				min_x = specs[i].x;
			if (specs[i].y < min_y)
				min_y = specs[i].y;
		}
		for (int i = 0; i < nreg; i++) {
			uint32_t rx = (uint32_t)((int64_t)specs[i].x - min_x);
			uint32_t ry = (uint32_t)((int64_t)specs[i].y - min_y);

			region = eis_device_new_region(device);
			if (!region) {
				eis_device_unref(device);
				return NULL;
			}
			eis_region_set_size(region, (uint32_t)specs[i].width,
					    (uint32_t)specs[i].height);
			eis_region_set_offset(region, rx, ry);
			eis_region_set_mapping_id(region, specs[i].mapping);
			eis_region_add(region);
			eis_region_unref(region);
			fprintf(stderr, "crd-eis: bölge[%d] %s %dx%d +%u,%u\n",
				i, specs[i].mapping, specs[i].width, specs[i].height,
				rx, ry);
		}
	}

	km_ret = eis_xkb_attach_to_device(device);
	if (km_ret != 0) {
		fprintf(stderr, "crd-eis: klavye haritası eklenemedi: %d\n", km_ret);
		eis_device_unref(device);
		return NULL;
	}
	return device;
}

static struct eis_device *
create_bound_device(struct eis_seat *seat, bool with_text)
{
	struct eis_device *device;

	g_device_generation = eis_xkb_keymap_generation();
	g_device_regions_generation = atomic_load(&g_regions_generation);
	device = new_bound_device(seat, with_text);
	if (device) {
		eis_device_add(device);
	}
	return device;
}

/* Masaüstü veya ekran düzeni değişince aygıt yeni harita/bölgelerle eklenir.
 * CRD eski cihazı kesintiye uğratmadan önce yenisini görmelidir (button_devices_). */
static void
refresh_devices(void)
{
	unsigned generation = eis_xkb_keymap_generation();
	unsigned reg_gen = atomic_load(&g_regions_generation);

	if (generation == g_device_generation &&
	    reg_gen == g_device_regions_generation) {
		return;
	}
	g_device_generation = generation;
	g_device_regions_generation = reg_gen;
	for (size_t i = 0; i < CRD_EIS_MAX_CLIENTS; i++) {
		struct eis_client *client = g_bound[i];
		struct eis_device *old;
		struct eis_device *fresh;

		if (!client) {
			continue;
		}
		old = eis_client_get_user_data(client);
		if (!old) {
			continue;
		}
		fresh = new_bound_device(eis_device_get_seat(old),
					 eis_device_has_capability(old, EIS_DEVICE_CAP_TEXT));
		if (!fresh) {
			fprintf(stderr, "crd-eis: yeni düzenle aygıt kurulamadı, eskisi kalıyor\n");
			continue;
		}
		eis_device_add(fresh);
		eis_client_set_user_data(client, fresh);
		eis_device_remove(old);
		eis_device_unref(old);
		fprintf(stderr, "crd-eis: aygıt güncel harita ve bölgelerle yenilendi: %s\n",
			eis_xkb_keymap_source());
	}
}

static void
provision_seat_for_client(struct eis_client *client)
{
	struct eis_seat *seat;

	seat = eis_client_new_seat(client, CRD_EIS_SEAT_NAME);
	if (!seat) {
		return;
	}

	eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
	eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER);
	eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
	eis_seat_configure_capability(seat, EIS_DEVICE_CAP_BUTTON);
	eis_seat_configure_capability(seat, EIS_DEVICE_CAP_SCROLL);
	eis_seat_configure_capability(seat, EIS_DEVICE_CAP_TEXT);
	eis_seat_add(seat);
	eis_seat_unref(seat);
}

static void
handle_seat_bind(struct eis_event *event)
{
	struct eis_client *client;
	struct eis_seat *seat;
	struct eis_device *existing;
	struct eis_device *device;
	bool wants_device;

	client = eis_event_get_client(event);
	seat = eis_event_get_seat(event);
	if (!client || !seat) {
		return;
	}

	wants_device = seat_bind_wants_device(event);
	existing = eis_client_get_user_data(client);

	if (wants_device && !existing) {
		device = create_bound_device(
		    seat, eis_event_seat_has_capability(event, EIS_DEVICE_CAP_TEXT));
		if (device) {
			eis_client_set_user_data(client, device);
			bound_add(client);
		}
		return;
	}

	if (!wants_device && existing) {
		eis_device_remove(existing);
		eis_device_unref(existing);
		eis_client_set_user_data(client, NULL);
		bound_remove(client);
	}
}

static void
handle_seat_device_requested(struct eis_event *event)
{
	struct eis_client *client;
	struct eis_seat *seat;

	client = eis_event_get_client(event);
	seat = eis_event_get_seat(event);
	if (!client || !seat) {
		return;
	}
	if (eis_client_get_user_data(client)) {
		return;
	}
	if (!seat_bind_wants_device(event)) {
		return;
	}

	handle_seat_bind(event);
}

static void
process_eis_event(struct eis_event *event)
{
	enum eis_event_type type;

	type = eis_event_get_type(event);
	switch (type) {
	case EIS_EVENT_CLIENT_CONNECT: {
		struct eis_client *client = eis_event_get_client(event);
		if (!client) {
			break;
		}
		if (!eis_client_is_sender(client)) {
			eis_client_disconnect(client);
			break;
		}
		eis_client_connect(client);
		provision_seat_for_client(client);
		break;
	}
	case EIS_EVENT_SEAT_BIND:
		handle_seat_bind(event);
		break;
	case EIS_EVENT_SEAT_DEVICE_REQUESTED:
		handle_seat_device_requested(event);
		break;
	case EIS_EVENT_DEVICE_READY: {
		struct eis_device *device = eis_event_get_device(event);
		if (device) {
			eis_device_resume(device);
		}
		break;
	}
	case EIS_EVENT_CLIENT_DISCONNECT: {
		struct eis_client *client = eis_event_get_client(event);
		struct eis_device *device;
		if (!client) {
			break;
		}
		device = eis_client_get_user_data(client);
		if (device) {
			eis_device_remove(device);
			eis_device_unref(device);
			eis_client_set_user_data(client, NULL);
		}
		bound_remove(client);
		break;
	}
	default:
		break;
	}
}

static void
drain_eis_events(void)
{
	struct eis_event *event;

	for (;;) {
		event = eis_get_event(g_eis);
		if (!event) {
			break;
		}
		process_eis_event(event);
		eis_event_unref(event);
	}
}

static void *
dispatch_main(void *arg)
{
	struct pollfd pfd;

	(void)arg;

	pfd.fd = eis_get_fd(g_eis);
	pfd.events = POLLIN;

	while (atomic_load(&g_dispatch_running)) {
		int ready = poll(&pfd, 1, 100);
		if (ready < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		pthread_mutex_lock(&g_eis_mu);
		if (ready > 0) {
			eis_dispatch(g_eis);
			drain_eis_events();
		}
		/* Olay işlenirken yayımlanan harita olay kuyruğu dışında uygulanır. */
		refresh_devices();
		pthread_mutex_unlock(&g_eis_mu);
	}

	return NULL;
}

int
eis_server_init(void)
{
	int ret;

	if (atomic_load(&g_initialized)) {
		return -EBUSY;
	}

	g_eis = eis_new(NULL);
	if (!g_eis) {
		return -ENOMEM;
	}

	ret = eis_set_flag(g_eis, EIS_FLAG_DEVICE_READY);
	if (ret != 0) {
		eis_unref(g_eis);
		g_eis = NULL;
		return ret;
	}

	ret = eis_setup_backend_fd(g_eis);
	if (ret != 0) {
		eis_unref(g_eis);
		g_eis = NULL;
		return ret;
	}

	g_client_fd = eis_backend_fd_add_client(g_eis);
	if (g_client_fd < 0) {
		ret = g_client_fd;
		eis_unref(g_eis);
		g_eis = NULL;
		g_client_fd = -1;
		return ret;
	}

	atomic_store(&g_dispatch_running, true);
	ret = pthread_create(&g_dispatch_thread, NULL, dispatch_main, NULL);
	if (ret != 0) {
		close(g_client_fd);
		g_client_fd = -1;
		eis_unref(g_eis);
		g_eis = NULL;
		return -ret;
	}

	atomic_store(&g_initialized, true);
	return 0;
}

int
eis_client_fd(void)
{
	if (!atomic_load(&g_initialized) || g_client_fd < 0) {
		return -EINVAL;
	}
	return g_client_fd;
}

int
eis_open_client_fd(void)
{
	int fd;

	if (!atomic_load(&g_initialized) || g_eis == NULL) {
		return -EINVAL;
	}
	pthread_mutex_lock(&g_eis_mu);
	fd = eis_backend_fd_add_client(g_eis);
	pthread_mutex_unlock(&g_eis_mu);
	return fd;
}
