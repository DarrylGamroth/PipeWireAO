test('pw-test-stream-buffer-return',
  executable('pw-test-stream-buffer-return', 'test-stream-buffer-return.c',
    dependencies : [pipewire_dep],
    include_directories : [includes_inc],
    c_args : ['-ffunction-sections', '-fdata-sections', '-fwhole-program'],
    link_args : ['-Wl,--gc-sections']),
  depends : [spa_support_lib])

test_apps = [
  'test-endpoint',
  'test-interfaces',
  # 'test-remote',
  'test-stream',
  'test-profile-buffer',
  'test-filter',
  'test-ndarray-filter',
  'test-ndarray-filter-admission',
  'test-ndarray-filter-metadata-admission',
  'test-ndarray-filter-buffer-metadata',
  'test-ndarray-filter-publication',
  'test-ndarray-control',
  'test-ndarray-filter-chain-parameter',
  'test-run-control',
  'test-polling-data-loop',
  'test-security-context',
]

if host_machine.system() == 'linux' and cc.has_header('linux/dma-heap.h')
  test_apps += ['test-ndarray-dmabuf']
endif

foreach a : test_apps
  test('pw-' + a,
    executable('pw-' + a, a + '.c',
      dependencies : [pipewire_dep],
      include_directories: [includes_inc],
      install : installed_tests_enabled,
      install_dir : installed_tests_execdir),
    depends : [spa_support_lib],
    env : [
      'PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir')),
      'PIPEWIREAO_CONFIG_DIR=@0@'.format(pipewire_dep.get_variable('confdatadir')),
      'PIPEWIREAO_MODULE_DIR=@0@'.format(pipewire_dep.get_variable('moduledir')),
      ])

  if installed_tests_enabled
    test_conf = configuration_data()
    test_conf.set('exec', installed_tests_execdir / 'pw-' + a)
    configure_file(
      input: installed_tests_template,
      output: 'pw-' + a + '.test',
      install_dir: installed_tests_metadir,
      configuration: test_conf
    )
  endif
endforeach

test('pw-test-row-transport-mix',
  executable('pw-test-row-transport-mix', 'test-row-transport-mix.c',
    dependencies : [pipewire_dep],
    include_directories : [includes_inc],
    c_args : ['-ffunction-sections', '-fdata-sections'],
    link_args : ['-Wl,--gc-sections']),
  depends : [spa_support_lib])

test('pw-test-filter-output-return',
  executable('pw-test-filter-output-return', 'test-filter-output-return.c',
    dependencies : [pipewire_dep],
    include_directories : [includes_inc],
    c_args : ['-ffunction-sections', '-fdata-sections'],
    link_args : ['-Wl,--gc-sections']),
  depends : [spa_support_lib])

test('pw-test-buffers-negotiate',
  executable('pw-test-buffers-negotiate', 'test-buffers-negotiate.c',
    dependencies : [pipewire_dep],
    include_directories : [includes_inc]),
  depends : [spa_support_lib])

test('pw-test-row-transport-order',
  executable('pw-test-row-transport-order', 'test-row-transport-order.c',
    dependencies : [pipewire_dep, pthread_lib],
    include_directories : [includes_inc],
    c_args : ['-ffunction-sections', '-fdata-sections', '-fwhole-program'],
    link_args : ['-Wl,--gc-sections']),
  depends : [spa_support_lib])

row_return_lifetime = executable('pw-test-row-return-lifetime',
  'test-row-return-lifetime.c',
  dependencies : [pipewire_dep, pthread_lib],
  include_directories : [includes_inc],
  c_args : ['-ffunction-sections', '-fdata-sections'],
  link_args : ['-Wl,--gc-sections'])
test('pw-test-row-return-mix-removal', row_return_lifetime,
  depends : [spa_support_lib],
  env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))])
test('pw-test-row-return-io-replacement', row_return_lifetime,
  args : ['replace'],
  depends : [spa_support_lib],
  env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))])

row_return_driver_port = static_library('pw-test-row-return-driver-port',
  'test-row-return-driver-port.c',
  dependencies : [pipewire_dep],
  include_directories : [includes_inc],
  c_args : ['-ffunction-sections', '-fdata-sections'])
test('pw-test-row-return-driver-lifetime',
  executable('pw-test-row-return-driver-lifetime',
    'test-row-return-driver-lifetime.c',
    link_with : row_return_driver_port,
    dependencies : [pipewire_dep, pthread_lib],
    include_directories : [includes_inc],
    c_args : ['-ffunction-sections', '-fdata-sections', '-fwhole-program'],
    link_args : ['-Wl,--gc-sections']),
  depends : [spa_support_lib],
  env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))])

