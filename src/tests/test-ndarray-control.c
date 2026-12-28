/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include <spa/param/props.h>

/* Drive both private handlers with the same Props. Control when a state
 * change arrives, whether work has drained and when publication fails. */
#define pw_filter_set_active test_set_active
#define pw_filter_get_data_loop test_data_loop
#define pw_filter_completion_pending test_pending
#define pw_filter_update_params test_publish
#define pw_filter_set_error test_error
#ifdef TEST_CHAIN
#define spa_fgn_graph_reset test_reset
#include "../modules/module-ndarray-filter-chain.c"
typedef struct impl host_t;
#else
#include "../pipewire/ndarray-filter.c"
typedef struct pw_ndarray_filter host_t;
#endif

static struct pw_loop *loop;
static int activation_result, reset_result, publish_result;
static unsigned activations, resets, publications, errors;
static bool draining;
static struct pw_ao_run_control_status run;
static struct pw_ao_reset_control_status reset;

int test_set_active(struct pw_filter *filter, bool active)
{
	host_t *host = (host_t *)filter;

	spa_assert_se(host->requested_state == (active ?
			PW_AO_RUN_CONTROL_STATE_RUNNING : PW_AO_RUN_CONTROL_STATE_STOPPED));
	activations++;
	return activation_result;
}

struct pw_loop *test_data_loop(struct pw_filter *filter SPA_UNUSED)
{
	return loop;
}

bool test_pending(struct pw_filter *filter SPA_UNUSED)
{
	return draining;
}

#ifdef TEST_CHAIN
int test_reset(struct spa_fgn_graph *graph SPA_UNUSED)
#else
static int test_reset(void *data SPA_UNUSED)
#endif
{
	resets++;
	return reset_result;
}

int test_error(struct pw_filter *filter SPA_UNUSED, int res,
		const char *message SPA_UNUSED, ...)
{
	spa_assert_se(res == publish_result);
	errors++;
	return 0;
}

int test_publish(struct pw_filter *filter SPA_UNUSED, void *port,
		const struct spa_pod **params, uint32_t count)
{
	/* The chain prepends graph Props. This standalone fixture has no owner Props. */
#ifdef TEST_CHAIN
	const uint32_t offset = 1;
#else
	const uint32_t offset = 0;
#endif
	spa_assert_se(port == NULL && count == offset + 2);
	spa_assert_se(pw_ao_run_control_parse_status(params[offset], &run) == 0);
	spa_assert_se(pw_ao_reset_control_parse_status(params[offset + 1], &reset) == 0);
	publications++;
	return publish_result;
}

static void dispatch(host_t *host SPA_UNUSED)
{
#ifdef TEST_CHAIN
	main_event(host, 1);
#endif
}

enum action { START, STOP, RESET, STREAMING, PAUSED, BAD_RUN, BAD_RESET };

