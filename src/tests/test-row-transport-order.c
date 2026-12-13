/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

/* Run the release path on one thread and an output-return retry on another.
 * The retry must not reach the source until the exact input ID is released. */
#include <pthread.h>
#include <pipewire/log.h>

PW_LOG_TOPIC(log_node, "pw.node");

#include "../pipewire/impl-node.c"

static pthread_barrier_t release_entered;
static pthread_barrier_t release_resume;
static uint32_t releases;
static uint32_t early_retries;
static uint32_t retry_commands;
static uint32_t wakeups;
static bool borrowed_row;
static const struct spa_node_methods source_methods;

int pw_data_loop_add_poll_source(struct pw_data_loop *loop SPA_UNUSED,
		struct pw_data_loop_source *source SPA_UNUSED)
{
	spa_assert_not_reached();
}

int pw_data_loop_remove_poll_source(struct pw_data_loop *loop SPA_UNUSED,
		struct pw_data_loop_source *source SPA_UNUSED)
{
	spa_assert_not_reached();
}

static int test_tee_process(void *object SPA_UNUSED)
{
	return SPA_STATUS_OK;
}

static const struct spa_node_methods tee_methods = {
	SPA_VERSION_NODE_METHODS,
	.process = test_tee_process,
};

static int signal_event(void *object SPA_UNUSED,
		struct spa_source *source SPA_UNUSED)
{
	__atomic_add_fetch(&wakeups, 1, __ATOMIC_ACQ_REL);
	return 0;
}

static int update_timer(void *object SPA_UNUSED, struct spa_source *source,
		struct timespec *value, struct timespec *interval, bool absolute)
{
	spa_assert(source && value && value->tv_nsec > 0 && !interval && !absolute);
	return 0;
}

static void destroy_timer(void *object SPA_UNUSED, struct spa_source *source)
{
	spa_assert(source != NULL);
}

static const struct spa_loop_utils_methods loop_methods = {
	SPA_VERSION_LOOP_UTILS_METHODS,
	.signal_event = signal_event,
	.update_timer = update_timer,
	.destroy_source = destroy_timer,
};

static int test_clock_gettime(void *object SPA_UNUSED,
		int clockid SPA_UNUSED, struct timespec *value)
{
	*value = (struct timespec) { .tv_sec = 1 };
	return 0;
}

static const struct spa_system_methods system_methods = {
	SPA_VERSION_SYSTEM_METHODS,
	.clock_gettime = test_clock_gettime,
};

static int test_trigger(struct pw_node_target *target SPA_UNUSED,
		uint64_t nsec SPA_UNUSED)
{
	return 0;
}

static void test_first_cycle(bool rows)
{
	struct impl impl = { 0 };
	struct pw_impl_node *driver = &impl.this;
	struct pw_node_activation activation = { 0 };
	struct spa_loop_utils utils = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopUtils,
				SPA_VERSION_LOOP_UTILS, &loop_methods, NULL),
	};
	struct pw_loop loop = { .utils = &utils };
	struct spa_source timer = { 0 };
	struct pw_node_activation committing = { .publication_window = PW_PUBLICATION_HELD };
	struct pw_node_activation peer = { .publication_window = PW_PUBLICATION_OPEN };
	struct pw_node_target departing = { .id = 3, .activation = &committing, .trigger = test_trigger };
	struct pw_node_target remaining = { .id = 2, .activation = &peer, .trigger = test_trigger };
	struct spa_io_position position = { 0 };
	struct spa_system system = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_System,
				SPA_VERSION_SYSTEM, &system_methods, NULL),
	};

	driver->driver_node = driver;
	driver->row_transport = rows;
	driver->rt.prepared = true;
	driver->rt.target.activation = &activation;
	driver->rt.target.system = &system;
	driver->rt.position = &position;
	SPA_ATOMIC_STORE(activation.status, PW_NODE_ACTIVATION_FINISHED);
	spa_hook_list_init(&driver->rt_listener_list);
	spa_list_init(&driver->rt.input_mix);
	spa_list_init(&driver->rt.output_mix);
	spa_list_init(&driver->rt.target_list);
	/* A busy follower prevents reset of every target. Losing that peer
	 * must not leave a claim in the surviving driver. */
	spa_list_append(&driver->rt.target_list, &remaining.link);
	spa_list_append(&driver->rt.target_list, &departing.link);
	driver->data_loop = &loop;
	if (!rows)
		spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	spa_assert_se(activation.position.clock.cycle == 0);
	spa_assert_se(peer.publication_window == PW_PUBLICATION_OPEN);
	/* An aborted cycle must not reopen a stopped follower. */
	peer.publication_window = PW_PUBLICATION_REQUESTED;
	impl.publication_retry = &timer;
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == 0);
	spa_assert_se(impl.publication_pending && impl.publication_status == SPA_STATUS_HAVE_DATA);
	retry_publication(&impl, 1);
	spa_assert_se(impl.publication_pending && activation.position.clock.cycle == 0);
	spa_assert_se(peer.publication_window == PW_PUBLICATION_REQUESTED);
	spa_list_remove(&departing.link);
	retry_publication(&impl, 1);
	spa_assert_se(!impl.publication_pending);
	retry_publication(&impl, 1);
	spa_assert_se(peer.publication_window == PW_PUBLICATION_OPEN);
	spa_assert_se(driver->row_cycle_inflight == rows);
	spa_assert_se(activation.position.clock.cycle == 1);
}

