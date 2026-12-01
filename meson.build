project('dory', 'c',
  version: '0.1.0',
  license: 'MIT',
  license_files: 'LICENSE',
  meson_version: '>= 1.1',
  default_options: [
    'c_std=gnu17',
    'warning_level=2',
    'buildtype=debugoptimized',
    'b_ndebug=if-release',
  ],
)

cc = meson.get_compiler('c')
add_project_arguments(cc.get_supported_arguments([
  '-Wshadow',
  '-Wstrict-prototypes',
  '-Wmissing-prototypes',
  '-Wno-unused-parameter',
  '-Wno-missing-field-initializers',
  '-Werror=implicit-function-declaration',
  '-Werror=incompatible-pointer-types',
  '-Werror=return-type',
]), language: 'c')

glib_req = '>= 2.80'
gio_dep = dependency('gio-unix-2.0', version: glib_req)
gtk_dep = dependency('gtk4', version: '>= 4.14')
gtk_wayland_dep = dependency('gtk4-wayland', version: '>= 4.14')
# roundf() and friends; part of libc on some systems.
m_dep = cc.find_library('m', required: false)
# Only for dory-player (audio/video in the preview); without it, no playback.
gst_dep = dependency('gstreamer-1.0', required: get_option('player'))
gst_app_dep = dependency('gstreamer-app-1.0', required: get_option('player'))

add_project_arguments(
  '-DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_80',
  '-DG_LOG_USE_STRUCTURED',
  language: 'c')

conf = configuration_data()
conf.set_quoted('DORY_VERSION', meson.project_version())
conf.set_quoted('DORY_APP_ID', 'io.github.c0r73x.Dory')
conf.set_quoted('DORY_PORTAL_BUS_NAME', 'org.freedesktop.impl.portal.desktop.dory')
conf.set_quoted('DORY_BINDIR', get_option('prefix') / get_option('bindir'))
conf.set_quoted('DORY_LIBEXECDIR', get_option('prefix') / get_option('libexecdir'))
conf.set_quoted('DORY_DATADIR', get_option('prefix') / get_option('datadir'))
configure_file(output: 'config.h', configuration: conf)
config_inc = include_directories('.')

subdir('src')
subdir('data')
subdir('tests')
