/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * Diagnostics & error-handling suite (DX-06..DX-10).
 *
 * Every test runs the real plugin sources against the local mock server
 * with three capture layers, so the tests pin the user-visible and the
 * debug-visible contracts, not internal strings:
 *
 *  - a PurpleDebugUiOps that records every message with the "openvk"
 *    category (DX-06 debug_log gating, DX-07 formatting/privacy);
 *  - a PurpleNotifyUiOps that records every purple_notify_* popup
 *    (DX-09 final send failure, Long Poll unavailability/recovery,
 *    DX-10 group-operation errors);
 *  - a PurpleConversationUiOps that records every conversation row with
 *    its message flags (DX-08 history-load system notices).
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111-1307  USA.
 */

#include <glib.h>
#include <gio/gio.h>
#include <string.h>

#include <libpurple/account.h>
#include <libpurple/blist.h>
#include <libpurple/conversation.h>
#include <libpurple/core.h>
#include <libpurple/debug.h>
#include <libpurple/eventloop.h>
#include <libpurple/notify.h>
#include <libpurple/plugin.h>
#include <libpurple/prpl.h>
#include <libpurple/server.h>
#include <libpurple/signals.h>
#include <libpurple/util.h>
#include <libpurple/version.h>

#include "openvk.h"
#include "conversations.h"
#include "longpoll.h"
#include "messages.h"
#include "prpl.h"

#include "http.h"

#include "mock-http.h"

/*
 * plugin.c is compiled with the static-prpl branch of
 * PURPLE_INIT_PLUGIN, so its exported entry point is this no-argument
 * function; the DX-07 test calls it to watch the init logging contract.
 */
extern gboolean purple_init_openvk_plugin(void);

/* ------------------------------------------------------------------ shared */

#define SELF_ID 42
#define SELF_NAME "u42"
#define PEER_ID 7
#define PEER_NAME "u7"
#define CHAT_ID 55
#define CHAT_ID2 56
#define SECRET_TOKEN "secret-token-do-not-log-0713"
#define SECRET_PASSWORD "secret-password-do-not-log"
#define SECRET_TEXT "secret-message-text-do-not-log-2830"
#define LP_SECRET_KEY "lp-secret-key-do-not-log"

static MockHttpServer *server;
static gchar *api_base;
static gchar *lp_base;

/*
 * A port that is bound and then released WITHOUT ever listening, so
 * every connect is refused by the kernel: the only deterministic way to
 * make libpurple produce a real transport error.  (A port whose mock
 * server was stopped is NOT usable: the fished socket, after
 * g_socket_service_stop(), still handshakes new connections and hands
 * libpurple an empty body, which the plugin classifies as an invalid
 * response.)
 */
static gchar *dead_base;

static void
set_api_base(OpenVkConnection *conn, const gchar *base)
{
	g_free(conn->api_base);
	conn->api_base = g_strdup(base);
}

static gchar *
make_dead_base(void)
{
	GSocket *sock;
	GInetAddress *address;
	GSocketAddress *socket_address;
	GSocketAddress *bound;
	GError *error = NULL;
	guint16 port;
	gchar *url;

	sock = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
	                    G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	socket_address = g_inet_socket_address_new(address, 0);
	g_assert(g_socket_bind(sock, socket_address, TRUE, &error));
	g_assert_no_error(error);
	bound = g_socket_get_local_address(sock, &error);
	g_assert_no_error(error);
	port = g_inet_socket_address_get_port((GInetSocketAddress *)bound);

	/* Release without listen(): the port answers nothing anymore. */
	g_object_unref(bound);
	g_object_unref(socket_address);
	g_object_unref(address);
	g_object_unref(sock);

	url = g_strdup_printf("http://127.0.0.1:%u/api", port);
	g_debug("dead base: %s", url);
	return url;
}

#define HISTORY_TEXT "diag history line"

/*
 * History with one incoming row.  peer_id is omitted on purpose so the
 * same body answers any conversation via the requesting peer fallback.
 */
#define HISTORY_BODY \
    "{\"response\":{\"count\":1,\"items\":[" \
    "{\"id\":60001,\"from_id\":7,\"out\":0,\"date\":1700000000," \
    "\"text\":\"" HISTORY_TEXT "\"}],\"profiles\":[]}}"

/* -------------------------------------------------------------- eventloop */

typedef struct {
	PurpleInputFunction function;
	gpointer data;
	gint fd;
	PurpleInputCondition condition;
} InputWatch;

static void
input_watch_free(gpointer data)
{
	g_free(data);
}

static gboolean
input_watch_cb(GIOChannel *channel, GIOCondition condition, gpointer data)
{
	InputWatch *watch = data;
	PurpleInputCondition purple_condition = 0;

	(void)channel;

	if (condition & G_IO_IN)
		purple_condition |= PURPLE_INPUT_READ;
	if (condition & G_IO_OUT)
		purple_condition |= PURPLE_INPUT_WRITE;

	watch->function(watch->data, watch->fd, purple_condition);
	return TRUE;
}

static guint
test_input_add(gint fd, PurpleInputCondition condition,
               PurpleInputFunction function, gpointer data)
{
	GIOChannel *channel;
	GIOCondition io_condition = 0;
	InputWatch *watch;
	guint id;

	if (condition & PURPLE_INPUT_READ)
		io_condition |= G_IO_IN;
	if (condition & PURPLE_INPUT_WRITE)
		io_condition |= G_IO_OUT;

	watch = g_new(InputWatch, 1);
	watch->function = function;
	watch->data = data;
	watch->fd = fd;
	watch->condition = condition;

	channel = g_io_channel_unix_new(fd);
	id = g_io_add_watch_full(channel, G_PRIORITY_DEFAULT, io_condition,
	                         input_watch_cb, watch, input_watch_free);
	g_io_channel_unref(channel);
	return id;
}

static PurpleEventLoopUiOps test_eventloop = {
	g_timeout_add,
	g_source_remove,
	test_input_add,
	g_source_remove,
	NULL, /* input_get_error */
	g_timeout_add_seconds,
	NULL, NULL, NULL,
};

/* -------------------------------------------------------- debug capture */

typedef struct {
	PurpleDebugLevel level;
	gchar *text;
} DebugLine;

static GPtrArray *debug_lines; /* of DebugLine*, grows until reset */

static void
debug_line_free(gpointer data)
{
	DebugLine *line = data;

	g_free(line->text);
	g_free(line);
}

static void
diag_debug_print(PurpleDebugLevel level, const char *category,
                 const char *arg_s)
{
	DebugLine *line;

	if (category == NULL || strncmp(category, "openvk", 6) != 0)
		return;

	line = g_new0(DebugLine, 1);
	line->level = level;
	line->text = g_strdup(arg_s != NULL ? arg_s : "(null)");
	g_ptr_array_add(debug_lines, line);
}

static PurpleDebugUiOps diag_debug_ops = {
	diag_debug_print,
	NULL, /* is_enabled */
	NULL, NULL, NULL, NULL,
};

static void
debug_reset(void)
{
	g_ptr_array_set_size(debug_lines, 0);
}

static guint
debug_count(gint level, const char *needle)
{
	guint found = 0;
	guint i;

	for (i = 0; i < debug_lines->len; i++) {
		DebugLine *line = g_ptr_array_index(debug_lines, i);

		if (level >= 0 && (gint)line->level != level)
			continue;
		if (needle != NULL && strstr(line->text, needle) == NULL)
			continue;
		found++;
	}
	return found;
}

