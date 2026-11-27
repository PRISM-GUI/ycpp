doctest_dep = dependency('doctest', fallback: ['doctest', 'doctest_dep'])

fixture_dir = join_paths(meson.project_source_root(), 'tests', 'fixtures')

# doctest names its anonymous variables with __COUNTER__, which newer clang reports under -Wpedantic
# as a C2y extension, and it includes libstdc++'s <ciso646>, which warns as deprecated. Both are the
# vendored header's business; the library itself stays pedantic-clean, and these executables are never
# a subproject consumer's (see the is_subproject guard in meson.build).
test_args = ['-DTEST_FIXTURE_DIR="@0@"'.format(fixture_dir)]
test_compiler = meson.get_compiler('cpp')
foreach flag : ['-Wno-c2y-extensions', '-Wno-#warnings']
  if test_compiler.has_argument(flag)
    test_args += flag
  endif
endforeach

test_sources = {
  'encoding': 'test_encoding.cpp',
  'any': 'test_any.cpp',
  'ids': 'test_ids.cpp',
  'update': 'test_update.cpp',
  'doc': 'test_doc.cpp',
  'map': 'test_map.cpp',
  'sequence': 'test_sequence.cpp',
  'differential': 'test_differential.cpp',
  'monkey': 'test_monkey.cpp',
  'observe_race': 'test_observe_race.cpp',
  'pending': 'test_pending.cpp',
}
if get_option('array').enabled()
  test_sources += {'array': 'test_array.cpp'}
endif
if get_option('text').enabled()
  test_sources += {'text': 'test_text.cpp'}
  test_sources += {'text_remote': 'test_text_remote.cpp'}
endif

foreach name, source : test_sources
  test_exe = executable(
    'test_' + name,
    source,
    dependencies: [ycpp_dep, doctest_dep],
    cpp_args: test_args,
  )
  test(name, test_exe, timeout: 600)
endforeach
