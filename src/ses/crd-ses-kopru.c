#include "fifo_yazici.h"

#include <pipewire/pipewire.h>
#include <signal.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	struct pw_main_loop *dongu;
	struct pw_stream *akis;
	fifo_yazici_t yazici;
	int hata_cikis;
} kopru_t;

static void on_durum_degisti(void *veri, enum pw_stream_state eski,
			     enum pw_stream_state yeni, const char *hata)
{
	kopru_t *k = veri;
	(void)eski;

	if (yeni == PW_STREAM_STATE_ERROR) {
		fprintf(stderr, "crd-ses-kopru: akış hatası: %s\n",
			hata ? hata : "bilinmeyen");
		k->hata_cikis = 1;
		pw_main_loop_quit(k->dongu);
	}
}

static void on_islem(void *veri)
{
	kopru_t *k = veri;
	struct pw_buffer *b = pw_stream_dequeue_buffer(k->akis);
	if (!b) {
		return;
	}

	struct spa_data *d = &b->buffer->datas[0];
	if (d->data && d->chunk && d->chunk->size > 0 &&
	    d->chunk->offset < d->maxsize) {
		size_t max_len = (size_t)(d->maxsize - d->chunk->offset);
		size_t n = d->chunk->size;
		if (n > max_len) {
			n = max_len;
		}
		fifo_yazici_it(&k->yazici, (const uint8_t *)d->data + d->chunk->offset, n);
	}

	pw_stream_queue_buffer(k->akis, b);
}

static void on_sinyal(void *veri, int sinyal)
{
	kopru_t *k = veri;
	(void)sinyal;
	pw_main_loop_quit(k->dongu);
}

static const struct pw_stream_events akis_olaylari = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_durum_degisti,
	.process = on_islem,
};

static void kullanim(const char *prog)
{
	fprintf(stderr, "kullanım: %s [--target <sink_node_name>] <fifo_yolu>\n", prog);
}

int main(int argc, char *argv[])
{
	const char *hedef = NULL;
	const char *fifo_yolu = NULL;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--target") == 0) {
			if (i + 1 >= argc) {
				kullanim(argv[0]);
				return 2;
			}
			hedef = argv[++i];
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			kullanim(argv[0]);
			return 0;
		} else if (argv[i][0] == '-') {
			fprintf(stderr, "crd-ses-kopru: bilinmeyen seçenek: %s\n", argv[i]);
			kullanim(argv[0]);
			return 2;
		} else if (!fifo_yolu) {
			fifo_yolu = argv[i];
		} else {
			kullanim(argv[0]);
			return 2;
		}
	}

	if (!fifo_yolu) {
		kullanim(argv[0]);
		return 2;
	}

	static kopru_t k;
	memset(&k, 0, sizeof(k));

	if (fifo_yazici_baslat(&k.yazici, fifo_yolu) < 0) {
		perror("crd-ses-kopru: fifo_yazici_baslat");
		return 1;
	}

	pw_init(&argc, &argv);

	k.dongu = pw_main_loop_new(NULL);
	if (!k.dongu) {
		fprintf(stderr, "crd-ses-kopru: pw_main_loop_new başarısız\n");
		fifo_yazici_durdur(&k.yazici);
		pw_deinit();
		return 1;
	}

	struct pw_loop *loop = pw_main_loop_get_loop(k.dongu);
	pw_loop_add_signal(loop, SIGINT, on_sinyal, &k);
	pw_loop_add_signal(loop, SIGTERM, on_sinyal, &k);

	struct pw_properties *props = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_MEDIA_ROLE, "Screen",
		PW_KEY_APP_NAME, "crd-ses",
		PW_KEY_NODE_NAME, "crd-ses",
		PW_KEY_STREAM_CAPTURE_SINK, "true",
		PW_KEY_NODE_PASSIVE, "true",
		NULL);
	if (!props) {
		fprintf(stderr, "crd-ses-kopru: pw_properties_new başarısız\n");
		pw_main_loop_destroy(k.dongu);
		fifo_yazici_durdur(&k.yazici);
		pw_deinit();
		return 1;
	}
	if (hedef && hedef[0] != '\0') {
		pw_properties_set(props, PW_KEY_TARGET_OBJECT, hedef);
	}

	k.akis = pw_stream_new_simple(loop, "crd-ses", props, &akis_olaylari, &k);
	if (!k.akis) {
		fprintf(stderr, "crd-ses-kopru: pw_stream_new_simple başarısız\n");
		pw_main_loop_destroy(k.dongu);
		fifo_yazici_durdur(&k.yazici);
		pw_deinit();
		return 1;
	}

	uint8_t pod_buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
	const struct spa_pod *params[1];
	struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(
		.format = SPA_AUDIO_FORMAT_S16_LE,
		.rate = 48000,
		.channels = 2,
		.position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR });
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

	if (pw_stream_connect(k.akis,
			      PW_DIRECTION_INPUT,
			      PW_ID_ANY,
			      PW_STREAM_FLAG_AUTOCONNECT |
			      PW_STREAM_FLAG_MAP_BUFFERS |
			      PW_STREAM_FLAG_RT_PROCESS,
			      params, 1) < 0) {
		fprintf(stderr, "crd-ses-kopru: pw_stream_connect başarısız\n");
		pw_stream_destroy(k.akis);
		pw_main_loop_destroy(k.dongu);
		fifo_yazici_durdur(&k.yazici);
		pw_deinit();
		return 1;
	}

	pw_main_loop_run(k.dongu);

	pw_stream_destroy(k.akis);
	pw_main_loop_destroy(k.dongu);
	fifo_yazici_durdur(&k.yazici);
	pw_deinit();

	return k.hata_cikis ? 1 : 0;
}
