# Each benchmark is one executable over the shared engines, heap tracker and link flags.
shared_sources = files('heap_tracker.cpp')
map_sources = files('map_bench.cpp', 'ycpp_engine.cpp')
text_sources = files('text_bench.cpp', 'text_ycpp_engine.cpp')

benchmarks_deps = [ycpp_dep]
benchmarks_args = ['-DBENCH_YRS=0']

if get_option('bench_yrs').enabled()
  yffi_dep = dependency('yffi', fallback: ['yffi', 'yffi_dep'])
  map_sources += files('yrs_engine.cpp')
  text_sources += files('text_yrs_engine.cpp')
  benchmarks_deps += yffi_dep
  benchmarks_args = ['-DBENCH_YRS=1']
endif

# One heap tracker for both engines: libyrs.a calls malloc, and so does the C library.
benchmarks_link_args = [
  '-Wl,--wrap=malloc',
  '-Wl,--wrap=calloc',
  '-Wl,--wrap=realloc',
  '-Wl,--wrap=free',
  '-Wl,--wrap=aligned_alloc',
  '-Wl,--wrap=posix_memalign',
]

foreach bench : [['map_bench', map_sources]]
  executable(
    bench[0],
    shared_sources + bench[1],
    dependencies: benchmarks_deps,
    cpp_args: benchmarks_args,
    link_args: benchmarks_link_args,
  )
endforeach

if get_option('text').enabled()
  executable(
    'text_bench',
    shared_sources + text_sources,
    dependencies: benchmarks_deps,
    cpp_args: benchmarks_args,
    link_args: benchmarks_link_args,
  )
endif

# The UTF-8 kernels are checked against a plain C++ copy of the WHATWG decoder; with `simd=none` this
# compares the portable code with itself, with a vector ISA it is the differential test.
utf8_check = executable(
  'utf8_check',
  'utf8_check.cpp',
  dependencies: [ycpp_dep],
  install: false,
)
test('utf8_check', utf8_check, timeout: 300)
