/*
 * Lifecycle test: exercises the REAL libpurple conversation engine together
 * with the REAL OpenVK protocol callbacks.
 *
 * The vendored libpurple 2.14.14 sources are explicit about the close
 * sequence (libpurple/conversation.c, purple_conversation_destroy()):
 *
 *     else if (type == PURPLE_CONV_TYPE_CHAT) {
 *     #if 0 ... old recursion guard ... #endif
 *         if (!purple_conv_chat_has_left(chat))
 *             serv_chat_leave(gc, chat_id);      -> prpl chat_leave callback
 *         if (!purple_conv_chat_has_left(chat))
 *             serv_got_chat_left(gc, chat_id);  -> "chat-left" signal
 *     }
 *
 * So closing a chat window DOES drive the prpl's chat_leave (the #if 0 block
 * only covered an obsolete early-return scheme).  The test pins down both
 * halves of the OpenVK contract:
 *
 *  - a plain window close runs openvk_chat_leave() (proved by the debug
 *    line written by openvk_chat_window_closed), yet schedules no
 *    messages.removeChatUser request at all;
 *  - closing a window that was already marked left (after an explicit leave
 *    or a kick) skips the callback via the has_left guard and leaves no
 *    requests behind either.
 *
 * The test registers a protocol whose PurplePluginProtocolInfo is a shallow
 * copy of openvk_prpl_info: every pointer (chat_leave, normalize, ...)
 * IS the real plugin callback.  Only login/close are swapped for stubs,
 * because this test must not touch the network.
 */


#include <glib.h>
#include <string.h>

#include <libpurple/account.h>
#include <libpurple/blist.h>
#include <libpurple/connection.h>
#include <libpurple/conversation.h>
#include <libpurple/core.h>
#include <libpurple/debug.h>
#include <libpurple/eventloop.h>
#include <libpurple/plugin.h>
#include <libpurple/prpl.h>
#include <libpurple/server.h>
#include <libpurple/signals.h>
#include <libpurple/version.h>

#include "openvk.h"
#include "messages.h"
#include "prpl.h"

/* ---------------------------------------------------------------- eventloop */


static guint
lifecycle_input_add(gint fd, PurpleInputCondition condition,
                    PurpleInputFunction function, gpointer data)
{
	/* No real I/O happens in this test; keep the no-op of upstream's
	 * own libpurple test harness. */

	(void)fd;
	(void)condition;
	(void)function;
	(void)data;
	return 0;
}

static PurpleEventLoopUiOps lifecycle_eventloop = {
	g_timeout_add,
	g_source_remove,
	lifecycle_input_add,
	g_source_remove,
	NULL,               /* input_get_error */
	g_timeout_add_seconds,
	NULL, NULL, NULL,
};

/* ------------------------------------------------------------------- debug */


static gint debug_chat_closed[2];       /* counts for chat ids 123 and 124 */


static gboolean
lifecycle_chat_closed(gint chat_id, const char *text)
{
	gchar *needle = g_strdup_printf("chat window closed (chat #%d)", chat_id);
	gboolean found = strstr(text, needle) != NULL;
	g_free(needle);
	return found;
}

static void
lifecycle_debug_print(PurpleDebugLevel level, const char *category,
                      const char *arg_s)
{
	(void)level;

	if (category == NULL || arg_s == NULL)
		return;
	if (strncmp(category, "openvk", 6) != 0)
		return;
	if (lifecycle_chat_closed(123, arg_s))
		debug_chat_closed[0]++;
	else if (lifecycle_chat_closed(124, arg_s))
		debug_chat_closed[1]++;
}

static PurpleDebugUiOps lifecycle_debug = {
	lifecycle_debug_print,
	NULL,               /* is_enabled */
	NULL,               /* _purple_reserved1 */
	NULL,               /* _purple_reserved2 */
	NULL,               /* _purple_reserved3 */
	NULL,               /* _purple_reserved4 */
};

/* ------------------------------------------------------------------ signals */
static gint chat_joined_count;
static gint chat_left_count;

static void
lifecycle_chat_joined_cb(PurpleConversation *conv, gpointer data)
{
	(void)conv;
	(void)data;
	chat_joined_count++;
}

static void
lifecycle_chat_left_cb(PurpleConversation *conv, gpointer data)
{
	(void)conv;
	(void)data;
	chat_left_count++;
}

