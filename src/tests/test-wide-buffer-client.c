/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <spa/param/buffers.h>
#include <spa/param/ndarray-utils.h>
#include <spa/pod/builder.h>
#include <pipewire/pipewire.h>
#include <pipewire/mem.h>

#define FOUR_GIB (UINT64_C(1) << 32)
#define CLIENT_OFFSET (FOUR_GIB + 123)
#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "%d: %s failed\n", __LINE__, #expr); exit(1); } } while (0)

struct endpoint {
	struct pw_main_loop *loop;
	struct pw_stream *stream;
	struct pw_mempool *pool;
	bool source, client_alloc, hold;
	uint64_t bytes;
	uint32_t type, planes, added, removed, frame, seen;
	struct pw_buffer *slots[2];

	/* Opt-in populated, single-plane F32 transfers. */
	bool full;
	uint64_t payload, second, total;
	struct pw_memblock *shared;
	_Atomic(struct pw_buffer *) prepared;
	struct pw_buffer *held[2];
	uint32_t held_frame[2];
};

static void state_changed(void *data, enum pw_stream_state old,
		enum pw_stream_state state, const char *error)
{
	if (state == PW_STREAM_STATE_ERROR) {
		fprintf(stderr, "stream error: %s\n", error);
		exit(1);
	}
	if (state == PW_STREAM_STATE_PAUSED)
		puts("READY");
	if (state == PW_STREAM_STATE_STREAMING)
		puts("STREAMING");
}

/* For exact pool and displacement tests, put two disjoint slots in one
 * MemFd. Fill alignment gaps as well, so no test relies on sparse zeros. */
static struct pw_memblock *shared_pool(struct endpoint *ep)
{
	if (!ep->shared) {
		struct pw_memblock *m = pw_mempool_alloc(ep->pool,
			PW_MEMBLOCK_FLAG_READWRITE | PW_MEMBLOCK_FLAG_MAP | PW_MEMBLOCK_FLAG_SEAL,
			SPA_DATA_MemFd, ep->total);
		CHECK(m && m->map);
		uint8_t *base = m->map->ptr;
		memset(base + ep->bytes, 0xa5, ep->second - ep->bytes);
		memset(base + ep->second + ep->bytes, 0x5a, ep->total - ep->second - ep->bytes);
		ep->shared = m;
	}
	return ep->shared;
}

static void add_buffer(void *userdata, struct pw_buffer *buffer)
{
	struct endpoint *ep = userdata;
	struct spa_buffer *b = buffer->buffer;
	struct spa_data *d = b->datas;

	uint32_t slot = ep->added - ep->removed;
	CHECK(b->n_datas == ep->planes && slot < 2);
	ep->slots[slot] = buffer;
	uint64_t displacement = ep->full ? (slot ? ep->second : 0) : CLIENT_OFFSET;
	if (ep->source && ep->client_alloc) {
		struct pw_memblock *m = ep->full ? shared_pool(ep) : pw_mempool_alloc(ep->pool,
				PW_MEMBLOCK_FLAG_READWRITE | PW_MEMBLOCK_FLAG_MAP | PW_MEMBLOCK_FLAG_SEAL,
				SPA_DATA_MemFd, CLIENT_OFFSET + ep->bytes);
		CHECK(m && m->map && b->n_datas == 1);
		buffer->user_data = m;
		d->type = SPA_DATA_MemFd;
		d->flags = SPA_DATA_FLAG_READWRITE | SPA_DATA_FLAG_MAPPABLE;
		d->fd = m->fd;
		d->mapoffset = displacement;
		d->data = SPA_PTROFF(m->map->ptr, displacement, void);
		d->maxsize = ep->bytes;
	}
	for (uint32_t i = 0; i < b->n_datas; i++) {
		CHECK(d[i].data && d[i].chunk && d[i].type == ep->type);
		CHECK(d[i].maxsize == ep->bytes);
		if (ep->client_alloc)
			CHECK(d[i].mapoffset == displacement);
		if (ep->type == SPA_DATA_MemPtr && i > 0)
			CHECK((uintptr_t)d[i].data - (uintptr_t)d[i-1].data >= ep->bytes);
	}
	if (ep->full) {
		struct stat st;
		CHECK(fstat(d->fd, &st) == 0);
		CHECK(st.st_size >= 0 && (uint64_t)st.st_size >= ep->bytes);
		CHECK(!ep->client_alloc || (uint64_t)st.st_size == ep->total);
		CHECK(d->mapoffset <= (uint64_t)st.st_size - ep->bytes);
		printf("FILE %u dev=%ju ino=%ju bytes=%ju offset=%"PRIu64"\n", slot,
			(uintmax_t)st.st_dev, (uintmax_t)st.st_ino, (uintmax_t)st.st_size,
			d->mapoffset);
	}
	if (!ep->client_alloc && slot == 1)
		CHECK(d->mapoffset >= ep->planes * ep->bytes);
	printf("ADD %u offset=%"PRIu64" bytes=%"PRIu64" planes=%u\n",
		ep->added++, d->mapoffset, ep->bytes, b->n_datas);
}