polling_remote_client = executable(
  'pw-test-polling-remote-client',
  'test-polling-remote-client.c',
  dependencies: [pipewire_dep],
)
polling_remote_env = environment()
polling_remote_env.set(
  'PIPEWIREAO_SPA_PLUGIN_DIR',
  spa_dep.get_variable('plugindir'),
)
polling_remote_env.set(
  'PIPEWIREAO_CONFIG_DIR',
  pipewire_dep.get_variable('confdatadir'),
)
polling_remote_env.set(
  'PIPEWIREAO_MODULE_DIR',
  pipewire_dep.get_variable('moduledir'),
)
test(
  'pw-test-polling-remote',
  find_program('python3'),
  args: [
    files('test-polling-remote.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    polling_remote_client.full_path(),
  ],
  depends: pipewire_daemon_required_modules +
    [spa_support_lib, pipewire_exec, pwao_link, polling_remote_client],
  env: polling_remote_env,
  timeout: 45,
)

test('pw-test-wide-buffer-protocol',
  executable('pw-test-wide-buffer-protocol',
    'test-wide-buffer-protocol.c',
    include_directories: [includes_inc],
    dependencies: [pipewire_dep]))

wide_buffer_client = executable(
  'pw-test-wide-buffer-client',
  'test-wide-buffer-client.c',
  dependencies: [pipewire_dep],
)
test(
  'pw-test-wide-buffer-remote',
  find_program('python3'),
  args: [
    files('test-wide-buffer-remote.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    wide_buffer_client.full_path(),
  ],
  depends: pipewire_daemon_required_modules +
    [spa_support_lib, pipewire_exec, pwao_link, wide_buffer_client],
  env: polling_remote_env,
  timeout: 90,
)

ndarray_filter_remote_filter = executable(
  'pw-test-ndarray-filter-remote-filter',
  'test-ndarray-filter-remote-filter.c',
  dependencies: [pipewire_dep, pthread_lib],
)
ndarray_filter_remote_client = executable(
  'pw-test-ndarray-filter-remote-client',
  'test-ndarray-filter-remote-client.c',
  dependencies: [pipewire_dep],
)
test(
  'pw-test-ndarray-filter-remote',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-remote.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    ndarray_filter_remote_filter.full_path(),
    ndarray_filter_remote_client.full_path(),
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    pwao_link,
    ndarray_filter_remote_filter,
    ndarray_filter_remote_client,
  ],
  env: polling_remote_env,
  timeout: 30,
)

test(
  'pw-test-ndarray-filter-metadata-remote',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-remote.py'),
    pipewire_exec.full_path(), pwao_link.full_path(),
    ndarray_filter_remote_filter.full_path(), ndarray_filter_remote_client.full_path(),
    '--metadata',
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib, pipewire_exec, pwao_link,
    ndarray_filter_remote_filter, ndarray_filter_remote_client,
  ],
  env: polling_remote_env,
  timeout: 30,
)

foreach name, options : {
  'input-mismatch': ['--metadata', '--malformed-input'],
  'output-mismatch': ['--metadata', '--malformed-output'],
}
  test(
    'pw-test-ndarray-filter-metadata-' + name,
    find_program('python3'),
    args: [files('test-ndarray-filter-remote.py'),
      pipewire_exec.full_path(), pwao_link.full_path(),
      ndarray_filter_remote_filter.full_path(), ndarray_filter_remote_client.full_path()] + options,
    depends: pipewire_daemon_required_modules + [spa_support_lib, pipewire_exec,
      pwao_link, ndarray_filter_remote_filter, ndarray_filter_remote_client],
    env: polling_remote_env,
    timeout: 30,
  )
endforeach

test(
  'pw-test-ndarray-filter-fifo',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-remote.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    ndarray_filter_remote_filter.full_path(),
    ndarray_filter_remote_client.full_path(),
    '--fifo-inputs',
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    pwao_link,
    ndarray_filter_remote_filter,
    ndarray_filter_remote_client,
  ],
  env: polling_remote_env,
  timeout: 30,
)

ndarray_fifo_ready = executable('pw-test-ndarray-filter-chain-fifo-ready',
  'test-ndarray-fifo-readiness.c',
  include_directories: [configinc],
  dependencies: [spa_dep, dl_lib, mathlib, pipewire_dep, pthread_lib],
  link_with: ndarray_filter_graph)
