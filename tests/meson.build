doctest_dep = dependency('doctest', fallback: ['doctest', 'doctest_dep'])

fixture_dir = join_paths(meson.project_source_root(), 'tests', 'fixtures')

# doctest names its anonymous variables with __COUNTER__, which clang 21 reports under -Wpedantic as a
# C2y extension; the library itself stays pedantic-clean, and these executables are never a
# subproject consumer's (see the is_subproject guard in meson.build).
test_args = ['-DTEST_FIXTURE_DIR="@0@"'.format(fixture_dir)]
if meson.get_compiler('cpp').get_id() == 'clang'
  # doctest's __COUNTER__ and libstdc++'s <ciso646> #warning are the vendored header's business.
  test_args += ['-Wno-c2y-extensions', '-Wno-#warnings']
endif

foreach name, source : {
  'encoding': 'test_encoding.cpp',
  'any': 'test_any.cpp',
  'ids': 'test_ids.cpp',
  'update': 'test_update.cpp',
  'doc': 'test_doc.cpp',
  'map': 'test_map.cpp',
  'differential': 'test_differential.cpp',
}
  test_exe = executable(
    'test_' + name,
    source,
    dependencies: [ycpp_dep, doctest_dep],
    cpp_args: test_args,
  )
  test(name, test_exe, timeout: 600)
endforeach