static void remove_buffer(void *userdata, struct pw_buffer *buffer)
{
	struct endpoint *ep = userdata;
	ep->removed++;
	CHECK(ep->removed <= ep->added);
	if (ep->source && ep->client_alloc) {
		if (!ep->full)
			pw_memblock_unref(buffer->user_data);
		else if (ep->removed == ep->added) {
			pw_memblock_unref(ep->shared);
			ep->shared = NULL;
		}
	}
	if (ep->full)
		printf("REMOVE %u\n", ep->removed);
}

static uint64_t now_ns(void)
{
	struct timespec t;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
	return (uint64_t)t.tv_sec * SPA_NSEC_PER_SEC + t.tv_nsec;
}

static void check_format(void *userdata, uint32_t id, const struct spa_pod *param)
{
	struct endpoint *ep = userdata;
	struct spa_ndarray_info info;

	if (!ep->full || id != SPA_PARAM_Format || !param)
		return;
	CHECK(spa_format_ndarray_parse(param, &info) == 0);
	CHECK(info.element_type == SPA_ELEMENT_TYPE_F32_LE);
	CHECK(info.layout == SPA_NDARRAY_LAYOUT_ROW_MAJOR);
	CHECK(info.n_dimensions == 1 && info.shape[0] == ep->payload / 4);
	puts("FORMAT");
}

static unsigned slot_index(struct endpoint *ep, struct pw_buffer *buffer)
{
	CHECK(buffer && (buffer == ep->slots[0] || buffer == ep->slots[1]));
	return buffer == ep->slots[1];
}

/* Each frame has a distinct, invertible sequence of finite F32 bit
 * patterns, including above word index 2^30. */
static void transfer(struct endpoint *ep, struct pw_buffer *buffer, uint32_t frame)
{
	struct spa_data *d = buffer->buffer->datas;
	uint64_t start = now_ns(), offset = 0;
	uint32_t tag = (frame * UINT32_C(0x9e3779b9)) & UINT32_C(0x1fffffff);
	uint32_t *words = d->data;

	/* With a short view the capacity stays fixed. Vary only chunk.offset.
	 * Populate and check the whole plane, including both guard regions. */
	if (ep->payload < ep->bytes)
		offset = ep->bytes - 8192 - 4 + 4 * (frame % 3);
	CHECK(offset <= ep->bytes - ep->payload);
	CHECK((uintptr_t)words % sizeof(*words) == 0);
	if (ep->source) {
		*d->chunk = (struct spa_chunk) {
			.offset = offset, .size = ep->payload, .stride = 4,
		};
		for (uint64_t i = 0; i < ep->bytes / 4; i++)
			words[i] = UINT32_C(0x00800000) + ((uint32_t)i ^ tag);
		buffer->size = ep->payload / 4;
	} else {
		CHECK(d->chunk->offset == offset && d->chunk->size == ep->payload);
		CHECK(d->chunk->stride == 4 && d->chunk->flags == 0);
		for (uint64_t i = 0; i < ep->bytes / 4; i++) {
			if (((words[i] - UINT32_C(0x00800000)) ^ tag) != i) {
				fprintf(stderr, "frame %u mismatch at byte %"PRIu64"\n", frame, 4 * i);
				exit(1);
			}
		}
		/* Check the first and last payload words via the file coordinates
		 * independently of the receiver's mapped pointer. */
		for (unsigned end = 0; end < 2; end++) {
			uint64_t pos = offset + (end ? ep->payload - 4 : 0);
			uint32_t value;
			CHECK(pread(d->fd, &value, sizeof(value), d->mapoffset + pos) == sizeof(value));
			CHECK(value == words[pos / 4]);
		}
	}
	printf("PASS %u slot=%u offset=%"PRIu64" ns=%"PRIu64"\n",
		frame, slot_index(ep, buffer), offset, now_ns() - start);
}

static void consume(struct endpoint *ep)
{
	struct pw_buffer *b = pw_stream_dequeue_buffer(ep->stream);
	if (b == NULL)
		return;
	unsigned slot = slot_index(ep, b);
	CHECK(ep->held[slot] == NULL);
	transfer(ep, b, ep->frame);
	if (ep->hold) {
		ep->held[slot] = b;
		ep->held_frame[slot] = ep->frame;
	} else
		CHECK(pw_stream_queue_buffer(ep->stream, b) >= 0);
	printf("RECEIVED %u\n", ep->frame++);
}