static void test_borrowed_cycle(void)
{
	struct impl impl = { 0 };
	struct pw_impl_node *driver = &impl.this, filter = { 0 };
	struct pw_impl_port input = { 0 }, output = { 0 };
	struct pw_node_activation activation = { 0 },
			filter_activation = { 0 };
	struct pw_node_target filter_target = {
		.id = 2,
		.node = &filter,
		.activation = &filter_activation,
		.active = true,
		.trigger = test_trigger,
	};
	struct spa_io_position position = { 0 };
	struct spa_system system = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_System,
				SPA_VERSION_SYSTEM, &system_methods, NULL),
	};
	struct spa_node tee = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node,
				SPA_VERSION_NODE, &tee_methods, NULL),
	};

	driver->driver_node = driver;
	driver->info.id = 1;
	output.mix = &tee;
	driver->row_transport = true;
	driver->row_cycle_inflight = true;
	driver->rt.prepared = true;
	driver->rt.target.activation = &activation;
	driver->rt.target.system = &system;
	driver->rt.position = &position;
	spa_hook_list_init(&driver->rt_listener_list);
	spa_list_init(&driver->rt.input_mix);
	spa_list_init(&driver->rt.output_mix);
	spa_list_append(&driver->rt.output_mix, &output.rt.node_link);
	spa_list_init(&driver->rt.target_list);
	spa_list_append(&driver->rt.target_list, &filter_target.link);
	spa_list_init(&filter.rt.input_mix);
	spa_list_init(&filter.input_ports);
	spa_list_append(&filter.input_ports, &input.link);
	spa_list_init(&input.mix_list);
	SPA_ATOMIC_STORE(activation.status, PW_NODE_ACTIVATION_FINISHED);
	SPA_ATOMIC_STORE(filter_activation.status, PW_NODE_ACTIVATION_FINISHED);
	filter_activation.active_driver_id = 1;
	borrowed_row = true;
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	spa_assert_se(activation.position.clock.cycle == 0);
	spa_assert_se(SPA_ATOMIC_LOAD(filter_activation.status) ==
			PW_NODE_ACTIVATION_FINISHED);
	borrowed_row = false;
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == 0);
	spa_assert_se(activation.position.clock.cycle == 1);
}