test('pw-test-ndarray-filter-chain-fifo-ready', ndarray_fifo_ready)
ndarray_fifo_plugin = shared_library('test-ndarray-fifo-plugin',
  'test-ndarray-fifo-plugin.c', dependencies: [spa_dep])
ndarray_fifo_chain = shared_library('pipewire-module-test-fifo-chain',
  'test-ndarray-fifo-chain.c',
  include_directories: [configinc],
  dependencies: [spa_dep, dl_lib, mathlib, pipewire_dep, pthread_lib],
  link_with: ndarray_filter_graph)
ndarray_fifo_filter = executable('pw-test-ndarray-filter-fifo-filter',
  'test-ndarray-filter-fifo-filter.c',
  dependencies: [pipewire_dep, pthread_lib],
  include_directories: [includes_inc],
)
ndarray_fifo_no_backlog = executable('pw-test-ndarray-filter-fifo-no-backlog',
  'test-ndarray-filter-fifo-filter.c',
  dependencies: [pipewire_dep, pthread_lib],
  include_directories: [includes_inc],
  c_args: ['-DTEST_DISABLE_FIFO_BACKLOG'],
)
ndarray_fifo_client = executable('pw-test-ndarray-filter-fifo-client',
  'test-ndarray-filter-fifo-client.c',
  dependencies: [pipewire_dep],
)
foreach scenario : [
  ['pw-test-ndarray-filter-chain-fifo-queued', ndarray_fifo_filter, ['--chain', ndarray_fifo_plugin.full_path()]],
  ['pw-test-ndarray-filter-chain-fifo-periodic', ndarray_fifo_filter, ['--chain', ndarray_fifo_plugin.full_path(), '--periodic']],
  ['pw-test-ndarray-filter-fifo-periodic', ndarray_fifo_filter, ['--periodic']],
  ['pw-test-ndarray-filter-fifo-queued', ndarray_fifo_filter, []],
  ['pw-test-ndarray-filter-fifo-no-backlog', ndarray_fifo_no_backlog, ['--expect-stall']],
]
  test(scenario[0], find_program('python3'),
    args: [files('test-ndarray-filter-fifo.py'),
      pipewire_exec.full_path(), pwao_link.full_path(),
      scenario[1].full_path(), ndarray_fifo_client.full_path()] + scenario[2],
    depends: pipewire_daemon_required_modules + [spa_support_lib,
      pipewire_exec, pwao_link, scenario[1], ndarray_fifo_client, ndarray_fifo_plugin, ndarray_fifo_chain],
    env: polling_remote_env,
    timeout: 30,
  )
endforeach

test(
  'pw-test-ndarray-filter-buffers32',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-remote.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    ndarray_filter_remote_filter.full_path(),
    ndarray_filter_remote_client.full_path(),
    '--buffers32',
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    pwao_link,
    ndarray_filter_remote_filter,
    ndarray_filter_remote_client,
  ],
  env: polling_remote_env,
  timeout: 30,
)

ndarray_filter_parameter_filter = executable(
  'pw-test-ndarray-filter-parameter-filter',
  'test-ndarray-filter-parameter-filter.c',
  dependencies: [pipewire_dep, pthread_lib],
)
ndarray_filter_parameter_client = executable(
  'pw-test-ndarray-filter-parameter-client',
  'test-ndarray-filter-parameter-client.c',
  dependencies: [pipewire_dep],
)
test(
  'pw-test-ndarray-filter-parameter',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-parameter.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    ndarray_filter_parameter_filter.full_path(),
    ndarray_filter_parameter_client.full_path(),
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    pwao_link,
    ndarray_filter_parameter_filter,
    ndarray_filter_parameter_client,
  ],
  env: polling_remote_env,
  timeout: 30,
)

ndarray_filter_props_filter = executable(
  'pw-test-ndarray-filter-props-filter',
  'test-ndarray-filter-props-filter.c',
  dependencies: [pipewire_dep, pthread_lib],
)
ndarray_filter_props_client = executable(
  'pw-test-ndarray-filter-props-client',
  'test-ndarray-filter-props-client.c',
  dependencies: [pipewire_dep],
)
test(
  'pw-test-ndarray-filter-props',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-props.py'),
    pipewire_exec.full_path(),
    ndarray_filter_props_filter.full_path(),
    ndarray_filter_props_client.full_path(),
    spa_filter_graph_plugin_ndarray_example.full_path(),
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    ndarray_filter_props_filter,
    ndarray_filter_props_client,
    pipewire_module_ndarray_filter_chain,
    spa_filter_graph_plugin_ndarray_example,
  ],
  env: polling_remote_env,
  timeout: 30,
)

