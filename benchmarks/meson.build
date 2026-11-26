benchmarks_sources = files('map_bench.cpp', 'ycpp_engine.cpp')
benchmarks_deps = [ycpp_dep]
benchmarks_args = ['-DBENCH_YRS=0']

if get_option('bench_yrs').enabled()
  yffi_dep = dependency('yffi', fallback: ['yffi', 'yffi_dep'])
  benchmarks_sources += files('yrs_engine.cpp')
  benchmarks_deps += yffi_dep
  benchmarks_args = ['-DBENCH_YRS=1']
endif

executable(
  'map_bench',
  benchmarks_sources,
  dependencies: benchmarks_deps,
  cpp_args: benchmarks_args,
  # One heap tracker for both engines: libyrs.a calls malloc, and so does the C library.
  link_args: [
    '-Wl,--wrap=malloc',
    '-Wl,--wrap=calloc',
    '-Wl,--wrap=realloc',
    '-Wl,--wrap=free',
    '-Wl,--wrap=aligned_alloc',
    '-Wl,--wrap=posix_memalign',
  ],
)