/* ---------------------------------------------------- fake protocol plugin */


static PurplePluginProtocolInfo lifecycle_prpl_info;
static OpenVkConnection *lifecycle_conn;

static void
lifecycle_login(PurpleAccount *account)
{
	PurpleConnection *gc = purple_account_get_connection(account);

	g_assert_nonnull(gc);

	/*
	 * The real constructor: it wires every table the plugin uses.  Only
	 * login-specific state (token, API base) stays empty, because this
	 * real openvk_login() does, so freeing the connection below
	 * unregisters them without a critical.
	 */

	lifecycle_conn = openvk_connection_new(gc);
	g_assert_nonnull(lifecycle_conn);
	lifecycle_conn->user_id = 42;

	purple_signal_connect(purple_conversations_get_handle(),
	                      "conversation-created", lifecycle_conn,
	                      PURPLE_CALLBACK(
	                          openvk_messages_conversation_created),
	                      lifecycle_conn);
	purple_signal_connect(purple_conversations_get_handle(),
	                      "deleting-conversation", lifecycle_conn,
	                      PURPLE_CALLBACK(
	                          openvk_messages_conversation_deleted),
	                      lifecycle_conn);

	purple_connection_set_state(gc, PURPLE_CONNECTED);
}

static PurplePluginInfo lifecycle_plugin_info = {
	.magic = PURPLE_PLUGIN_MAGIC,
	.major_version = PURPLE_MAJOR_VERSION,
	.minor_version = PURPLE_MINOR_VERSION,
	.type = PURPLE_PLUGIN_PROTOCOL,
	.ui_requirement = NULL,
	.flags = 0,
	.dependencies = NULL,
	.priority = PURPLE_PRIORITY_DEFAULT,
	.id = "prpl-lifecycle",
	.name = "Lifecycle test",
	.version = "0.1",
	.summary = "Lifecycle test protocol",
	.description = "Drives the real OpenVK prpl callbacks.",
	.author = "moloo4ni",
	.homepage = "https://github.com/moloo4ni/openvk-purple",
	.load = NULL,
	.unload = NULL,
	.destroy = NULL,
	.ui_info = NULL,
	.extra_info = &lifecycle_prpl_info,
	.prefs_info = NULL,
	.actions = NULL,
};

static PurplePlugin lifecycle_plugin;

/* ------------------------------------------------------------------ helpers */


static PurpleConnection *
lifecycle_connected(void)
{
	PurpleAccount *account;
	PurpleConnection *gc = NULL;

	memset(&lifecycle_plugin, 0, sizeof(lifecycle_plugin));
	lifecycle_plugin.native_plugin = TRUE;
	lifecycle_plugin.info = &lifecycle_plugin_info;

	/*
	 * Point the protocol info at the plugin's real callback table.  chat_leave,
	 * normalize, get_chat_name, chat_send and everything else stay the real
	 * functions; only login/close are test stubs.
	 */

	lifecycle_prpl_info = openvk_prpl_info;
	lifecycle_prpl_info.login = lifecycle_login;
	lifecycle_prpl_info.close = NULL;

	g_assert(purple_plugin_register(&lifecycle_plugin));
	g_assert_nonnull(purple_find_prpl("prpl-lifecycle"));

	account = purple_account_new("tester", "prpl-lifecycle");
	purple_account_set_alias(account, "Tester");
	purple_account_set_password(account, "test");
	purple_accounts_add(account);

	purple_connection_new(account, FALSE, "test");

	gc = purple_account_get_connection(account);
	g_assert_nonnull(gc);
	g_assert_cmpint(purple_connection_get_state(gc), ==, PURPLE_CONNECTED);
	g_assert(lifecycle_conn != NULL);
	g_assert(purple_connection_get_protocol_data(gc) == lifecycle_conn);

	return gc;
}

/* --------------------------------------------------------------- fixtures */


static PurpleConversation *
lifecycle_open_chat(PurpleConnection *gc, gint chat_id, const char *name)
{
	PurpleConversation *conv = serv_got_joined_chat(gc, chat_id, name);

	g_assert_nonnull(conv);
	g_assert(purple_find_chat(gc, chat_id) == conv);
	return conv;
}

/* ------------------------------------------------------------------- tests */


/*
 * Plain window close: the core MUST drive openvk_chat_leave() (proving the
 * libpurple chain destroy -> serv_chat_leave -> prpl chat_leave), and the
 * plugin's callback must not schedule any server request.
 */