static gboolean
debug_text_absent(const char **needles)
{
	guint i, j;

	for (i = 0; i < debug_lines->len; i++) {
		DebugLine *line = g_ptr_array_index(debug_lines, i);

		for (j = 0; needles[j] != NULL; j++) {
			if (strstr(line->text, needles[j]) != NULL)
				return FALSE;
		}
	}
	return TRUE;
}

static gboolean
debug_all_lines_newline_terminated(void)
{
	guint i;

	for (i = 0; i < debug_lines->len; i++) {
		DebugLine *line = g_ptr_array_index(debug_lines, i);
		gsize length;

		if (line->text == NULL || line->text[0] == '\0')
			return FALSE;
		length = strlen(line->text);
		if (line->text[length - 1] != '\n')
			return FALSE;
	}
	return TRUE;
}

typedef struct {
	gint level;
	const gchar *needle;
	guint at_least;
} DebugWatch;

static gboolean
check_debug_count(gpointer data)
{
	DebugWatch *watch = data;

	return debug_count(watch->level, watch->needle) >= watch->at_least;
}


/* ------------------------------------------------------- notify capture */

typedef struct {
	PurpleNotifyMsgType type;
	gchar *title;
	gchar *primary;
	gchar *secondary;
} NotifyLine;

static GPtrArray *notify_lines; /* of NotifyLine* */

static void
notify_line_free(gpointer data)
{
	NotifyLine *line = data;

	g_free(line->title);
	g_free(line->primary);
	g_free(line->secondary);
	g_free(line);
}

static void *
diag_notify_message(PurpleNotifyMsgType type, const char *title,
                    const char *primary, const char *secondary)
{
	NotifyLine *line = g_new0(NotifyLine, 1);

	line->type = type;
	line->title = g_strdup(title != NULL ? title : "");
	line->primary = g_strdup(primary != NULL ? primary : "");
	line->secondary = g_strdup(secondary != NULL ? secondary : "");
	g_ptr_array_add(notify_lines, line);
	return GINT_TO_POINTER(1);
}

static void
diag_notify_close(PurpleNotifyType type, void *ui_handle)
{
	(void)type;
	(void)ui_handle;
}

static PurpleNotifyUiOps diag_notify_ops = {
	.notify_message = diag_notify_message,
	.notify_email = NULL,
	.notify_emails = NULL,
	.notify_formatted = NULL,
	.notify_searchresults = NULL,
	.notify_searchresults_new_rows = NULL,
	.notify_userinfo = NULL,
	.notify_uri = NULL,
	.close_notify = diag_notify_close,
};

static void
notify_reset(void)
{
	g_ptr_array_set_size(notify_lines, 0);
}

/* Sentinel matching any popup type. */
#define NOTIFY_ANY ((PurpleNotifyMsgType)-1)

static guint
notify_count(PurpleNotifyMsgType type)
{
	guint found = 0;
	guint i;

	for (i = 0; i < notify_lines->len; i++) {
		NotifyLine *line = g_ptr_array_index(notify_lines, i);

		if (type == NOTIFY_ANY || line->type == type)
			found++;
	}
	return found;
}

static gchar *
notify_concat(const NotifyLine *line)
{
	return g_strdup_printf("[%s|%s|%s]", line->title, line->primary,
	                        line->secondary);
}

/* The needle must appear somewhere in at least one popup. */
static guint
notify_count_text(PurpleNotifyMsgType type, const char *needle)
{
	guint found = 0;
	guint i;

	for (i = 0; i < notify_lines->len; i++) {
		NotifyLine *line = g_ptr_array_index(notify_lines, i);
		gchar *text = notify_concat(line);

		if ((type == NOTIFY_ANY || line->type == type) &&
		    strstr(text, needle) != NULL)
			found++;
		g_free(text);
	}
	return found;
}

/* ------------------------------------------------------ conversation ui */

typedef struct {
	PurpleMessageFlags flags;
	gchar *text;
} UiRow;

static void
ui_row_free(gpointer data)
{
	UiRow *row = data;

	g_free(row->text);
	g_free(row);
}

static void
ui_write(PurpleConversation *conv, const gchar *who, const gchar *alias,
         const gchar *markup, PurpleMessageFlags flags, time_t date)
{
	GPtrArray *rows = conv->ui_data;
	UiRow *row;
	gchar *plain = NULL;

	(void)alias;
	(void)date;
	(void)who;

	if (rows == NULL) {
		rows = g_ptr_array_new_with_free_func(ui_row_free);
		conv->ui_data = rows;
	}

	/* Rendered plain text: markup is stripped exactly like Pidgin does. */
	purple_markup_html_to_xhtml(markup, NULL, &plain);
	if (plain == NULL)
		plain = g_strdup(markup != NULL ? markup : "");
	while (*plain == '\n' || *plain == '\r' || *plain == ' ') {
		gchar *next = g_strdup(plain + 1);

		g_free(plain);
		plain = next;
	}

	row = g_new0(UiRow, 1);
	row->flags = flags;
	row->text = plain;
	g_ptr_array_add(rows, row);
}
static void
ui_destroy(PurpleConversation *conv)
{
	GPtrArray *rows = conv->ui_data;

	if (rows != NULL)
		g_ptr_array_free(rows, TRUE);
}

static PurpleConversationUiOps diag_chat_ui = {
	.create_conversation = NULL,
	.destroy_conversation = ui_destroy,
	.write_conv = ui_write,
};

static guint
ui_count(PurpleConversation *conv, const char *needle,
         PurpleMessageFlags mask)
{
	GPtrArray *rows = (conv != NULL) ? conv->ui_data : NULL;
	guint found = 0;
	guint i;

	for (i = 0; rows != NULL && i < rows->len; i++) {
		UiRow *row = g_ptr_array_index(rows, i);

		if (needle != NULL && strstr(row->text, needle) == NULL)
			continue;
		if (mask != 0 && (row->flags & mask) == 0)
			continue;
		found++;
	}
	return found;
}

static PurpleConversation *
open_im(PurpleConnection *gc, const gchar *name)
{
	PurpleConversation *conv = purple_find_conversation_with_account(
	    PURPLE_CONV_TYPE_IM, name, purple_connection_get_account(gc));

	if (conv != NULL)
		return conv;
	return purple_conversation_new(PURPLE_CONV_TYPE_IM,
	                               purple_connection_get_account(gc), name);
}

/* --------------------------------------------------------------- waiters */

typedef struct {
	GMainLoop *loop;
	gboolean (*check)(gpointer);
	gpointer data;
	guint tick_id;
} Waiter;

typedef struct {
	guint id;
	GMainLoop *loop;
} WaitGuard;

static gboolean
wait_guard_quit(gpointer data)
{
	WaitGuard *guard = data;

	guard->id = 0;
	g_main_loop_quit(guard->loop);
	return FALSE;
}

static gboolean
waiter_tick(gpointer data)
{
	Waiter *waiter = data;

	if (waiter->check(waiter->data)) {
		waiter->tick_id = 0;
		g_main_loop_quit(waiter->loop);
		return FALSE;
	}
	return TRUE;
}

