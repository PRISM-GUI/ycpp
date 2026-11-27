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

# The options reach the sources as one generated header rather than as a compile argument, so a
# consumer that looks at <ycpp/config.hpp> sees the configuration the library was built with.
text_enabled = get_option('text').enabled()
array_enabled = get_option('array').enabled()
ycpp_config = configuration_data()
ycpp_config.set10('YCPP_FEATURE_TEXT', text_enabled)
ycpp_config.set10('YCPP_FEATURE_ARRAY', array_enabled)
# Generated into <builddir>/include/ycpp/config.hpp, which include_directories('include') covers.
subdir('include/ycpp')

# Floating point formatting/parsing without libstdc++'s floating charconv, which costs ~200 KB of
# text on Cortex-M (see scripts/size_check.sh).
# Static always: a board has no shared libraries, and the two are small.
dragonbox_dep = dependency('dragonbox', fallback: ['dragonbox', 'dragonbox_dep'], default_options: ['default_library=static'])
fast_float_dep = dependency('FastFloat', fallback: ['fast_float', 'fast_float_dep'])

ycpp_sources = files(
  'src/encoding.cpp',
  'src/any.cpp',
  'src/state_vector.cpp',
  'src/delete_set.cpp',
  'src/content.cpp',
  'src/utf8.cpp',
  'src/sequence.cpp',
  'src/index.cpp',
  'src/store.cpp',
  'src/update.cpp',
  'src/integrate.cpp',
  'src/doc.cpp',
  'src/map.cpp',
  'src/json_parse.cpp',
  # The store-side half of the text type: Yjs runs it on every transaction, so it stays compiled even
  # when the text API is off (see src/text_cleanup.cpp).
  'src/text_cleanup.cpp',
)

if text_enabled
  ycpp_sources += files('src/text.cpp')
endif

if array_enabled
  ycpp_sources += files('src/array.cpp')
endif

ycpp_depth_arg = '-DYCPP_MAX_ANY_DEPTH=@0@'.format(get_option('max_any_depth'))

# The UTF-8 helpers are the whole cost of pasting or applying a large text (see .superpowers/utf8-simd.md).
# `none` keeps the portable scalar code; every other choice compiles the xsimd kernels and fixes the
# instruction set at build time, because a wheel cannot dispatch per call and a board build must stay
# scalar (and small).
simd_choice = get_option('simd')
simd_args = []
simd_deps = []
if simd_choice != 'none'
  simd_deps += dependency('xsimd', fallback: ['xsimd', 'xsimd_dep'])
  simd_args += '-DYCPP_UTF8_SIMD'
  simd_isa = {'sse4.2': '-msse4.2', 'avx2': '-mavx2', 'native': '-march=native'}
  if host_machine.cpu_family() in ['x86', 'x86_64']
    simd_args += simd_isa[simd_choice]
  elif simd_choice == 'native'
    simd_args += '-march=native'
  else
    # An arm build asked for an x86 level: keep the vector path on the compiler's own baseline.
    warning('simd=' + simd_choice + ' has no x86 meaning on ' + host_machine.cpu_family() + '; using the default ISA')
  endif
endif

ycpp_lib = library(
  'ycpp',
  ycpp_sources,
  include_directories: ycpp_include,
  dependencies: [dragonbox_dep, fast_float_dep] + simd_deps,
  cpp_args: ['-fno-exceptions', ycpp_depth_arg] + simd_args,
)

ycpp_dep = declare_dependency(
  link_with: ycpp_lib,
  include_directories: ycpp_include,
  dependencies: [dragonbox_dep, fast_float_dep],
  compile_args: [ycpp_depth_arg],
)

meson.override_dependency('ycpp', ycpp_dep)

# A subproject user (PRISM) wants the library and nothing else: its tests, fuzzer and benchmarks
# are not a consumer's business, and a board build has no host to run them on.
if not meson.is_subproject()
  if get_option('fuzz')
    # Not registered as a test: run it by hand, e.g.
    #   builddir-fuzz/fuzz_apply_update -max_total_time=300
    executable(
      'fuzz_apply_update',
      'tests/fuzz_apply_update.cpp',
      dependencies: ycpp_dep,
      cpp_args: ['-fsanitize=fuzzer,address'],
      link_args: ['-fsanitize=fuzzer,address'],
    )
  endif

  subdir('tests')

  if get_option('benchmarks')
    subdir('benchmarks')
  endif
endif

if get_option('python').enabled()
  subdir('python')
endif
