# The UTF-8 differential check needs neither Yrs nor the heap tracker, so it can be built on its own
# (`-Dutf8_check=true`) whenever a vector ISA is selected: `meson test utf8_check` then compares the
# xsimd kernels with a plain C++ copy of the WHATWG decoder.
if get_option('benchmarks') or get_option('utf8_check')
  utf8_check = executable('utf8_check', 'utf8_check.cpp', dependencies: [ycpp_dep], install: false)
  test('utf8_check', utf8_check, timeout: 300)
endif

if not get_option('benchmarks')
  # Each benchmark is one executable over the shared engines, heap tracker and link flags.
  subdir_done()
endif

shared_sources = files('heap_tracker.cpp')
map_sources = files('map_bench.cpp', 'ycpp_engine.cpp')
text_sources = files('text_bench.cpp', 'text_ycpp_engine.cpp')

benchmarks_deps = [ycpp_dep]
benchmarks_args = ['-DBENCH_YRS=0']
# The heap column needs `-Wl,--wrap` on the C allocator, which only a GNU-style ELF linker provides
# (plus glibc's malloc_usable_size). Elsewhere the benchmarks still build and report no heap bytes.
heap_tracking = host_machine.system() == 'linux'

if get_option('bench_yrs').enabled()
  yffi_dep = dependency('yffi', fallback: ['yffi', 'yffi_dep'])
  map_sources += files('yrs_engine.cpp')
  text_sources += files('text_yrs_engine.cpp')
  benchmarks_deps += yffi_dep
  benchmarks_args = ['-DBENCH_YRS=1']
endif

# One heap tracker for both engines: libyrs.a calls malloc, and so does the C library.
benchmarks_link_args = []
if heap_tracking
  benchmarks_args += '-DBENCH_HEAP=1'
  benchmarks_link_args += [
    '-Wl,--wrap=malloc',
    '-Wl,--wrap=calloc',
    '-Wl,--wrap=realloc',
    '-Wl,--wrap=free',
    '-Wl,--wrap=aligned_alloc',
    '-Wl,--wrap=posix_memalign',
  ]
else
  benchmarks_args += '-DBENCH_HEAP=0'
  message('benchmarks: heap tracking is off, --wrap needs an ELF linker')
endif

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

