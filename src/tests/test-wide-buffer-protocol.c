/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

/* Feed malformed Pods directly to the native decoders. A failed parse must
 * neither dispatch a buffer callback nor retain the incoming file rights. */
#include "../modules/module-client-node/protocol-native.c"

PW_LOG_TOPIC(mod_topic, "test.wide-buffer");
#define HIGH (INT64_C(1) << 32)

static int on_use(void *data, enum spa_direction direction, uint32_t port,
		uint32_t mix, uint32_t flags, uint32_t n, struct pw_client_node_buffer *b)
{
	unsigned *calls = data;
	spa_assert_se(n == 1 && b->offset == HIGH && b->size == HIGH + 8);
	spa_assert_se((uintptr_t)b->buffer->datas[0].data == HIGH);
	(*calls)++;
	return 0;
}

static int on_buffers(void *data, enum spa_direction direction, uint32_t port,
		uint32_t mix, uint32_t n, struct spa_buffer **b)
{
	unsigned *calls = data;
	spa_assert_se(n == 1 && b[0]->n_datas == 2);
	spa_assert_se(b[0]->datas[0].fd != b[0]->datas[1].fd);
	for (uint32_t i = 0; i < 2; i++) {
		spa_assert_se(b[0]->datas[i].mapoffset == HIGH);
		spa_assert_se(close(b[0]->datas[i].fd) == 0);
	}
	(*calls)++;
	return 0;
}

static void check_server_planes(void)
{
	struct pw_proxy proxy = { 0 };
	struct spa_hook hook;
	const struct pw_client_node_events events = {
		.version = PW_VERSION_CLIENT_NODE_EVENTS, .port_use_buffers = on_use,
	};
	unsigned calls = 0;
	uint8_t storage[512];
	struct spa_pod_builder b;
	struct pw_protocol_native_message msg = { .data = storage };

	spa_hook_list_init(&proxy.object_listener_list);
	spa_hook_list_append(&proxy.object_listener_list, &hook, &events, &calls);
#define CHECK_USE(result, mem, off, len, type, ref, map, cap) do { \
	spa_pod_builder_init(&b, storage, sizeof(storage)); \
	spa_pod_builder_add_struct(&b, SPA_POD_Int(0), SPA_POD_Int(0), SPA_POD_Int(0), \
		SPA_POD_Int(0), SPA_POD_Int(1), SPA_POD_Int(mem), off, SPA_POD_Long((int64_t)(len)), \
		SPA_POD_Int(0), SPA_POD_Int(1), SPA_POD_Id(type), SPA_POD_Long((int64_t)(ref)), \
		SPA_POD_Int(0), SPA_POD_Long((int64_t)(map)), SPA_POD_Long((int64_t)(cap))); \
	msg.size = b.state.offset; \
	spa_assert_se(client_node_demarshal_port_use_buffers(&proxy, &msg) == (result)); \
} while (0)
	CHECK_USE(-EINVAL, 1, SPA_POD_Int(0), 64, SPA_DATA_MemPtr, 32, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(-HIGH), 64, SPA_DATA_MemPtr, 32, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), -1, SPA_DATA_MemPtr, 32, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), INT64_MAX, SPA_DATA_MemPtr, 32, 0, 8);
	CHECK_USE(-EINVAL, SPA_ID_INVALID, SPA_POD_Long(HIGH), 64, SPA_DATA_MemId, 1, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), 31, SPA_DATA_MemId, 1, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), 64, SPA_DATA_MemId, HIGH + 1, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), 64, SPA_DATA_MemId, SPA_ID_INVALID, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), 64, SPA_DATA_MemId, 1, HIGH, INT64_MAX);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), 64, SPA_DATA_MemPtr, 0, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), HIGH + 7, SPA_DATA_MemPtr, HIGH, 0, 8);
	CHECK_USE(-EINVAL, 1, SPA_POD_Long(HIGH), HIGH + 8, SPA_DATA_MemPtr, HIGH, 0, -1);
	spa_assert_se(calls == 0);
	CHECK_USE(0, 1, SPA_POD_Long(HIGH), HIGH + 8, SPA_DATA_MemPtr, HIGH, 0, 8);
	spa_assert_se(calls == 1);
#undef CHECK_USE
}

static void check_client_planes(void)
{
	struct pw_resource resource = { 0 };
	struct spa_hook hook;
	const struct pw_client_node_methods methods = {
		.version = PW_VERSION_CLIENT_NODE_METHODS, .port_buffers = on_buffers,
	};
	unsigned calls = 0;
	const struct { int64_t fd, offset, size; } cases[] = {
		{ -1, HIGH, 4 }, { HIGH, HIGH, 4 }, { 0, -1, 4 }, { 0, HIGH, -4 },
		{ 0, HIGH, INT64_MAX }, { 0, HIGH, 5 }, { 0, HIGH, 4 },
	};
	spa_hook_list_init(&resource.object_listener_list);
	spa_hook_list_append(&resource.object_listener_list, &hook, &methods, &calls);
	for (uint32_t i = 0; i < SPA_N_ELEMENTS(cases); i++) {
		uint8_t storage[512];
		struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
		FILE *file = tmpfile();
		spa_assert_se(file && ftruncate(fileno(file), HIGH + 4) == 0);
		int original = dup(fileno(file)), fd = original;
		fclose(file);
		struct pw_protocol_native_message msg = { .data = storage, .fds = &fd, .n_fds = 1 };
		bool valid = i + 1 == SPA_N_ELEMENTS(cases);
		spa_assert_se(original >= 0);
		spa_pod_builder_add_struct(&b,
			SPA_POD_Int(0), SPA_POD_Int(0), SPA_POD_Int(0), SPA_POD_Int(1), SPA_POD_Int(2),
			SPA_POD_Id(SPA_DATA_MemFd), SPA_POD_Fd(0), SPA_POD_Int(0),
			SPA_POD_Long(HIGH), SPA_POD_Long(INT64_C(4)),
			SPA_POD_Id(SPA_DATA_MemFd), SPA_POD_Pod(&SPA_POD_INIT_Fd(cases[i].fd).pod),
			SPA_POD_Int(0),
			SPA_POD_Long(cases[i].offset), SPA_POD_Long(cases[i].size));
		msg.size = b.state.offset;
		spa_assert_se(client_node_demarshal_port_buffers(&resource, &msg) == (valid ? 0 : -EINVAL));
		spa_assert_se(calls == (valid ? 1u : 0u));
		spa_assert_se(fcntl(original, F_GETFD) == -1 && errno == EBADF);
	}
}

int main(void)
{
	check_server_planes();
	check_client_planes();
	spa_assert_se(valid_io(1, HIGH, 8));
	spa_assert_se(valid_io(SPA_ID_INVALID, 0, 0));
	spa_assert_se(!valid_io(SPA_ID_INVALID, HIGH, 8));
	spa_assert_se(!valid_io(1, HIGH, HIGH));
	spa_assert_se(valid_activation(1, HIGH, sizeof(struct pw_node_activation)));
	spa_assert_se(!valid_activation(1, HIGH + 1, sizeof(struct pw_node_activation)));
	spa_assert_se(!valid_activation(1, HIGH, sizeof(struct pw_node_activation) - 1));
	return 0;
}
