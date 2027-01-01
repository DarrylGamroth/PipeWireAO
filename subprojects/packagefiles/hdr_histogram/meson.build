project('hdr_histogram', 'c', version : '0.12.1', default_options : ['c_std=gnu11'])

# Only the in-memory histogram and writer/reader synchronization are used.
hdr_inc = include_directories('include')
hdr_lib = static_library('hdr_histogram',
  'src/hdr_histogram.c',
  'src/hdr_thread.c',
  'src/hdr_writer_reader_phaser.c',
  include_directories : hdr_inc,
  gnu_symbol_visibility : 'hidden',
  pic : true,
  install : false)
hdr_dep = declare_dependency(
  link_with : hdr_lib,
  include_directories : hdr_inc,
  dependencies : [dependency('threads'), meson.get_compiler('c').find_library('m', required : false)])

install_data('LICENSE.txt', 'COPYING.txt',
  install_dir : get_option('datadir') / 'licenses' / 'pipewire-ao' / 'HdrHistogram_c')
