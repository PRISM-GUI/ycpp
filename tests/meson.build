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
  'content': 'test_content.cpp',
  'index': 'test_index.cpp',
  'ids': 'test_ids.cpp',
  'doc': 'test_doc.cpp',
  'sequence': 'test_sequence.cpp',
  'monkey': 'test_monkey.cpp',
  'observe_race': 'test_observe_race.cpp',
  'pending': 'test_pending.cpp',
  'relay': 'test_relay.cpp',
  'update_v2': 'test_update_v2.cpp',
  'sync': 'test_sync.cpp',
  'awareness': 'test_awareness.cpp',
}

# A suite that drives a type needs the type compiled in: a build without it skips the suite instead
# of failing to link against handles that are not there.
if text_enabled
  test_sources += {
    'update': 'test_update.cpp',
    'differential': 'test_differential.cpp',
    'text': 'test_text.cpp',
    'text_snapshot': 'test_text_snapshot.cpp',
    'text_remote': 'test_text_remote.cpp',
  }
endif

if text_enabled and array_enabled
  test_sources += {'array': 'test_array.cpp'}
  test_sources += {'map': 'test_map.cpp'}
  test_sources += {'update_after_cleanup': 'test_update_after_cleanup.cpp'}
  if observe_deep_enabled
    test_sources += {'deep_observe': 'test_deep_observe.cpp'}
  endif
  test_sources += {'relative_position': 'test_relative_position.cpp'}
endif

if xml_enabled
  test_sources += {'xml': 'test_xml.cpp'}
endif

# The subdoc tests store documents in arrays and move a document with xml observers.
if subdoc_enabled and array_enabled and xml_enabled
  test_sources += {'subdoc': 'test_subdoc.cpp'}
endif

if text_enabled and array_enabled and xml_enabled
  test_sources += {'snapshot': 'test_snapshot.cpp'}
endif

if undo_enabled and text_enabled and array_enabled and xml_enabled
  test_sources += {'undo': 'test_undo.cpp'}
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
