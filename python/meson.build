py = import('python').find_installation(pure: false)

nanobind_dep = dependency('nanobind', fallback: ['nanobind', 'nanobind_dep'])

# windows.h defines min/max macros, which break std::max(...) in nanobind's sources (compiled into
# this target); the free-threaded build includes windows.h where the GIL build does not.
python_args = host_machine.system() == 'windows' ? ['-DNOMINMAX', '-DWIN32_LEAN_AND_MEAN'] : []

# The stable ABI from 3.12 (nanobind's floor): one abi3 wheel per platform serves every later
# CPython. A free-threaded interpreter has no stable ABI, so it gets its own build.
ycpp_limited_api = py.get_variable('Py_GIL_DISABLED', 0) == 0 ? '3.12' : ''

py.extension_module(
  '_ycpp',
  'src/_ycpp.cpp',
  cpp_args: python_args,
  dependencies: [ycpp_dep, nanobind_dep],
  limited_api: ycpp_limited_api,
  install: true,
  subdir: 'ycpp',
)

py.install_sources(
  'ycpp/__init__.py',
  'ycpp/_array.py',
  'ycpp/_awareness.py',
  'ycpp/_doc.py',
  'ycpp/_event.py',
  'ycpp/_id_map.py',
  'ycpp/_map.py',
  'ycpp/_provider.py',
  'ycpp/_snapshot.py',
  'ycpp/_sticky_index.py',
  'ycpp/_stream.py',
  'ycpp/_sync.py',
  'ycpp/_text.py',
  'ycpp/_transaction.py',
  'ycpp/_typed.py',
  'ycpp/_undo.py',
  'ycpp/_update.py',
  'ycpp/_xml.py',
  subdir: 'ycpp',
)