static void test_retained_row_retry(void)
{
	struct impl impl = { 0 };
	struct pw_impl_node *driver = &impl.this, filter = { 0 };
	struct pw_impl_port input = { 0 }, output = { 0 };
	struct pw_node_activation activation = { 0 }, filter_activation = { 0 };
	struct pw_node_target target = {
		.id = 2, .node = &filter, .activation = &filter_activation,
		.active = true, .trigger = test_trigger,
	};
	struct spa_io_position position = { 0 };
	struct spa_system system = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_System,
				SPA_VERSION_SYSTEM, &system_methods, NULL),
	};
	struct spa_node source = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node,
				SPA_VERSION_NODE, &source_methods, NULL),
	};
	struct spa_node tee = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node,
				SPA_VERSION_NODE, &tee_methods, NULL),
	};
	struct spa_source event = { 0 };
	struct spa_loop_utils utils = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopUtils,
				SPA_VERSION_LOOP_UTILS, &loop_methods, NULL),
	};
	struct pw_loop loop = { .utils = &utils };
	struct spa_command retry =
		SPA_NODE_COMMAND_INIT(SPA_NODE_COMMAND_RequestProcess);
	uint32_t before = retry_commands;

	driver->node = &source;
	output.mix = &tee;
	driver->driver_node = driver;
	driver->driving = true;
	driver->row_transport = true;
	driver->row_cycle_inflight = true;
	driver->info.id = 1;
	driver->info.state = PW_NODE_STATE_RUNNING;
	driver->rt.prepared = true;
	driver->rt.target.activation = &activation;
	driver->rt.target.system = &system;
	driver->rt.position = &position;
	driver->rt.reliable_event = &event;
	driver->data_loop = &loop;
	spa_hook_list_init(&driver->rt_listener_list);
	spa_list_init(&driver->rt.input_mix);
	spa_list_init(&driver->rt.output_mix);
	spa_list_append(&driver->rt.output_mix, &output.rt.node_link);
	spa_list_init(&driver->rt.target_list);
	spa_list_append(&driver->rt.target_list, &target.link);
	spa_list_init(&filter.rt.input_mix);
	spa_list_init(&filter.input_ports);
	spa_list_append(&filter.input_ports, &input.link);
	spa_list_init(&input.mix_list);
	SPA_ATOMIC_STORE(activation.status, PW_NODE_ACTIVATION_FINISHED);
	SPA_ATOMIC_STORE(filter_activation.status, PW_NODE_ACTIVATION_FINISHED);
	filter_activation.active_driver_id = driver->info.id;
	borrowed_row = true;
	releases = 1;

	/* The output return requests a cycle without another source row. */
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	handle_request_process_command(driver, &retry);
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == before + 1);
	output.rt.io.status = SPA_STATUS_HAVE_DATA;
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	output.rt.io.status = SPA_STATUS_NEED_DATA;
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == before + 2);
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == 0);
	spa_assert_se(activation.position.clock.cycle == 1);
	spa_assert_se(borrowed_row);
	/* The held row still waits for the retry's downstream completion. */
	SPA_ATOMIC_STORE(filter_activation.status, PW_NODE_ACTIVATION_AWAKE);
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	SPA_ATOMIC_STORE(activation.status, PW_NODE_ACTIVATION_FINISHED);
	SPA_ATOMIC_STORE(filter_activation.status, PW_NODE_ACTIVATION_FINISHED);
	borrowed_row = false;
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == 0);
	spa_assert_se(activation.position.clock.cycle == 2);
	retry_commands = before;
	releases = 0;
	wakeups = 0;
}