static void control(struct endpoint *ep, char command)
{
	if (!ep->source) {
		unsigned slot = command - '0';
		CHECK(slot < 2 && ep->held[slot]);
		/* Re-read before returning the loan. A blocked producer must
		 * not have changed even a single element. */
		transfer(ep, ep->held[slot], ep->held_frame[slot]);
		CHECK(pw_stream_queue_buffer(ep->stream, ep->held[slot]) >= 0);
		ep->held[slot] = NULL;
		printf("RELEASED %u\n", slot);
		return;
	}
	CHECK(atomic_load(&ep->prepared) == NULL);
	if (command == '?') {
		for (unsigned i = 0; i < 8; i++) {
			CHECK(pw_stream_dequeue_buffer(ep->stream) == NULL);
			CHECK(errno == EBUSY || errno == EAGAIN || errno == EPIPE);
		}
		printf("BLOCKED %u\n", ep->frame);
		return;
	}
	CHECK(command == '!');
	struct pw_buffer *b = pw_stream_dequeue_buffer(ep->stream);
	/* A busy first slot is rotated to the back of the dequeued ring. */
	if (b == NULL && errno == EBUSY)
		b = pw_stream_dequeue_buffer(ep->stream);
	CHECK(b != NULL);
	transfer(ep, b, ep->frame++);
	atomic_store(&ep->prepared, b);
	CHECK(pw_stream_trigger_process(ep->stream) >= 0);
}

static void process(void *userdata)
{
	struct endpoint *ep = userdata;
	if (ep->full) {
		/* The main loop does bulk work. The driver's process callback
		 * publishes only a prepared loan. */
		if (ep->source) {
			struct pw_buffer *b = atomic_exchange(&ep->prepared, NULL);
			if (b)
				CHECK(pw_stream_queue_buffer(ep->stream, b) >= 0);
		} else
			consume(ep);
		return;
	}
	struct pw_buffer *buffer = pw_stream_dequeue_buffer(ep->stream);
	uint64_t n = ep->bytes;
	const uint64_t positions[] = { 0, 1, FOUR_GIB / 2 - 1, FOUR_GIB / 2,
		FOUR_GIB - 1, FOUR_GIB, FOUR_GIB + 1, n - 1 };
	if (buffer == NULL)
		return;
	CHECK(ep->added == 2);
	CHECK(buffer == ep->slots[0] || buffer == ep->slots[1]);
	ep->seen |= buffer == ep->slots[0] ? 1 : 2;
	/* Exercise both slots with a full span, then a high subview. */
	uint64_t offset = ep->frame >= 2 ? n - 16 : 0;
	int64_t stride = (ep->frame & 1) ? -4 : 4;
	for (uint32_t i = 0; i < ep->planes; i++) {
		struct spa_data *d = &buffer->buffer->datas[i];
		uint8_t *bytes = d->data;
		if (ep->source) {
			d->chunk->offset = offset;
			d->chunk->size = n - offset;
			d->chunk->stride = stride;
		} else {
			CHECK(d->chunk->offset == offset && d->chunk->size == n - offset);
			CHECK(d->chunk->stride == stride);
		}
		for (uint32_t k = 0; k < SPA_N_ELEMENTS(positions); k++) {
			uint64_t pos = positions[k];
			uint8_t value = 1 + (ep->frame * 43 + i * 11 + k) % 255;
			if (pos >= n || pos < offset)
				continue;
			if (ep->source)
				bytes[pos] = value;
			else {
				CHECK(bytes[pos] == value);
				if (d->type == SPA_DATA_MemFd) {
					uint8_t observed;
					CHECK(pread(d->fd, &observed, 1, d->mapoffset + pos) == 1);
					CHECK(observed == value);
				}
			}
		}
	}
	ep->frame++;
	if (ep->frame == 4)
		CHECK(ep->seen == 3);
	if (ep->hold) {
		puts("HELD");
		return;
	}
	CHECK(pw_stream_queue_buffer(ep->stream, buffer) >= 0);
	printf("FRAME %u\n", ep->frame);
}

static void trigger(void *userdata, int fd, uint32_t mask)
{
	struct endpoint *ep = userdata;
	char c;
	CHECK(read(fd, &c, 1) == 1);
	if (ep->full) {
		control(ep, c);
		return;
	}
	CHECK(pw_stream_trigger_process(ep->stream) >= 0);
}

static void stop(void *userdata, int sig)
{
	struct endpoint *ep = userdata;
	pw_main_loop_quit(ep->loop);
}

static const struct pw_stream_events events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = state_changed,
	.param_changed = check_format,
	.add_buffer = add_buffer,
	.remove_buffer = remove_buffer,
	.process = process,
};