ndarray_arrival_merge = executable(
  'pw-test-ndarray-arrival-merge',
  'test-ndarray-arrival-merge.c',
  dependencies : [pipewire_dep],
)
ndarray_arrival_merge_env = environment()
ndarray_arrival_merge_env.set('PIPEWIREAO_CONFIG_DIR', meson.current_source_dir())
ndarray_arrival_merge_env.set('PIPEWIREAO_SPA_PLUGIN_DIR', spa_dep.get_variable('plugindir'))
ndarray_arrival_merge_env.set('PIPEWIREAO_MODULE_DIR', pipewire_dep.get_variable('moduledir'))
ndarray_arrival_merge_deps = [spa_support_lib, pipewire_module_ndarray_arrival_merge,
    pipewire_module_scheduler_v1, pipewire_module_protocol_native, pipewire_module_access,
    pipewire_module_spa_node_factory, pipewire_module_client_node]
test('pw-test-ndarray-arrival-merge', ndarray_arrival_merge,
  args : ['test-ndarray-arrival-merge.conf'],
  depends : ndarray_arrival_merge_deps,
  env : ndarray_arrival_merge_env,
)
test('pw-test-ndarray-arrival-merge-overflow', ndarray_arrival_merge,
  args : ['test-ndarray-arrival-merge.conf', 'overflow'],
  depends : ndarray_arrival_merge_deps,
  env : ndarray_arrival_merge_env,
)
test('pw-test-ndarray-arrival-merge-stall', ndarray_arrival_merge,
  args : ['test-ndarray-arrival-merge.conf', 'stall'],
  depends : ndarray_arrival_merge_deps,
  env : ndarray_arrival_merge_env,
)

test('pw-test-ndarray-chain-control',
  executable('pw-test-ndarray-chain-control', 'test-ndarray-control.c',
    c_args : ['-DTEST_CHAIN'],
    include_directories : [configinc],
    dependencies : [spa_dep, dl_lib, mathlib, pipewire_dep, pthread_lib],
    link_with : ndarray_filter_graph),
  args : [spa_filter_graph_plugin_ndarray_example.full_path()],
  depends : [spa_support_lib, spa_filter_graph_plugin_ndarray_example],
  env : polling_remote_env)

ndarray_filter_chain_props = executable(
  'pw-test-ndarray-filter-chain-props',
  'test-ndarray-filter-chain-props.c',
  dependencies: [pipewire_dep],
)
ndarray_filter_chain_buffer_removal = executable(
  'pw-test-ndarray-filter-chain-buffer-removal',
  'test-ndarray-filter-chain-buffer-removal.c',
  dependencies: [pipewire_dep],
)
ndarray_filter_chain_rate = executable(
  'pw-test-ndarray-filter-chain-rate',
  'test-ndarray-filter-chain-rate.c',
  include_directories : [configinc],
  dependencies : [spa_dep, dl_lib, mathlib, pipewire_dep, pthread_lib],
  link_with : ndarray_filter_graph,
)
test('pw-test-ndarray-filter-chain-rate', ndarray_filter_chain_rate)

ndarray_filter_chain_feedback = executable(
  'pw-test-ndarray-filter-chain-feedback',
  'test-ndarray-filter-chain-feedback.c',
  include_directories : [configinc],
  dependencies : [spa_dep, dl_lib, mathlib, pipewire_dep, pthread_lib],
  link_with : ndarray_filter_graph,
)
test(
  'pw-test-ndarray-filter-chain-feedback',
  ndarray_filter_chain_feedback,
  args : [spa_filter_graph_plugin_ndarray_example.full_path()],
  depends : [spa_support_lib, spa_filter_graph_plugin_ndarray_example],
  env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))],
)
test(
  'pw-test-ndarray-filter-chain-props',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-chain-props.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    ndarray_filter_chain_props.full_path(),
    spa_filter_graph_plugin_ndarray_example.full_path(),
    spa_filter_graph_plugin_ndarray_test_unstable.full_path(),
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    pwao_link,
    ndarray_filter_chain_props,
    pipewire_module_ndarray_filter_chain,
    spa_filter_graph_plugin_ndarray_example,
    spa_filter_graph_plugin_ndarray_test_unstable,
  ],
  env: polling_remote_env,
  timeout: 30,
)

