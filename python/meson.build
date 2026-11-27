py = import('python').find_installation(pure: false)

nanobind_dep = dependency('nanobind', fallback: ['nanobind', 'nanobind_dep'])

py.extension_module(
  '_ycpp',
  'src/_ycpp.cpp',
  dependencies: [ycpp_dep, nanobind_dep],
  install: true,
  subdir: 'ycpp',
)

py.install_sources(
  'ycpp/__init__.py',
  'ycpp/_array.py',
  'ycpp/_doc.py',
  'ycpp/_event.py',
  'ycpp/_map.py',
  'ycpp/_text.py',
  'ycpp/_transaction.py',
  subdir: 'ycpp',
)
