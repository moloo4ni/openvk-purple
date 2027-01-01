/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * Request data lifecycle audit (Bugfix 2.1).
 *
 * The plugin starts per-operation HTTP requests whose user_data carries
 * callback state (a chat id, an OpenVkChatTopicRequest, an
 * OpenVkChatRefreshRequest or an OpenVkHistoryRequest).  This suite runs
 * the real plugin logic against the local mock server and pins down the
 * lifecycle properties the Bugfix 2 audit established:
 *
 *  - a duplicate join while the first join is still in flight converges
 *    into ONE conversation object with the LATEST server answer applied
 *    (title, member list) and exactly one history load; a join attempt
 *    with the window already open must not issue a new members request;
 *  - closing the chat window before the history answer arrives leaves no
 *    state behind: the late answer is dropped, a subsequent rejoin
 *    reloads the history into the new conversation exactly once;
 *  - logging out while a join (or a chat history load) is in flight
 *    cancels the request; the held server answer lands nowhere, no
 *    callback runs on freed state, and conversation data pointers set by
 *    the plugin are cleared (they must not dangle at the freed requests);
 *  - logging out while a title change and a member refresh are in flight
 *    frees both tracked requests exactly once (chat_topic_requests and
 *    chat_refresh_requests are alive right before the teardown) and the
 *    cancelled title change never reaches the conversation later.
 *
 * The wrapper-level cancel contract itself (cancel kills the libpurple
 * fetch, the callback can never run afterwards, exactly one free) is
 * covered by tests/test-http.c against the same mock server; this suite
 * proves the plugin-owned callback data on top of that contract.
 *
 * Every test drives its own PurpleAccount, so each scenario owns an
 * isolated OpenVkConnection and the account shutdowns cannot influence
 * each other.  Account names must stay unique: purple_account_new
 * returns an already registered account for a repeated name.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111-1301  USA
 */

#include <glib.h>
#include <string.h>
#include <glib/gstdio.h>

#include <libpurple/account.h>
#include <libpurple/buddyicon.h>
#include <libpurple/imgstore.h>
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
#include "http.h"
#include "conversations.h"
#include "messages.h"
#include "longpoll.h"
#include "peers.h"
#include "prpl.h"

#include "mock-http.h"

/* ------------------------------------------------------------------ shared */

#define SELF_ID 42
#define SELF_NAME "u42"
#define OTHER_ID 7
#define OTHER_NAME "u7"
#define HISTORY_NEEDLE "req history line"
#define CHAT_TITLE "Req Chat"

static MockHttpServer *server;
static gchar *api_base;

/* Members answer with the account (42) and user 7 as members. */
#define MEMBERS_BODY \
    "{\"response\":{\"count\":2,\"items\":[" \
    "{\"member_id\":42,\"is_admin\":false,\"is_owner\":true}," \
    "{\"member_id\":7,\"is_admin\":true,\"is_owner\":false}]," \
    "\"chat_settings\":{\"title\":\"" CHAT_TITLE "\",\"state\":\"in\"," \
    "\"members_count\":2},\"profiles\":[]}}"

/*
 * The second members answer of the duplicate-join scenario: a title
 * change and user 7 gone.  The duplicate join callback must apply THIS
 * latest answer instead of returning early on the open conversation.
 */
#define MEMBERS_BODY_ROUND2 \
    "{\"response\":{\"count\":1,\"items\":[" \
    "{\"member_id\":42,\"is_admin\":false,\"is_owner\":true}]," \
    "\"chat_settings\":{\"title\":\"Req Chat R2\",\"state\":\"in\"," \
    "\"members_count\":1},\"profiles\":[]}}"

/*
 * History with one incoming row.  The peer_id is omitted on purpose:
 * openvk_message_item_parse() falls back to the requesting peer, so the
 * same body answers any chat.
 */
#define HISTORY_BODY \
    "{\"response\":{\"count\":1,\"items\":[" \
    "{\"id\":30100,\"from_id\":7,\"out\":0,\"date\":1700000000," \
    "\"text\":\"" HISTORY_NEEDLE "\"}]}}"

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

/* Run the loop until check() passes (polled every 25 ms) or timeout_ms. */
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
	return waiter.tick_id == 0; /* FALSE when the guard fired first */
}

static gboolean
check_never(gpointer data)
{
	(void)data;
	return FALSE;
}

static gboolean
check_requests_active(gpointer data)
{
	return ((OpenVkConnection *)data)->requests != NULL;
}

typedef struct {
	PurpleConnection *gc;
	gint chat_id;
} ChatWatch;

/* The chat conversation exists and its initial history request is in flight. */
static gboolean
check_history_in_flight(gpointer data)
{
	ChatWatch *watch = data;
	PurpleConversation *conv = purple_find_chat(watch->gc, watch->chat_id);
	OpenVkConnection *conn;

	if (conv == NULL)
		return FALSE;
	conn = purple_connection_get_protocol_data(watch->gc);
	if (conn == NULL || conn->history_requests == NULL)
		return FALSE;
	return purple_conversation_get_data(conv, "openvk-history-loading") !=
	       NULL;
}

static gboolean
check_topic_refresh_tracked(gpointer data)
{
	OpenVkConnection *conn = data;

	return conn->chat_topic_requests != NULL &&
	       conn->chat_refresh_requests != NULL;
}

/* -------------------------------------------------------- capture helpers */

static guint
count_requests(const gchar *needle)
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

static guint
chat_user_count(PurpleConvChat *chat, const gchar *name)
{
	GList *users = purple_conv_chat_get_users(chat);
	guint found = 0;
	GList *cursor;

	for (cursor = users; cursor != NULL; cursor = cursor->next) {
		PurpleConvChatBuddy *buddy = cursor->data;

		if (buddy != NULL && buddy->name != NULL &&
		    strcmp(buddy->name, name) == 0)
			found++;
	}
	return found;
}

static guint
conv_history_row_count(PurpleConversation *conv, const gchar *needle)
{
	GList *messages = purple_conversation_get_message_history(conv);
	guint found = 0;
	GList *cursor;

	for (cursor = messages; cursor != NULL; cursor = cursor->next) {
		PurpleConvMessage *message = cursor->data;

		if (message != NULL && message->what != NULL &&
		    strstr(message->what, needle) != NULL)
			found++;
	}
	return found;
}

/* ------------------------------------------------ scripted mock responder */

/*
 * One scripted answer: the first entry whose needle is contained in the
 * request path (and whose optional parameter matches) serves the next
 * request and consumes one hit.  Entries are scanned from the top, so a
 * per-request sequence is built by listing one hit per answer.
 */
typedef struct {
	const gchar *needle;   /* substring of the request path */
	const gchar *param;    /* optional form parameter name to match */
	const gchar *value;    /* required decoded parameter value */
	const gchar *body;     /* response body, owned elsewhere */
	guint delay_ms;        /* MOCK delay before the answer */
	gint hits;             /* >0 limited, <0 unlimited, 0 exhausted */
	gsize body_len;        /* binary images; zero means strlen(body) */
	guint status;         /* zero means 200 */
} ReqAnswer;

static ReqAnswer req_script[16];
static guint req_script_len;

static void
script_reset(void)
{
	memset(req_script, 0, sizeof(req_script));
	req_script_len = 0;
}

static void
script_add(const gchar *needle, const gchar *param, const gchar *value,
           const gchar *body, guint delay_ms, gint hits)
{
	ReqAnswer *answer;

	g_assert_cmpuint(req_script_len + 1, <=, G_N_ELEMENTS(req_script));

	answer = &req_script[req_script_len++];
	answer->needle = needle;
	answer->param = param;
	answer->value = value;
	answer->body = body;
	answer->delay_ms = delay_ms;
	answer->hits = hits;
}

static void
req_responder(const MockHttpRequest *request, MockHttpResponse *response,
              gpointer user_data)
{
	const gchar *path = request->path;
	guint i;

	(void)user_data;

	response->action = MOCK_HTTP_ACTION_RESPOND;
	response->status = 200;
	response->body = "{}";
	response->body_len = 2;

	for (i = 0; i < req_script_len; i++) {
		ReqAnswer *answer = &req_script[i];
		const gchar *param;

		if (answer->hits == 0)
			continue;
		if (strstr(path, answer->needle) == NULL)
			continue;
		if (answer->param != NULL) {
			param = g_hash_table_lookup(request->params,
			                            answer->param);
			if (param == NULL || strcmp(param, answer->value) != 0)
				continue;
		}
		if (answer->hits > 0)
			answer->hits--;

		if (answer->delay_ms != 0) {
			response->action = MOCK_HTTP_ACTION_DELAY_RESPOND;
			response->delay_ms = answer->delay_ms;
		}
		response->body = answer->body;
		response->body_len = answer->body_len != 0 ? answer->body_len
		                                          : strlen(answer->body);
		response->status = answer->status != 0 ? answer->status : 200;
		return;
	}

	/* Unscripted requests still succeed with an empty JSON object. */
}

/* --------------------------------------------------------- protocol setup */

static PurplePluginProtocolInfo req_prpl_info;
static gboolean protocol_ready;