test(
  'pw-test-ndarray-filter-chain-buffer-removal',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-chain-buffer-removal.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    ndarray_filter_chain_buffer_removal.full_path(),
    spa_filter_graph_plugin_ndarray_example.full_path(),
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    pwao_link,
    ndarray_filter_chain_buffer_removal,
    pipewire_module_ndarray_filter_chain,
    spa_filter_graph_plugin_ndarray_example,
  ],
  env: polling_remote_env,
  timeout: 30,
)

test(
  'pw-test-ndarray-filter-chain-teardown',
  find_program('python3'),
  args: [
    files('test-ndarray-filter-chain-props.py'),
    pipewire_exec.full_path(),
    pwao_link.full_path(),
    ndarray_filter_chain_props.full_path(),
    spa_filter_graph_plugin_ndarray_example.full_path(),
    spa_filter_graph_plugin_ndarray_test_unstable.full_path(),
    'teardown',
  ],
  depends: pipewire_daemon_required_modules + [
    spa_support_lib,
    pipewire_exec,
    pwao_link,
    ndarray_filter_chain_props,
    pipewire_module_ndarray_filter_chain,
    spa_filter_graph_plugin_ndarray_example,
    spa_filter_graph_plugin_ndarray_test_unstable,
  ],
  env: polling_remote_env,
  timeout: 30,
)

if have_cpp
  test_cpp = executable('pw-test-cpp', 'test-cpp.cpp',
                          dependencies : [pipewire_dep],
                          install : installed_tests_enabled,
                          install_dir : installed_tests_execdir)
  test('pw-test-cpp', test_cpp)

  if installed_tests_enabled
    test_conf = configuration_data()
    test_conf.set('exec', installed_tests_execdir / 'pw-test-cpp')
    configure_file(
      input: installed_tests_template,
      output: 'pw-test-cpp.test',
      install_dir: installed_tests_metadir,
      configuration: test_conf
    )
  endif
endif

# CPU stand-in only. Do not link the driver or depend on a GPU at test time.
if (host_machine.system() == 'linux' and cc.sizeof('void *') == 8 and
    cc.has_header('cuda.h') and cc.has_header_symbol('cuda.h', 'CU_MEM_RANGE_FLAG_DMA_BUF_MAPPING_TYPE_PCIE'))
  if is_variable('ndarray_filter_graph') and is_variable('spa_filter_graph_plugin_ndarray_example')
    rdma_chain_test = executable('pw-test-rdma-chain',
      ['test-rdma-chain.c', 'rdma-test-driver.c', '../pipewire/rdma.c'],
      c_args : ['-DPW_HAVE_GPUDIRECT'],
      dependencies : [spa_dep, dl_lib, mathlib, pipewire_dep, pthread_lib],
      link_with : ndarray_filter_graph,
      include_directories : [configinc, pipewire_inc, includes_inc])
    if is_variable('spa_filter_graph_plugin_ndarray_test_group')
      test('pw-test-rdma-device', rdma_chain_test,
        args : [spa_filter_graph_plugin_ndarray_test_group.full_path(), 'parameter'],
        depends : [spa_support_lib, spa_filter_graph_plugin_ndarray_test_group],
        env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))])
    endif
    test('pw-test-rdma-chain', rdma_chain_test,
      args : [spa_filter_graph_plugin_ndarray_example.full_path()],
      depends : [spa_support_lib, spa_filter_graph_plugin_ndarray_example],
      env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))])
  endif
  test('pw-test-rdma-admission', executable('pw-test-rdma-admission',
    ['test-ndarray-filter-admission.c', 'rdma-test-driver.c', '../pipewire/rdma.c'],
    c_args : ['-DPW_HAVE_GPUDIRECT', '-DPW_TEST_RDMA'],
    dependencies : [pipewire_dep],
    include_directories : [pipewire_inc, includes_inc]),
    depends : [spa_support_lib],
    env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))])
  test('pw-test-rdma', executable('pw-test-rdma',
    ['test-rdma.c', 'rdma-test-driver.c', '../pipewire/rdma.c'],
    c_args : ['-DPW_HAVE_GPUDIRECT'],
    dependencies : [spa_dep],
    include_directories : [pipewire_inc, includes_inc]))
endif

if hdr_dep.found()
  test('pw-test-profile-histogram',
    executable('pw-test-profile-histogram', 'test-profile-histogram.c',
      dependencies : [pipewire_dep, hdr_dep, mathlib],
      include_directories : [includes_inc],
      c_args : ['-DHAVE_HDR_HISTOGRAM']),
    depends : [spa_support_lib],
    env : ['PIPEWIREAO_SPA_PLUGIN_DIR=@0@'.format(spa_dep.get_variable('plugindir'))])
endif