static void test_retry_unprepare(void)
{
	struct impl impl = { 0 };
	struct pw_impl_node *driver = &impl.this;
	struct pw_node_activation activation = { 0 };
	struct pw_impl_port staged = { 0 };
	struct pw_node_activation follower = { .publication_window = PW_PUBLICATION_OPEN };
	struct pw_node_target peer = { .activation = &follower };
	struct pw_node_activation claimed = { .publication_window = PW_PUBLICATION_HELD };
	struct pw_node_target owner = { .activation = &claimed };
	struct spa_loop_utils utils = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopUtils,
				SPA_VERSION_LOOP_UTILS, &loop_methods, NULL),
	};
	struct pw_loop loop = { .utils = &utils };
	struct spa_source timer = { 0 };
	uint32_t before = retry_commands;

	driver->driver_node = driver;
	driver->remote = true;
	driver->row_transport = true;
	driver->row_cycle_inflight = true;
	driver->info.state = PW_NODE_STATE_RUNNING;
	driver->rt.prepared = true;
	driver->rt.target.activation = &activation;
	driver->rt.reliable_retry_dispatched = true;
	SPA_ATOMIC_STORE(driver->rt.reliable_retry_pending, 1);
	SPA_ATOMIC_STORE(driver->rt.reliable_release_pending, 1);
	SPA_ATOMIC_STORE(activation.status, PW_NODE_ACTIVATION_FINISHED);
	spa_list_init(&driver->rt.input_mix);
	spa_list_init(&driver->rt.output_mix);
	spa_list_init(&driver->rt.target_list);

	/* Stop before the tee runs. Recycle the staged loan on restart
	 * without advertising that frame or letting a follower commit. */
	driver->data_loop = &loop;
	spa_list_append(&driver->rt.output_mix, &staged.rt.node_link);
	spa_list_append(&driver->rt.target_list, &peer.link);
	spa_list_append(&driver->rt.target_list, &owner.link);
	staged.rt.io.status = SPA_STATUS_HAVE_DATA;
	staged.rt.io.buffer_id = 7;
	impl.publication_retry = &timer;
	impl.publication_pending = true;
	impl.publication_status = SPA_STATUS_HAVE_DATA;
	spa_assert_se(do_node_unprepare(NULL, false, 0, NULL, 0, driver) == 0);
	spa_assert_se(!impl.publication_pending && !impl.publication_retry);
	spa_assert_se(staged.rt.io.status == SPA_STATUS_NEED_DATA && staged.rt.io.buffer_id == 7);
	spa_assert_se(follower.publication_window == PW_PUBLICATION_REQUESTED);
	spa_assert_se(claimed.publication_window == PW_PUBLICATION_HELD);
	spa_list_remove(&owner.link);
	spa_list_remove(&staged.rt.node_link);
	spa_list_remove(&peer.link);
	spa_assert_se(!driver->rt.prepared);
	spa_assert_se(!driver->row_cycle_inflight);
	spa_assert_se(!driver->rt.reliable_retry_dispatched);
	spa_assert_se(SPA_ATOMIC_LOAD(driver->rt.reliable_retry_pending) == 0);
	/* Stopping a cycle does not consume a pending borrowed-row release. */
	spa_assert_se(SPA_ATOMIC_LOAD(driver->rt.reliable_release_pending) == 1);
	spa_assert_se(SPA_ATOMIC_LOAD(activation.status) == PW_NODE_ACTIVATION_INACTIVE);
	SPA_ATOMIC_STORE(driver->rt.reliable_release_pending, 0);
	spa_assert_se(do_node_prepare(NULL, false, 0, NULL, 0, driver) == 0);
	spa_assert_se(driver->rt.prepared);
	spa_assert_se(SPA_ATOMIC_LOAD(activation.status) == PW_NODE_ACTIVATION_FINISHED);
	flush_reliable_retry(driver);
	spa_assert_se(retry_commands == before);
	spa_assert_se(!driver->rt.reliable_retry_dispatched);
}