static gboolean
wait_for(GMainLoop *loop, gboolean (*check)(gpointer), gpointer data,
         guint timeout_ms)
{
	Waiter waiter;
	WaitGuard guard;

	memset(&waiter, 0, sizeof(waiter));
	waiter.loop = loop;
	waiter.check = check;
	waiter.data = data;

	memset(&guard, 0, sizeof(guard));
	guard.loop = loop;

	waiter.tick_id = g_timeout_add(25, waiter_tick, &waiter);
	guard.id = g_timeout_add(timeout_ms, wait_guard_quit, &guard);
	g_main_loop_run(loop);

	if (waiter.tick_id != 0)
		g_source_remove(waiter.tick_id);
	if (guard.id != 0)
		g_source_remove(guard.id);
	return waiter.tick_id == 0;
}

static gboolean
check_never(gpointer data)
{
	(void)data;
	return FALSE;
}

static gboolean
check_history_done(gpointer data)
{
	PurpleConversation *conv = data;

	return purple_conversation_get_data(conv,
	                                     "openvk-history-loading") == NULL;
}

typedef struct {
	PurpleConversation *conv;
	const gchar *needle;
} RowWatch;

static gboolean
check_conv_row(gpointer data)
{
	RowWatch *watch = data;

	return ui_count(watch->conv, watch->needle,
	                PURPLE_MESSAGE_ERROR) > 0 ||
	       ui_count(watch->conv, watch->needle, 0) > 0;
}

typedef struct {
	PurpleConnection *gc;
	int chat_id;
} ChatWatch;

static gboolean
check_chat_open(gpointer data)
{
	ChatWatch *watch = data;

	return purple_find_chat(watch->gc, watch->chat_id) != NULL;
}

static gboolean
check_notify_any(gpointer data)
{
	PurpleNotifyMsgType type = GPOINTER_TO_INT(data);

	return notify_count(type) > 0;
}

/* ------------------------------------------------ scripted mock responder */

typedef struct {
	const gchar *needle;   /* substring of the request path */
	const gchar *body;    /* response body, owned elsewhere */
	guint delay_ms;        /* delay before the answer */
	MockHttpAction action; /* respond / delay-respond / hold / close */
	gint hits;             /* >0 limited, <0 unlimited, 0 exhausted */
} DiagAnswer;

static DiagAnswer diag_script[16];
static guint diag_script_len;

static void
script_reset(void)
{
	memset(diag_script, 0, sizeof(diag_script));
	diag_script_len = 0;
}

static void
script_add(const gchar *needle, const gchar *body, gint hits,
           guint delay_ms, MockHttpAction action)
{
	DiagAnswer *answer;

	g_assert_cmpuint(diag_script_len + 1, <=, G_N_ELEMENTS(diag_script));

	answer = &diag_script[diag_script_len++];
	answer->needle = needle;
	answer->body = body;
	answer->hits = hits;
	answer->delay_ms = delay_ms;
	answer->action = action;
}

static void
diag_responder(const MockHttpRequest *request, MockHttpResponse *response,
               gpointer user_data)
{
	guint i;

	(void)user_data;

	response->action = MOCK_HTTP_ACTION_RESPOND;
	response->status = 200;
	response->body = "{}";
	response->body_len = 2;

	for (i = 0; i < diag_script_len; i++) {
		DiagAnswer *answer = &diag_script[i];

		if (answer->hits == 0)
			continue;
		if (strstr(request->path, answer->needle) == NULL)
			continue;

		if (answer->hits > 0)
			answer->hits--;

		response->action = answer->action;
		response->delay_ms = answer->delay_ms;
		if (answer->action == MOCK_HTTP_ACTION_RESPOND ||
		    answer->action == MOCK_HTTP_ACTION_DELAY_RESPOND) {
			response->body = answer->body;
			response->body_len = strlen(answer->body);
		}
		return;
	}
}

/* --------------------------------------------------------- protocol setup */

static PurplePluginProtocolInfo diag_prpl_info;
static gboolean protocol_ready;

static void
diag_login(PurpleAccount *account)
{
	PurpleConnection *gc = purple_account_get_connection(account);
	OpenVkConnection *conn;

	g_assert_nonnull(gc);

	/* The real connection constructor wires every table the plugin uses. */
	conn = openvk_connection_new(gc);
	g_assert_nonnull(conn);

	conn->user_id = SELF_ID;
	g_free(conn->token);
	conn->token = g_strdup(SECRET_TOKEN);
	g_free(conn->api_base);
	conn->api_base = g_strdup(api_base);
	g_free(conn->api_version);
	conn->api_version = g_strdup(OPENVK_DEFAULT_API_VERSION);

	purple_signal_connect(purple_conversations_get_handle(),
	                      "conversation-created", conn,
	                      PURPLE_CALLBACK(
	                          openvk_messages_conversation_created),
	                      conn);
	purple_signal_connect(purple_conversations_get_handle(),
	                      "deleting-conversation", conn,
	                      PURPLE_CALLBACK(
	                          openvk_messages_conversation_deleted),
	                      conn);

	purple_connection_set_state(gc, PURPLE_CONNECTED);
}

static PurplePluginInfo diag_plugin_info = {
	.magic = PURPLE_PLUGIN_MAGIC,
	.major_version = PURPLE_MAJOR_VERSION,
	.minor_version = PURPLE_MINOR_VERSION,
	.type = PURPLE_PLUGIN_PROTOCOL,
	.ui_requirement = NULL,
	.flags = 0,
	.dependencies = NULL,
	.priority = PURPLE_PRIORITY_DEFAULT,
	.id = "prpl-openvk-diag",
	.name = "OpenVK diagnostics test",
	.version = "0.1",
	.summary = "Diagnostics test protocol",
	.description = "Drives the real OpenVK plugin callbacks.",
	.author = "moloo4ni",
	.homepage = "https://github.com/moloo4ni/openvk-purple",
	.load = NULL,
	.unload = NULL,
	.destroy = NULL,
	.ui_info = NULL,
	.extra_info = &diag_prpl_info,
	.prefs_info = NULL,
	.actions = NULL,
};

static PurplePlugin diag_plugin;

static void
ensure_protocol(void)
{
	if (protocol_ready)
		return;

	memset(&diag_plugin, 0, sizeof(diag_plugin));
	diag_plugin.native_plugin = TRUE;
	diag_plugin.info = &diag_plugin_info;

	/* Everything except login is the plugin callback under test. */
	diag_prpl_info = openvk_prpl_info;
	diag_prpl_info.login = diag_login;
	diag_prpl_info.close = NULL;

	g_assert(purple_plugin_register(&diag_plugin));
	g_assert_nonnull(purple_find_prpl("prpl-openvk-diag"));
	protocol_ready = TRUE;
}

/* One test = one account = one isolated OpenVkConnection (unique name). */
static PurpleConnection *
connect_account(const gchar *username, gboolean debug_log)
{
	PurpleAccount *account;
	PurpleConnection *gc;

	ensure_protocol();

	account = purple_account_new(username, "prpl-openvk-diag");
	purple_account_set_alias(account, "Tester");
	purple_account_set_password(account, SECRET_PASSWORD);
	purple_account_set_password(account, SECRET_PASSWORD);
	purple_accounts_add(account);
	if (debug_log)
		purple_account_set_bool(account, "debug_log", TRUE);

	purple_connection_new(account, FALSE, SECRET_PASSWORD);

	gc = purple_account_get_connection(account);
	g_assert_nonnull(gc);
	g_assert_cmpint(purple_connection_get_state(gc), ==, PURPLE_CONNECTED);
	g_assert_nonnull(purple_connection_get_protocol_data(gc));
	return gc;
}