int main(int argc, char **argv)
{
	struct endpoint ep = { 0 };
	struct pw_context *context;
	struct pw_core *core;
	struct pw_loop *loop;
	struct spa_hook listener;
	uint8_t storage[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	const struct spa_pod *params[2];
	enum pw_stream_flags flags = PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_NO_CONVERT;

	CHECK(argc == 5 || argc == 9);
	setbuf(stdout, NULL);
	ep.source = spa_streq(argv[1], "source");
	ep.hold = spa_streq(argv[1], "hold");
	ep.client_alloc = spa_streq(argv[2], "client");
	ep.type = spa_streq(argv[2], "ptr") ? SPA_DATA_MemPtr : SPA_DATA_MemFd;
	ep.bytes = strtoull(argv[3], NULL, 10);
	ep.planes = atoi(argv[4]);
	CHECK(ep.bytes >= 16 && ep.bytes <= INT64_MAX && ep.planes > 0);
	if (argc == 9) {
		ep.full = true;
		ep.payload = strtoull(argv[5], NULL, 10);
		ep.second = strtoull(argv[6], NULL, 10);
		ep.total = strtoull(argv[7], NULL, 10);
		ep.frame = strtoul(argv[8], NULL, 10);
		CHECK(ep.type == SPA_DATA_MemFd && ep.planes == 1);
		CHECK(ep.bytes <= FOUR_GIB + 8192 && ep.bytes % 4 == 0);
		CHECK(ep.payload >= 4 && ep.payload % 4 == 0 && ep.payload <= ep.bytes);
		CHECK(ep.payload == ep.bytes || (ep.payload == 4096 && ep.bytes >= 8196));
		CHECK(!ep.client_alloc || (ep.total <= 2 * (FOUR_GIB + 8192) &&
			ep.total >= ep.bytes && ep.second >= ep.bytes &&
			ep.second <= ep.total - ep.bytes && ep.second % 4 == 0));
		if (!ep.source)
			flags &= ~PW_STREAM_FLAG_RT_PROCESS;
		atomic_init(&ep.prepared, NULL);
	}
	pw_init(NULL, NULL);
	CHECK((ep.loop = pw_main_loop_new(NULL)));
	loop = pw_main_loop_get_loop(ep.loop);
	pw_loop_enter(loop);
	CHECK(pw_loop_add_signal(loop, SIGTERM, stop, &ep));
	CHECK((ep.pool = pw_mempool_new(NULL)));
	context = pw_context_new(loop, pw_properties_new("mem.allow-mlock", "false", NULL), 0);
	CHECK(context && (core = pw_context_connect(context, NULL, 0)));
	ep.stream = pw_stream_new(core, argv[1], pw_properties_new(
			PW_KEY_NODE_NAME, ep.source ? "wide-source" : "wide-sink",
			PW_KEY_MEDIA_TYPE, "Application", "mem.allow-mlock", "false", NULL));
	CHECK(ep.stream);
	pw_stream_add_listener(ep.stream, &listener, &events, &ep);
	if (ep.full) {
		struct spa_ndarray_info info = SPA_NDARRAY_INFO_INIT(
			.element_type = SPA_ELEMENT_TYPE_F32_LE,
			.layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR,
			.n_dimensions = 1, .shape = { ep.payload / 4 });
		params[0] = spa_format_ndarray_build(&b, SPA_PARAM_EnumFormat, &info);
		CHECK(params[0]);
	} else {
		params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
			SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_application),
			SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_ndarray),
			SPA_FORMAT_NDARRAY_schema, SPA_POD_String("org.pipewire.test.sparse-planes/1"));
	}
	params[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(2),
			SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(ep.planes),
			SPA_PARAM_BUFFERS_size, SPA_POD_Long((int64_t)ep.bytes),
			SPA_PARAM_BUFFERS_stride, SPA_POD_Long(INT64_C(4)),
			SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << ep.type));
	if (ep.source)
		flags |= PW_STREAM_FLAG_DRIVER;
	if (ep.source || (ep.hold && ep.full)) {
		CHECK(pw_loop_add_io(loop, STDIN_FILENO, SPA_IO_IN, false, trigger, &ep));
	}
	flags |= ep.source && ep.client_alloc ? PW_STREAM_FLAG_ALLOC_BUFFERS : PW_STREAM_FLAG_MAP_BUFFERS;
	CHECK(pw_stream_connect(ep.stream, ep.source ? PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT,
			PW_ID_ANY, flags, params, 2) >= 0);
	pw_main_loop_run(ep.loop);
	pw_stream_destroy(ep.stream);
	CHECK(ep.added == ep.removed && ep.shared == NULL);
	pw_core_disconnect(core);
	pw_context_destroy(context);
	pw_mempool_destroy(ep.pool);
	pw_loop_leave(loop);
	pw_main_loop_destroy(ep.loop);
	pw_deinit();
	return 0;
}