static void test_ready_before_async_completion(void)
{
	struct impl impl = { 0 };
	struct pw_impl_node *driver = &impl.this, publisher = { 0 };
	struct pw_impl_port output = { 0 };
	struct pw_node_activation activation = { 0 }, publisher_activation = { 0 };
	struct pw_node_target target = {
		.id = 2, .node = &publisher, .activation = &publisher_activation,
		.active = true, .trigger = test_trigger,
	};
	struct spa_io_position position = { 0 };
	struct spa_system system = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_System,
				SPA_VERSION_SYSTEM, &system_methods, NULL),
	};
	struct spa_node source = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node,
				SPA_VERSION_NODE, &source_methods, NULL),
	};
	struct spa_node tee = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node,
				SPA_VERSION_NODE, &tee_methods, NULL),
	};
	struct spa_source event = { 0 };
	struct spa_loop_utils utils = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopUtils,
				SPA_VERSION_LOOP_UTILS, &loop_methods, NULL),
	};
	struct pw_loop loop = { .utils = &utils };
	uint32_t before = retry_commands, before_wakeups = wakeups;

	driver->node = &source;
	driver->driver_node = driver;
	driver->driving = true;
	driver->row_transport = true;
	driver->row_cycle_inflight = true;
	driver->info.id = 1;
	driver->info.state = PW_NODE_STATE_RUNNING;
	driver->rt.prepared = true;
	driver->rt.target.activation = &activation;
	driver->rt.target.system = &system;
	driver->rt.position = &position;
	driver->rt.reliable_event = &event;
	driver->data_loop = &loop;
	spa_hook_list_init(&driver->rt_listener_list);
	spa_list_init(&driver->rt.input_mix);
	spa_list_init(&driver->rt.output_mix);
	spa_list_init(&driver->rt.target_list);
	spa_list_append(&driver->rt.target_list, &target.link);
	spa_list_append(&driver->rt.output_mix, &output.rt.node_link);
	output.mix = &tee;
	output.rt.io.status = SPA_STATUS_HAVE_DATA;
	output.rt.io.buffer_id = 3;
	publisher.driver_node = driver;
	publisher.async = true;
	publisher_activation.active_driver_id = driver->info.id;
	pw_node_activation_update_flag(&publisher_activation,
			PW_NODE_ACTIVATION_FLAG_ASYNC, true);
	SPA_ATOMIC_STORE(activation.status, PW_NODE_ACTIVATION_FINISHED);
	SPA_ATOMIC_STORE(publisher_activation.status, PW_NODE_ACTIVATION_AWAKE);
	activation.position.clock.cycle = 17;
	borrowed_row = false;
	releases = 1;

	/* The old source cycle finished, but its async Parameter publisher has
	 * not finished. Retain this new source row's rejected activation. */
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	spa_assert_se(SPA_ATOMIC_LOAD(driver->rt.reliable_retry_pending) == 1);
	spa_assert_se(!driver->rt.reliable_retry_dispatched);
	spa_assert_se(wakeups == before_wakeups + 1);
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == before);
	spa_assert_se(activation.position.clock.cycle == 17);
	spa_assert_se(SPA_ATOMIC_LOAD(publisher_activation.status) ==
			PW_NODE_ACTIVATION_AWAKE);

	/* A retried ready can still be busy. It must rearm the same latch. */
	driver->rt.reliable_retry_dispatched = true;
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	spa_assert_se(!driver->rt.reliable_retry_dispatched);
	spa_assert_se(SPA_ATOMIC_LOAD(driver->rt.reliable_retry_pending) == 1);
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == before);

	/* Completion cannot dispatch while a new row overlaps a borrowed row. */
	SPA_ATOMIC_STORE(publisher_activation.status, PW_NODE_ACTIVATION_FINISHED);
	borrowed_row = true;
	reliable_request_event(driver, 1);
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == before);
	spa_assert_se(SPA_ATOMIC_LOAD(driver->rt.reliable_retry_pending) == 1);
	spa_assert_se(!driver->rt.reliable_retry_dispatched);
	spa_assert_se(output.rt.io.status == SPA_STATUS_HAVE_DATA);
	spa_assert_se(output.rt.io.buffer_id == 3);

	borrowed_row = false;
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == before + 1);
	spa_assert_se(SPA_ATOMIC_LOAD(driver->rt.reliable_retry_pending) == 0);
	spa_assert_se(driver->rt.reliable_retry_dispatched);
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == before + 1);
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == 0);
	spa_assert_se(activation.position.clock.cycle == 18);
	spa_assert_se(!driver->rt.reliable_retry_dispatched);
	spa_assert_se(SPA_ATOMIC_LOAD(publisher_activation.status) ==
			PW_NODE_ACTIVATION_NOT_TRIGGERED);

	retry_commands = before;
	wakeups = before_wakeups;
	releases = 0;
}

void pw_log_log_object(enum spa_log_level level SPA_UNUSED,
		const struct spa_log_topic *topic SPA_UNUSED,
		const char *file SPA_UNUSED, int line SPA_UNUSED,
		const char *func SPA_UNUSED, uint32_t flags SPA_UNUSED,
		const void *object SPA_UNUSED)
{
	spa_assert_not_reached();
}

int pw_impl_port_reuse_reliable_input(struct pw_impl_port *port SPA_UNUSED)
{
	pthread_barrier_wait(&release_entered);
	pthread_barrier_wait(&release_resume);
	__atomic_store_n(&releases, 1, __ATOMIC_RELEASE);
	return 1;
}

bool pw_impl_port_has_reliable_peer(struct pw_impl_port *port SPA_UNUSED)
{
	return false;
}

void pw_impl_port_collect_reliable_output_return(struct pw_impl_port *port SPA_UNUSED)
{
	spa_assert_not_reached();
}

int pw_impl_port_publish_row_return(struct pw_impl_port *port SPA_UNUSED)
{
	return 0;
}

int pw_impl_port_reuse_row_output(struct pw_impl_port *port SPA_UNUSED,
		bool release_local SPA_UNUSED)
{
	return 0;
}

bool pw_impl_port_has_borrowed_row(struct pw_impl_port *port SPA_UNUSED)
{
	return borrowed_row;
}

static int source_send_command(void *object SPA_UNUSED,
		const struct spa_command *command)
{
	spa_assert_se(SPA_NODE_COMMAND_ID(command) ==
			SPA_NODE_COMMAND_RequestProcess);
	if (__atomic_load_n(&releases, __ATOMIC_ACQUIRE) == 0)
		__atomic_store_n(&early_retries, 1, __ATOMIC_RELEASE);
	__atomic_add_fetch(&retry_commands, 1, __ATOMIC_ACQ_REL);
	return 0;
}

