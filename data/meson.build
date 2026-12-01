datadir = get_option('prefix') / get_option('datadir')

install_data('dory.portal',
  install_dir: datadir / 'xdg-desktop-portal' / 'portals')

service_conf = configuration_data()
service_conf.set('bindir', get_option('prefix') / get_option('bindir'))
configure_file(
  input: 'org.freedesktop.impl.portal.desktop.dory.service.in',
  output: 'org.freedesktop.impl.portal.desktop.dory.service',
  configuration: service_conf,
  install_dir: datadir / 'dbus-1' / 'services')

install_data('io.github.c0r73x.Dory.desktop',
  install_dir: datadir / 'applications')

install_data('icons/io.github.c0r73x.Dory.svg',
  install_dir: datadir / 'icons' / 'hicolor' / 'scalable' / 'apps')

# Preview scripts that run unless the user turns them off (see README).
install_data('preview.d/sd-metadata',
  install_dir: datadir / 'dory' / 'preview.d',
  install_mode: 'rwxr-xr-x')

gnome = import('gnome')
gnome.post_install(gtk_update_icon_cache: true, update_desktop_database: true)