static void
req_login(PurpleAccount *account)
{
	PurpleConnection *gc = purple_account_get_connection(account);
	OpenVkConnection *conn;

	g_assert_nonnull(gc);

	/*
	 * The real connection constructor: it wires every table the plugin
	 * uses, exactly like openvk_login() minus the auth network chain.
	 */
	conn = openvk_connection_new(gc);
	g_assert_nonnull(conn);

	conn->user_id = SELF_ID;
	g_free(conn->token);
	conn->token = g_strdup("test-token");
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

static PurplePluginInfo req_plugin_info = {
	.magic = PURPLE_PLUGIN_MAGIC,
	.major_version = PURPLE_MAJOR_VERSION,
	.minor_version = PURPLE_MINOR_VERSION,
	.type = PURPLE_PLUGIN_PROTOCOL,
	.ui_requirement = NULL,
	.flags = 0,
	.dependencies = NULL,
	.priority = PURPLE_PRIORITY_DEFAULT,
	.id = "prpl-request-lifecycle",
	.name = "Request lifecycle test",
	.version = "0.1",
	.summary = "Request lifecycle test protocol",
	.description = "Drives the real OpenVK plugin callbacks.",
	.author = "moloo4ni",
	.homepage = "https://github.com/moloo4ni/openvk-purple",
	.load = NULL,
	.unload = NULL,
	.destroy = NULL,
	.ui_info = NULL,
	.extra_info = &req_prpl_info,
	.prefs_info = NULL,
	.actions = NULL,
};

static PurplePlugin req_plugin;

static void
ensure_protocol(void)
{
	if (protocol_ready)
		return;

	memset(&req_plugin, 0, sizeof(req_plugin));
	req_plugin.native_plugin = TRUE;
	req_plugin.info = &req_plugin_info;

	/* Everything except login/close is the plugin callback under test. */
	req_prpl_info = openvk_prpl_info;
	req_prpl_info.login = req_login;
	req_prpl_info.close = NULL;

	g_assert(purple_plugin_register(&req_plugin));
	g_assert_nonnull(purple_find_prpl("prpl-request-lifecycle"));
	protocol_ready = TRUE;
}

/*
 * One test = one account = one isolated OpenVkConnection.  The account
 * name must be unique per test (purple_account_new returns existing
 * accounts), and closing the account uses the plugin's real
 * openvk_close() path: conn->closing, the request closures, the signal
 * disconnects and the full teardown all run exactly as in Pidgin.
 */
static PurpleConnection *
connect_account(const gchar *username)
{
	PurpleAccount *account;
	PurpleConnection *gc;

	ensure_protocol();

	account = purple_account_new(username, "prpl-request-lifecycle");
	purple_account_set_alias(account, "Tester");
	purple_account_set_password(account, "test-password");
	purple_accounts_add(account);

	purple_connection_new(account, FALSE, "test-password");

	gc = purple_account_get_connection(account);
	g_assert_nonnull(gc);
	g_assert_cmpint(purple_connection_get_state(gc), ==, PURPLE_CONNECTED);
	g_assert_nonnull(purple_connection_get_protocol_data(gc));
	return gc;
}

static void
close_account(PurpleConnection *gc)
{
	openvk_close(gc);
	g_assert_null(gc->proto_data);
}

/* A connection with no request in flight or scheduled. */
static gboolean
check_conn_idle(gpointer data)
{
	OpenVkConnection *conn = data;

	return conn->requests == NULL && conn->pending_sends == NULL &&
	       conn->chat_topic_requests == NULL &&
	       conn->chat_refresh_requests == NULL;
}

static PurpleChat *
chat_titles_saved_chat(PurpleAccount *account, const gchar *id, const gchar *title)
{
	GHashTable *components = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                              g_free, g_free);
	PurpleGroup *group = purple_find_group("Chat title tests");
	PurpleChat *chat;

	if (group == NULL) {
		group = purple_group_new("Chat title tests");
		purple_blist_add_group(group, NULL);
	}
	g_hash_table_insert(components, g_strdup("chat_id"), g_strdup(id));
	chat = purple_chat_new(account, title, components);
	purple_blist_add_chat(chat, group, NULL);
	return chat;
}

static guint
chat_titles_node_count(PurpleAccount *account)
{
	PurpleBlistNode *node;
	guint count = 0;

	for (node = purple_blist_get_root(); node != NULL;
	     node = purple_blist_node_next(node, TRUE)) {
		if (PURPLE_BLIST_NODE_IS_CHAT(node) &&
		    purple_chat_get_account((PurpleChat *)node) == account)
			count++;
	}
	return count;
}

static void
chat_titles_close(PurpleConnection *gc)
{
	PurpleAccount *account = purple_connection_get_account(gc);
	PurpleBlistNode *node = purple_blist_get_root();

	while (node != NULL) {
		PurpleBlistNode *next = purple_blist_node_next(node, TRUE);

		if (PURPLE_BLIST_NODE_IS_CHAT(node) &&
		    purple_chat_get_account((PurpleChat *)node) == account) {
			purple_buddy_icons_node_set_custom_icon(node, NULL, 0);
			purple_blist_remove_chat((PurpleChat *)node);
		}
		node = next;
	}
	close_account(gc);
	purple_connection_destroy(gc);
}

/* ------------------------------------------------------------------ tests */

/*
 * Duplicate join while the first join is still in flight:
 *   - both members requests are really answered;
 *   - both answers converge into ONE conversation object;
 *   - the SECOND (latest) answer defines the title and the member set;
 *   - exactly one history load runs;
 *   - a further join with the window already open issues no request.
 */
static void
req_duplicate_join_converges(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("req-doublejoin");
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	PurpleAccount *account = purple_connection_get_account(gc);
	PurpleConversation *conv;
	PurpleConvChat *chat;
	guint members_base = count_requests("getConversationMembers");
	guint history_base = count_requests("getHistory");

	script_reset();
	/*
	 * Both joins stay in flight until the second one starts; the second
	 * answer is deliberately later, so the final state is deterministic:
	 * the latest answer must win no matter how the two replies are
	 * interleaved.
	 */
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 400, 1);
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY_ROUND2,
	           900, 1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);

	openvk_chat_join(conn, gc, 41);
	/* No conversation object exists yet: the first request is in flight. */
	g_assert_null(purple_find_chat(gc, 41));
	openvk_chat_join(conn, gc, 41);

	g_assert(wait_for(loop, check_conn_idle, conn, 15000));

	conv = purple_find_chat(gc, 41);
	g_assert_nonnull(conv);
	/* Precisely one conversation object for the chat id. */
	g_assert(purple_find_conversation_with_account(PURPLE_CONV_TYPE_CHAT,
	                                               "#chat41",
	                                               account) == conv);

	/* The latest members answer defines title, and the member set. */
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Req Chat R2");
	chat = purple_conversation_get_chat_data(conv);
	g_assert_nonnull(chat);
	g_assert_cmpuint(chat_user_count(chat, SELF_NAME), ==, 1);
	g_assert_cmpuint(chat_user_count(chat, OTHER_NAME), ==, 0);
	g_assert_nonnull(purple_conversation_get_data(conv,
	                                              "openvk-history-loaded"));
	g_assert_cmpstr(openvk_chat_title(conn, 41), ==, "Req Chat R2");
	g_assert_cmpstr(purple_conv_chat_get_topic(chat), ==, "ID: 41");
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Req Chat R2");

	/* Both join requests crossed the wire, history loaded exactly once. */
	g_assert_cmpuint(count_requests("getConversationMembers"), ==,
	                 members_base + 2);
	g_assert_cmpuint(count_requests("getHistory"), ==, history_base + 1);

	/*
	 * A third join with the window open must take the launcher's
	 * early-return path: no new members request leaves the plugin.
	 */
	openvk_chat_join(conn, gc, 41);
	wait_for(loop, check_never, NULL, 300);
	g_assert_cmpuint(count_requests("getConversationMembers"), ==,
	                 members_base + 2);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * The chat window closes before the history answer arrives:
 *   - the late answer finds no conversation and writes nothing;
 *   - after the rejoin the history reloads into the new conversation
 *     exactly once, with the original title and members.
 */
static void
req_reopen_after_close_before_history(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("req-reopen");
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	PurpleAccount *account = purple_connection_get_account(gc);
	ChatWatch watch;
	PurpleConversation *first;
	PurpleConversation *conv;
	PurpleConvChat *chat;
	guint history_base = count_requests("getHistory");

	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 0, 2);
	/* The first history answer is deliberately late. */
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 700, 1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, 1);

	watch.gc = gc;
	watch.chat_id = 42;
	openvk_chat_join(conn, gc, 42);
	g_assert(wait_for(loop, check_history_in_flight, &watch, 15000));

	first = purple_find_chat(gc, 42);
	g_assert_nonnull(first);

	/* Close the window while the history request is still in flight. */
	purple_conversation_destroy(first);
	g_assert_null(purple_find_chat(gc, 42));

	/* The late answer arrives and must be dropped untouched. */
	g_assert(wait_for(loop, check_conn_idle, conn, 15000));
	g_assert_cmpuint(count_requests("getHistory"), ==, history_base + 1);

	/* Rejoin: a fresh conversation with a fresh history load. */
	openvk_chat_join(conn, gc, 42);
	g_assert(wait_for(loop, check_conn_idle, conn, 15000));

	conv = purple_find_chat(gc, 42);
	g_assert_nonnull(conv);
	g_assert(purple_find_conversation_with_account(PURPLE_CONV_TYPE_CHAT,
	                                               "#chat42",
	                                               account) == conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, CHAT_TITLE);
	chat = purple_conversation_get_chat_data(conv);
	g_assert_nonnull(chat);
	g_assert_cmpuint(chat_user_count(chat, SELF_NAME), ==, 1);
	g_assert_cmpuint(chat_user_count(chat, OTHER_NAME), ==, 1);
	g_assert_cmpuint(conv_history_row_count(conv, HISTORY_NEEDLE), ==, 1);
	g_assert_cmpuint(count_requests("getHistory"), ==, history_base + 2);

	purple_conversation_destroy(conv);
	close_account(gc);
	g_main_loop_unref(loop);
}

/*
 * Logout while the members (join) request is still in flight:
 *   - the request is cancelled, the held answer must land nowhere;
 *   - no conversation existed yet and none may appear afterwards.
 */
static void
req_logout_mid_join(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("req-logout-join");
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	guint members_base = count_requests("getConversationMembers");

	script_reset();
	/* The mock holds the answer until long after the logout below. */
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 900, -1);

	openvk_chat_join(conn, gc, 43);

	/* The join request is provably in flight at this point. */
	g_assert(wait_for(loop, check_requests_active, conn, 15000));
	g_assert_null(purple_find_chat(gc, 43));
	g_assert_cmpuint(count_requests("getConversationMembers"), ==,
	                 members_base + 1);

	close_account(gc);

	/* Let the held answer (and any leftover event) actually arrive. */
	g_assert(!wait_for(loop, check_never, NULL, 1400));

	/*
	 * Nothing crashed on the freed callback state and no retry left the
	 * plugin after the logout.
	 */
	g_assert_cmpuint(count_requests("getConversationMembers"), ==,
	                 members_base + 1);
	g_assert_null(purple_find_chat(gc, 43));
	purple_connection_destroy(gc);
	g_main_loop_unref(loop);
}

