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
gio_dep = dependency('gio-2.0', version: '>=2.28')
purple_dep = dependency('purple', version: '>=2.14', required: false)
if not purple_dep.found()
  purple_dep = dependency('libpurple', version: '>=2.14')
endif

# The sources include libpurple headers as <libpurple/account.h>. Some
# installs (the Windows cross prefix) expose them that way through the
# pkg-config Cflags, while stock "make install" puts them in
# <includedir>/libpurple directly. Anchor on the pkg-config includedir so
# both layout styles compile without touching the sources.
purple_pkgc = purple_dep
purple_dep = declare_dependency(
  compile_args: ['-I' + purple_pkgc.get_variable(
    pkgconfig: 'includedir',
    default_value: get_option('includedir'),
  )],
  dependencies: purple_pkgc,
)

purple_plugindir = purple_pkgc.get_variable(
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
  'src/diag.c',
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
    'src/diag.c',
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
  dependencies: [glib_dep, purple_dep],
  c_args: test_c_args,
)
test('format', test_format)

test_chat = executable(
  'test-chat',
  files(
    'tests/test-chat.c',
    'src/diag.c',
    'src/conversations.c',
    'src/longpoll.c',
    'src/messages.c',
    'src/peers.c',
    'src/api.c',
    'src/http.c',
    'src/json.c',
    'src/format.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, purple_dep],
  c_args: test_c_args,
)
test('chat', test_chat)

# Drives the real libpurple 2.14 conversation engine (purple_conversation_
# destroy -> serv_chat_leave -> the plugin's real chat_leave callback) with
# the real plugin source files.  plugin.c is not linked: the test registers
# its own PurplePluginInfo whose protocol table is a copy of openvk_prpl_info,
# so every callback except login/close IS the plugin code under test.
test_lifecycle = executable(
  'test-lifecycle',
  files(
    'tests/test-lifecycle.c',
    'src/diag.c',
    'src/openvk.c',
    'src/prpl.c',
    'src/auth.c',
    'src/http.c',
    'src/json.c',
    'src/api.c',
    'src/peers.c',
    'src/conversations.c',
    'src/format.c',
    'src/messages.c',
    'src/longpoll.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, purple_dep],
  c_args: test_c_args,
)
test('lifecycle', test_lifecycle)

# HTTP transport tests: drive the real URL fetcher of libpurple 2.14
# against a local in-process mock server (tests/mock-http.c) started on
# an OS-assigned 127.0.0.1 port.  Cover success, responses larger than
# libpurple's 512 KiB default cap (P1), HTTP error bodies, delays,
# timeouts, cancellation, connection close mid-request, synchronous
# (in-launch) failures, and POST bodies.  No external network needed.
test_http = executable(
  'test-http',
  files(
    'tests/test-http.c',
    'tests/mock-http.c',
    'src/http.c',
    'src/json.c',
    'src/format.c',
    'src/diag.c',
    'src/openvk.c',
    'src/prpl.c',
    'src/auth.c',
    'src/longpoll.c',
    'src/messages.c',
    'src/api.c',
    'src/conversations.c',
    'src/peers.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, gio_dep, purple_dep],
  c_args: test_c_args,
)
test('http', test_http)

# Integration tests that drive the real libpurple conversation engine
# together with the real plugin join/send/long-poll paths against the
# local mock server: chat window identity for equal titles (P2), the
# outgoing plain-text conversion both for IM and chats (P3), and the
# kick -> read-only -> blocked send -> invite -> restored cycle (T2).
test_sending = executable(
  'test-sending',
  files(
    'tests/test-sending.c',
    'tests/mock-http.c',
    'src/diag.c',
    'src/openvk.c',
    'src/prpl.c',
    'src/auth.c',
    'src/http.c',
    'src/json.c',
    'src/api.c',
    'src/peers.c',
    'src/conversations.c',
    'src/format.c',
    'src/messages.c',
    'src/longpoll.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, gio_dep, purple_dep],
  c_args: test_c_args,
)
test('sending', test_sending, timeout: 90)

# Request data lifecycle audit (Bugfix 2.1): the join/leave/invite callback
# data is verified as integer-only, and the tracked topic/refresh/history
# request data is exercised across completion, duplicate join, window close
# and account logout while requests are still in flight, against the same
# local mock server.  The wrapper-level cancel contract is test-http's.
test_request_lifecycle = executable(
  'test-request-lifecycle',
  files(
    'tests/test-request-lifecycle.c',
    'tests/mock-http.c',
    'src/diag.c',
    'src/openvk.c',
    'src/prpl.c',
    'src/auth.c',
    'src/http.c',
    'src/json.c',
    'src/api.c',
    'src/peers.c',
    'src/conversations.c',
    'src/format.c',
    'src/messages.c',
    'src/longpoll.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, gio_dep, purple_dep],
  c_args: test_c_args,
)
test('request-lifecycle', test_request_lifecycle, timeout: 90)

# Diagnostics suite (DX-06..DX-10): debug_log gating per account (PurpleDebug
# ui_ops capture), privacy/formatting of the debug stream, history-load
# system notices (PurpleConversation ui ops), send-retry and Long Poll
# recovery diagnostics, uniform group-operation errors (PurpleNotify ui
# ops).  plugin.c is linked for the init-logging check (compiled as the
# static-prpl branch of PURPLE_INIT_PLUGIN, so its entry point is
# purple_init_openvk_plugin() and it registers nothing on its own).
# The send-retry exhaustion scenario walks the real backoff chain
# (1+2+4+8+16+32 s), which dominates the timeout.
test_diagnostics = executable(
  'test-diagnostics',
  files(
    'tests/test-diagnostics.c',
    'tests/mock-http.c',
    'src/plugin.c',
    'src/diag.c',
    'src/openvk.c',
    'src/prpl.c',
    'src/auth.c',
    'src/http.c',
    'src/json.c',
    'src/api.c',
    'src/peers.c',
    'src/conversations.c',
    'src/format.c',
    'src/messages.c',
    'src/longpoll.c',
    'third_party/cjson/cJSON.c',
  ),
  include_directories: plugin_inc,
  dependencies: [glib_dep, gio_dep, purple_dep],
  c_args: test_c_args,
)
test('diagnostics', test_diagnostics, timeout: 180)

# Mock server URL handling (DX-11): the Python mock's bind host must stay
# separate from the advertised base URL it returns for the long-poll server
# and avatar links, so a Windows VM can reach the Linux host.  Unit tests
# for the advertised-URL resolution plus loopback-only integration tests
# over real sockets; no external address is ever dialed.
python_tests = import('python').find_installation('python3')
test('mock-server', python_tests, args: [files('tests/test-mock-server.py')])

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
