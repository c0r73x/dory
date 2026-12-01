# tests

# File operations engine, tested against the contract in src/fileops.h.
test_fileops = executable('test-fileops', 'test-fileops.c',
  dependencies: [gio_dep],
  link_with: core_lib,
  include_directories: [config_inc, include_directories('../src')])

test('fileops', test_fileops,
  args: ['--tap'],
  protocol: 'tap',
  env: ['GIO_USE_VFS=local'],
  timeout: 120)
