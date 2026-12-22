xemu_ss.add(files(
  'actions.cc',
  'animation.cc',
  'compat.cc',
  'debug.cc',
  'font-manager.cc',
  'gl-helpers.cc',
  'input-manager.cc',
  'main-menu.cc',
  'main.cc',
  'misc.cc',
  'menubar.cc',
  'monitor.cc',
  'notifications.cc',
  'popup-menu.cc',
  'reporting.cc',
  'scene-components.cc',
  'scene-manager.cc',
  'scene.cc',
  'snapshot-manager.cc',
  'uwp-file-browser.cc',
  'viewport-manager.cc',
  'welcome.cc',
  'widgets.cc',
  'gv-lang.cc',
))

if d3d12.found()
  xemu_ss.add(files('imgui-dx12-backend.cc', 'd3d12-textures.cc'))
endif

if host_os == 'windows'
  xemu_ss.add(files('update.cc', 'win32-dxgi-present.cc'))
endif
