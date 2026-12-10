core_lib = static_library('dory-core',
  'util.c', 'settings.c', 'fileops.c',
  dependencies: [gio_dep],
  include_directories: config_inc)
core_dep = declare_dependency(link_with: core_lib, dependencies: [gio_dep],
  include_directories: include_directories('.'))

dory_sources = [
  'main.c',
  'dory-app.c',
  'dory-window.c',
  'dory-frame.c',
  'browser.c',
  'deps.c',
  'desktop-settings.c',
  'git-status.c',
  'gtk-util.c',
  'sidebar.c',
  'drives.c',
  'trash.c',
  'pathbar.c',
  'search.c',
  'thumbnails.c',
  'preview.c',
  'context-menu.c',
  'fileops-ui.c',
  'clipboard.c',
  'picker.c',
]

executable('dory', dory_sources,
  dependencies: [core_dep, gtk_dep, gtk_wayland_dep, m_dep,
                 dependency('gdk-pixbuf-2.0')],
  include_directories: config_inc,
  install: true)

if gst_dep.found() and gst_app_dep.found()
  executable('dory-player', 'player.c',
    dependencies: [gio_dep, gst_dep, gst_app_dep],
    include_directories: config_inc,
    install: true,
    install_dir: get_option('libexecdir'))
endif