static void
close_account(PurpleConnection *gc)
{
	/*
	 * The real close path: it cancels the pending HTTP requests, stops
	 * the long poll, tears the connection down, and logs the shutdown
	 * state line.
	 */
	openvk_close(gc);
	g_assert_null(gc->proto_data);
}

static OpenVkConnection *
conn_of(PurpleConnection *gc)
{
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);

	g_assert_nonnull(conn);
	return conn;
}

static guint
request_count(const gchar *needle)
{
	guint total = mock_http_request_count(server);
	guint found = 0;
	guint i;

	for (i = 0; i < total; i++) {
		gchar *path = mock_http_get_request_path(server, i);

		if (path != NULL && strstr(path, needle) != NULL)
			found++;
		g_free(path);
	}
	return found;
}

/* ---------------------------------------------------------- DX-06 tests */

/*
 * debug_log=false (the default): verbose detail lines (the per-request
 * HTTP trace) must stay out of the debug log while important failures
 * remain visible.
 */
static void
dx06_off_keeps_detail_out_and_failures_in(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx06-off", FALSE);
	PurpleConversation *conv;
	RowWatch watch;

	script_reset();
	script_add("getHistory", "not-json{", 1, 0, MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	conv = open_im(gc, PEER_NAME);
	g_assert_nonnull(conv);
	g_assert(wait_for(loop, check_history_done, conv, 10000));

	/* The HTTP request line (verbose) must be absent with the flag off. */
	g_assert_cmpuint(debug_count(-1, "http: "), ==, 0);
	/* The failed history load (important) must be visible as a warning. */
	g_assert_cmpuint(debug_count(PURPLE_DEBUG_WARNING, NULL), >, 0);
	g_assert_cmpuint(debug_count(PURPLE_DEBUG_WARNING, "history"), >=, 1);
	/* Functional behaviour with the flag off: the notice is in the window. */
	g_assert_cmpuint(ui_count(conv, "Could not load the OpenVK history",
	                          PURPLE_MESSAGE_ERROR),
	                 ==, 1);

	watch.conv = conv;
	watch.needle = "unused";
	(void)watch;

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * debug_log=true: the same flow logs the verbose HTTP request trace in
 * addition to the important lines.
 */
static void
dx06_on_adds_detail(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConversation *conv;
	PurpleConnection *gc;

	script_reset();
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	gc = connect_account("dx06-on", TRUE);
	conv = open_im(gc, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, conv, 10000));

	/* Exactly one POST line for the one history request. */
	g_assert_cmpuint(debug_count(-1, "http: POST"), ==, 1);
	/* The flag changes logging only: the history still displayed. */
	g_assert_cmpuint(ui_count(conv, HISTORY_TEXT, 0), ==, 1);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * The switch is per-account: two accounts in one process, one with the
 * flag on.  The verbose line appears exactly once, from the right one.
 * Functional behaviour (request count, displayed rows) is unchanged.
 */
static void
dx06_per_account_toggle(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *plain = connect_account("dx06-plain", FALSE);
	PurpleConnection *verbose = connect_account("dx06-verbose", TRUE);
	PurpleConversation *c1, *c2;

	script_reset();
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);

	mock_http_clear_captures(server);
	debug_reset();
	c1 = open_im(plain, PEER_NAME);
	c2 = open_im(verbose, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, c1, 10000));
	g_assert(wait_for(loop, check_history_done, c2, 10000));

	/* Exactly one HTTP request line: from the verbose account only. */
	g_assert_cmpuint(debug_count(-1, "http: POST"), ==, 1);
	/* Both accounts did the same functional amount of work. */
	g_assert_cmpuint(request_count("getHistory"), ==, 2);
	g_assert_cmpuint(ui_count(c1, HISTORY_TEXT, 0), >=, 1);
	g_assert_cmpuint(ui_count(c1, HISTORY_TEXT, 0),
	                 ==, ui_count(c2, HISTORY_TEXT, 0));

	purple_conversation_destroy(c1);
	purple_conversation_destroy(c2);
	close_account(plain);
	close_account(verbose);
	g_main_loop_unref(loop);
}

/* ---------------------------------------------------------- DX-07 tests */

/*
 * Every "openvk" debug line must end with a newline (they merge into one
 * endless line in Pidgin's debug window otherwise).
 */
static void
dx07_lines_newline_terminated(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConversation *conv;
	PurpleConnection *gc;

	script_reset();
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("messages.send", "{\"response\":71003}", -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	gc = connect_account("dx07-nl", TRUE);
	conv = open_im(gc, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, conv, 10000));

	/* First send to the refused port: a transport error arms the retry;
	 * the rest of the flow goes back to the live mock. */
	set_api_base(conn_of(gc), dead_base);
	purple_conv_im_send(purple_conversation_get_im_data(conv), "nl probe");
	{
		DebugWatch dwatch;

		dwatch.level = -1;
		dwatch.needle = "attempt";
		dwatch.at_least = 1;
		g_assert(wait_for(loop, check_debug_count, &dwatch, 15000));
	}
	set_api_base(conn_of(gc), api_base);
	{
		DebugWatch dwatch;

		/* The retried send succeeds, which emits the final result line. */
		dwatch.level = -1;
		dwatch.needle = "succeeded";
		dwatch.at_least = 1;
		g_assert(wait_for(loop, check_debug_count, &dwatch, 15000));
	}
	/* The message is displayed exactly once. */
	g_assert_cmpuint(ui_count(conv, "nl probe", 0), ==, 1);

	/*
	 * Every captured line must end with a newline and every entry of
	 * the flow must have produced a line: login state, the request
	 * trace, the retry diagnostics, and the shutdown.
	 */
	g_assert_cmpuint(debug_lines->len, >=, 4);
	g_assert(debug_all_lines_newline_terminated());
	/* The retry diagnostics of DX-09 are part of the newline contract. */
	g_assert_cmpuint(debug_count(-1, "attempt"), >=, 1);

	purple_conversation_destroy(conv);
	debug_reset();
	close_account(gc);
	g_assert_cmpuint(debug_count(-1, "connection closed"), >=, 1);
	g_assert(debug_all_lines_newline_terminated());
	g_main_loop_unref(loop);
}

/*
 * No secrets in the debug log in either debug_log mode: password, token,
 * message text, and the Long Poll key never appear.  Both accounts run
 * the same IM send + long-poll flow, one with each setting.
 */