static void
test_close_calls_chat_leave_without_api(void)
{
	PurpleConnection *gc = lifecycle_connected();
	OpenVkConnection *conn = lifecycle_conn;
	gint closed_before = debug_chat_closed[0];
	gint left_before = chat_left_count;
	gint joined_before = chat_joined_count;
	PurpleConversation *conv;

	conv = lifecycle_open_chat(gc, 123, "Lifecycle chat");
	g_assert_cmpint(chat_joined_count, ==, joined_before + 1);
	g_assert_cmpint(chat_left_count, ==, left_before);
	g_assert_cmpint(debug_chat_closed[0], ==, closed_before);

	purple_conversation_destroy(conv);

	/* The real openvk_chat_leave ran: its debug line appeared once. */

	g_assert_cmpint(debug_chat_closed[0], ==, closed_before + 1);
	/* The core then called serv_got_chat_left (chat-left signal). */

	g_assert_cmpint(chat_left_count, ==, left_before + 1);
	/* No server mutation was scheduled anywhere. */

	g_assert(conn->requests == NULL);
	g_assert(conn->chat_leave_requests == NULL);
	g_assert(conn->chat_refresh_requests == NULL);
	g_assert(conn->chat_topic_requests == NULL);
	/* The window is gone; a fresh open must build a new conversation. */

	g_assert(purple_find_chat(gc, 123) == NULL);
}

/*
 * Close and reopen cycle: each pass runs the same core chain and stays
 * free of API traffic.
 */

static void
test_close_and_reopen_cycle(void)
{
	OpenVkConnection *conn = lifecycle_conn;
	PurpleConnection *gc = conn->gc;
	gint closed_before = debug_chat_closed[0];
	gint joined_before = chat_joined_count;
	gint left_before = chat_left_count;
	PurpleConversation *conv;

	g_assert_nonnull(gc);

	conv = lifecycle_open_chat(gc, 123, "Lifecycle chat");
	g_assert_cmpint(chat_joined_count, ==, joined_before + 1);
	/* Joining itself must not drive chat_leave. */

	purple_conversation_destroy(conv);
	g_assert_cmpint(debug_chat_closed[0], ==, closed_before + 1);
	g_assert_cmpint(chat_left_count, ==, left_before + 1);

	conv = lifecycle_open_chat(gc, 123, "Lifecycle chat");
	g_assert_cmpint(chat_joined_count, ==, joined_before + 2);
	g_assert_cmpint(debug_chat_closed[0], ==, closed_before + 1);
	purple_conversation_destroy(conv);
	g_assert_cmpint(debug_chat_closed[0], ==, closed_before + 2);
	g_assert_cmpint(chat_left_count, ==, left_before + 2);

	g_assert(conn->requests == NULL);
	g_assert(conn->chat_leave_requests == NULL);
}

/*
 * Closing a window that libpurple already knows is left (after an explicit
 * leave or a kick): the has_left guard in purple_conversation_destroy()
 * skips serv_chat_leave, so chat_leave must NOT run, and no chat-left
 * signal or request may appear.
 */

static void
test_close_after_left_skips_chat_leave(void)
{
	OpenVkConnection *conn = lifecycle_conn;
	PurpleConnection *gc = conn->gc;
	gint joined_before = chat_joined_count;
	gint left_before = chat_left_count;
	PurpleConversation *conv;

	g_assert_nonnull(gc);

	conv = lifecycle_open_chat(gc, 124, "Lifecycle left chat");
	g_assert_cmpint(chat_joined_count, ==, joined_before + 1);

	/* The window was marked left: an explicit leave or a kick happened. */

	purple_conv_chat_left(PURPLE_CONV_CHAT(conv));

	purple_conversation_destroy(conv);

	/* chat_leave was skipped by the core's has_left guard. */

	g_assert_cmpint(debug_chat_closed[1], ==, 0);
	/* serv_got_chat_left was skipped as well. */

	g_assert_cmpint(chat_left_count, ==, left_before);
	/* Nothing is left behind either way. */

	g_assert(conn->requests == NULL);
	g_assert(conn->chat_leave_requests == NULL);
	g_assert(purple_find_chat(gc, 124) == NULL);
}

