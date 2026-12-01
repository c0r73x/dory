datadir = get_option('prefix') / get_option('datadir')

if get_option('portal')
  install_data('dory.portal',
    install_dir: datadir / 'xdg-desktop-portal' / 'portals')

  service_conf = configuration_data()
  service_conf.set('bindir', get_option('prefix') / get_option('bindir'))
  configure_file(
    input: 'org.freedesktop.impl.portal.desktop.dory.service.in',
    output: 'org.freedesktop.impl.portal.desktop.dory.service',
    configuration: service_conf,
    install_dir: datadir / 'dbus-1' / 'services')
endif

install_data('io.github.c0r73x.Dory.desktop',
  install_dir: datadir / 'applications')

install_data('icons/io.github.c0r73x.Dory.svg',
  install_dir: datadir / 'icons' / 'hicolor' / 'scalable' / 'apps')

# Preview scripts that run unless the user turns them off (see README).
install_data('preview.d/sd-metadata',
  install_dir: datadir / 'dory' / 'preview.d',
  install_mode: 'rwxr-xr-x')

# Refresh the icon and desktop caches after a plain install, when the
# tools are there (build machines and package builds often lack them).
gnome = import('gnome')
gnome.post_install(
  gtk_update_icon_cache: find_program('gtk4-update-icon-cache', 'gtk-update-icon-cache',
                                      required: false).found(),
  update_desktop_database: find_program('update-desktop-database', required: false).found())
