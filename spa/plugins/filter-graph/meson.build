ndarray_filter_graph = static_library('spa-filter-graph-ndarray',
  [ 'filter-graph-ndarray.c',
    'ndarray-executor.c' ],
  include_directories : [configinc],
  dependencies : [ spa_dep, dl_lib, mathlib, pthread_lib ],
  install : false,
)

if get_option('tests').allowed()
  if host_machine.system() == 'linux'
    test('spa-filter-graph-stage-trace', executable('test-filter-graph-stage-trace',
      'test-stage-trace.c', include_directories : [configinc],
      dependencies : [spa_dep, pthread_lib]))
  endif
  spa_filter_graph_plugin_ndarray_example = shared_library('spa-filter-graph-ndarray-example',
    [ 'plugin_ndarray_example.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, mathlib, pthread_lib ],
    install : false,
  )

  spa_filter_graph_plugin_ndarray_example_retained = shared_library(
    'spa-filter-graph-ndarray-example-retained',
    [ 'plugin_ndarray_example.c' ],
    c_args : [ '-DSPA_FGN_EXAMPLE_PLUGIN_FLAGS=SPA_FGN_PLUGIN_FLAG_RETAIN_LIBRARY' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, mathlib, pthread_lib ],
    install : false,
  )

  spa_filter_graph_plugin_ndarray_test_unstable = shared_library(
    'spa-filter-graph-ndarray-test-unstable',
    [ 'plugin_ndarray_test_unstable.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep ],
    install : false,
  )

  spa_filter_graph_plugin_ndarray_test_group = shared_library(
    'spa-filter-graph-ndarray-test-group',
    [ 'plugin_ndarray_test_group.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, mathlib, pthread_lib ],
    install : false,
  )
  ndarray_filter_graph_group_test = executable('test-filter-graph-ndarray-group',
    [ 'test-filter-graph-ndarray-group.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, dl_lib ],
    link_with : ndarray_filter_graph,
    install : false,
  )
  test('spa-filter-graph-ndarray-group-c', ndarray_filter_graph_group_test,
    args : [spa_filter_graph_plugin_ndarray_test_group.full_path(),
            spa_filter_graph_plugin_ndarray_example.full_path(),
            spa_filter_graph_plugin_ndarray_test_unstable.full_path()],
    depends : [spa_filter_graph_plugin_ndarray_test_group,
               spa_filter_graph_plugin_ndarray_example,
               spa_filter_graph_plugin_ndarray_test_unstable],
  )

  ndarray_filter_graph_test = executable('test-filter-graph-ndarray',
    [ 'test-filter-graph-ndarray.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, dl_lib, mathlib ],
    link_with : ndarray_filter_graph,
    install : false,
  )

  ndarray_filter_graph_retain_test = executable(
    'test-filter-graph-ndarray-retain',
    [ 'test-filter-graph-ndarray-retain.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, dl_lib ],
    link_with : ndarray_filter_graph,
    install : false,
  )

  executable('benchmark-filter-graph-ndarray-revolt-classic',
    [ 'benchmark-filter-graph-ndarray-revolt-classic.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, dl_lib, mathlib ],
    link_with : ndarray_filter_graph,
    install : false,
  )

  executable('benchmark-filter-graph-ndarray-executor',
    [ 'benchmark-filter-graph-ndarray-executor.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, mathlib ],
    link_with : ndarray_filter_graph,
    install : false,
  )

  executable('benchmark-filter-graph-ndarray-row',
    [ 'benchmark-filter-graph-ndarray-row.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, dl_lib, mathlib ],
    link_with : ndarray_filter_graph,
    install : false,
  )

  executable('benchmark-filter-graph-ndarray-pwfs-row',
    [ 'benchmark-filter-graph-ndarray-row.c' ],
    c_args : [ '-DBENCHMARK_PWFS' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, dl_lib, mathlib ],
    link_with : ndarray_filter_graph,
    install : false,
  )

  executable('benchmark-filter-graph-ndarray-region-control',
    [ 'benchmark-filter-graph-ndarray-region-control.c' ],
    include_directories : [configinc],
    dependencies : [ spa_dep, dl_lib, mathlib ],
    link_with : ndarray_filter_graph,
    install : false,
  )

  test('spa-filter-graph-ndarray-c',
    ndarray_filter_graph_test,
    args : [ spa_filter_graph_plugin_ndarray_example.full_path(),
             spa_filter_graph_plugin_ndarray_test_unstable.full_path(),
             'conditional' ],
    depends : [ spa_filter_graph_plugin_ndarray_example,
                spa_filter_graph_plugin_ndarray_test_unstable ],
  )

  test('spa-filter-graph-ndarray-retained-c',
    ndarray_filter_graph_retain_test,
    args : [ spa_filter_graph_plugin_ndarray_example_retained.full_path() ],
    depends : [ spa_filter_graph_plugin_ndarray_example_retained ],
  )

  rustc = find_program('rustc', required : false)
  if rustc.found()
    spa_filter_graph_plugin_ndarray_example_rust = custom_target(
      'spa-filter-graph-ndarray-example-rust',
      input : 'plugin_ndarray_example.rs',
      output : 'libspa-filter-graph-ndarray-example-rust.so',
      command : [ rustc, '--edition=2024', '--crate-type=cdylib',
                  '-C', 'panic=unwind', '-o', '@OUTPUT@', '@INPUT@' ],
    )
    test('spa-filter-graph-ndarray-rust',
      ndarray_filter_graph_test,
      args : [ spa_filter_graph_plugin_ndarray_example_rust.full_path(),
               spa_filter_graph_plugin_ndarray_test_unstable.full_path() ],
      depends : [ spa_filter_graph_plugin_ndarray_example_rust,
                  spa_filter_graph_plugin_ndarray_test_unstable ],
    )
  endif
endif

if not get_option('audioconvert').allowed()
  subdir_done()
endif

plugin_dependencies = []
if get_option('spa-plugins').allowed()
  plugin_dependencies += audioconvert_dep
endif

simd_cargs = []
simd_dependencies = []

if have_sse
  filter_graph_sse = static_library('filter_graph_sse',
    ['pffft.c',
     'audio-dsp-sse.c' ],
    include_directories : [configinc],
    c_args : [sse_args, '-O3', '-DHAVE_SSE'],
    dependencies : [ spa_dep ],
    install : false
    )
  simd_cargs += ['-DHAVE_SSE']
  simd_dependencies += filter_graph_sse
endif
if have_avx2 and have_fma
  filter_graph_avx2_fma = static_library('filter_graph_avx2_fma',
    ['audio-dsp-avx2.c' ],
    include_directories : [configinc],
    c_args : [avx2_args, fma_args, '-O3', '-DHAVE_AVX2', '-DHAVE_FMA'],
    dependencies : [ spa_dep ],
    install : false
    )
  simd_cargs += ['-DHAVE_AVX2', '-DHAVE_FMA']
  simd_dependencies += filter_graph_avx2_fma
endif
if have_neon
  filter_graph_neon = static_library('filter_graph_neon',
    ['pffft.c' ],
    c_args : [neon_args, '-O3', '-DHAVE_NEON'],
    dependencies : [ spa_dep ],
    install : false
    )
  simd_cargs += ['-DHAVE_NEON']
  simd_dependencies += filter_graph_neon
endif

filter_graph_c = static_library('filter_graph_c',
  ['pffft.c',
   'audio-dsp.c',
   'audio-dsp-c.c' ],
  include_directories : [configinc],
  c_args : [simd_cargs, '-O3', '-DPFFFT_SIMD_DISABLE'],
  dependencies : [ spa_dep, fftw_dep],
  install : false
)
simd_dependencies += filter_graph_c

spa_filter_graph = shared_library('spa-filter-graph',
  ['filter-graph.c' ],
  include_directories : [configinc],
  dependencies : [ spa_dep, sndfile_dep, plugin_dependencies, mathlib ],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  objects : audioconvert_c.extract_objects('biquad.c'),
  link_with: simd_dependencies
)


filter_graph_dependencies = [
  spa_dep, mathlib, sndfile_dep, plugin_dependencies
]

spa_filter_graph_plugin_builtin = shared_library('spa-filter-graph-plugin-builtin',
  [ 'plugin_builtin.c',
    'convolver.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  dependencies : [ filter_graph_dependencies ],
  objects : audioconvert_c.extract_objects('biquad.c')
)

spa_filter_graph_plugin_ladspa = shared_library('spa-filter-graph-plugin-ladspa',
  [ 'plugin_ladspa.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  dependencies : [ filter_graph_dependencies, dl_lib ]
)

if libmysofa_dep.found()
spa_filter_graph_plugin_sofa = shared_library('spa-filter-graph-plugin-sofa',
  [ 'plugin_sofa.c',
    'convolver.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  dependencies : [ filter_graph_dependencies, libmysofa_dep ]
)
endif

if lilv_lib.found()
spa_filter_graph_plugin_lv2 = shared_library('spa-filter-graph-plugin-lv2',
  [ 'plugin_lv2.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  dependencies : [ filter_graph_dependencies, lilv_lib ]
)
endif

if ebur128_lib.found()
spa_filter_graph_plugin_ebur128 = shared_library('spa-filter-graph-plugin-ebur128',
  [ 'plugin_ebur128.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  dependencies : [ filter_graph_dependencies, lilv_lib, ebur128_lib ]
)
endif

if avfilter_dep.found()
spa_filter_graph_plugin_ffmpeg = shared_library('spa-filter-graph-plugin-ffmpeg',
  [ 'plugin_ffmpeg.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  dependencies : [ filter_graph_dependencies, avfilter_dep, avutil_dep]
)
endif

if onnxruntime_dep.found()
spa_filter_graph_plugin_onnx = shared_library('spa-filter-graph-plugin-onnx',
  [ 'plugin_onnx.c' ],
  include_directories : [configinc],
  install : true,
  install_dir : spa_plugindir / 'filter-graph',
  dependencies : [ filter_graph_dependencies, onnxruntime_dep]
)
endif
