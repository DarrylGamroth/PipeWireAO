/* SPDX-License-Identifier: MIT */
/* Private-core fixture for the Julia and Rust device command tests. */
#include <errno.h>
#include <spa/monitor/device.h>
#include <spa/param/props.h>
#include <spa/pod/iter.h>
#include <pipewire/impl.h>

struct binding_device {
	struct spa_device spa;
	struct spa_hook_list listeners;
	struct pw_impl_device *device;
};

static int add_listener(void *data, struct spa_hook *listener,
		const struct spa_device_events *events, void *user_data)
{
	struct binding_device *self = data;
	spa_hook_list_append(&self->listeners, listener, events, user_data);
	return 0;
}

static int send_command(void *data, const struct spa_command *command)
{
	struct binding_device *self = data;
	const struct spa_pod_prop *prop;
	const char *value;

	if (SPA_DEVICE_COMMAND_ID(command) != SPA_DEVICE_COMMAND_User)
		return -EINVAL;
	prop = spa_pod_find_prop(&command->pod, NULL, SPA_PROP_device);
	if (prop == NULL || spa_pod_get_string(&prop->value, &value) < 0)
		return -EINVAL;

	struct spa_dict_item item = SPA_DICT_ITEM_INIT("test.receipt", value);
	return pw_impl_device_update_properties(self->device, &SPA_DICT_INIT(&item, 1));
}

static const struct spa_device_methods methods = {
	SPA_VERSION_DEVICE_METHODS,
	.add_listener = add_listener,
	.send_command = send_command,
};

SPA_EXPORT
int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
	struct pw_context *context = pw_impl_module_get_context(module);
	struct pw_impl_device *device;
	struct binding_device *self;
	int res;

	(void)args;
	device = pw_context_create_device(context,
			pw_properties_new(PW_KEY_DEVICE_NAME, "test.binding.device", NULL),
			sizeof(struct binding_device));
	if (device == NULL)
		return -errno;
	self = pw_impl_device_get_user_data(device);
	self->device = device;
	spa_hook_list_init(&self->listeners);
	self->spa.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Device,
			SPA_VERSION_DEVICE, &methods, self);

	res = pw_impl_device_set_implementation(device, &self->spa);
	if (res >= 0)
		res = pw_impl_device_register(device, NULL);
	if (res < 0)
		pw_impl_device_destroy(device);
	return res;
}