/*
 * Logout while the chat history request is still in flight:
 *   - the conversation data pointer the plugin stored
 *     ("openvk-history-loading") is cleared by the teardown, so the
 *     surviving window never carries a pointer to freed request state;
 *   - the held history answer lands nowhere.
 */
static void
req_logout_mid_history(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("req-logout-history");
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	ChatWatch watch;
	PurpleConversation *conv;
	guint history_base = count_requests("getHistory");

	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 0, 1);
	/* The history answer would arrive long after the logout below. */
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 900, 1);

	watch.gc = gc;
	watch.chat_id = 44;
	openvk_chat_join(conn, gc, 44);
	g_assert(wait_for(loop, check_history_in_flight, &watch, 15000));

	conv = purple_find_chat(gc, 44);
	g_assert_nonnull(conv);
	g_assert_nonnull(purple_conversation_get_data(conv,
	                                              "openvk-history-loading"));
	g_assert_cmpuint(count_requests("getHistory"), ==, history_base + 1);

	close_account(gc);

	/* The request state was freed: nothing may dangle from the window. */
	g_assert_null(purple_conversation_get_data(conv,
	                                              "openvk-history-loading"));

	/* The held answer arrives and must touch nothing. */
	g_assert(!wait_for(loop, check_never, NULL, 1400));
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, CHAT_TITLE);
	g_assert_cmpuint(conv_history_row_count(conv, HISTORY_NEEDLE), ==, 0);
	g_assert_cmpuint(count_requests("getHistory"), ==, history_base + 1);

	/*
	 * The conversation outlives the connection: destroying it exercises
	 * the disconnected handler path (the prpl must not be called back
	 * into with the freed connection).
	 */
	purple_conversation_destroy(conv);
	g_assert_null(purple_find_chat(gc, 44));
	purple_connection_destroy(gc);
	g_main_loop_unref(loop);
}

/*
 * Logout while a title change and a member refresh are in flight:
 *   - both tracked request lists (Bugfix 2) are alive right before the
 *     teardown, which proves the cancellation owns exactly these
 *     records;
 *   - the cancelled title change must never reach the conversation.
 */
static void
req_logout_mid_topic_refresh(void)
{
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConnection *gc = connect_account("req-logout-topic");
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	PurpleConversation *conv;
	guint members_base = count_requests("getConversationMembers");
	guint history_base = count_requests("getHistory");
	guint edit_base = count_requests("editChat");

	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 0, 1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, 1);
	/* Both late answers skip past the logout below: the refresh must not
	 * consume the fast members answer of the initial join. */
	script_add("messages.editChat", NULL, NULL, "{\"response\":1}", 900,
	           1);
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 900, 1);

	openvk_chat_join(conn, gc, 45);
	g_assert(wait_for(loop, check_conn_idle, conn, 15000));

	conv = purple_find_chat(gc, 45);
	g_assert_nonnull(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, CHAT_TITLE);
	g_assert_cmpuint(count_requests("getConversationMembers"), ==,
	                 members_base + 1);
	g_assert_cmpuint(count_requests("getHistory"), ==, history_base + 1);

	/* The title change and the member refresh go on the wire. */
	req_prpl_info.set_chat_topic(gc, 45, "Fresh title");
	openvk_chat_refresh(conn, 45);

	g_assert(wait_for(loop, check_topic_refresh_tracked, conn, 15000));
	g_assert_cmpuint(g_list_length(conn->chat_topic_requests), ==, 1);
	g_assert_cmpuint(g_list_length(conn->chat_refresh_requests), ==, 1);
	g_assert_nonnull(conn->chat_refresh_generations);
	g_assert_cmpuint(count_requests("editChat"), ==, edit_base + 1);
	g_assert_cmpuint(count_requests("getConversationMembers"), ==,
	                 members_base + 2);
	/* The change was still in flight: nothing was applied yet. */
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, CHAT_TITLE);

	close_account(gc);
	g_assert_null(gc->proto_data);

	/* Both held answers now arrive on cancelled requests. */
	g_assert(!wait_for(loop, check_never, NULL, 1400));

	/* The cancelled title change never reached the conversation. */
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, CHAT_TITLE);
	g_assert_cmpuint(count_requests("editChat"), ==, edit_base + 1);
	g_assert_cmpuint(count_requests("getConversationMembers"), ==,
	                 members_base + 2);

	purple_conversation_destroy(conv);
	purple_connection_destroy(gc);
	g_main_loop_unref(loop);
}

/* Real libpurple lookups and title recalculation, not GTK tab simulation. */
static void
chat_titles_find_by_id_and_account(void)
{
	PurpleConnection *gc = connect_account("titles-lookup");
	PurpleConnection *other_gc = connect_account("titles-other-account");
	PurpleAccount *account = purple_connection_get_account(gc);
	PurpleAccount *other = purple_connection_get_account(other_gc);
	PurpleChat *first = chat_titles_saved_chat(account, "57430", "Same title");
	PurpleChat *second = chat_titles_saved_chat(account, "57431", "Same title");
	PurpleChat *foreign = chat_titles_saved_chat(other, "57430", "Other account");
	const gchar *invalid[] = {
		"57430", "Same title", "#chat", "#chat0", "#chat-1", "#chat+57430",
		"#chat57430x", "#chat57430 ", " #chat57430", "#CHAT57430",
		"#chat#chat57430", "#chat57430/1", "#chat57430.0", "#chat\xc2\xb9",
		"#chat2147483648", "#chat999999999999999999999999999999999999"
	};
	guint i;

	chat_titles_saved_chat(other, "57432", "Only on other account");
	g_assert(purple_blist_find_chat(account, "#chat57430") == first);
	g_assert(purple_blist_find_chat(account, "#chat57431") == second);
	g_assert(purple_blist_find_chat(other, "#chat57430") == foreign);
	g_assert_null(purple_blist_find_chat(account, "#chat57432"));
	g_assert_null(purple_blist_find_chat(account, "#chat57499"));
	for (i = 0; i < G_N_ELEMENTS(invalid); i++)
		g_assert_null(purple_blist_find_chat(account, invalid[i]));
	g_assert_null(req_prpl_info.find_blist_chat(NULL, "#chat57430"));
	g_assert_null(req_prpl_info.find_blist_chat(account, NULL));
	g_assert_null(req_prpl_info.find_blist_chat(account, ""));

	chat_titles_close(gc);
	chat_titles_close(other_gc);
}

static void
chat_titles_autoset_alias(void)
{
	PurpleConnection *gc = connect_account("titles-autoset");
	PurpleAccount *account = purple_connection_get_account(gc);
	PurpleChat *saved = chat_titles_saved_chat(account, "57430", "Беседа & друзья");
	PurpleConversation *conv = serv_got_joined_chat(gc, 57430, "#chat57430");
	guint i;

	for (i = 0; i < 3; i++) {
		purple_conversation_set_title(conv, "#chat57430");
		purple_conversation_autoset_title(conv);
		g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Беседа & друзья");
	}
	purple_blist_alias_chat(saved, "Новое название");
	purple_conversation_foreach(purple_conversation_autoset_title);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Новое название");
	g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat57430");

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
}