static void
dx07_no_secrets_in_debug_log(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx07-privacy-on", TRUE);
	PurpleConnection *quiet = connect_account("dx07-privacy-off", FALSE);
	static gchar lpserver_body[512];

	script_reset();
	script_add("messages.send", "{\"response\":71001}", -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);
	g_snprintf(lpserver_body, sizeof(lpserver_body),
	           "{\"response\":{\"server\":\"%s\",\"key\":\"%s\","
	           "\"ts\":118,\"pts\":1}}",
	           lp_base, LP_SECRET_KEY);
	script_add("getLongPollServer", lpserver_body, -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);
	script_add("/lp", "{}", 1, 0, MOCK_HTTP_ACTION_CLOSE);
	script_add("/lp", "{\"ts\":120,\"updates\":[]}", -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	{
		PurpleConversation *conv = open_im(gc, PEER_NAME);

		purple_conv_im_send(purple_conversation_get_im_data(conv),
		                   SECRET_TEXT);
		purple_conv_im_send(purple_conversation_get_im_data(conv),
		                   SECRET_TEXT);
		purple_conversation_destroy(conv);
	}
	{
		PurpleConversation *conv = open_im(quiet, PEER_NAME);

		purple_conv_im_send(purple_conversation_get_im_data(conv),
		                   SECRET_TEXT);
		purple_conversation_destroy(conv);
	}
	openvk_longpoll_start(conn_of(gc));
	openvk_longpoll_start(conn_of(quiet));
	/* Let the long polls fail (close) and recover at least once. */
	g_assert(!wait_for(loop, check_never, NULL, 3000));

	{
		const char *never[] = {
			SECRET_PASSWORD,
			SECRET_TOKEN,
			SECRET_TEXT,
			LP_SECRET_KEY,
			"Authorization",
			"Bearer ",
			"password=",
			"random_id",
			"token=",
			NULL,
		};

		g_assert(debug_text_absent(never));
	}

	close_account(quiet);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * The plugin init path logs its initialization exactly once (it used to
 * log the same line twice).
 */
static void
dx07_plugin_init_logged_once(void)
{
	debug_reset();
	g_assert(purple_init_openvk_plugin());
	g_assert_cmpuint(debug_count(-1, "plugin initialized"), ==, 1);
}

/* ---------------------------------------------------------- DX-08 tests */

/*
 * A transport failure of the history request shows ONE clear system row
 * in the conversation (not a silent empty history), keeps accepting live
 * long-poll messages while the load failed, and does not duplicate the
 * notice.  Classifying token: "network error".
 */
static void
dx08_history_transport_error_notice(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx08-transport", FALSE);
	PurpleConversation *conv;

	script_reset();

	/* Refused connections are the only real transport failures. */
	set_api_base(conn_of(gc), dead_base);

	debug_reset();
	notify_reset();
	conv = open_im(gc, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, conv, 10000));

	/* One system row for the failed load, class transport. */
	g_assert_cmpuint(ui_count(conv, "Could not load the OpenVK history",
	                          PURPLE_MESSAGE_ERROR),
	                 ==, 1);
	g_assert_cmpuint(ui_count(conv, "network error", 0), ==, 1);
	/* Not a single history row made up. */
	g_assert_cmpuint(ui_count(conv, HISTORY_TEXT, 0), ==, 0);
	/* The log carried one classified warning. */
	g_assert_cmpuint(debug_count(PURPLE_DEBUG_WARNING, "network error"),
	                 >=, 1);
	/* No popup duplicates the window notice. */
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 0);

	/*
	 * Live long-poll messages keep flowing while history is broken:
	 * delivered directly, not through the failed request.
	 */
	openvk_messages_receive_event(conn_of(gc), 70001, PEER_ID, PEER_ID,
	                              FALSE, (time_t)0, "live during error",
	                              NULL);
	{
		RowWatch watch;

		watch.conv = conv;
		watch.needle = "live during error";
		g_assert(wait_for(loop, check_conv_row, &watch, 10000));
	}

	/* The live message added no second notice. */
	g_assert_cmpuint(ui_count(conv, "Could not load the OpenVK history",
	                          PURPLE_MESSAGE_ERROR),
	                 ==, 1);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * An OpenVK API error for the history request: the notice carries the
 * numeric code and the server message, and closing + reopening the
 * conversation retries the load and succeeds exactly once.
 */
static void
dx08_history_api_error_then_retry(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx08-apierr", FALSE);
	PurpleConversation *first, *second;

	script_reset();
	script_add("getHistory",
	           "{\"error\":{\"error_code\":15,"
	           "\"error_msg\":\"Access denied\"}}",
	           1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);

	mock_http_clear_captures(server);
	first = open_im(gc, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, first, 10000));

	/* Exactly one classified notice with code AND server text. */
	g_assert_cmpuint(ui_count(first, "OpenVK error 15", 0), ==, 1);
	g_assert_cmpuint(ui_count(first, "Access denied", 0), ==, 1);
	g_assert_cmpuint(ui_count(first, "Could not load the OpenVK history",
	                          PURPLE_MESSAGE_ERROR),
	                 ==, 1);
	g_assert_cmpuint(ui_count(first, HISTORY_TEXT, 0), ==, 0);

	/* Reopen retries the load: the fresh window shows the history. */
	purple_conversation_destroy(first);
	second = open_im(gc, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, second, 10000));

	/* No second notice; the history appears once; exactly two loads ran. */
	g_assert_cmpuint(ui_count(second, "Could not load the OpenVK history",
	                          PURPLE_MESSAGE_ERROR),
	                 ==, 0);
	g_assert_cmpuint(ui_count(second, HISTORY_TEXT, 0), ==, 1);
	g_assert_cmpuint(request_count("getHistory"), ==, 2);

	purple_conversation_destroy(second);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Malformed JSON for the history request: an "invalid server response"
 * notice, exactly one.
 */
static void
dx08_history_invalid_response_notice(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx08-invalid", FALSE);
	PurpleConversation *conv;

	script_reset();
	script_add("getHistory", "not-json{}", 1, 0, MOCK_HTTP_ACTION_RESPOND);

	conv = open_im(gc, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, conv, 10000));

	g_assert_cmpuint(ui_count(conv, "invalid server response", 0), ==, 1);
	g_assert_cmpuint(ui_count(conv, "Could not load the OpenVK history",
	                          PURPLE_MESSAGE_ERROR),
	                 ==, 1);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Graceful cancel: the window closes while the history request is in
 * flight.  The late answer must not leave an error notice anywhere (the
 * conversation is gone) and nothing may crash or dangle.
 */
static void
dx08_history_open_window_close_is_no_error(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx08-cancel", FALSE);
	PurpleConversation *conv;

	script_reset();
	script_add("getHistory", HISTORY_BODY, 1, 800,
	           MOCK_HTTP_ACTION_DELAY_RESPOND);

	debug_reset();
	notify_reset();
	mock_http_clear_captures(server);
	conv = open_im(gc, PEER_NAME);

	/* Close the window while the answer is held back. */
	purple_conversation_destroy(conv);
	g_assert(!wait_for(loop, check_never, NULL, 1400));

	/* Cancel is silent: no notice, no warning log, no popup. */
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 0);
	g_assert_cmpuint(debug_count(PURPLE_DEBUG_WARNING, NULL), ==, 0);
	/* The held answer was dropped and no duplicate request left. */
	g_assert_cmpuint(request_count("getHistory"), ==, 1);

	close_account(gc);
	g_main_loop_unref(loop);
}

/* ---------------------------------------------------------- DX-09 tests */

/*
 * Send with a transport hiccup: the retry stays invisible to the user
 * (no popup), the message is displayed exactly once, and the verbose log
 * shows the attempt, the cause, and the delay of the retry.
 */
