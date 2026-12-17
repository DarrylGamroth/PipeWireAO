/* PipeWire */
/* SPDX-License-Identifier: MIT */

/* Exercise the module with real graph execution and controlled buffer loans. */
#define pw_filter_dequeue_buffer test_dequeue
#define pw_filter_queue_buffer test_queue
#include "../modules/module-ndarray-filter-chain.c"
#undef pw_filter_queue_buffer
#undef pw_filter_dequeue_buffer

static struct pw_buffer *ready[2];
static int returned[2];

struct pw_buffer *test_dequeue(void *data)
{
	enum spa_direction d = ((struct port *)data)->direction;
	struct pw_buffer *loan = ready[d];
	ready[d] = NULL;
	return loan;
}

int test_queue(void *data, struct pw_buffer *buffer)
{
	spa_assert_se(buffer->buffer->datas->type == SPA_DATA_DmaBuf);
	spa_assert_se(buffer->buffer->datas->data == NULL);
	returned[((struct port *)data)->direction]++;
	return 0;
}

int main(int argc, char **argv)
{
	struct port in = { .direction = SPA_DIRECTION_INPUT }, out = { .direction = SPA_DIRECTION_OUTPUT };
	struct port *inputs[] = { &in }, *outputs[] = { &out };
	struct pw_buffer *src[] = { NULL }, *dst[] = { NULL };
	struct spa_buffer *process_inputs[1], *process_outputs[1];
	struct impl impl = {
		.completion_fd = -1, .inputs = inputs, .outputs = outputs, .n_inputs = 1, .n_outputs = 1,
		.input_buffers = src, .output_buffers = dst,
		.process_inputs = process_inputs, .process_outputs = process_outputs,
	};
	struct pw_rdma_pool *pool;
	uint32_t sizes[] = { 16, 16, 16, 16 };
	struct spa_meta_header headers[2] = { 0 };
	struct spa_meta metas[2];
	struct spa_chunk chunks[2] = { { .size = 16, .stride = 4 }, {0} };
	struct spa_data planes[2] = { 0 };
	struct spa_buffer buffers[2];
	struct pw_buffer loans[2];
	char config[4096];
	spa_assert_se(argc == 2);
	pw_init(NULL, NULL);
	spa_assert_se(pw_rdma_pool_new(sizes, 4, &pool) == 0);
	for (int i = 0; i < 2; i++) {
		metas[i] = (struct spa_meta){ SPA_META_Header, sizeof(headers[i]), &headers[i] };
		planes[i].chunk = &chunks[i];
		buffers[i] = (struct spa_buffer){ .n_metas = 1, .metas = &metas[i],
			.n_datas = 1, .datas = &planes[i] };
		loans[i] = (struct pw_buffer){ .buffer = &buffers[i] };
	}
	planes[0].type = SPA_DATA_DmaBuf;
	planes[0].flags = SPA_DATA_FLAG_READABLE;
	planes[0].maxsize = 16;
	planes[0].fd = pw_rdma_pool_export(pool, 0);
	planes[1].type = 1u << SPA_DATA_DmaBuf;
	spa_assert_se(pw_rdma_stage_new(pool, 1, 1, &impl.stage) == 0);
	for (int i = 0; i < 2; i++)
		spa_assert_se(pw_rdma_stage_port(impl.stage, i, 16) == 0);
	filter_add_buffer(&impl, &out, &loans[1]);
	/* An external plugin can provide the same one-vector identity fixture. */
	if (argv[1][0] != '{')
		snprintf(config, sizeof(config),
			"{ nodes = [ { type = ndarray name = n plugin = \"%s\" label = scale-f32"
			" config = { shape = [ 4 ] schema = test.vector/1 } } ]"
			" inputs = [ \"n:in\" ] outputs = [ \"n:out\" ] }", argv[1]);
	spa_assert_se(spa_fgn_graph_new(argv[1][0] == '{' ? argv[1] : config, &impl.graph) == 0);
	spa_assert_se(spa_fgn_graph_activate(impl.graph) == 0);
	for (int i = 0; i < 3; i++) {
		float request[] = { i + 0.5f, -1.25f, 3.0f, 0.0f }, result[4];
		spa_assert_se(pwrite(planes[0].fd, request, 16, 0) == 16);
		headers[0].seq = i + 1;
		chunks[0].flags = i == 1 ? SPA_CHUNK_FLAG_CORRUPTED : 0;
		ready[0] = &loans[0];
		if (i != 2)
			ready[1] = &loans[1];
		process(&impl, NULL);
		spa_assert_se(returned[0] == i + 1 && returned[1] == (i == 2 ? 2 : 1));
		spa_assert_se(chunks[1].size == (i == 1 ? 0 : 16));
		if (i != 1) {
			spa_assert_se(pread(planes[1].fd, result, 16, 0) == 16);
			spa_assert_se(memcmp(request, result, 16) == 0);
		}
	}
	spa_assert_se(spa_fgn_graph_deactivate(impl.graph) == 0);
	spa_fgn_graph_free(impl.graph);
	pw_rdma_stage_destroy(impl.stage);
	close(planes[0].fd);
	spa_assert_se(pw_rdma_pool_destroy(pool) == 0);
	pw_deinit();
	return 0;
}