static void
foreign_login(PurpleAccount *account)
{
	PurpleConnection *gc = purple_account_get_connection(account);

	/* A foreign protocol's private data need not fit OpenVkConnection. */
	gc->proto_data = g_malloc0(1);
	purple_connection_set_state(gc, PURPLE_CONNECTED);
}

static void
test_foreign_conversation_and_shutdown(void)
{
	static PurplePlugin foreign_plugin;
	static PurplePluginInfo foreign_info;
	static PurplePluginProtocolInfo foreign_prpl;
	PurpleAccount *account;
	PurpleConnection *gc;
	PurpleConversation *conv;

	if (lifecycle_conn == NULL)
		lifecycle_connected();
	foreign_info = lifecycle_plugin_info;
	foreign_info.id = "prpl-foreign";
	foreign_prpl = lifecycle_prpl_info;
	foreign_prpl.login = foreign_login;
	foreign_info.extra_info = &foreign_prpl;
	foreign_plugin.native_plugin = TRUE;
	foreign_plugin.info = &foreign_info;
	g_assert(purple_plugin_register(&foreign_plugin));
	account = purple_account_new("foreign", "prpl-foreign");
	purple_accounts_add(account);
	purple_connection_new(account, FALSE, "test");
	gc = purple_account_get_connection(account);
	g_assert_nonnull(gc);

	conv = purple_conversation_new(PURPLE_CONV_TYPE_IM, account, "u7");
	g_assert_nonnull(conv);
	g_assert_null(purple_conversation_get_data(conv, "openvk-history-loaded"));
	g_assert_null(purple_conversation_get_data(conv, "openvk-history-loading"));
	g_assert_null(lifecycle_conn->history_requests);
	g_assert_null(lifecycle_conn->requests);
	purple_conversation_destroy(conv);

	/* No global handler may retain the freed OpenVK connection. */
	openvk_connection_free(lifecycle_conn);
	lifecycle_conn = NULL;
	conv = purple_conversation_new(PURPLE_CONV_TYPE_IM, account, "u8");
	g_assert_nonnull(conv);
	purple_conversation_destroy(conv);
	g_free(gc->proto_data);
	gc->proto_data = NULL;
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	debug_chat_closed[0] = 0;
	debug_chat_closed[1] = 0;
	chat_joined_count = 0;
	chat_left_count = 0;

	/*
	 * g_test_init() makes GLib warnings and criticals fatal.  The locally
	 * built libpurple 2.14.14 core itself emits one GLib-CRITICAL
	 * (g_hash_table_insert on a NULL table) whenever a core signal such as
	 * "account-created" is emitted — reproduced by a bare probe with no
	 * OpenVK code involved.  Reset the mask to the GLib default so the
	 * libpurple chatter does not fail the run; every assertion below is
	 * unaffected and stays strict.
	 */
	g_log_set_always_fatal(G_LOG_FATAL_MASK);

	purple_util_set_user_dir("/dev/null");
	purple_eventloop_set_ui_ops(&lifecycle_eventloop);
	purple_core_init("openvk-lifecycle-test");
	/* A buddy list object, like a real UI set up after connecting the
	 * core: conversation management looks up chats in it. */
	purple_set_blist(purple_blist_new());
	purple_debug_set_enabled(TRUE);
	purple_debug_set_ui_ops(&lifecycle_debug);

	purple_signal_connect(purple_conversations_get_handle(), "chat-joined",
	                      GINT_TO_POINTER(1), PURPLE_CALLBACK(
	                          lifecycle_chat_joined_cb), NULL);
	purple_signal_connect(purple_conversations_get_handle(), "chat-left",
	                      GINT_TO_POINTER(1), PURPLE_CALLBACK(
	                          lifecycle_chat_left_cb), NULL);

	g_test_add_func("/lifecycle/close-without-api",
	                test_close_calls_chat_leave_without_api);
	g_test_add_func("/lifecycle/close-reopen-cycle",
	                test_close_and_reopen_cycle);
	g_test_add_func("/lifecycle/close-after-left",
	                test_close_after_left_skips_chat_leave);
	g_test_add_func("/lifecycle/foreign-conversation-and-shutdown",
	                test_foreign_conversation_and_shutdown);

	{
		gint result = g_test_run();

		/*
		 * Free the connection table by hand.  purple_core_quit() is not
		 * called: the protocol plugin struct is a static object, and the
		 * conversation engine has already been emptied above.
		 */

		openvk_connection_free(lifecycle_conn);

		return result;
	}
}