static void
dx09_send_retry_transport_then_success(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx09-send-retry", TRUE);
	PurpleConversation *conv;
	RowWatch watch;

	script_reset();
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("messages.send", "{\"response\":71001}", -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	notify_reset();
	conv = open_im(gc, PEER_NAME);
	g_assert(wait_for(loop, check_history_done, conv, 10000));

	/* The first send is refused by the dead port: a transport error
	 * arms the retry; the retry goes back to the live mock. */
	set_api_base(conn_of(gc), dead_base);
	purple_conv_im_send(purple_conversation_get_im_data(conv),
	                    "retry probe one");
	{
		DebugWatch dwatch;

		dwatch.level = -1;
		dwatch.needle = "attempt";
		dwatch.at_least = 1;
		g_assert(wait_for(loop, check_debug_count, &dwatch, 15000));
	}
	set_api_base(conn_of(gc), api_base);
	{
		DebugWatch dwatch;

		/* The retry fires after its 1 s backoff; wait for its success
		 * before counting the diagnostic lines. */
		dwatch.level = -1;
		dwatch.needle = "succeeded";
		dwatch.at_least = 1;
		g_assert(wait_for(loop, check_debug_count, &dwatch, 15000));
	}
	watch.conv = conv;
	watch.needle = "retry probe one";
	g_assert(wait_for(loop, check_conv_row, &watch, 15000));

	/* Retrying details are visible in the verbose log. */
	g_assert_cmpuint(debug_count(-1, "messages.send"), >=, 2);
	g_assert_cmpuint(debug_count(-1, "attempt"), >=, 1);
	g_assert_cmpuint(debug_count(-1, "network error"), >=, 1);
	/* Success after the retry is recorded. */
	g_assert_cmpuint(debug_count(-1, "succeeded"), >=, 1);
	/* No user popup for a temporary delay. */
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 0);
	/* The message is displayed exactly once. */
	g_assert_cmpuint(ui_count(conv, "retry probe one", 0), ==, 1);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * API error 29 follows the same retry path: details in the log, no user
 * popup while retrying, success in the end.  The retry line names the
 * code and the server message.
 */
static void
dx09_send_retry_code29_then_success(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx09-send-29", TRUE);
	PurpleConversation *conv;
	RowWatch watch;

	script_reset();
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("messages.send",
	           "{\"error\":{\"error_code\":29,\"error_msg\":"
	           "\"Rate limit reached\"}}",
	           1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("messages.send", "{\"response\":71002}", -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	notify_reset();
	conv = open_im(gc, PEER_NAME);
	purple_conv_im_send(purple_conversation_get_im_data(conv),
	                    "retry probe 29");
	{
		DebugWatch dwatch;

		/* The echo shows at once; wait for the retried send to land. */
		dwatch.level = -1;
		dwatch.needle = "succeeded";
		dwatch.at_least = 1;
		g_assert(wait_for(loop, check_debug_count, &dwatch, 15000));
	}
	watch.conv = conv;
	watch.needle = "retry probe 29";
	g_assert(wait_for(loop, check_conv_row, &watch, 15000));

	g_assert_cmpuint(debug_count(-1, "OpenVK error 29"), >=, 1);
	g_assert_cmpuint(debug_count(-1, "Rate limit reached"), >=, 1);
	g_assert_cmpuint(debug_count(-1, "attempt"), >=, 1);
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 0);
	g_assert_cmpuint(ui_count(conv, "retry probe 29", 0), ==, 1);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Retries run out (API error 29 every time): one clear popup naming the
 * code, a final warning in the log, attempts logged up to the last, and
 * no message text or random_id in the log.  The full backoff chain of
 * the send retry policy dominates the run time (~63s).
 */
static void
dx09_send_retries_exhausted(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx09-send-exhaust", FALSE);
	PurpleConversation *conv;

	script_reset();
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("messages.send",
	           "{\"error\":{\"error_code\":29,\"error_msg\":"
	           "\"Rate limit reached\"}}",
	           7, 0, MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	notify_reset();
	conv = open_im(gc, PEER_NAME);
	purple_conv_im_send(purple_conversation_get_im_data(conv),
	                    "give up probe");

	/*
	 * The final popup appears after the last (seventh) attempt; the
	 * backoff chain is 1+2+4+8+16+32 seconds.
	 */
	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 80000));

	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	g_assert_cmpuint(
	    notify_count_text(PURPLE_NOTIFY_MSG_ERROR, "OpenVK error 29"), ==,
	    1);
	/* A final warning line exists for the exhausted send. */
	g_assert_cmpuint(debug_count(PURPLE_DEBUG_WARNING, "OpenVK error 29"),
	                 >=, 1);
	/* No message text and no random id leaked into the log. */
	{
		const char *never[] = {
			"give up probe",
			"random_id",
			SECRET_TOKEN,
			NULL,
		};

		g_assert(debug_text_absent(never));
	}
	/* Exactly one popup for the whole episode. */
	g_assert_cmpuint(notify_lines->len, ==, 1);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Long Poll dies and recovers.  While down: ONE user warning for the
 * whole episode (not one per cycle) and verbose attempt/delay lines.
 * On recovery: ONE user notice and a log line.  The long-poll key is
 * never logged.
 */
static void
dx09_longpoll_unavailable_recover_once(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx09-lp", TRUE);
	static gchar lpserver_body[512];

	/*
	 * The long-poll server answer points back at the mock; three poll
	 * requests fail on the transport, the fourth recovers.
	 */
	script_reset();
	g_snprintf(lpserver_body, sizeof(lpserver_body),
	           "{\"response\":{\"server\":\"%s\",\"key\":\"%s\","
	           "\"ts\":118,\"pts\":1}}",
	           lp_base, LP_SECRET_KEY);
	script_add("getLongPollServer", lpserver_body, -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);
	script_add("/lp", "{}", 3, 0, MOCK_HTTP_ACTION_CLOSE);
	script_add("/lp", "{\"ts\":120,\"updates\":[]}", -1, 0,
	           MOCK_HTTP_ACTION_RESPOND);

	debug_reset();
	notify_reset();
	openvk_longpoll_start(conn_of(gc));
	g_assert(!wait_for(loop, check_never, NULL, 12500));

	/* Exactly one warning for the whole episode. */
	g_assert_cmpuint(
	    notify_count(PURPLE_NOTIFY_MSG_WARNING), ==, 1);
	/* Exactly one recovery notice. */
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_INFO), ==, 1);
	/* Verbose transition trace with attempt and delay. */
	g_assert_cmpuint(debug_count(-1, "long-poll"), >=, 4);
	g_assert_cmpuint(debug_count(-1, "attempt"), >=, 3);
	g_assert_cmpuint(debug_count(-1, "recovered"), >=, 1);
	/* The always-off user warning transition is in the log too. */
	g_assert_cmpuint(debug_count(PURPLE_DEBUG_WARNING, "long-poll"),
	                 >=, 1);
	/* The secret long-poll key stayed out of every line. */
	{
		const char *never[] = {LP_SECRET_KEY, SECRET_TOKEN, NULL};

		g_assert(debug_text_absent(never));
	}

	close_account(gc);
	g_main_loop_unref(loop);
}

/* ---------------------------------------------------------- DX-10 tests */

/* Shared driver: one failing refresh with one classified popup. */
static void
dx10_refresh_class(const gchar *username, const char *body,
                   MockHttpAction action, const char *needle1,
                   const char *needle2)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account(username, FALSE);
	OpenVkConnection *conn = conn_of(gc);
	gchar *text;
	NotifyLine *line;

	script_reset();
	if (action == MOCK_HTTP_ACTION_CLOSE) {
		/* Transport class: the refused port, not a closed connection
		 * (libpurple 2.14 delivers that as an empty body). */
		script_add("getConversationMembers", "{}", -1, 0,
		           MOCK_HTTP_ACTION_RESPOND);
		set_api_base(conn, dead_base);
	} else {
		script_add("getConversationMembers", body, 1, 0, action);
	}

	debug_reset();
	notify_reset();
	openvk_chat_refresh(conn, CHAT_ID);
	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 10000));

	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	g_assert_cmpuint(notify_lines->len, ==, 1);
	line = g_ptr_array_index(notify_lines, 0);
	text = notify_concat(line);
	g_assert(strstr(text, needle1) != NULL);
	if (needle2 != NULL)
		g_assert(strstr(text, needle2) != NULL);
	g_free(text);
	/* The popup names the chat. */
	line = g_ptr_array_index(notify_lines, 0);
	text = notify_concat(line);
	g_assert(strstr(text, "chat #55") != NULL);
	g_free(text);
	/* No duplicated reporting: exactly one classified warning line. */
	g_assert_cmpuint(debug_count(PURPLE_DEBUG_WARNING, needle1), ==, 1);

	close_account(gc);
	g_main_loop_unref(loop);
}

