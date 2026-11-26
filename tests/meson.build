doctest_dep = dependency('doctest', fallback: ['doctest', 'doctest_dep'])

fixture_dir = join_paths(meson.project_source_root(), 'tests', 'fixtures')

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
    cpp_args: ['-DTEST_FIXTURE_DIR="@0@"'.format(fixture_dir)],
  )
  test(name, test_exe, timeout: 600)
endforeach