static void send_request(host_t *host, enum action action, int64_t token)
{
	uint8_t buffer[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	struct spa_pod *pod;

	if (action == BAD_RUN || action == BAD_RESET) {
		/* A known token but missing required fields. */
		const char *key = action == BAD_RUN ? PW_AO_RUN_CONTROL_KEY_REQUEST_TOKEN
				: PW_AO_RESET_CONTROL_KEY_REQUEST_TOKEN;
		struct spa_pod_frame object, values;
		spa_pod_builder_push_object(&b, &object, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
		spa_pod_builder_prop(&b, SPA_PROP_params, 0);
		spa_pod_builder_push_struct(&b, &values);
		spa_pod_builder_add(&b, SPA_POD_String(key), SPA_POD_Long(token), 0);
		spa_pod_builder_pop(&b, &values);
		pod = spa_pod_builder_pop(&b, &object);
	} else if (action == RESET) {
		pod = pw_ao_reset_control_build_request(&b, token);
	} else {
		pod = pw_ao_run_control_build_request(&b, token, action == START ?
				PW_AO_RUN_CONTROL_STATE_RUNNING : PW_AO_RUN_CONTROL_STATE_STOPPED);
	}
	spa_assert_se(pod != NULL);
	filter_param_changed(host, NULL, SPA_PARAM_Props, pod);
}

static void check_admission(host_t *host)
{
	const struct step {
		enum action action;
		int64_t token;
		int result;
		int64_t last_run, last_reset;
		unsigned activations, resets;
		int effect_result;
		bool draining;
	} steps[] = {
		{ BAD_RUN,   50, -EINVAL,    0,  0, 0, 0 },
		{ BAD_RESET, 50, -EINVAL,    0,  0, 0, 0 },
		{ START,     40, -EIO,      40,  0, 1, 0, -EIO },
		{ START,     41, 0,         41,  0, 2, 0 },
		{ START,     40, -EBUSY,    41,  0, 2, 0 },
		{ START,     41, -EBUSY,    41,  0, 2, 0 },
		{ STOP,      42, -EBUSY,    41,  0, 2, 0 },
		{ RESET,     41, -EBUSY,    41, 41, 2, 0 },
		{ RESET,     41, -EALREADY, 41, 41, 2, 0 },
		{ STREAMING, 41, 0,         41, 41, 2, 0 },
		{ START,     41, -EALREADY, 41, 41, 2, 0 },
		{ START,     40, -ESTALE,   41, 41, 2, 0 },
		{ START,     42, 0,         42, 41, 2, 0 },
		{ RESET,     43, -EBUSY,    42, 43, 2, 0 },
		{ STOP,      43, 0,         43, 43, 3, 0 },
		{ PAUSED,    43, 0,         43, 43, 3, 0 },
		{ RESET,     43, -EALREADY, 43, 43, 3, 0 },
		{ RESET,     42, -ESTALE,   43, 43, 3, 0 },
		{ RESET,     44, -EAGAIN,   43, 44, 3, 0, 0, true },
		{ RESET,     44, -EALREADY, 43, 44, 3, 0 },
		{ RESET,     45, -EBUSY,    43, 45, 3, 1, -EAGAIN },
		{ RESET,     46, 0,         43, 46, 3, 2 },
	};
	enum pw_ao_run_control_state actual = PW_AO_RUN_CONTROL_STATE_STOPPED;

	for (size_t i = 0; i < SPA_N_ELEMENTS(steps); i++) {
		const struct step *s = &steps[i];
		unsigned before = publications;
		bool transition = s->activations > activations && s->result == 0;

		struct pw_ao_run_control_status prior_run = run;
		struct pw_ao_reset_control_status prior_reset = reset;

		activation_result = reset_result = s->effect_result;
		draining = s->draining;
		if (s->action == STREAMING || s->action == PAUSED) {
			bool start = s->action == STREAMING;
			actual = start ? PW_AO_RUN_CONTROL_STATE_RUNNING : PW_AO_RUN_CONTROL_STATE_STOPPED;
			filter_state_changed(host, start ? PW_FILTER_STATE_PAUSED : PW_FILTER_STATE_STREAMING,
					start ? PW_FILTER_STATE_STREAMING : PW_FILTER_STATE_PAUSED, NULL);
		} else {
			send_request(host, s->action, s->token);
		}
		dispatch(host);
		fprintf(stderr, "step %zu actual=%d pending=%d last=%" PRIi64 "/%" PRIi64
				" calls=%u/%u publications=%u run=%" PRIi64 "/%d reset=%" PRIi64 "/%d\n",
				i, host->actual_state, host->requested_state,
				host->last_request_token, host->last_reset_token,
				activations, resets, publications, run.completed_token, run.result,
				reset.completed_token, reset.result);
		spa_assert_se(errors == 0);
		spa_assert_se(host->actual_state == actual);
		spa_assert_se(host->last_request_token == s->last_run);
		spa_assert_se(host->last_reset_token == s->last_reset);
		spa_assert_se(activations == s->activations && resets == s->resets);
		if (transition) {
			spa_assert_se(publications == before);
			spa_assert_se(host->requested_state != PW_AO_RUN_CONTROL_STATE_UNKNOWN);
			continue;
		}
		spa_assert_se(publications == before + 1);
		spa_assert_se(run.actual_state == actual);
		spa_assert_se(host->completed_token == run.completed_token);
		spa_assert_se(host->run_control_result == run.result);
		spa_assert_se(host->completed_reset_token == reset.completed_token);
		spa_assert_se(host->reset_result == reset.result);
		if (s->action == RESET || s->action == BAD_RESET) {
			spa_assert_se(reset.completed_token == s->token && reset.result == s->result);
			spa_assert_se(run.completed_token == prior_run.completed_token &&
					run.result == prior_run.result);
		} else {
			spa_assert_se(run.completed_token == s->token && run.result == s->result);
			spa_assert_se(reset.completed_token == prior_reset.completed_token &&
					reset.result == prior_reset.result);
		}
	}
}

static void check_state_changes(host_t *host)
{
	/* Streaming alone cannot start an owner. A later Run can complete
	 * immediately against the already streaming filter. */
	filter_state_changed(host, PW_FILTER_STATE_PAUSED, PW_FILTER_STATE_STREAMING, NULL);
	spa_assert_se(host->actual_state == PW_AO_RUN_CONTROL_STATE_STOPPED);
	send_request(host, START, 47);
	dispatch(host);
	spa_assert_se(run.completed_token == 47 && run.result == 0);
	spa_assert_se(run.actual_state == PW_AO_RUN_CONTROL_STATE_RUNNING);
	send_request(host, START, 47);
	dispatch(host);
	spa_assert_se(run.result == -EALREADY);
	filter_state_changed(host, PW_FILTER_STATE_STREAMING, PW_FILTER_STATE_PAUSED, NULL);
	dispatch(host);
	spa_assert_se(run.completed_token == 47 && run.actual_state == PW_AO_RUN_CONTROL_STATE_STOPPED);
	/* Only the chain retains the prior result on an unsolicited state change. */
#ifdef TEST_CHAIN
	spa_assert_se(run.result == -EALREADY);
#else
	spa_assert_se(run.result == 0);
#endif
}

static void check_publication(host_t *host)
{
	unsigned before = publications;

	send_request(host, STOP, 50);
	send_request(host, STOP, 51);
#ifdef TEST_CHAIN
	/* The main event publishes only the latest retained snapshot. */
	spa_assert_se(publications == before && host->completed_token == 51);
	dispatch(host);
	spa_assert_se(publications == before + 1);
	spa_assert_se(run.completed_token == 51 && run.result == 0);
	publish_result = -EAGAIN;
	send_request(host, STOP, 52);
	dispatch(host);
	spa_assert_se(publications == before + 2 && errors == 0 && host->publish_after_process);
	publish_result = 0;
	dispatch(host);
	spa_assert_se(publications == before + 3 && !host->publish_after_process);
	spa_assert_se(run.completed_token == 52);
#else
	spa_assert_se(publications == before + 2 && run.completed_token == 51);
#endif
	spa_assert_se(run.completed_token == host->completed_token && run.result == 0);
	publish_result = -EIO;
	send_request(host, RESET, 53);
	dispatch(host);
	spa_assert_se(errors == 1 && resets == 3 && reset.completed_token == 53);
#ifdef TEST_CHAIN
	spa_assert_se(host->completed_reset_token == 53);
#else
	/* The standalone filter commits the token only on successful publication. */
	spa_assert_se(host->completed_reset_token == 46 && host->error == -EIO);
#endif
}

int main(int argc, char *argv[])
{
	host_t host = { 0 };

	pw_init(&argc, &argv);
	loop = pw_loop_new(NULL);
	spa_assert_se(loop != NULL);
	pw_loop_enter(loop);
	host.filter = (struct pw_filter *)&host;
	host.actual_state = PW_AO_RUN_CONTROL_STATE_STOPPED;
#ifdef TEST_CHAIN
	char *config;
	spa_assert_se(argc == 2);
	spa_assert_se(asprintf(&config, "{ nodes = [ { type = ndarray name = scale "
			"plugin = \"%s\" label = scale-f32 config = { shape = [ 1 ] } } ] "
			"inputs = [ \"scale:in\" ] outputs = [ ] }", argv[1]) > 0);
	spa_assert_se(spa_fgn_graph_new(config, &host.graph) == 0);
	free(config);
	spa_assert_se(pthread_mutex_init(&host.control_lock, NULL) == 0);
	host.completion_fd = -1;
	host.filter_state = PW_FILTER_STATE_PAUSED;
	host.run_control = host.reset_control = true;
#else
	host.state = PW_FILTER_STATE_PAUSED;
	host.flags = PW_NDARRAY_FILTER_FLAG_OWNER_RUN_CONTROL |
			PW_NDARRAY_FILTER_FLAG_OWNER_RESET_CONTROL;
	host.completion_enabled = true;
	host.events.reset = test_reset;
#endif
	check_admission(&host);
	check_state_changes(&host);
	check_publication(&host);
#ifdef TEST_CHAIN
	spa_fgn_graph_free(host.graph);
	spa_assert_se(pthread_mutex_destroy(&host.control_lock) == 0);
#endif
	pw_loop_leave(loop);
	pw_loop_destroy(loop);
	pw_deinit();
	return 0;
}