static void
dx10_refresh_api_error_with_server_text(void)
{
	/*
	 * A known code with a server message that the 917 (and some 15)
	 * access-denied variants do NOT hit: those keep the previous-stage
	 * read-only conversion instead of a failure report (see
	 * /dx10/join-api-error-and-readonly).
	 */
	dx10_refresh_class(
	    "dx10-refresh-api",
	    "{\"error\":{\"error_code\":5,"
	    "\"error_msg\":\"User authorization failed\"}}",
	    MOCK_HTTP_ACTION_RESPOND,
	    "OpenVK error 5", "User authorization failed");
}

static void
dx10_refresh_unknown_code(void)
{
	dx10_refresh_class(
	    "dx10-refresh-unknown",
	    "{\"error\":{\"error_code\":424242,\"error_msg\":\"\"}}",
	    MOCK_HTTP_ACTION_RESPOND,
	    "OpenVK error 424242", NULL);
}

static void
dx10_refresh_transport_error(void)
{
	dx10_refresh_class("dx10-refresh-transport", "{}",
	                   MOCK_HTTP_ACTION_CLOSE,
	                   "network error", NULL);
}

static void
dx10_refresh_invalid_response(void)
{
	dx10_refresh_class("dx10-refresh-invalid", "not-json{}",
	                   MOCK_HTTP_ACTION_RESPOND,
	                   "invalid server response", NULL);
}

/*
 * Join: the same classification, and the memory of the DX-audit fix: the
 * 917 access-denied behavior (read-only window) stays intact.
 */
static void
dx10_join_api_error_and_readonly(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx10-join", FALSE);
	OpenVkConnection *conn = conn_of(gc);
	PurpleConversation *conv;
	gchar *text;
	ChatWatch watch;

	/* Transport error class: the refused port. */
	script_reset();
	set_api_base(conn, dead_base);

	notify_reset();
	openvk_chat_join(conn, gc, CHAT_ID);
	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 10000));
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	text = notify_concat(g_ptr_array_index(notify_lines, 0));
	g_assert(strstr(text, "Could not join chat #55") != NULL);
	g_assert(strstr(text, "network error") != NULL);
	g_free(text);

	/*
	 * The 917 variant opens the read-only window instead of an error:
	 * previous-stage behavior must survive.
	 */
	script_reset();
	set_api_base(conn, api_base);
	script_add("getConversationMembers",
	           "{\"error\":{\"error_code\":917,"
	           "\"error_msg\":\"access denied\"}}",
	           1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);

	notify_reset();
	watch.gc = gc;
	watch.chat_id = CHAT_ID2;
	openvk_chat_join(conn, gc, CHAT_ID2);
	g_assert(wait_for(loop, check_chat_open, &watch, 10000));
	conv = purple_find_chat(gc, CHAT_ID2);
	g_assert_nonnull(conv);
	g_assert_cmpuint(ui_count(conv, "read-only", 0), >=, 1);
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 0);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Leave: class and chat id in the popup; the numeric code is kept even
 * though the server sent a message (the old text dropped one of them).
 */
static void
dx10_leave_api_error(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx10-leave", FALSE);
	GHashTable *components;
	PurpleChat *chat;
	GList *menu;
	PurpleMenuAction *action = NULL;
	GList *cursor;
	gchar *text;

	/*
	 * The plugin leaves server-side via the buddy-list menu action:
	 * that is the only user path that sends messages.removeChatUser.
	 */
	components = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                   g_free);
	g_hash_table_insert(components, g_strdup("chat_id"), g_strdup("55"));
	chat = purple_chat_new(purple_connection_get_account(gc),
	                       "leave probe", components);
	purple_blist_add_chat(chat, NULL, NULL);

	script_reset();
	script_add("messages.removeChatUser",
	           "{\"error\":{\"error_code\":917,"
	           "\"error_msg\":\"access denied\"}}",
	           1, 0, MOCK_HTTP_ACTION_RESPOND);

	notify_reset();
	menu = diag_prpl_info.blist_node_menu((PurpleBlistNode *)chat);
	for (cursor = menu; cursor != NULL; cursor = cursor->next) {
		action = cursor->data;
		break;
	}
	g_assert_nonnull(action);
	{
		void (*callback)(PurpleBlistNode *, gpointer) =
		    (void (*)(PurpleBlistNode *, gpointer))action->callback;

		callback((PurpleBlistNode *)chat, action->data);
	}
	/* The caller frees the returned action objects and the list itself. */
	g_list_free_full(menu, (GDestroyNotify)purple_menu_action_free);

	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 10000));
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	text = notify_concat(g_ptr_array_index(notify_lines, 0));
	g_assert(strstr(text, "leave chat #55") != NULL);
	g_assert(strstr(text, "OpenVK error 917") != NULL);
	g_assert(strstr(text, "access denied") != NULL);
	g_free(text);

	purple_blist_remove_chat(chat);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Invite: the popup names the chat (the chat id used to be discarded
 * entirely), the code, and the server message.
 */
static void
dx10_invite_api_error(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx10-invite", FALSE);
	gchar *text;

	script_reset();
	script_add("messages.addChatUser",
	           "{\"error\":{\"error_code\":15,"
	           "\"error_msg\":\"Access denied to chat\"}}",
	           1, 0, MOCK_HTTP_ACTION_RESPOND);

	notify_reset();
	diag_prpl_info.chat_invite(gc, CHAT_ID, NULL, PEER_NAME);
	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 10000));
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	text = notify_concat(g_ptr_array_index(notify_lines, 0));
	/* The chat id names the failed invitation (DX-10); the invitee is
	 * deliberately not in the integer-callback message. */
	g_assert(strstr(text, "invite the user into chat #55") != NULL);
	g_assert(strstr(text, "OpenVK error 15") != NULL);
	g_assert(strstr(text, "Access denied to chat") != NULL);
	g_free(text);

	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Title change: API, transport, and invalid classes all name the chat;
 * every class has exactly one popup.
 */