static void
chat_titles_join_registration(gconstpointer data)
{
	const gchar *stored_id = data;
	gchar *username = g_strdup_printf("titles-join-%s", stored_id != NULL ? stored_id : "new");
	PurpleConnection *gc = connect_account(username);
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConversation *conv;
	PurpleChat *saved = NULL;

	g_free(username);
	if (stored_id != NULL)
		saved = chat_titles_saved_chat(account, stored_id, "Stale title");
	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);

	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	g_assert_nonnull(conv);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	if (saved == NULL)
		saved = purple_blist_find_chat(account, "#chat57430");
	g_assert_nonnull(saved);
	g_assert(purple_blist_find_chat(account, "#chat57430") == saved);
	g_assert_cmpstr(purple_chat_get_name(saved), ==, CHAT_TITLE);
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");

	openvk_chat_join(conn, gc, 57430);
	g_assert(purple_find_chat(gc, 57430) == conv);
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	purple_conversation_destroy(conv);
	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	g_assert_nonnull(conv);
	g_assert(purple_blist_find_chat(account, "#chat57430") == saved);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);

	script_reset();
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY_ROUND2, 0, -1);
	openvk_chat_refresh(conn, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Req Chat R2");
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
	g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat57430");
	g_assert(purple_blist_find_chat(account, "#chat57430") == saved);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_titles_read_only_registration(gconstpointer data)
{
	PurpleConnection *gc = connect_account(data != NULL ? "titles-read-only-saved"
	                                                  : "titles-read-only");
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConversation *conv;
	PurpleChat *saved;

	if (data != NULL)
		chat_titles_saved_chat(account, "#chat57431", "Saved read-only title");
	else
		g_hash_table_replace(conn->chats, g_strdup("57431"),
		                     g_strdup("Saved read-only title"));
	script_reset();
	script_add("getConversationMembers", NULL, NULL,
	           "{\"error\":{\"error_code\":917,\"error_msg\":\"Access denied\"}}", 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	openvk_chat_join(conn, gc, 57431);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57431);
	g_assert_nonnull(conv);
	g_assert(purple_conv_chat_has_left(PURPLE_CONV_CHAT(conv)));
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	saved = purple_blist_find_chat(account, "#chat57431");
	g_assert_nonnull(saved);
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Saved read-only title");
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57431");
	openvk_chat_open_read_only(conn, 57431);
	g_assert(purple_find_chat(gc, 57431) == conv);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	purple_conversation_destroy(conv);

	openvk_chat_open_read_only(conn, 57431);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57431);
	g_assert_nonnull(conv);
	g_assert(purple_conv_chat_has_left(PURPLE_CONV_CHAT(conv)));
	g_assert(purple_blist_find_chat(account, "#chat57431") == saved);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	purple_blist_alias_chat(saved, "Renamed read-only title");
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Renamed read-only title");
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57431");
	g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat57431");

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_titles_auto_open_registration(gconstpointer data)
{
	PurpleConnection *gc = connect_account(data != NULL ? "titles-auto-open-saved"
	                                                  : "titles-auto-open");
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConversation *conv;
	PurpleChat *saved;

	if (data != NULL)
		chat_titles_saved_chat(account, "00057432", "Cached title");
	else
		g_hash_table_replace(conn->chats, g_strdup("57432"), g_strdup("Cached title"));
	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	conv = openvk_chat_auto_open(conn, 57432);
	g_assert_nonnull(conv);
	/* The alias must already exist before the asynchronous refresh. */
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	saved = purple_blist_find_chat(account, "#chat57432");
	g_assert_nonnull(saved);
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Cached title");
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57432");
	g_assert(openvk_chat_auto_open(conn, 57432) == conv);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, CHAT_TITLE);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	purple_conversation_destroy(conv);

	conv = openvk_chat_auto_open(conn, 57432);
	g_assert_nonnull(conv);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	g_assert(purple_blist_find_chat(account, "#chat57432") == saved);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, CHAT_TITLE);
	g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat57432");
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57432");

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_titles_join_without_server_title(void)
{
	PurpleConnection *gc = connect_account("titles-join-without-title");
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleChat *saved = chat_titles_saved_chat(account, "57430", "Saved title");
	PurpleConversation *conv;

	script_reset();
	script_add("getConversationMembers", NULL, NULL,
	           "{\"response\":{\"count\":1,\"items\":[{\"member_id\":42}],"
	           "\"chat_settings\":{\"state\":\"in\",\"members_count\":1},\"profiles\":[]}}", 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	g_assert_nonnull(conv);
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Saved title");
	g_assert(purple_blist_find_chat(account, "#chat57430") == saved);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_titles_saved_without_alias(void)
{
	PurpleConnection *gc = connect_account("titles-saved-without-alias");
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleChat *saved = chat_titles_saved_chat(account, "57433", NULL);
	PurpleConversation *conv;

	script_reset();
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	openvk_chat_open_read_only(conn, 57433);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57433);
	g_assert_nonnull(conv);
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Беседа 57433");
	g_assert_cmpstr(saved->alias, ==, "Беседа 57433");
	g_assert_cmpstr(g_hash_table_lookup(purple_chat_get_components(saved), "title"),
	                ==, "Беседа 57433");
	g_assert_cmpstr(g_hash_table_lookup(purple_chat_get_components(saved), "chat_id"),
	                ==, "57433");
	g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat57433");
	g_assert(purple_blist_find_chat(account, "#chat57433") == saved);
	g_assert_cmpuint(chat_titles_node_count(account), ==, 1);

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static const struct {
	const gchar *name;
	const gchar *field;
	const gchar *expected;
	gboolean valid;
} title_cases[] = {
	{ "server-title", ",\"title\":\"Обсуждение проекта\"", "Обсуждение проекта", TRUE },
	{ "server-fallback-title", ",\"title\":\"Беседа 57430\"", "Беседа 57430", TRUE },
	{ "missing", "", "Беседа 57430", FALSE },
	{ "empty", ",\"title\":\"\"", "Беседа 57430", FALSE },
	{ "spaces", ",\"title\":\"  \\t\\n \"", "Беседа 57430", FALSE },
	{ "unicode-spaces", ",\"title\":\"\u00a0\u2003\"", "Беседа 57430", FALSE },
	{ "truncated-spaces", ",\"title\":\""
	    "\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003"
	    "\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003"
	    "\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003"
	    "\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003\u2003"
	    "hidden title\"", "Беседа 57430", FALSE },
	{ "controls", ",\"title\":\"\\u0001\\u007f\"", "Беседа 57430", FALSE },
	{ "invalid-utf8", ",\"title\":\"\xff\"", "Беседа 57430", FALSE },
	{ "non-string", ",\"title\":42", "Беседа 57430", FALSE },
	{ "technical", ",\"title\":\"#chat57430\"", "Беседа 57430", FALSE },
	{ "technical-padded", ",\"title\":\" #chat00057430 \"", "Беседа 57430", FALSE },
};

#define MEMBERS_WITHOUT_TITLE \
	"{\"response\":{\"items\":[{\"member_id\":42}],\"chat_settings\":{\"state\":\"in\"}}}"

static PurpleChat *
chat_titles_assert_display(OpenVkConnection *conn, PurpleConversation *conv,
                           const gchar *expected, const gchar *stored_id)
{
	PurpleChat *saved = purple_blist_find_chat(conn->account, "#chat57430");
	GHashTable *components;
	guint i;

	g_assert_nonnull(conv);
	g_assert_nonnull(saved);
	components = purple_chat_get_components(saved);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, expected);
	g_assert_cmpstr(saved->alias, ==, expected);
	g_assert_cmpstr(g_hash_table_lookup(components, "title"), ==, expected);
	g_assert_cmpstr(openvk_chat_title(conn, 57430), ==, expected);
	for (i = 0; i < 3; i++) {
		purple_conversation_autoset_title(conv);
		g_assert_cmpstr(purple_conversation_get_title(conv), ==, expected);
	}
	g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat57430");
	g_assert_cmpstr(g_hash_table_lookup(components, "chat_id"), ==, stored_id);
	g_assert_cmpuint(chat_titles_node_count(conn->account), ==, 1);
	return saved;
}

static void
chat_titles_fallback_join(gconstpointer data)
{
	guint index = GPOINTER_TO_UINT(data);
	gchar *username = g_strdup_printf("titles-fallback-join-%s", title_cases[index].name);
	PurpleConnection *gc = connect_account(username);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *body = g_strdup_printf(
	    "{\"response\":{\"items\":[{\"member_id\":42}],"
	    "\"chat_settings\":{\"state\":\"in\"%s}}}", title_cases[index].field);
	const gchar *expected = title_cases[index].expected;
	PurpleConversation *conv;
	PurpleChat *saved;
	guint i;

	g_free(username);
	if (title_cases[index].valid) {
		chat_titles_saved_chat(conn->account, "57430", "Stale title");
		g_hash_table_replace(conn->chats, g_strdup("57430"), g_strdup("Stale title"));
	}
	script_reset();
	script_add("getConversationMembers", NULL, NULL, body, 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	saved = chat_titles_assert_display(conn, conv, expected, "57430");

	/* A local alias must survive a refresh that supplies no usable title. */
	if (!title_cases[index].valid) {
		purple_blist_alias_chat(saved, "Saved user title");
		expected = "Saved user title";
	}
	for (i = 0; i < 2; i++) {
		openvk_chat_refresh(conn, 57430);
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		g_assert(chat_titles_assert_display(conn, conv, expected, "57430") == saved);
	}
	purple_conversation_destroy(conv);
	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	g_assert(chat_titles_assert_display(conn, conv, expected, "57430") == saved);

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
	g_free(body);
}

static const struct {
	const gchar *name;
	gboolean read_only;
	const gchar *alias;
	const gchar *cached;
	const gchar *expected;
} fallback_open_cases[] = {
	{ "read-only", TRUE, NULL, NULL, "Беседа 57430" },
	{ "read-only-legacy", TRUE, "#chat57430", "#chat57430", "Беседа 57430" },
	{ "incoming", FALSE, NULL, NULL, "Беседа 57430" },
	{ "incoming-legacy", FALSE, "#chat57430", "#chat57430", "Беседа 57430" },
	{ "read-only-keep-alias", TRUE, "User title", "Беседа 57430", "User title" },
	{ "incoming-keep-alias", FALSE, "User title", "#chat57430", "User title" },
};

static void
chat_titles_fallback_open(gconstpointer data)
{
	guint index = GPOINTER_TO_UINT(data);
	gchar *username = g_strdup_printf("titles-fallback-%s", fallback_open_cases[index].name);
	PurpleConnection *gc = connect_account(username);
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleChat *saved = NULL;
	const gchar *stored_id = "57430";
	guint i;

	g_free(username);
	if (fallback_open_cases[index].alias != NULL) {
		stored_id = "#chat00057430";
		saved = chat_titles_saved_chat(account, stored_id, fallback_open_cases[index].alias);
	}
	if (fallback_open_cases[index].cached != NULL)
		g_hash_table_replace(conn->chats, g_strdup("57430"),
		                     g_strdup(fallback_open_cases[index].cached));
	script_reset();
	script_add("getConversationMembers", NULL, NULL,
	           fallback_open_cases[index].read_only
	               ? "{\"error\":{\"error_code\":917,\"error_msg\":\"Access denied\"}}"
	               : MEMBERS_WITHOUT_TITLE, 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	for (i = 0; i < 2; i++) {
		PurpleConversation *conv;
		PurpleChat *current;

		if (fallback_open_cases[index].read_only) {
			openvk_chat_join(conn, gc, 57430);
			g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		} else {
			openvk_messages_receive_event(conn, 70200 + i, 2000057430LL, 7,
			                              FALSE, 1700000001, "Incoming title test", NULL);
		}
		conv = purple_find_chat(gc, 57430);
		current = chat_titles_assert_display(conn, conv,
		    fallback_open_cases[index].expected, stored_id);
		if (saved != NULL)
			g_assert(current == saved);
		saved = current;
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		g_assert(chat_titles_assert_display(conn, conv,
		    fallback_open_cases[index].expected, stored_id) == saved);
		g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
		g_assert_cmpint(purple_conv_chat_has_left(PURPLE_CONV_CHAT(conv)), ==,
		                fallback_open_cases[index].read_only);
		if (!fallback_open_cases[index].read_only)
			g_assert_cmpuint(conv_history_row_count(conv, "Incoming title test"), ==, 1);
		purple_conversation_destroy(conv);
	}
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_titles_refresh_saved(gconstpointer data)
{
	gboolean legacy = GPOINTER_TO_INT(data);
	PurpleConnection *gc = connect_account(legacy ? "titles-refresh-legacy" : "titles-refresh-saved");
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleChat *saved = chat_titles_saved_chat(account, "#chat00057430",
	                                         legacy ? "#chat57430" : "User title");
	PurpleConversation *conv = serv_got_joined_chat(gc, 57430, "#chat57430");

	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_WITHOUT_TITLE, 0, -1);
	openvk_chat_refresh(conn, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	g_assert(chat_titles_assert_display(conn, conv,
	    legacy ? "Беседа 57430" : "User title", "#chat00057430") == saved);
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_titles_list_fallback(gconstpointer data)
{
	gboolean keep_alias = GPOINTER_TO_INT(data);
	PurpleConnection *gc = connect_account(keep_alias ? "titles-list-saved" : "titles-list-legacy");
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleChat *saved = chat_titles_saved_chat(conn->account, "#chat00057430",
	                                         keep_alias ? "User title" : "#chat57430");
	PurpleConversation *conv;
	guint i;

	script_reset();
	script_add("getConversations", NULL, NULL,
	           "{\"response\":{\"count\":1,\"items\":[{\"conversation\":{"
	           "\"peer\":{\"id\":2000057430,\"type\":\"chat\"},"
	           "\"chat_settings\":{\"title\":\" \\t \"}}}]}}", 0, -1);
	for (i = 0; i < 2; i++) {
		g_assert(openvk_conversations_start(conn));
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		conv = serv_got_joined_chat(gc, 57430, "#chat57430");
		g_assert(chat_titles_assert_display(conn, conv,
		    keep_alias ? "User title" : "Беседа 57430", "#chat00057430") == saved);
		purple_conversation_destroy(conv);
	}

	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_id_topic_rename(gconstpointer data)
{
	gboolean closed = GPOINTER_TO_INT(data);
	PurpleConnection *gc = connect_account(closed ? "id-topic-rename-closed" : "id-topic-rename");
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	const gchar *title = "Новое название & друзья + %";
	PurpleConversation *conv;
	PurpleConversation *other;
	PurpleConversation *im;
	PurpleChat *saved;
	PurpleBuddy *buddy;
	guint first_request;
	guint i;

	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_BODY, 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	g_assert_nonnull(conv);
	saved = purple_blist_find_chat(account, "#chat57430");
	g_assert_nonnull(saved);

	script_reset();
	script_add("messages.editChat", NULL, NULL, "{\"response\":1}", 0, 1);
	first_request = mock_http_request_count(server);
	g_assert(req_prpl_info.options & OPT_PROTO_CHAT_TOPIC);
	req_prpl_info.set_chat_topic(gc, 57430, title);
	if (closed)
		purple_conversation_destroy(conv);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	g_assert_cmpuint(mock_http_request_count(server), ==, first_request + 1);
	{
		gchar *path = mock_http_get_request_path(server, first_request);
		gchar *sent_id = mock_http_get_request_param(server, first_request, "chat_id");
		gchar *sent_title = mock_http_get_request_param(server, first_request, "title");

		g_assert_nonnull(strstr(path, "messages.editChat"));
		g_assert_cmpint(mock_http_get_request_method(server, first_request), ==, MOCK_HTTP_POST);
		g_assert_cmpstr(sent_id, ==, "57430");
		g_assert_cmpstr(sent_title, ==, title);
		g_free(path);
		g_free(sent_id);
		g_free(sent_title);
	}
	g_assert_cmpstr(saved->alias, ==, title);
	g_assert_cmpstr(g_hash_table_lookup(purple_chat_get_components(saved), "title"), ==, title);
	g_assert_cmpstr(openvk_chat_title(conn, 57430), ==, title);

	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_WITHOUT_TITLE, 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	if (closed)
		conv = openvk_chat_auto_open(conn, 57430);
	g_assert_nonnull(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, title);
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));

	other = openvk_chat_auto_open(conn, 57431);
	buddy = purple_buddy_new(account, OTHER_NAME, "Personal dialog");
	purple_blist_add_buddy(buddy, NULL, purple_find_group("OpenVK"), NULL);
	im = purple_conversation_new(PURPLE_CONV_TYPE_IM, account, OTHER_NAME);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	for (i = 0; i < 3; i++) {
		openvk_chat_refresh(conn, 57430);
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		/* Core title recalculation on multiple conversations, not a GTK tab test. */
		purple_conversation_foreach(purple_conversation_autoset_title);
		g_assert_cmpstr(saved->alias, ==, title);
		g_assert_cmpstr(purple_conversation_get_title(conv), ==, title);
		g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat57430");
		g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
		g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(other)), ==, "ID: 57431");
		g_assert_cmpint(purple_conversation_get_type(im), ==, PURPLE_CONV_TYPE_IM);
		g_assert_cmpstr(purple_conversation_get_name(im), ==, OTHER_NAME);
		g_assert_cmpstr(purple_conversation_get_title(im), ==, "Personal dialog");
	}

	/* A rejected rename must leave the successful name and ID untouched. */
	script_reset();
	script_add("messages.editChat", NULL, NULL,
	           "{\"error\":{\"error_code\":15,\"error_msg\":\"Access denied\"}}", 0, 1);
	req_prpl_info.set_chat_topic(gc, 57430, "Rejected title");
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	g_assert_cmpstr(saved->alias, ==, title);
	g_assert_cmpstr(openvk_chat_title(conn, 57430), ==, title);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, title);
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");

	purple_conversation_destroy(im);
	purple_blist_remove_buddy(buddy);
	purple_conversation_destroy(other);
	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
chat_id_topic_reconnect(void)
{
	PurpleConnection *gc = connect_account("id-topic-reconnect");
	PurpleAccount *account = purple_connection_get_account(gc);
	OpenVkConnection *conn = purple_connection_get_protocol_data(gc);
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	PurpleConversation *conv;
	PurpleChat *saved = chat_titles_saved_chat(account, "#chat00057430", "Saved title");

	script_reset();
	script_add("getConversationMembers", NULL, NULL, MEMBERS_WITHOUT_TITLE, 0, -1);
	script_add("getHistory", NULL, NULL, HISTORY_BODY, 0, -1);
	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	g_assert_nonnull(conv);
	close_account(gc);
	purple_connection_destroy(gc);

	purple_connection_new(account, FALSE, "test-password");
	gc = purple_account_get_connection(account);
	g_assert_nonnull(gc);
	conn = purple_connection_get_protocol_data(gc);
	g_assert_nonnull(conn);
	g_assert_null(openvk_chat_title(conn, 57430));
	g_assert(purple_find_chat(gc, 57430) == conv);
	purple_conversation_autoset_title(conv);
	g_assert_cmpstr(purple_conversation_get_title(conv), ==, "Saved title");
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
	openvk_chat_refresh(conn, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	g_assert(chat_titles_assert_display(conn, conv, "Saved title", "#chat00057430") == saved);
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");
	purple_conversation_destroy(conv);
	openvk_chat_join(conn, gc, 57430);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	conv = purple_find_chat(gc, 57430);
	g_assert(chat_titles_assert_display(conn, conv, "Saved title", "#chat00057430") == saved);
	g_assert_cmpstr(purple_conv_chat_get_topic(PURPLE_CONV_CHAT(conv)), ==, "ID: 57430");

	purple_conversation_destroy(conv);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

/* ------------------------------------------------------------ chat avatars */

/* Two valid, distinct GIF89a images; no GTK decoder is needed by libpurple. */
static const gchar avatar_a[] =
    "GIF89a\1\0\1\0\x80\0\0\xff\0\0\0\0\0!\xf9\4\1\0\0\0\0,"
    "\0\0\0\0\1\0\1\0\0\2\2D\1\0;";
static const gchar avatar_b[] =
    "GIF89a\1\0\1\0\x80\0\0\0\xff\0\0\0\0!\xf9\4\1\0\0\0\0,"
    "\0\0\0\0\1\0\1\0\0\2\2D\1\0;";
static gchar *avatar_profile;
static const gchar *test_executable;

static void
avatar_script(const gchar *path, const gchar *bytes, gsize len, guint status,
              guint delay)
{
	script_add(path, NULL, NULL, bytes, delay, -1);
	req_script[req_script_len - 1].body_len = len;
	req_script[req_script_len - 1].status = status;
}

static gchar *
avatar_members(const gchar *fields)
{
	return g_strdup_printf("{\"response\":{\"items\":[{\"member_id\":42}],"
	                       "\"chat_settings\":{\"title\":\"Same title\",%s}}}", fields);
}

static gchar *
avatar_photo_fields(const gchar *path)
{
	gchar *url = mock_http_url(server, path);
	gchar *fields = g_strdup_printf("\"photo_100\":\"%s\"", url);
	g_free(url);
	return fields;
}

static PurpleChat *
avatar_chat(PurpleAccount *account, gint id)
{
	gchar *name = g_strdup_printf("#chat%d", id);
	PurpleChat *chat = openvk_find_blist_chat(account, name);
	g_free(name);
	g_assert_nonnull(chat);
	return chat;
}

static void
avatar_assert(PurpleAccount *account, gint id, const gchar *bytes, gsize len)
{
	PurpleStoredImage *image = purple_buddy_icons_node_find_custom_icon(
	    PURPLE_BLIST_NODE(avatar_chat(account, id)));

	if (bytes == NULL) {
		g_assert_null(image);
		return;
	}
	g_assert_nonnull(image);
	g_assert_cmpuint(purple_imgstore_get_size(image), ==, len);
	g_assert(memcmp(purple_imgstore_get_data(image), bytes, len) == 0);
	purple_imgstore_unref(image);
}

static void
avatar_refresh(GMainLoop *loop, OpenVkConnection *conn, gint id,
               const gchar *fields)
{
	gchar *body = avatar_members(fields);
	script_reset();
	script_add("getConversationMembers", NULL, NULL, body, 0, -1);
	avatar_script("/avatar/a", avatar_a, sizeof(avatar_a) - 1, 200, 0);
	avatar_script("/avatar/b", avatar_b, sizeof(avatar_b) - 1, 200, 0);
	openvk_chat_refresh(conn, id);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	g_free(body);
}

static void
avatar_join(GMainLoop *loop, OpenVkConnection *conn, gint id, const gchar *path)
{
	gchar *fields = avatar_photo_fields(path);
	gchar *body = avatar_members(fields);
	script_reset();
	script_add("getConversationMembers", NULL, NULL, body, 0, -1);
	script_add("getHistory", NULL, NULL, "{\"response\":{\"items\":[]}}", 0, -1);
	avatar_script("/avatar/a", avatar_a, sizeof(avatar_a) - 1, 200, 0);
	avatar_script("/avatar/b", avatar_b, sizeof(avatar_b) - 1, 200, 0);
	openvk_chat_join(conn, conn->gc, id);
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	g_free(fields);
	g_free(body);
}

static void
avatar_list_updates(void)
{
	PurpleConnection *gc = connect_account("avatars-list");
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *fields = avatar_photo_fields("/avatar/a");
	gchar *body = g_strdup_printf("{\"response\":{\"count\":1,\"items\":[{"
	    "\"conversation\":{\"peer\":{\"id\":2000000511,\"type\":\"chat\"},"
	    "\"chat_settings\":{\"title\":\"Same title\",%s}}}]}}", fields);
	guint before = count_requests("/avatar/");

	script_reset();
	script_add("getConversations", NULL, NULL, body, 0, -1);
	avatar_script("/avatar/a", avatar_a, sizeof(avatar_a) - 1, 200, 0);
	g_assert(openvk_conversations_start(conn));
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	avatar_assert(conn->account, 511, avatar_a, sizeof(avatar_a) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, before + 1);
	/* Cached URL and a partial settings reply must both preserve the icon. */
	avatar_refresh(loop, conn, 511, fields);
	avatar_refresh(loop, conn, 511, "\"state\":\"in\"");
	avatar_refresh(loop, conn, 511, "\"photo\":{}");
	avatar_refresh(loop, conn, 511, "\"photo_100\":123");
	g_assert_cmpuint(count_requests("/avatar/"), ==, before + 1);
	avatar_assert(conn->account, 511, avatar_a, sizeof(avatar_a) - 1);
	g_free(fields);
	fields = avatar_photo_fields("/avatar/b");
	avatar_refresh(loop, conn, 511, fields);
	avatar_assert(conn->account, 511, avatar_b, sizeof(avatar_b) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, before + 2);
	avatar_refresh(loop, conn, 511, "\"photo\":null");
	avatar_assert(conn->account, 511, NULL, 0);
	g_assert_null(purple_blist_node_get_string(
	    PURPLE_BLIST_NODE(avatar_chat(conn->account, 511)), "openvk-avatar-sha256"));
	/* A complete getConversations reply confirms absence, unlike members. */
	avatar_refresh(loop, conn, 511, fields);
	script_reset();
	script_add("getConversations", NULL, NULL,
	    "{\"response\":{\"count\":1,\"items\":[{\"conversation\":{"
	    "\"peer\":{\"id\":2000000511,\"type\":\"chat\"},"
	    "\"chat_settings\":{\"title\":\"Same title\"}}}]}}", 0, -1);
	g_assert(openvk_conversations_start(conn));
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	avatar_assert(conn->account, 511, NULL, 0);
	g_free(body);
	g_free(fields);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
avatar_identity(void)
{
	PurpleConnection *gc = connect_account("avatars-identity");
	PurpleConnection *other = connect_account("avatars-other-account");
	OpenVkConnection *conn = gc->proto_data;
	OpenVkConnection *other_conn = other->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	avatar_join(loop, conn, 521, "/avatar/a");
	avatar_join(loop, conn, 522, "/avatar/b");
	avatar_join(loop, other_conn, 521, "/avatar/b");
	avatar_assert(conn->account, 521, avatar_a, sizeof(avatar_a) - 1);
	avatar_assert(conn->account, 522, avatar_b, sizeof(avatar_b) - 1);
	avatar_assert(other_conn->account, 521, avatar_b, sizeof(avatar_b) - 1);
	chat_titles_close(other);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
avatar_local_override(void)
{
	PurpleConnection *gc = connect_account("avatars-local");
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *a = avatar_photo_fields("/avatar/a");
	gchar *b = avatar_photo_fields("/avatar/b");
	gchar *file = g_build_filename(avatar_profile, "local.gif", NULL);
	PurpleBlistNode *node;
	guint before;

	avatar_join(loop, conn, 531, "/avatar/a");
	avatar_assert(conn->account, 531, avatar_a, sizeof(avatar_a) - 1);
	node = PURPLE_BLIST_NODE(avatar_chat(conn->account, 531));
	g_assert(g_file_set_contents(file, avatar_b, sizeof(avatar_b) - 1, NULL));
	/* This is exactly the API Pidgin's custom-icon file chooser invokes. */
	g_assert_nonnull(purple_buddy_icons_node_set_custom_icon_from_file(node, file));
	before = count_requests("/avatar/");
	avatar_refresh(loop, conn, 531, a); /* must check ownership before URL cache */
	g_assert_null(purple_blist_node_get_string(node, "openvk-avatar-sha256"));
	avatar_refresh(loop, conn, 531, b);
	avatar_refresh(loop, conn, 531, "\"photo\":null");
	avatar_assert(conn->account, 531, avatar_b, sizeof(avatar_b) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, before);
	/* A pre-existing local icon is protected too. */
	chat_titles_saved_chat(conn->account, "532", "Same title");
	node = PURPLE_BLIST_NODE(avatar_chat(conn->account, 532));
	purple_buddy_icons_node_set_custom_icon_from_file(node, file);
	avatar_refresh(loop, conn, 532, a);
	avatar_assert(conn->account, 532, avatar_b, sizeof(avatar_b) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, before);
	g_free(a);
	g_free(b);
	g_remove(file);
	g_free(file);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
avatar_disabled(void)
{
	PurpleConnection *gc = connect_account("avatars-disabled");
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	guint before = count_requests("/avatar/");
	purple_account_set_bool(conn->account, "download_avatars", FALSE);
	avatar_join(loop, conn, 541, "/avatar/a");
	avatar_assert(conn->account, 541, NULL, 0);
	g_assert_cmpuint(count_requests("/avatar/"), ==, before);
	purple_account_set_bool(conn->account, "download_avatars", TRUE);
	{
		gchar *fields = avatar_photo_fields("/avatar/a");
		avatar_refresh(loop, conn, 541, fields);
		g_free(fields);
	}
	avatar_assert(conn->account, 541, avatar_a, sizeof(avatar_a) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, before + 1);
	/* Removing the cached image must permit reloading the same URL. */
	purple_buddy_icons_node_set_custom_icon(PURPLE_BLIST_NODE(avatar_chat(conn->account, 541)),
	                                        NULL, 0);
	{
		gchar *fields = avatar_photo_fields("/avatar/a");
		avatar_refresh(loop, conn, 541, fields);
		g_free(fields);
	}
	avatar_assert(conn->account, 541, avatar_a, sizeof(avatar_a) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, before + 2);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
avatar_failures(void)
{
	PurpleConnection *gc = connect_account("avatars-errors");
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *fields = avatar_photo_fields("/avatar/error");
	gchar *body = avatar_members(fields);
	gchar *large = g_malloc0(512 * 1024 + 1);
	guint i;
	guint before = count_requests("/avatar/error");

	memcpy(large, avatar_b, sizeof(avatar_b) - 1);
	avatar_join(loop, conn, 551, "/avatar/a");
	for (i = 0; i < 3; i++) {
		script_reset();
		script_add("getConversationMembers", NULL, NULL, body, 0, -1);
		avatar_script("/avatar/error", i == 1 ? "not an image" : i == 2 ? large : avatar_b,
		              i == 1 ? 12 : i == 2 ? 512 * 1024 + 1 : sizeof(avatar_b) - 1,
		              i == 0 ? 503 : 200, 0);
		openvk_chat_refresh(conn, 551);
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		avatar_assert(conn->account, 551, avatar_a, sizeof(avatar_a) - 1);
		g_assert_cmpuint(count_requests("/avatar/error"), ==, before + i + 1);
	}
	/* Failed local request launch must leave the previous icon too. */
	avatar_refresh(loop, conn, 551, "\"photo_100\":\"file:///invalid.gif\"");
	avatar_assert(conn->account, 551, avatar_a, sizeof(avatar_a) - 1);
	g_assert_cmpuint(count_requests("/avatar/error"), ==, before + 3);
	g_free(large);
	g_free(body);
	g_free(fields);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static void
avatar_auto_readonly(gconstpointer data)
{
	gboolean readonly = GPOINTER_TO_INT(data);
	PurpleConnection *gc = connect_account(readonly ? "avatars-readonly" : "avatars-auto");
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *url = mock_http_url(server, "/avatar/a");
	gchar *fields = g_strdup_printf("\"state\":\"%s\",\"photo\":{\"photo_200\":\"%s\"}",
	                                readonly ? "left" : "in", url);
	gchar *body = avatar_members(fields);
	script_reset();
	script_add("getConversationMembers", NULL, NULL, body, 0, -1);
	script_add("getHistory", NULL, NULL, "{\"response\":{\"items\":[]}}", 0, -1);
	avatar_script("/avatar/a", avatar_a, sizeof(avatar_a) - 1, 200, 0);
	if (readonly)
		openvk_chat_join(conn, gc, 561);
	else
		g_assert_nonnull(openvk_chat_auto_open(conn, 561));
	g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	avatar_assert(conn->account, 561, avatar_a, sizeof(avatar_a) - 1);
	g_assert_cmpint(purple_conv_chat_has_left(PURPLE_CONV_CHAT(purple_find_chat(gc, 561))),
	                ==, readonly);
	g_free(url);
	g_free(fields);
	g_free(body);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static gboolean
avatar_fetch_received(gpointer data)
{
	return count_requests("/avatar/slow") > GPOINTER_TO_UINT(data);
}

static void
avatar_races(gconstpointer data)
{
	guint mode = GPOINTER_TO_UINT(data);
	gchar *username = g_strdup_printf("avatars-race-%u", mode);
	PurpleConnection *gc = connect_account(username);
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *fields = avatar_photo_fields("/avatar/slow");
	gchar *body = avatar_members(fields);
	guint before = count_requests("/avatar/slow");
	PurpleBlistNode *node;

	g_free(username);
	avatar_join(loop, conn, 571, "/avatar/a");
	script_reset();
	script_add("getConversationMembers", NULL, NULL, body, 0, -1);
	avatar_script("/avatar/slow", avatar_a, sizeof(avatar_a) - 1, 200, 600);
	openvk_chat_refresh(conn, 571);
	g_assert(wait_for(loop, avatar_fetch_received, GUINT_TO_POINTER(before), 5000));
	node = PURPLE_BLIST_NODE(avatar_chat(conn->account, 571));
	if (mode == 0) {
		gchar *b = avatar_photo_fields("/avatar/b");
		avatar_refresh(loop, conn, 571, b);
		avatar_assert(conn->account, 571, avatar_b, sizeof(avatar_b) - 1);
		g_free(b);
	} else if (mode == 1) {
		avatar_refresh(loop, conn, 571, "\"photo\":null");
		avatar_assert(conn->account, 571, NULL, 0);
	} else if (mode == 2) {
		purple_buddy_icons_node_set_custom_icon(node,
		    g_memdup(avatar_b, sizeof(avatar_b) - 1), sizeof(avatar_b) - 1);
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		avatar_assert(conn->account, 571, avatar_b, sizeof(avatar_b) - 1);
	} else if (mode == 3) {
		purple_buddy_icons_node_set_custom_icon(node, NULL, 0);
		purple_blist_remove_chat((PurpleChat *)node);
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
	} else if (mode == 5) {
		avatar_refresh(loop, conn, 571, fields);
		avatar_assert(conn->account, 571, avatar_a, sizeof(avatar_a) - 1);
		g_assert_cmpuint(count_requests("/avatar/slow"), ==, before + 1);
	} else {
		chat_titles_close(gc);
		gc = NULL;
		/* Drive the loop past the server reply after the real connection free. */
		wait_for(loop, check_never, NULL, 900);
	}
	if (gc != NULL)
		chat_titles_close(gc);
	g_free(fields);
	g_free(body);
	g_main_loop_unref(loop);
}

static gboolean
avatar_lp_processed(gpointer data)
{
	OpenVkConnection *conn = data;
	return count_requests("/nim") >= 2 && conn->chat_refresh_requests == NULL &&
	       conn->avatar_active == 0;
}

static void
avatar_lp_action(GMainLoop *loop, OpenVkConnection *conn, const gchar *action,
                 const gchar *fields)
{
	gchar *url = mock_http_url(server, "/nim");
	gchar *lp = g_strdup_printf(
	    "{\"response\":{\"server\":\"%s\",\"key\":\"test\",\"ts\":1}}", url);
	gchar *event = g_strdup_printf("{\"ts\":2,\"updates\":[[4,%u,0,2000000581,1700000000,"
	    "\"\",\"\",{\"from\":\"7\",\"source_act\":\"%s\"},0]]}",
	    g_random_int_range(800000, 900000), action);
	gchar *members = avatar_members(fields);

	mock_http_clear_captures(server);
	script_reset();
	script_add("getLongPollServer", NULL, NULL, lp, 0, -1);
	script_add("/nim", NULL, NULL, event, 0, 1);
	script_add("/nim", NULL, NULL, "{\"ts\":3,\"updates\":[]}", 500, -1);
	script_add("getConversationMembers", NULL, NULL, members, 0, -1);
	script_add("getById", NULL, NULL, "{\"response\":{\"items\":[]}}", 0, -1);
	avatar_script("/avatar/a", avatar_a, sizeof(avatar_a) - 1, 200, 0);
	avatar_script("/avatar/b", avatar_b, sizeof(avatar_b) - 1, 200, 0);
	openvk_longpoll_start(conn);
	g_assert(wait_for(loop, avatar_lp_processed, conn, 5000));
	g_assert_cmpuint(count_requests("getConversationMembers"), ==, 1);
	openvk_http_request_cancel_all(conn);
	openvk_longpoll_stop(conn);
	g_free(members);
	g_free(event);
	g_free(lp);
	g_free(url);
}

static void
avatar_longpoll(void)
{
	PurpleConnection *gc = connect_account("avatars-longpoll");
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *a = avatar_photo_fields("/avatar/a");
	gchar *b = avatar_photo_fields("/avatar/b");

	avatar_join(loop, conn, 581, "/avatar/a");
	avatar_lp_action(loop, conn, "chat_photo_update", b);
	avatar_assert(conn->account, 581, avatar_b, sizeof(avatar_b) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, 1);
	avatar_lp_action(loop, conn, "chat_photo_update", b);
	g_assert_cmpuint(count_requests("/avatar/"), ==, 0);
	/* Removal is authoritative even when the following members reply is partial. */
	avatar_lp_action(loop, conn, "chat_photo_remove", "\"state\":\"in\"");
	avatar_assert(conn->account, 581, NULL, 0);
	avatar_refresh(loop, conn, 581, a);
	purple_buddy_icons_node_set_custom_icon(PURPLE_BLIST_NODE(avatar_chat(conn->account, 581)),
	    g_memdup(avatar_b, sizeof(avatar_b) - 1), sizeof(avatar_b) - 1);
	avatar_lp_action(loop, conn, "chat_photo_remove", "\"state\":\"in\"");
	avatar_assert(conn->account, 581, avatar_b, sizeof(avatar_b) - 1);
	g_assert_cmpuint(count_requests("/avatar/"), ==, 0);
	g_free(a);
	g_free(b);
	chat_titles_close(gc);
	g_main_loop_unref(loop);
}

static gboolean
avatar_three_received(gpointer data)
{
	(void)data;
	return count_requests("/avatar/slow") >= 3;
}

static void
avatar_queue(gconstpointer data)
{
	gboolean logout = GPOINTER_TO_INT(data);
	PurpleConnection *gc = connect_account(logout ? "avatars-queue-logout" : "avatars-queue");
	OpenVkConnection *conn = gc->proto_data;
	GMainLoop *loop = g_main_loop_new(NULL, FALSE);
	gchar *fields = avatar_photo_fields("/avatar/slow");
	gchar *body = avatar_members(fields);
	gchar *url = mock_http_url(server, "/avatar/slow-user");
	cJSON *user = cJSON_CreateObject();
	gint i;

	mock_http_clear_captures(server);
	script_reset();
	script_add("getConversationMembers", NULL, NULL, body, 0, -1);
	script_add("getHistory", NULL, NULL, "{\"response\":{\"items\":[]}}", 0, -1);
	avatar_script("/avatar/slow", avatar_a, sizeof(avatar_a) - 1, 200, 700);
	cJSON_AddNumberToObject(user, "id", 777);
	cJSON_AddStringToObject(user, "photo_100", url);
	openvk_peer_show_buddy(conn, openvk_peer_cache_user(conn, user));
	cJSON_Delete(user);
	for (i = 591; i < 595; i++)
		openvk_chat_join(conn, gc, i);
	g_assert(wait_for(loop, avatar_three_received, NULL, 5000));
	wait_for(loop, check_never, NULL, 100);
	g_assert_cmpuint(count_requests("/avatar/slow"), ==, 3);
	g_assert_cmpuint(conn->avatar_active, ==, 3);
	g_assert_cmpuint(g_queue_get_length(conn->avatar_queue), ==, 2);
	if (logout) {
		chat_titles_close(gc);
		wait_for(loop, check_never, NULL, 800);
		g_assert_cmpuint(count_requests("/avatar/slow"), ==, 3);
	} else {
		g_assert(wait_for(loop, check_conn_idle, conn, 5000));
		g_assert_cmpuint(count_requests("/avatar/slow"), ==, 5);
		for (i = 591; i < 595; i++)
			avatar_assert(conn->account, i, avatar_a, sizeof(avatar_a) - 1);
		chat_titles_close(gc);
	}
	g_free(url);
	g_free(body);
	g_free(fields);
	g_main_loop_unref(loop);
}

/* Separate processes exercise real blist.xml and icon-cache persistence. */
static gint
avatar_restart_process(const gchar *stage, const gchar *profile)
{
	PurpleConnection *gc;
	OpenVkConnection *conn;
	GMainLoop *loop;
	PurpleBlistNode *node;
	gchar *cache = g_build_filename(profile, "icons", NULL);
	gchar *file = g_build_filename(profile, "local.gif", NULL);
	gchar *fields;
	static PurpleBlistUiOps blist_ops;

	g_log_set_always_fatal(G_LOG_FATAL_MASK);
	purple_util_set_user_dir(profile);
	purple_eventloop_set_ui_ops(&test_eventloop);
	purple_core_init("openvk-avatar-restart-test");
	/* Headless tests normally omit the UI ops that enable blist persistence. */
	purple_blist_set_ui_ops(&blist_ops);
	purple_set_blist(purple_blist_new());
	purple_buddy_icons_set_cache_dir(cache);
	server = mock_http_start();
	mock_http_set_responder(server, req_responder, NULL);
	api_base = mock_http_url(server, "/api.php");
	gc = connect_account("avatars-restart");
	conn = gc->proto_data;
	loop = g_main_loop_new(NULL, FALSE);
	purple_blist_load();
	if (strcmp(stage, "save") == 0) {
		avatar_join(loop, conn, 601, "/avatar/a");
		avatar_assert(conn->account, 601, avatar_a, sizeof(avatar_a) - 1);
	} else {
		node = PURPLE_BLIST_NODE(avatar_chat(conn->account, 601));
		avatar_assert(conn->account, 601, avatar_a, sizeof(avatar_a) - 1);
		g_assert_nonnull(purple_blist_node_get_string(node, "openvk-avatar-sha256"));
		fields = g_strdup_printf("\"photo_100\":\"%s\"",
		    purple_blist_node_get_string(node, "openvk-avatar-url"));
		avatar_refresh(loop, conn, 601, fields);
		g_assert_cmpuint(count_requests("/avatar/"), ==, 0);
		g_free(fields);
		g_assert(g_file_set_contents(file, avatar_b, sizeof(avatar_b) - 1, NULL));
		g_assert_nonnull(purple_buddy_icons_node_set_custom_icon_from_file(node, file));
		/* Same URL after a local change must discard ownership before the skip. */
		fields = g_strdup_printf("\"photo_100\":\"%s\"",
		    purple_blist_node_get_string(node, "openvk-avatar-url"));
		avatar_refresh(loop, conn, 601, fields);
		g_free(fields);
		g_assert_null(purple_blist_node_get_string(node, "openvk-avatar-sha256"));
		/* The user changes the saved server icon after Pidgin restarted. */
		fields = avatar_photo_fields("/avatar/b");
		avatar_refresh(loop, conn, 601, fields);
		avatar_refresh(loop, conn, 601, "\"photo\":null");
		avatar_assert(conn->account, 601, avatar_b, sizeof(avatar_b) - 1);
		g_assert_cmpuint(count_requests("/avatar/"), ==, 0);
		g_assert_null(purple_blist_node_get_string(node, "openvk-avatar-sha256"));
		g_free(fields);
	}
	if (purple_find_chat(gc, 601) != NULL)
		purple_conversation_destroy(purple_find_chat(gc, 601));
	close_account(gc);
	purple_connection_destroy(gc);
	/* Flush using libpurple's own serializer, not a test-made settings copy. */
	purple_blist_schedule_save();
	purple_blist_uninit();
	mock_http_stop(server);
	g_main_loop_unref(loop);
	g_free(api_base);
	g_free(file);
	g_free(cache);
	return 0;
}

static void
avatar_restart(void)
{
	gchar *profile = g_build_filename(avatar_profile, "restart", NULL);
	const gchar *stages[] = {"save", "load"};
	guint i;
	g_assert_cmpint(g_mkdir(profile, 0700), ==, 0);
	for (i = 0; i < G_N_ELEMENTS(stages); i++) {
		gchar *args[] = {(gchar *)test_executable, "--avatar-restart",
		                  (gchar *)stages[i], profile, NULL};
		gchar *output = NULL;
		gchar *errors = NULL;
		gint status;
		GError *error = NULL;
		g_assert(g_spawn_sync(NULL, args, NULL, 0, NULL, NULL, &output, &errors,
		                      &status, &error));
		g_assert_no_error(error);
		if (status != 0)
			g_test_message("restart %s: %s\n%s", stages[i], output, errors);
		g_assert_cmpint(status, ==, 0);
		g_free(output);
		g_free(errors);
	}
	g_free(profile);
}

static void
avatar_remove_test_dir(const gchar *path)
{
	GDir *dir = g_dir_open(path, 0, NULL);
	const gchar *name;
	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL) {
		gchar *child = g_build_filename(path, name, NULL);
		if (g_file_test(child, G_FILE_TEST_IS_DIR))
			avatar_remove_test_dir(child);
		else
			g_assert_cmpint(g_remove(child), ==, 0);
		g_free(child);
	}
	g_dir_close(dir);
	g_assert_cmpint(g_rmdir(path), ==, 0);
}

/* ------------------------------------------------------------------- main */

int
main(int argc, char **argv)
{
	gint result;
	guint i;

	if (argc == 4 && strcmp(argv[1], "--avatar-restart") == 0)
		return avatar_restart_process(argv[2], argv[3]);
	g_test_init(&argc, &argv, NULL);

	/*
	 * g_test_init() makes GLib warnings and criticals fatal; the local
	 * libpurple core itself emits criticals for global signals in the
	 * headless test harness (see tests/test-lifecycle.c).  Restore the
	 * default mask so that libpurple chatter does not fail the run.
	 */
	g_log_set_always_fatal(G_LOG_FATAL_MASK);

	purple_util_set_user_dir("/dev/null");
	purple_eventloop_set_ui_ops(&test_eventloop);
	purple_core_init("openvk-request-lifecycle-test");
	purple_set_blist(purple_blist_new());
	purple_debug_set_enabled(TRUE);
	avatar_profile = g_strdup_printf("/tmp/openvk-chat-avatars-test-%u", g_random_int());
	g_assert_cmpint(g_mkdir(avatar_profile, 0700), ==, 0);
	purple_buddy_icons_set_cache_dir(avatar_profile);
	test_executable = argv[0];

	server = mock_http_start();
	mock_http_set_responder(server, req_responder, NULL);
	api_base = mock_http_url(server, "/api.php");

	g_test_add_func("/requests/duplicate-join-converges",
	                req_duplicate_join_converges);
	g_test_add_func("/requests/reopen-after-close-before-history",
	                req_reopen_after_close_before_history);
	g_test_add_func("/requests/logout-mid-join", req_logout_mid_join);
	g_test_add_func("/requests/logout-mid-history", req_logout_mid_history);
	g_test_add_func("/requests/logout-mid-topic-refresh",
	                req_logout_mid_topic_refresh);
	g_test_add_func("/chat-titles/find-by-id-and-account",
	                chat_titles_find_by_id_and_account);
	g_test_add_func("/chat-titles/autoset-alias", chat_titles_autoset_alias);
	g_test_add_data_func("/chat-titles/join-new", NULL, chat_titles_join_registration);
	g_test_add_data_func("/chat-titles/join-saved", "57430", chat_titles_join_registration);
	g_test_add_data_func("/chat-titles/join-saved-prefixed", "#chat57430",
	                     chat_titles_join_registration);
	g_test_add_data_func("/chat-titles/join-saved-padded", "00057430",
	                     chat_titles_join_registration);
	g_test_add_data_func("/chat-titles/read-only", NULL, chat_titles_read_only_registration);
	g_test_add_data_func("/chat-titles/read-only-saved", GINT_TO_POINTER(1),
	                     chat_titles_read_only_registration);
	g_test_add_data_func("/chat-titles/auto-open", NULL, chat_titles_auto_open_registration);
	g_test_add_data_func("/chat-titles/auto-open-saved", GINT_TO_POINTER(1),
	                     chat_titles_auto_open_registration);
	g_test_add_func("/chat-titles/join-without-server-title",
	                chat_titles_join_without_server_title);
	g_test_add_func("/chat-titles/saved-without-alias", chat_titles_saved_without_alias);
	for (i = 0; i < G_N_ELEMENTS(title_cases); i++) {
		gchar *path = g_strdup_printf("/chat-titles/fallback-join/%s", title_cases[i].name);

		g_test_add_data_func(path, GUINT_TO_POINTER(i), chat_titles_fallback_join);
		g_free(path);
	}
	for (i = 0; i < G_N_ELEMENTS(fallback_open_cases); i++) {
		gchar *path = g_strdup_printf("/chat-titles/fallback-open/%s",
		                              fallback_open_cases[i].name);

		g_test_add_data_func(path, GUINT_TO_POINTER(i), chat_titles_fallback_open);
		g_free(path);
	}
	g_test_add_data_func("/chat-titles/refresh-saved", NULL, chat_titles_refresh_saved);
	g_test_add_data_func("/chat-titles/refresh-legacy", GINT_TO_POINTER(1),
	                     chat_titles_refresh_saved);
	g_test_add_data_func("/chat-titles/list-legacy", NULL, chat_titles_list_fallback);
	g_test_add_data_func("/chat-titles/list-keep-alias", GINT_TO_POINTER(1),
	                     chat_titles_list_fallback);

	g_test_add_data_func("/chat-id-topic/rename", NULL, chat_id_topic_rename);
	g_test_add_data_func("/chat-id-topic/rename-closed", GINT_TO_POINTER(1), chat_id_topic_rename);
	g_test_add_func("/chat-id-topic/reconnect", chat_id_topic_reconnect);

	g_test_add_func("/chat-avatars/list-updates", avatar_list_updates);
	g_test_add_func("/chat-avatars/identity", avatar_identity);
	g_test_add_func("/chat-avatars/local-override", avatar_local_override);
	g_test_add_func("/chat-avatars/disabled", avatar_disabled);
	g_test_add_func("/chat-avatars/errors", avatar_failures);
	g_test_add_data_func("/chat-avatars/auto-open", NULL, avatar_auto_readonly);
	g_test_add_data_func("/chat-avatars/read-only", GINT_TO_POINTER(1), avatar_auto_readonly);
	g_test_add_data_func("/chat-avatars/race-url", GUINT_TO_POINTER(0), avatar_races);
	g_test_add_data_func("/chat-avatars/race-remove", GUINT_TO_POINTER(1), avatar_races);
	g_test_add_data_func("/chat-avatars/race-local", GUINT_TO_POINTER(2), avatar_races);
	g_test_add_data_func("/chat-avatars/race-delete-node", GUINT_TO_POINTER(3), avatar_races);
	g_test_add_data_func("/chat-avatars/logout", GUINT_TO_POINTER(4), avatar_races);
	g_test_add_data_func("/chat-avatars/race-duplicate", GUINT_TO_POINTER(5), avatar_races);
	g_test_add_func("/chat-avatars/longpoll", avatar_longpoll);
	g_test_add_data_func("/chat-avatars/queue", NULL, avatar_queue);
	g_test_add_data_func("/chat-avatars/queue-logout", GINT_TO_POINTER(1), avatar_queue);
	g_test_add_func("/chat-avatars/restart-local-override", avatar_restart);

	result = g_test_run();

	mock_http_stop(server);
	g_free(api_base);
	avatar_remove_test_dir(avatar_profile);
	g_free(avatar_profile);
	return result;
}