static const struct spa_node_methods source_methods = {
	SPA_VERSION_NODE_METHODS,
	.send_command = source_send_command,
};

static void *run_release(void *data)
{
	flush_reliable_input_returns(data);
	flush_reliable_retry(data);
	return NULL;
}

int main(int argc, char *argv[])
{
	struct impl impl = { 0 };
	struct pw_impl_node *driver = &impl.this;
	struct pw_impl_port input = { 0 };
	struct spa_node source = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node,
				SPA_VERSION_NODE, &source_methods, NULL),
	};
	struct pw_node_activation activation = { 0 };
	struct pw_node_activation follower_activation = { 0 };
	struct pw_node_target follower = {
		.activation = &follower_activation,
		.active = true,
	};
	struct spa_io_position position = { 0 };
	struct spa_source request_event = { 0 };
	struct spa_loop_utils utils = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopUtils,
				SPA_VERSION_LOOP_UTILS, &loop_methods, NULL),
	};
	struct pw_loop loop = { .utils = &utils };
	struct spa_command retry =
		SPA_NODE_COMMAND_INIT(SPA_NODE_COMMAND_RequestProcess);
	pthread_t thread;

	pw_init(&argc, &argv);
	test_first_cycle(false);
	test_first_cycle(true);
	test_borrowed_cycle();
	test_retained_row_retry();
	test_ready_before_async_completion();
	test_retry_unprepare();
	pthread_barrier_init(&release_entered, NULL, 2);
	pthread_barrier_init(&release_resume, NULL, 2);
	driver->node = &source;
	driver->driver_node = driver;
	driver->driving = true;
	driver->output_mode = OUTPUT_MODE_RELIABLE;
	driver->row_transport = true;
	driver->row_cycle_inflight = true;
	driver->info.state = PW_NODE_STATE_RUNNING;
	driver->rt.target.activation = &activation;
	driver->rt.position = &position;
	driver->rt.prepared = true;
	driver->rt.reliable_event = &request_event;
	driver->data_loop = &loop;
	SPA_ATOMIC_STORE(activation.status, PW_NODE_ACTIVATION_FINISHED);
	spa_list_init(&driver->rt.input_mix);
	spa_list_init(&driver->rt.output_mix);
	spa_list_init(&driver->rt.target_list);
	spa_list_append(&driver->rt.target_list, &follower.link);
	spa_list_append(&driver->rt.input_mix, &input.rt.node_link);
	SPA_ATOMIC_STORE(follower_activation.status, PW_NODE_ACTIVATION_AWAKE);
	SPA_ATOMIC_STORE(driver->rt.reliable_release_pending, 1);
	spa_assert_se(node_ready(driver, SPA_STATUS_HAVE_DATA) == -EBUSY);
	spa_assert_se(SPA_ATOMIC_LOAD(activation.status) ==
			PW_NODE_ACTIVATION_FINISHED);
	SPA_ATOMIC_STORE(follower_activation.status, PW_NODE_ACTIVATION_FINISHED);
	spa_assert_se(pthread_create(&thread, NULL, run_release, driver) == 0);
	pthread_barrier_wait(&release_entered);
	handle_request_process_command(driver, &retry);
	pthread_barrier_wait(&release_resume);
	spa_assert_se(pthread_join(thread, NULL) == 0);
	spa_assert_se(releases == 1);
	spa_assert_se(early_retries == 0);
	spa_assert_se(retry_commands == 1);
	/* A buffer returned after completion must wake the source without a
	 * second camera packet or another graph-completion callback. */
	handle_request_process_command(driver, &retry);
	spa_assert_se(wakeups == 3);
	spa_assert_se(retry_commands == 1);
	spa_assert_se(SPA_ATOMIC_LOAD(driver->rt.reliable_retry_pending) == 1);
	/* test_retained_row_retry covers the callback transition; model it here. */
	driver->rt.reliable_retry_dispatched = false;
	reliable_request_event(driver, 1);
	spa_assert_se(retry_commands == 2);
	pthread_barrier_destroy(&release_entered);
	pthread_barrier_destroy(&release_resume);
	pw_deinit();
	return 0;
}