static void
dx10_title_change_classes(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("dx10-title", FALSE);
	PurpleConversation *conv;
	PurpleConvChat *chat_data;
	gchar *text;

	/* A window must exist for the read-only checks below. */
	script_reset();
	script_add("getConversationMembers",
	           "{\"response\":{\"count\":1,\"items\":"
	           "[{\"member_id\":42,\"is_admin\":false,"
	           "\"is_owner\":true}],\"chat_settings\":"
	           "{\"title\":\"Diag Chat\",\"state\":\"in\"},"
	           "\"profiles\":[]}}",
	           1, 0, MOCK_HTTP_ACTION_RESPOND);
	script_add("getHistory", HISTORY_BODY, -1, 0, MOCK_HTTP_ACTION_RESPOND);

	{
		ChatWatch watch;

		watch.gc = gc;
		watch.chat_id = CHAT_ID;
		openvk_chat_join(conn_of(gc), gc, CHAT_ID);
		g_assert(wait_for(loop, check_chat_open, &watch, 10000));
	}
	conv = purple_find_chat(gc, CHAT_ID);
	g_assert_nonnull(conv);
	chat_data = purple_conversation_get_chat_data(conv);
	g_assert_nonnull(chat_data);

	/* API error with code and server text. */
	script_reset();
	script_add("messages.editChat",
	           "{\"error\":{\"error_code\":15,"
	           "\"error_msg\":\"Access denied to chat\"}}",
	           1, 0, MOCK_HTTP_ACTION_RESPOND);
	notify_reset();
	diag_prpl_info.set_chat_topic(gc, CHAT_ID, "New title");
	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 10000));
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	text = notify_concat(g_ptr_array_index(notify_lines, 0));
	g_assert(strstr(text, "change the title of chat #55") != NULL);
	g_assert(strstr(text, "OpenVK error 15") != NULL);
	g_assert(strstr(text, "Access denied to chat") != NULL);
	g_free(text);

	/* Transport error names the chat too: the refused port. */
	script_reset();
	set_api_base(conn_of(gc), dead_base);
	notify_reset();
	diag_prpl_info.set_chat_topic(gc, CHAT_ID, "New title 2");
	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 10000));
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	text = notify_concat(g_ptr_array_index(notify_lines, 0));
	g_assert(strstr(text, "change the title of chat #55") != NULL);
	g_assert(strstr(text, "network error") != NULL);
	g_free(text);

	/* Invalid response classification. */
	script_reset();
	set_api_base(conn_of(gc), api_base);
	script_add("messages.editChat", "{{invalid", 1, 0,
	           MOCK_HTTP_ACTION_RESPOND);
	notify_reset();
	diag_prpl_info.set_chat_topic(gc, CHAT_ID, "New title 3");
	g_assert(wait_for(loop, check_notify_any,
	                  GINT_TO_POINTER(PURPLE_NOTIFY_MSG_ERROR), 10000));
	g_assert_cmpuint(notify_count(PURPLE_NOTIFY_MSG_ERROR), ==, 1);
	text = notify_concat(g_ptr_array_index(notify_lines, 0));
	g_assert(strstr(text, "change the title of chat #55") != NULL);
	g_assert(strstr(text, "invalid server response") != NULL);
	g_free(text);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/* ------------------------------------------------------------------- main */

int
main(int argc, char **argv)
{
	gint result;

	g_test_init(&argc, &argv, NULL);

	/*
	 * g_test_init() makes GLib warnings and criticals fatal; libpurple
	 * itself emits criticals in the headless harness (see
	 * tests/test-lifecycle.c).  Restore the default mask.
	 */
	g_log_set_always_fatal(G_LOG_FATAL_MASK);

	purple_util_set_user_dir("/dev/null");
	purple_eventloop_set_ui_ops(&test_eventloop);
	purple_core_init("openvk-diagnostics-test");
	purple_set_blist(purple_blist_new());
	purple_debug_set_enabled(TRUE);
	purple_debug_set_ui_ops(&diag_debug_ops);
	purple_notify_set_ui_ops(&diag_notify_ops);
	purple_conversations_set_ui_ops(&diag_chat_ui);

	debug_lines = g_ptr_array_new_with_free_func(debug_line_free);
	notify_lines = g_ptr_array_new_with_free_func(notify_line_free);

	server = mock_http_start();
	mock_http_set_responder(server, diag_responder, NULL);
	api_base = mock_http_url(server, "/api");
	lp_base = mock_http_url(server, "/lp");
	dead_base = make_dead_base();

	g_test_add_func("/dx06/off-keeps-detail-out-and-failures-in",
	                dx06_off_keeps_detail_out_and_failures_in);
	g_test_add_func("/dx06/on-adds-detail", dx06_on_adds_detail);
	g_test_add_func("/dx06/per-account-toggle", dx06_per_account_toggle);

	g_test_add_func("/dx07/lines-newline-terminated",
	                dx07_lines_newline_terminated);
	g_test_add_func("/dx07/no-secrets-in-debug-log",
	                dx07_no_secrets_in_debug_log);
	g_test_add_func("/dx07/plugin-init-logged-once",
	                dx07_plugin_init_logged_once);

	g_test_add_func("/dx08/history-transport-error-notice",
	                dx08_history_transport_error_notice);
	g_test_add_func("/dx08/history-api-error-then-retry",
	                dx08_history_api_error_then_retry);
	g_test_add_func("/dx08/history-invalid-response-notice",
	                dx08_history_invalid_response_notice);
	g_test_add_func("/dx08/history-open-window-close-is-no-error",
	                dx08_history_open_window_close_is_no_error);

	g_test_add_func("/dx09/send-retry-transport-then-success",
	                dx09_send_retry_transport_then_success);
	g_test_add_func("/dx09/send-retry-code29-then-success",
	                dx09_send_retry_code29_then_success);
	g_test_add_func("/dx09/send-retries-exhausted",
	                dx09_send_retries_exhausted);
	g_test_add_func("/dx09/longpoll-unavailable-recover-once",
	                dx09_longpoll_unavailable_recover_once);

	g_test_add_func("/dx10/refresh-api-error-with-server-text",
	                dx10_refresh_api_error_with_server_text);
	g_test_add_func("/dx10/refresh-unknown-code", dx10_refresh_unknown_code);
	g_test_add_func("/dx10/refresh-transport-error",
	                dx10_refresh_transport_error);
	g_test_add_func("/dx10/refresh-invalid-response",
	                dx10_refresh_invalid_response);
	g_test_add_func("/dx10/join-api-error-and-readonly",
	                dx10_join_api_error_and_readonly);
	g_test_add_func("/dx10/leave-api-error", dx10_leave_api_error);
	g_test_add_func("/dx10/invite-api-error", dx10_invite_api_error);
	g_test_add_func("/dx10/title-change-classes", dx10_title_change_classes);

	result = g_test_run();

	mock_http_stop(server);
	g_free(api_base);
	g_free(lp_base);
	g_free(dead_base);
	g_ptr_array_unref(debug_lines);
	g_ptr_array_unref(notify_lines);
	return result;
}
