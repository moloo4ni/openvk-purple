project(
  'openvk-purple',
  'c',
  version: '0.1.0',
  license: 'GPL-2.0-or-later',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
  ],
)

glib_dep = dependency('glib-2.0', version: '>=2.28')
purple_dep = dependency('purple', version: '>=2.14', required: false)
if not purple_dep.found()
  purple_dep = dependency('libpurple', version: '>=2.14')
endif

purple_plugindir = purple_dep.get_variable(
  pkgconfig: 'plugindir',
  default_value: get_option('libdir') / 'purple-2',
)

pidgin_dep = dependency('pidgin', required: false)
if pidgin_dep.found()
  pidgin_datadir = pidgin_dep.get_variable(
    pkgconfig: 'datadir',
    default_value: get_option('datadir'),
  )
else
  pidgin_datadir = get_option('datadir')
endif

plugin_dir = get_option('plugin_dir')
if plugin_dir == ''
  plugin_dir = purple_plugindir
endif

sources = files(
  'src/plugin.c',
  'src/openvk.c',
  'src/prpl.c',
  'src/http.c',
  'src/json.c',
  'src/api.c',
  'src/auth.c',
  'src/peers.c',
  'src/conversations.c',
  'src/format.c',
  'src/messages.c',
  'src/longpoll.c',
  'third_party/cjson/cJSON.c',
)

plugin_inc = include_directories('src', 'third_party/cjson')

openvk = shared_module(
  'openvk',
  sources,
  name_prefix: '',
  include_directories: plugin_inc,
  dependencies: [glib_dep, purple_dep],
  c_args: [
    '-DPURPLE_PLUGINS',
    '-DGLIB_VERSION_MAX_ALLOWED=GLIB_VERSION_2_28',
    '-DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_28',
  ],
  install: true,
  install_dir: plugin_dir,
)

test_c_args = [
  '-DGLIB_VERSION_MAX_ALLOWED=GLIB_VERSION_2_28',
  '-DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_28',
]

test_json = executable(
  'test-json',
  files(
    'tests/test-json.c',
    'src/json.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep],
  c_args: test_c_args,
)
test('json', test_json)

test_api = executable(
  'test-api',
  files(
    'tests/test-api.c',
    'src/api.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, purple_dep],
  c_args: test_c_args,
)
test('api', test_api)

test_peers = executable(
  'test-peers',
  files(
    'tests/test-peers.c',
    'src/peers.c',
    'src/http.c',
    'src/json.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, purple_dep],
  c_args: test_c_args,
)
test('peers', test_peers)

test_format = executable(
  'test-format',
  files(
    'tests/test-format.c',
    'src/format.c',
    'src/json.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep],
  c_args: test_c_args,
)
test('format', test_format)

protocol_icon_dir = pidgin_datadir / 'pixmaps/pidgin/protocols'
install_data(
  'data/openvk-16.png',
  install_dir: protocol_icon_dir / '16',
)
install_data(
  'data/openvk-22.png',
  install_dir: protocol_icon_dir / '22',
)
install_data(
  'data/openvk-48.png',
  install_dir: protocol_icon_dir / '48',
)

summary({
  'Plugin directory': plugin_dir,
  'libpurple': purple_dep.version(),
  'GLib': glib_dep.version(),
}, section: 'OpenVK')
