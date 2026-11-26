project(
  'ycpp',
  'cpp',
  version: '0.1.0',
  license: 'MIT',
  meson_version: '>=1.5',
  default_options: [
    'cpp_std=c++23',
    'warning_level=3',
    'default_library=static',
  ],
)

ycpp_include = include_directories('include')

ycpp_sources = files(
  'src/encoding.cpp',
  'src/any.cpp',
  'src/state_vector.cpp',
  'src/delete_set.cpp',
  'src/content.cpp',
  'src/utf8.cpp',
  'src/store.cpp',
  'src/update.cpp',
)

ycpp_lib = library(
  'ycpp',
  ycpp_sources,
  include_directories: ycpp_include,
  cpp_args: ['-fno-exceptions'],
)

ycpp_dep = declare_dependency(
  link_with: ycpp_lib,
  include_directories: ycpp_include,
)

subdir('tests')
