/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * Integration tests for the plugin paths a GUI client drives, against the
 * real libpurple 2.14.14 core, the real plugin sources, and a local
 * in-process mock server (tests/mock-http.c):
 *
 *  P2 (chat identity) — two OpenVK chats sharing the human title "Test"
 *      (chats #5 and #9) must map to two distinct PurpleConversation
 *      windows (#chat5/#chat9) with the title attached through
 *      purple_conversation_set_title(); messages routed for chat #9 must
 *      land in the window of chat #9, and a member-list update of #5
 *      must not alter #9.  The read-only (left) state of one chat must
 *      stay on that chat.
 *
 *  P3 (outgoing format) — Pidgin hands the prpl marked-up HTML.  The
 *      exact "message" parameter of every messages.send request must
 *      contain the plain-text conversion (purple_markup_html_to_xhtml()
 *      dest_plain): plain text, bold, italic, multiple fragments,
 *      newlines, links (with the URL suffix libpurple itself adds to
 *      plain text), entities, non-ASCII text.  The local chat window
 *      displays the same plain text, and entities are never escaped
 *      twice.
 *
 *  T2 (chat membership) — a self-kick long-poll event (code 4,
 *      source_act="chat_kick_user", source_mid == own id) switches the
 *      window to read-only (left flag, member list cleared);
 *      openvk_chat_send() then refuses without producing ANY request;
 *      a later chat_invite_user event restores membership and sending;
 *      repeated kicks leave a consistent state.
 *
 *  T3 (live own-message sync) — the own account receives every message
 *      it sent back through the long poll with the outbox flag set, no
 *      matter which client sent it.  The failures M4 exposed live in the
 *      outbox handling, so every scenario here drives the real long-poll
 *      pipeline of mock-http:
 *        A  a message typed in the web client, IM window open: appears
 *           once, rendered as the user's own outgoing text;
 *        B  same for an open group-chat window;
 *        C  messages of other users still arrive unchanged (no
 *           regression of the common path);
 *        D  a message sent from this Pidgin (IM and chat) is displayed
 *           once by the local echo and the follow-up long-poll echo
 *           adds no duplicate;
 *        R  the echo may even overtake the send response — the recorded
 *           random_id drops it before the seen table knows the id;
 *        E  a repeated delivery of one event stays one row;
 *        F  an own web message for a closed window is not swallowed:
 *           opening the conversation shows it from history;
 *        G  a message already loaded from history gains no duplicate
 *           from its long-poll event.
 *
 *  T3 own_random_ids lifetime (this suite) — the record of a send may
 *      outlive the send itself when the outcome stayed ambiguous:
 *        X  an active retry keeps the record, which never carries a
 *           deadline, and the retry reuses the same random_id;
 *        L  a garbled send answer (ambiguous terminal) leaves a bounded
 *           tombstone: the late echo of that send stays suppressed inside
 *           the window, without a duplicated row or a getById fetch;
 *        M  once the tombstone window closes, the random value is free:
 *           an independent web message that drew the same value shows
 *           up like any other outbox message, and the record is gone;
 *        N  a tombstone never suppresses a different peer;
 *        O  a verified server refusal drops the record at once;
 *        P  a burst of ambiguous outcomes cannot grow the table above
 *           OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT;
 *      The tombstone deadline is plain per-record data, so tests age a
 *      record by writing its deadline — no real 48-hour waiting and no
 *      global time hook.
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
#include <time.h>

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
#include <libpurple/util.h>
#include <libpurple/version.h>

#include "api.h"
#include "conversations.h"
#include "format.h"
#include "http.h"
#include "longpoll.h"
#include "messages.h"
#include "openvk.h"
#include "peers.h"
#include "prpl.h"

#include "mock-http.h"

#define SELF_ID 42LL

/* --------------------------------------------------------------- eventloop */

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
input_watch_cb(GIOChannel *source, GIOCondition condition, gpointer data)
{
    InputWatch *watch = data;
    PurpleInputCondition purple_condition = 0;

    (void)source;

    if (condition & G_IO_IN)
        purple_condition |= PURPLE_INPUT_READ;
    if (condition & G_IO_OUT)
        purple_condition |= PURPLE_INPUT_WRITE;
    if (purple_condition == 0)
        purple_condition = watch->condition;

    watch->function(watch->data, watch->fd, purple_condition);
    return TRUE;
}

static guint
test_input_add(gint fd, PurpleInputCondition condition,
               PurpleInputFunction function, gpointer data)
{
    GIOChannel *channel;
    InputWatch *watch;
    GIOCondition io_condition = 0;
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

/* Headless UI: interpret the actual write_conv payload with libpurple's
 * HTML-to-text parser, not the unrendered strings in conversation history. */
static void
ui_write(PurpleConversation *conv, const gchar *who, const gchar *alias,
         const gchar *markup, PurpleMessageFlags flags, time_t date)
{
    GPtrArray *rows = conv->ui_data;
    gchar *plain = NULL;

    (void)who;
    (void)alias;
    (void)flags;
    (void)date;
    if (rows == NULL) {
        rows = g_ptr_array_new_with_free_func(g_free);
        conv->ui_data = rows;
    }
    purple_markup_html_to_xhtml(markup, NULL, &plain);
    g_ptr_array_add(rows, plain);
}

static void
ui_destroy(PurpleConversation *conv)
{
    GPtrArray *rows = conv->ui_data;

    if (rows != NULL)
        g_ptr_array_free(rows, TRUE);
}

static guint
ui_count(PurpleConversation *conv, const gchar *plain)
{
    GPtrArray *rows = conv->ui_data;
    guint count = 0;
    guint i;

    for (i = 0; rows != NULL && i < rows->len; i++) {
        if (g_strcmp0(g_ptr_array_index(rows, i), plain) == 0)
            count++;
    }
    return count;
}

static PurpleConversationUiOps test_ui = {
    .write_conv = ui_write,
    .destroy_conversation = ui_destroy,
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
check_conn_idle(gpointer data)
{
    OpenVkConnection *conn = data;

    return conn->requests == NULL && conn->pending_sends == NULL;
}

/* ---------------------------------------------- mock server and API answers */

static MockHttpServer *server;
static gchar *api_base; /* http://127.0.0.1:<port>/api.php */
static gchar *lp_base; /* http://127.0.0.1:<port>/lp */

/* One scripted body per incoming request of that kind; oldest first. */
static GQueue *queue_members;   /* messages.getConversationMembers */
static GQueue *queue_lp;       /* long-poll answer bodies */
static GQueue *queue_send;      /* messages.send answer bodies */
static GQueue *queue_byid;      /* messages.getById answer bodies */
static GQueue *queue_history;   /* messages.getHistory answer bodies */
static guint send_delay_ms;     /* delay of messages.send answers */
static guint send_fail_next;    /* number of next messages.send requests that
                                  must fail on the transport level */

/* Chat #N where the account (42) and user 7 are members, title "Test". */
#define MEMBERS_IN_TEST \
    "{\"response\":{\"count\":2,\"items\":[" \
    "{\"member_id\":42,\"is_admin\":false,\"is_owner\":true}," \
    "{\"member_id\":7,\"is_admin\":true,\"is_owner\":false}]," \
    "\"chat_settings\":{\"title\":\"Test\",\"state\":\"in\"," \
    "\"members_count\":2},\"profiles\":[]}}"

/* Chat #N where only the account (42) remained. */
#define MEMBERS_IN_TEST_ONLY_SELF \
    "{\"response\":{\"count\":1,\"items\":[" \
    "{\"member_id\":42,\"is_admin\":false,\"is_owner\":true}]," \
    "\"chat_settings\":{\"title\":\"Test\",\"state\":\"in\"," \
    "\"members_count\":1},\"profiles\":[]}}"

/* Chat #N the account was kicked from: no member data, state "kicked". */
#define MEMBERS_KICKED_NO_ITEMS \
    "{\"response\":{\"count\":0,\"items\":[]," \
    "\"chat_settings\":{\"title\":\"Test\",\"state\":\"kicked\"," \
    "\"members_count\":0},\"profiles\":[]}}"

static void
queues_clear(void)
{
    if (queue_members != NULL)
        g_queue_free_full(queue_members, g_free);
    queue_members = NULL;
    if (queue_lp != NULL)
        g_queue_free_full(queue_lp, g_free);
    queue_lp = NULL;
    if (queue_send != NULL)
        g_queue_free_full(queue_send, g_free);
    queue_send = NULL;
    if (queue_byid != NULL)
        g_queue_free_full(queue_byid, g_free);
    queue_byid = NULL;
    if (queue_history != NULL)
        g_queue_free_full(queue_history, g_free);
    queue_history = NULL;
    send_delay_ms = 0;
    send_fail_next = 0;
}

static void
queue_members_push(const gchar *body)
{
    if (queue_members == NULL)
        queue_members = g_queue_new();
    g_queue_push_tail(queue_members, g_strdup(body));
}

static void
queue_lp_push(const gchar *body)
{
    if (queue_lp == NULL)
        queue_lp = g_queue_new();
    g_queue_push_tail(queue_lp, g_strdup(body));
}

/* Same as queue_lp_push() but takes ownership of a freshly built
 * body, so dynamic answers are not copied and leaked. */
static void
queue_lp_push_owned(gchar *body)
{
    if (queue_lp == NULL)
        queue_lp = g_queue_new();
    g_queue_push_tail(queue_lp, body);
}

static void
queue_send_push(const gchar *body)
{
    if (queue_send == NULL)
        queue_send = g_queue_new();
    g_queue_push_tail(queue_send, g_strdup(body));
}

/* Takes ownership of a freshly built messages.send body; the mock
 * writer frees it after responding. */
static void
queue_send_push_owned(gchar *body)
{
    if (queue_send == NULL)
        queue_send = g_queue_new();
    g_queue_push_tail(queue_send, body);
}

/* Takes ownership of a freshly built getById body; the mock writer
 * frees it after responding. */
static void
queue_byid_push_owned(gchar *body)
{
    if (queue_byid == NULL)
        queue_byid = g_queue_new();
    g_queue_push_tail(queue_byid, body);
}

/* Takes ownership of a freshly built getHistory body: the queue hands it
 * to the mock writer (owns_body), which frees it after responding. */
static void
queue_history_push_owned(gchar *body)
{
    if (queue_history == NULL)
        queue_history = g_queue_new();
    g_queue_push_tail(queue_history, body);
}

static const gchar *
queue_pop(GQueue **queue)
{
    if (*queue == NULL || g_queue_is_empty(*queue))
        return NULL;
    return g_queue_pop_head(*queue);
}

/* Queue bodies are freshly allocated; hand the ownership to the mock
 * writer so the responder does not leak.  A NULL body means the queue
 * ran dry and the caller supplies the static default instead. */
static const gchar *
queue_pop_owned(GQueue **queue, const gchar *fallback, gboolean *owned)
{
    const gchar *body = queue_pop(queue);

    if (body != NULL) {
        *owned = TRUE;
        return body;
    }
    *owned = FALSE;
    return fallback;
}

/*
 * Long-poll answer with a code-4 group-chat action message.  The event
 * vector layout matches what openvk_longpoll_parse_message() reads:
 * [code, message_id, flags, peer_id, ts, text, extra, attachments].
 */
static gchar *
lp_action_body(gint64 chat_id, const gchar *source_act)
{
    return g_strdup_printf(
        "{\"ts\":101,\"updates\":[[4,64001,8198,%lld,1700000000,"
        "\"\",\"\",{\"source_act\":\"%s\",\"source_mid\":42,"
        "\"from\":7}]]}",
        (long long)(2000000000LL + chat_id), source_act);
}

static void
sending_responder(const MockHttpRequest *request, MockHttpResponse *response,
                  gpointer user_data)
{
    const gchar *path = request->path;

    (void)user_data;

    response->action = MOCK_HTTP_ACTION_RESPOND;
    response->status = 200;
    response->body = "{}";
    response->body_len = 2;

    if (strstr(path, "/method/messages.getConversationMembers") != NULL) {
        response->body = queue_pop_owned(&queue_members, MEMBERS_IN_TEST,
                                        &response->owns_body);
        response->body_len = strlen(response->body);
        return;
    }

    if (strstr(path, "/method/messages.send") != NULL) {
        /* Simulate a dropped connection before any HTTP answer: the
         * plugin's fetch callback gets a transport error and resorts
         * to its retry backoff. */
        if (send_fail_next > 0) {
            send_fail_next--;
            response->action = MOCK_HTTP_ACTION_CLOSE;
            response->body = "";
            response->body_len = 0;
            return;
        }
        response->body = queue_pop_owned(&queue_send,
                                         "{\"response\":64001}",
                                         &response->owns_body);
        if (send_delay_ms > 0) {
            response->action = MOCK_HTTP_ACTION_DELAY_RESPOND;
            response->delay_ms = send_delay_ms;
        }
        response->body_len = strlen(response->body);
        return;
    }

    if (strstr(path, "/method/messages.getLongPollServer") != NULL) {
        static gchar body[512];

        g_snprintf(body, sizeof(body),
                   "{\"response\":{\"server\":\"%s\",\"key\":\"testkey\","
                   "\"ts\":100}}",
                   lp_base);
        response->body = body;
        response->body_len = strlen(body);
        return;
    }

    if (strstr(path, "/method/messages.getHistory") != NULL) {
        response->body = queue_pop_owned(&queue_history,
                                         "{\"response\":{\"count\":0,\"items\":[]}}",
                                         &response->owns_body);
        response->body_len = strlen(response->body);
        return;
    }

    if (strstr(path, "/method/messages.getById") != NULL) {
        response->body = queue_pop_owned(&queue_byid,
                                         "{\"response\":{\"count\":0,\"items\":[]}}",
                                         &response->owns_body);
        response->body_len = strlen(response->body);
        return;
    }

    if (strcmp(path, "/lp") == 0) {
        response->body = queue_pop_owned(&queue_lp,
                                         "{\"ts\":102,\"updates\":[]}",
                                         &response->owns_body);
        response->body_len = strlen(response->body);
        return;
    }

    /* Unknown API calls succeed with an empty response. */
}

/* ------------------------------------------------------------ capture utils */

static guint
count_requests_with_path(const gchar *needle)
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
count_send_requests(void)
{
    return count_requests_with_path("/method/messages.send");
}

static guint
count_lp_requests(void)
{
    guint total = mock_http_request_count(server);
    guint found = 0;
    guint i;

    for (i = 0; i < total; i++) {
        gchar *path = mock_http_get_request_path(server, i);

        if (path != NULL && strcmp(path, "/lp") == 0)
            found++;
        g_free(path);
    }
    return found;
}

/* The "message" parameter of the most recent messages.send request. */
static gchar *
last_send_message_param(void)
{
    guint total = mock_http_request_count(server);
    guint i;

    for (i = total; i > 0; i--) {
        guint index = i - 1;
        gchar *path = mock_http_get_request_path(server, index);

        if (path != NULL &&
            strstr(path, "/method/messages.send") != NULL) {
            gchar *value = mock_http_get_request_param(server, index,
                                                       "message");

            g_free(path);
            return value;
        }
        g_free(path);
    }
    return NULL;
}

/* ------------------------------------------------------ fake protocol plugin */

static PurplePluginProtocolInfo sending_prpl_info;
static OpenVkConnection *sending_conn;
static PurpleConnection *sending_gc;

static void
sending_login(PurpleAccount *account)
{
    PurpleConnection *gc = purple_account_get_connection(account);

    g_assert_nonnull(gc);

    sending_conn = openvk_connection_new(gc);
    g_assert_nonnull(sending_conn);

    sending_conn->user_id = SELF_ID;

    /* The real login flow fills these fields through openvk_auth_start()
     * (auth.c).  The stub pins them directly: nothing else must differ
     * from a production connection. */
    g_free(sending_conn->token);
    sending_conn->token = g_strdup("test-token");
    g_free(sending_conn->api_base);
    sending_conn->api_base = g_strdup(api_base);
    g_free(sending_conn->api_version);
    sending_conn->api_version = g_strdup(OPENVK_DEFAULT_API_VERSION);

    purple_signal_connect(purple_conversations_get_handle(),
                          "conversation-created", sending_conn,
                          PURPLE_CALLBACK(
                              openvk_messages_conversation_created),
                          sending_conn);
    purple_signal_connect(purple_conversations_get_handle(),
                          "deleting-conversation", sending_conn,
                          PURPLE_CALLBACK(
                              openvk_messages_conversation_deleted),
                          sending_conn);

    purple_connection_set_state(gc, PURPLE_CONNECTED);
}

static PurplePluginInfo sending_plugin_info = {
    .magic = PURPLE_PLUGIN_MAGIC,
    .major_version = PURPLE_MAJOR_VERSION,
    .minor_version = PURPLE_MINOR_VERSION,
    .type = PURPLE_PLUGIN_PROTOCOL,
    .ui_requirement = NULL,
    .flags = 0,
    .dependencies = NULL,
    .priority = PURPLE_PRIORITY_DEFAULT,
    .id = "prpl-sending",
    .name = "Sending integration test",
    .version = "0.1",
    .summary = "Sending integration test protocol",
    .description = "Drives the real OpenVK prpl callbacks.",
    .author = "moloo4ni",
    .homepage = "https://github.com/moloo4ni/openvk-purple",
    .load = NULL,
    .unload = NULL,
    .destroy = NULL,
    .ui_info = NULL,
    .extra_info = &sending_prpl_info,
    .prefs_info = NULL,
    .actions = NULL,
};

static PurplePlugin sending_plugin;

static void
sending_connected(void)
{
    PurpleAccount *account;

    /* One connection serves every integration test in this suite, like
     * the lifecycle test harness: a second purple_connection_new() on
     * the same account is rejected by libpurple, and re-registering
     * protocol plugins mid-run is not supported either.  Conversations
     * are destroyed by each test, the connection object stays. */
    if (sending_conn != NULL)
        return;

    memset(&sending_plugin, 0, sizeof(sending_plugin));
    sending_plugin.native_plugin = TRUE;
    sending_plugin.info = &sending_plugin_info;

    /* Everything except login/close is the plugin callback under test. */
    sending_prpl_info = openvk_prpl_info;
    sending_prpl_info.login = sending_login;
    sending_prpl_info.close = NULL;

    g_assert(purple_plugin_register(&sending_plugin));
    g_assert_nonnull(purple_find_prpl("prpl-sending"));

    account = purple_account_new("tester", "prpl-sending");
    purple_account_set_alias(account, "Tester");
    purple_account_set_password(account, "test-password");
    purple_accounts_add(account);

    purple_connection_new(account, FALSE, "test-password");

    sending_gc = purple_account_get_connection(account);
    g_assert_nonnull(sending_gc);
    g_assert_cmpint(purple_connection_get_state(sending_gc), ==,
                   PURPLE_CONNECTED);
    g_assert_nonnull(sending_conn);
    g_assert(purple_connection_get_protocol_data(sending_gc) ==
             sending_conn);
}

static void
sending_shutdown(void)
{
    if (sending_conn != NULL)
        openvk_connection_free(sending_conn);
    sending_conn = NULL;
    sending_gc = NULL;
}

/* Join a chat through the real join flow and wait until the plugin is
 * idle (join answer processed, history request done).  The long-poll
 * loop must NOT be running for the idle check to hold. */
static PurpleConversation *
join_chat_and_wait(GMainLoop *loop, gint chat_id)
{
    PurpleConversation *conv;

    openvk_chat_join(sending_conn, sending_gc, chat_id);

    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    conv = purple_find_chat(sending_gc, chat_id);
    if (conv == NULL) {
        guint i;
        guint total = mock_http_request_count(server);

        g_printerr("JOIN FAILED chat=%d captures=%u api_base=%s\n",
                   (gint)chat_id, total, sending_conn->api_base);
        for (i = 0; i < total; i++) {
            gchar *path = mock_http_get_request_path(server, i);

            g_printerr("  capture[%u] path=%s\n", i, path);
            g_free(path);
        }
    }
    g_assert_nonnull(conv);
    return conv;
}

/* --------------------------------------------------------- per-state checks */

typedef struct {
    PurpleConvChat *chat;
    gboolean want_left;
} ChatLeftCheck;

static gboolean
check_chat_left_state(gpointer data)
{
    ChatLeftCheck *check = data;

    if (purple_conv_chat_has_left(check->chat) != check->want_left)
        return FALSE;
    if (check->want_left)
        return g_list_length(purple_conv_chat_get_users(check->chat)) == 0;
    return g_list_length(purple_conv_chat_get_users(check->chat)) == 2;
}

typedef struct {
    guint seen_before;
    guint want_more;
} LpRequestCheck;

static gboolean
check_lp_requests(gpointer data)
{
    LpRequestCheck *check = data;

    return count_lp_requests() >= check->seen_before + check->want_more;
}

static gboolean
check_never(gpointer data)
{
    (void)data;
    return FALSE;
}


/* ------------------------------------------------------------------- tests */

/* P2 unit level: the window name derives from the chat id only. */
static void
p2_internal_name(void)
{
    gchar *name;

    name = openvk_chat_internal_name(5);
    g_assert_cmpstr(name, ==, "#chat5");
    g_free(name);

    name = openvk_chat_internal_name(9);
    g_assert_cmpstr(name, ==, "#chat9");
    g_free(name);

    /* Degenerate ids fall back to a harmless prefix. */
    name = openvk_chat_internal_name(0);
    g_assert_cmpstr(name, ==, "#chat");
    g_free(name);

    name = openvk_chat_internal_name(-3);
    g_assert_cmpstr(name, ==, "#chat");
    g_free(name);
}

/* Search the conversation history for an exact text match, skipping the
 * log-keeper notes libpurple itself appends to the history in tests
 * without a UI logger. */
static gboolean
history_contains(PurpleConversation *conv, const gchar *text)
{
    GList *history = purple_conversation_get_message_history(conv);
    GList *cursor;

    for (cursor = history; cursor != NULL; cursor = cursor->next) {
        PurpleConvMessage *message = cursor->data;

        if (message != NULL && message->what != NULL &&
            strcmp(message->what, text) == 0)
            return TRUE;
    }
    return FALSE;
}

/* P2 scenario A: chats #5 and #9 with the same title "Test". */
static void
p2_same_title_two_windows(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv5;
    PurpleConversation *conv9;
    PurpleConvChat *chat5;
    PurpleConvChat *chat9;
    GList *users;

    sending_connected();
    queues_clear();

    /* The join answers for both chats carry the same human title. */
    queue_members_push(MEMBERS_IN_TEST);
    queue_members_push(MEMBERS_IN_TEST);
    /* A later refresh of #5 with a shortened member list. */
    queue_members_push(MEMBERS_IN_TEST_ONLY_SELF);

    conv5 = join_chat_and_wait(loop, 5);

    /* Scenario A: the second join has the same title and must NOT be
     * routed into the window of chat #5. */
    conv9 = join_chat_and_wait(loop, 9);

    g_assert_nonnull(conv5);
    g_assert_nonnull(conv9);
    g_assert(conv5 != conv9);

    /* Both windows are found back by chat id, the way messages are
     * routed and the way history requests identify them. */
    g_assert(purple_find_chat(sending_gc, 5) == conv5);
    g_assert(purple_find_chat(sending_gc, 9) == conv9);

    /* The internal conversation names are unique... */
    g_assert_cmpstr(purple_conversation_get_name(conv5), ==, "#chat5");
    g_assert_cmpstr(purple_conversation_get_name(conv9), ==, "#chat9");

    /* ... while both windows carry the same human title. */
    g_assert_cmpstr(purple_conversation_get_title(conv5), ==, "Test");
    g_assert_cmpstr(purple_conversation_get_title(conv9), ==, "Test");

    chat5 = purple_conversation_get_chat_data(conv5);
    chat9 = purple_conversation_get_chat_data(conv9);
    g_assert_cmpint(purple_conv_chat_get_id(chat5), ==, 5);
    g_assert_cmpint(purple_conv_chat_get_id(chat9), ==, 9);
    g_assert(!purple_conv_chat_has_left(chat5));
    g_assert(!purple_conv_chat_has_left(chat9));

    /* Member lists are per-conversation. */
    users = purple_conv_chat_get_users(chat5);
    g_assert_cmpint(g_list_length(users), ==, 2);
    users = purple_conv_chat_get_users(chat9);
    g_assert_cmpint(g_list_length(users), ==, 2);

    /* A member-list update of #5 (user 7 left) must not alter #9. */
    openvk_chat_refresh(sending_conn, 5);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    g_assert_cmpint(
        g_list_length(purple_conv_chat_get_users(chat5)), ==, 1);
    g_assert_cmpint(
        g_list_length(purple_conv_chat_get_users(chat9)), ==, 2);

    /* Message routing follows the chat id, not the shared title. */
    serv_got_chat_in(sending_gc, 9, "u7", PURPLE_MESSAGE_RECV,
                     "hello nine", time(NULL));
    serv_got_chat_in(sending_gc, 5, "u7", PURPLE_MESSAGE_RECV,
                     "hello five", time(NULL));

    g_assert(history_contains(conv9, "hello nine"));
    g_assert(!history_contains(conv5, "hello nine"));
    g_assert(history_contains(conv5, "hello five"));
    g_assert(!history_contains(conv9, "hello five"));

    purple_conversation_destroy(conv5);
    purple_conversation_destroy(conv9);
    g_main_loop_unref(loop);
}

/* P2 scenario B: the read-only state of one chat stays on that chat. */
static void
p2_read_only_not_inherited(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv5;
    PurpleConversation *conv9;
    PurpleConvChat *chat5;

    sending_connected();
    queues_clear();

    queue_members_push(MEMBERS_IN_TEST);
    queue_members_push(MEMBERS_IN_TEST);

    conv5 = join_chat_and_wait(loop, 5);
    chat5 = purple_conversation_get_chat_data(conv5);
    g_assert(!purple_conv_chat_has_left(chat5));

    /* Chat #5 got closed on the server: the window turns read-only. */
    openvk_chat_mark_self_left(sending_conn, 5);
    g_assert(purple_conv_chat_has_left(chat5));

    /* Chat #9 shares the title "Test".  Opening it as a member must not
     * inherit the left flag of chat #5. */
    conv9 = join_chat_and_wait(loop, 9);
    {
        PurpleConvChat *chat9 = purple_conversation_get_chat_data(conv9);

        g_assert_cmpstr(purple_conversation_get_name(conv9), ==, "#chat9");
        g_assert_cmpstr(purple_conversation_get_title(conv9), ==, "Test");
        g_assert(!purple_conv_chat_has_left(chat9));
    }
    /* And chat #5 keeps its own state. */
    g_assert(purple_conv_chat_has_left(chat5));

    /* The read-only state of #9 does not flow back onto #5 either: close
     * the #9 window and let the server say the account is not a member
     * there anymore. */
    purple_conversation_destroy(conv9);
    openvk_chat_open_read_only(sending_conn, 9);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));
    {
        PurpleConversation *reopened = purple_find_chat(sending_gc, 9);
        PurpleConvChat *chat9;

        g_assert_nonnull(reopened);
        chat9 = purple_conversation_get_chat_data(reopened);
        g_assert_cmpstr(purple_conversation_get_name(reopened), ==,
                        "#chat9");
        g_assert_cmpstr(purple_conversation_get_title(reopened), ==,
                        "Test");
        g_assert(purple_conv_chat_has_left(chat9));

        /* The two chats still have distinct identities. */
        g_assert_cmpint(purple_conv_chat_get_id(chat9), ==, 9);
        g_assert_cmpint(purple_conv_chat_get_id(chat5), ==, 5);
        g_assert(purple_conv_chat_has_left(chat5));

        purple_conversation_destroy(reopened);
    }

    purple_conversation_destroy(conv5);
    g_main_loop_unref(loop);
}

/*
 * P3: the outgoing conversion matrix, run through the REAL prpl entry
 * points (openvk_send_im / openvk_chat_send) against the mock API.  The
 * assertion reads back the "message" parameter of the messages.send
 * request the server actually received.
 */
static const struct {
    const gchar *markup; /* what Pidgin hands the prpl */
    const gchar *plain;  /* what OpenVK must receive */
} outgoing_matrix[] = {
    {"hello", "hello"},
    {"<b>bold text</b>", "bold text"},
    {"<i>italic text</i>", "italic text"},
    {"one <b>two</b> three <i>four</i> five", "one two three four five"},
    {"line1<br>line2", "line1\nline2"},
    /* libpurple's own plain destination appends the URL of a link whose
     * text differs from the target; that IS the plain text OpenVK
     * should receive. */
    {"<a href=\"https://example.com/x\">docs</a>",
     "docs <https://example.com/x>"},
    {"a &amp; b &lt;int&gt;", "a & b <int>"},
    /* Entities must not be escaped twice on the way out. */
    {"&amp;lt;", "&lt;"},
    /* Non-ASCII round-trips through the URL encoding of the query. */
    {"Привет <b>мир</b>!", "Привет мир!"},
    {"<b>жирный</b> и <i>курсив</i>", "жирный и курсив"},
};

static void
p3_matrix_im(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    guint i;

    sending_connected();
    queues_clear();

    for (i = 0; i < G_N_ELEMENTS(outgoing_matrix); i++) {
        gint status;
        gchar *message;

        status = sending_prpl_info.send_im(sending_gc, "u7",
                                           outgoing_matrix[i].markup,
                                           PURPLE_MESSAGE_SEND);
        g_assert_cmpint(status, ==, 1);

        g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

        message = last_send_message_param();
        g_assert_nonnull(message);
        g_assert_cmpstr(message, ==, outgoing_matrix[i].plain);
        g_free(message);
    }

    g_main_loop_unref(loop);
}

static void
p3_matrix_chat(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    guint i;

    sending_connected();
    queues_clear();

    queue_members_push(MEMBERS_IN_TEST);
    conv = join_chat_and_wait(loop, 5);

    for (i = 0; i < G_N_ELEMENTS(outgoing_matrix); i++) {
        gint status;
        gchar *message;

        /* Distinct sends receive distinct server IDs, as in the real API. */
        queue_send_push_owned(g_strdup_printf("{\"response\":%u}", 64010 + i));
        status = sending_prpl_info.chat_send(sending_gc, 5,
                                             outgoing_matrix[i].markup,
                                             PURPLE_MESSAGE_SEND);
        g_assert_cmpint(status, ==, 1);

        g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

        message = last_send_message_param();
        g_assert_nonnull(message);
        g_assert_cmpstr(message, ==, outgoing_matrix[i].plain);
        g_free(message);

        /* The local window shows the same plain text, never the markup
         * or a double-escaped entity. */
        g_assert_cmpuint(ui_count(conv, outgoing_matrix[i].plain), ==, 1);
        if (strchr(outgoing_matrix[i].markup, '<') != NULL)
            g_assert_cmpuint(ui_count(conv, outgoing_matrix[i].markup), ==, 0);
    }

    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/* P3 unit level: degenerate inputs to the converter itself. */
static void
p3_degenerate_input(void)
{
    gchar *out;

    out = openvk_format_outgoing_plain(NULL);
    g_assert_cmpstr(out, ==, "");
    g_free(out);

    out = openvk_format_outgoing_plain("");
    g_assert_cmpstr(out, ==, "");
    g_free(out);

    /* Broken markup degrades to its text content, never to an error or
     * to the raw markup of the whole string. */
    out = openvk_format_outgoing_plain("<b>unclosed");
    g_assert_cmpstr(out, ==, "unclosed");
    g_free(out);

    /* A markup-only string carries no text, so nothing goes on the wire
     * except the separator the converter emits for the newline-free
     * input. */
    out = openvk_format_outgoing_plain("<b>");
    g_assert_cmpstr(out, ==, "");
    g_free(out);
}

/*
 * T2: the whole kick/block/invite cycle through the real long-poll
 * pipeline and the real send path.
 */
static void
t2_membership_kick_cycle(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvChat *chat;
    ChatLeftCheck state;
    LpRequestCheck lp_wait;
    gint status;
    guint sends_before;
    guint lp_before;

    sending_connected();
    queues_clear();

    queue_members_push(MEMBERS_IN_TEST);

    conv = join_chat_and_wait(loop, 7);
    chat = purple_conversation_get_chat_data(conv);

    g_assert_cmpint(g_list_length(purple_conv_chat_get_users(chat)), ==, 2);
    g_assert(!purple_conv_chat_has_left(chat));

    /* Start the long-poll loop against the mock server. */
    openvk_longpoll_start(sending_conn);
    lp_before = count_lp_requests();
    lp_wait.seen_before = lp_before;
    lp_wait.want_more = 1;
    g_assert(wait_for(loop, check_lp_requests, &lp_wait, 15000));

    /* Self-kick for chat #7: source_mid == own id (42). */
    queue_lp_push_owned(lp_action_body(7, "chat_kick_user"));
    queue_members_push(MEMBERS_KICKED_NO_ITEMS);

    state.chat = chat;
    state.want_left = TRUE;
    g_assert(wait_for(loop, check_chat_left_state, &state, 20000));

    /* The window keeps its identity while read-only. */
    g_assert(purple_find_chat(sending_gc, 7) == conv);
    g_assert_cmpstr(purple_conversation_get_name(conv), ==, "#chat7");

    /* Sending from a kicked chat must not produce a request at all. */
    sends_before = count_send_requests();
    status = sending_prpl_info.chat_send(sending_gc, 7,
                                        "<b>must not</b> leave",
                                        PURPLE_MESSAGE_SEND);
    g_assert_cmpint(status, ==, -1);
    g_assert_cmpuint(count_send_requests(), ==, sends_before);

    /* Invite self back: membership and the member list are restored. */
    queue_lp_push_owned(lp_action_body(7, "chat_invite_user"));
    queue_members_push(MEMBERS_IN_TEST);

    state.chat = chat;
    state.want_left = FALSE;
    g_assert(wait_for(loop, check_chat_left_state, &state, 20000));

    /* Sending works again and converts the markup. */
    sends_before = count_send_requests();
    status = sending_prpl_info.chat_send(sending_gc, 7, "<b>still</b> here",
                                        PURPLE_MESSAGE_SEND);
    g_assert_cmpint(status, ==, 1);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));
    g_assert_cmpuint(count_send_requests(), ==, sends_before + 1);
    {
        gchar *message = last_send_message_param();

        g_assert_cmpstr(message, ==, "still here");
        g_free(message);
    }

    /* A repeated kick must switch the window back consistently. */
    queue_lp_push_owned(lp_action_body(7, "chat_kick_user"));
    queue_members_push(MEMBERS_KICKED_NO_ITEMS);

    state.chat = chat;
    state.want_left = TRUE;
    g_assert(wait_for(loop, check_chat_left_state, &state, 20000));

    sends_before = count_send_requests();
    status = sending_prpl_info.chat_send(sending_gc, 7, "again",
                                        PURPLE_MESSAGE_SEND);
    g_assert_cmpint(status, ==, -1);
    g_assert_cmpuint(count_send_requests(), ==, sends_before);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));

    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/* ------------------------------------------------------------ T3 helpers */

/*
 * Long-poll answer carrying one event 4.  The vector layout matches the
 * production format openvk-im emits for the protocol version and mode
 * flags the plugin requests:
 * [code, message_id, flags, peer_id, ts, "", text, attachments, random_id].
 */
static gchar *
lp_message_body(gint64 message_id, gint64 flags, gint64 peer_id,
                const gchar *text, gint64 from_id, gint64 random_id)
{
    return g_strdup_printf(
        "{\"ts\":102,\"updates\":[[4,%lld,%lld,%lld,1700002100,\"\","
        "\"%s\",{\"from\":%lld,\"conversation_message_id\":%lld},%lld]]}",
        (long long)message_id, (long long)flags, (long long)peer_id, text,
        (long long)from_id, (long long)message_id, (long long)random_id);
}

/* messages.getById answer with one full message object. */
static gchar *
byid_body(gint64 message_id, gint64 peer_id, gint64 from_id, gboolean out,
          const gchar *text)
{
    return g_strdup_printf(
        "{\"response\":{\"count\":1,\"items\":[{\"id\":%lld,"
        "\"peer_id\":%lld,\"from_id\":%lld,\"out\":%d,\"date\":1700002100,"
        "\"text\":\"%s\",\"conversation_message_id\":%lld}]}}",
        (long long)message_id, (long long)peer_id, (long long)from_id,
        out ? 1 : 0, text, (long long)message_id);
}

/* messages.getHistory answer with one full message object as its item. */
static gchar *
history_body(gint64 message_id, gint64 peer_id, gint64 from_id, gboolean out,
             const gchar *text)
{
    return g_strdup_printf(
        "{\"response\":{\"count\":1,\"items\":[{\"id\":%lld,"
        "\"peer_id\":%lld,\"from_id\":%lld,\"out\":%d,\"date\":1700002000,"
        "\"text\":\"%s\",\"conversation_message_id\":%lld}],\"profiles\":[],"
        "\"groups\":[]}}",
        (long long)message_id, (long long)peer_id, (long long)from_id,
        out ? 1 : 0, text, (long long)message_id);
}

/* Number of history records of the conversation with the exact text. */
static guint
history_count(PurpleConversation *conv, const gchar *text)
{
    GList *history = purple_conversation_get_message_history(conv);
    GList *cursor;
    guint count = 0;

    for (cursor = history; cursor != NULL; cursor = cursor->next) {
        PurpleConvMessage *message = cursor->data;

        if (message != NULL && message->what != NULL &&
            strcmp(message->what, text) == 0)
            count++;
    }
    return count;
}

typedef struct {
    PurpleConversation *conv;
    const gchar *text;
    guint want_at_least;
} HistoryCheck;

static gboolean
check_history_count(gpointer data)
{
    HistoryCheck *check = data;

    return history_count(check->conv, check->text) >= check->want_at_least;
}

/* Number of history records whose text CONTAINS the needle (the history
 * loader prefixes the sender alias, exact text is not comparable). */
static guint
history_count_contains(PurpleConversation *conv, const gchar *needle)
{
    GList *history = purple_conversation_get_message_history(conv);
    GList *cursor;
    guint count = 0;

    for (cursor = history; cursor != NULL; cursor = cursor->next) {
        PurpleConvMessage *message = cursor->data;

        if (message != NULL && message->what != NULL &&
            strstr(message->what, needle) != NULL)
            count++;
    }
    return count;
}

typedef struct {
    PurpleConversation *conv;
    const gchar *needle;
    guint want_at_least;
} HistoryContainsCheck;

static gboolean
check_history_contains(gpointer data)
{
    HistoryContainsCheck *check = data;

    return history_count_contains(check->conv, check->needle) >=
           check->want_at_least;
}

/* Flags of the first record with this exact text (0 when absent). */
static PurpleMessageFlags
message_flags_of(PurpleConversation *conv, const gchar *text)
{
    GList *history = purple_conversation_get_message_history(conv);
    GList *cursor;

    for (cursor = history; cursor != NULL; cursor = cursor->next) {
        PurpleConvMessage *message = cursor->data;

        if (message != NULL && message->what != NULL &&
            strcmp(message->what, text) == 0)
            return purple_conversation_message_get_flags(message);
    }
    return 0;
}

static gboolean
check_no_pending_sends(gpointer data)
{
    return ((OpenVkConnection *)data)->pending_sends == NULL;
}

/*
 * The "message" parameter of the most recent messages.send is used by p3;
 * T3 needs the random_id the plugin generated to build a faithful echo.
 */
static gchar *
last_send_request_param(const gchar *name)
{
    guint total = mock_http_request_count(server);
    guint i;

    for (i = total; i > 0; i--) {
        guint index = i - 1;
        gchar *path = mock_http_get_request_path(server, index);

        if (path != NULL &&
            strstr(path, "/method/messages.send") != NULL) {
            gchar *value = mock_http_get_request_param(server, index, name);

            g_free(path);
            return value;
        }
        g_free(path);
    }
    return NULL;
}

typedef struct {
    guint want_at_least;
} RequestCountCheck;

static gboolean
check_send_requests(gpointer data)
{
    return count_send_requests() >= ((RequestCountCheck *)data)->want_at_least;
}

/*
 * Start the real long-poll loop.  Bodies queued in queue_lp answer the
 * requests in order; a body pushed before the start is delivered by the
 * very first long-poll request.
 */
static void
lp_start_and_wait_first(GMainLoop *loop, LpRequestCheck *lp_wait)
{
    openvk_longpoll_start(sending_conn);
    lp_wait->seen_before = 0;
    lp_wait->want_more = 1;
    g_assert(wait_for(loop, check_lp_requests, lp_wait, 15000));
}

/* --------------------------------------------------------------- T3 tests */

/*
 * T3 A: a message the account sent in the web interface while the IM
 * window in Pidgin stays open.  The long poll returns it with the
 * outbox flag, but nothing of this Pidgin instance saw it before.  It
 * must appear in the open window exactly once, rendered as the user's
 * own outgoing text.
 */
static void
t3_web_own_im_open_window(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    HistoryCheck shown;
    LpRequestCheck lp_wait;
    PurpleMessageFlags flags;

    sending_connected();
    queues_clear();

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    g_assert_nonnull(purple_conversation_get_im_data(conv));

    /* The creation history request must finish before the event. */
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    queue_byid_push_owned(byid_body(64100, 7, SELF_ID, TRUE, "written on the web"));
    queue_lp_push_owned(lp_message_body(64100, 2, 7, "written on the web",
                                  SELF_ID, 555000111));

    lp_start_and_wait_first(loop, &lp_wait);

    shown.conv = conv;
    shown.text = "written on the web";
    shown.want_at_least = 1;
    g_assert(wait_for(loop, check_history_count, &shown, 15000));
    g_assert_cmpuint(history_count(conv, "written on the web"), ==, 1);

    flags = message_flags_of(conv, "written on the web");
    g_assert(flags & PURPLE_MESSAGE_SEND);
    g_assert(!(flags & PURPLE_MESSAGE_RECV));

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 B: same scenario for an open group-chat window.  The own message
 * from the web client must land in the window of that chat, once.
 */
static void
t3_web_own_chat_open_window(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    HistoryCheck shown;
    LpRequestCheck lp_wait;
    PurpleMessageFlags flags;

    sending_connected();
    queues_clear();

    queue_members_push(MEMBERS_IN_TEST);
    conv = join_chat_and_wait(loop, 5);
    g_assert_nonnull(conv);

    queue_byid_push_owned(byid_body(64101, 2000000005LL, SELF_ID, TRUE,
                              "web into the chat"));
    queue_lp_push_owned(lp_message_body(64101, 18, 2000000005LL,
                                  "web into the chat", SELF_ID, 555000222));

    lp_start_and_wait_first(loop, &lp_wait);

    shown.conv = conv;
    shown.text = "web into the chat";
    shown.want_at_least = 1;
    g_assert(wait_for(loop, check_history_count, &shown, 15000));
    g_assert_cmpuint(history_count(conv, "web into the chat"), ==, 1);

    /* serv_got_chat_in recognizes the self chat member and renders it
     * as an own outgoing message. */
    flags = message_flags_of(conv, "web into the chat");
    g_assert(flags & PURPLE_MESSAGE_SEND);
    g_assert(!(flags & PURPLE_MESSAGE_RECV));

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 C: the incoming routes keep working after the outbox fix: a
 * personal and a chat message from another user arrive through the
 * long poll and render as received.
 */
static void
t3_incoming_still_arrive(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *im_conv;
    PurpleConversation *chat_conv;
    HistoryCheck shown;
    LpRequestCheck lp_wait;
    PurpleMessageFlags flags;

    sending_connected();
    queues_clear();

    im_conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                      sending_conn->account, "u7");
    g_assert_nonnull(im_conv);
    queue_members_push(MEMBERS_IN_TEST);
    chat_conv = join_chat_and_wait(loop, 5);
    g_assert_nonnull(chat_conv);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    queue_byid_push_owned(byid_body(64102, 7, 7, FALSE, "hi from bob"));
    queue_lp_push_owned(lp_message_body(64102, 1, 7, "hi from bob", 7,
                                  555000333));
    queue_byid_push_owned(byid_body(64103, 2000000005LL, 7, FALSE,
                              "hi from bob in chat"));
    queue_lp_push_owned(lp_message_body(64103, 17, 2000000005LL,
                              "hi from bob in chat", 7, 555000334));

    lp_start_and_wait_first(loop, &lp_wait);

    shown.conv = im_conv;
    shown.text = "hi from bob";
    shown.want_at_least = 1;
    g_assert(wait_for(loop, check_history_count, &shown, 15000));

    shown.conv = chat_conv;
    shown.text = "hi from bob in chat";
    g_assert(wait_for(loop, check_history_count, &shown, 15000));

    g_assert_cmpuint(history_count(im_conv, "hi from bob"), ==, 1);
    g_assert_cmpuint(history_count(chat_conv, "hi from bob in chat"), ==,
                    1);

    flags = message_flags_of(im_conv, "hi from bob");
    g_assert(flags & PURPLE_MESSAGE_RECV);
    flags = message_flags_of(chat_conv, "hi from bob in chat");
    g_assert(flags & PURPLE_MESSAGE_RECV);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(im_conv);
    purple_conversation_destroy(chat_conv);
    g_main_loop_unref(loop);
}

/*
 * T3 D (IM): a message sent from this Pidgin instance is displayed by
 * libpurple's own local echo when it is typed.  The follow-up
 * long-poll echo of that send must not add a second row.
 */
static void
t3_plugin_send_no_echo_dup_im(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    LpRequestCheck lp_wait;
    guint byid_base;
    gchar *rid;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* Send through the same UI path Pidgin uses. */
    purple_conv_im_send(im, "typed in pidgin");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(history_count(conv, "typed in pidgin"), ==, 1);

    rid = last_send_request_param("random_id");
    g_assert_nonnull(rid);

    /* The server echoes the same send back (outbox flag, the plugin's own
     * random_id and message id). */
    queue_lp_push_owned(lp_message_body(64001, 2, 7, "typed in pidgin",
                                  SELF_ID, g_ascii_strtoll(rid, NULL, 10)));
    g_free(rid);

    lp_start_and_wait_first(loop, &lp_wait);

    g_assert_cmpuint(history_count(conv, "typed in pidgin"), ==, 1);
    /* The echo of an own send is dropped before any messages.getById
     * request. */
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 0);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 D (chat): same for a group chat, where the local echo is written
 * by the plugin's own send callback.
 */
static void
t3_plugin_send_no_echo_dup_chat(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvChat *chat;
    LpRequestCheck lp_wait;
    guint byid_base;
    gchar *rid;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    queue_members_push(MEMBERS_IN_TEST);
    conv = join_chat_and_wait(loop, 5);
    chat = purple_conversation_get_chat_data(conv);
    g_assert_nonnull(chat);

    purple_conv_chat_send(chat, "typed in chat pidgin");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(history_count(conv, "typed in chat pidgin"), ==, 1);

    rid = last_send_request_param("random_id");
    g_assert_nonnull(rid);

    queue_lp_push_owned(lp_message_body(64001, 18, 2000000005LL,
                                  "typed in chat pidgin", SELF_ID,
                                  g_ascii_strtoll(rid, NULL, 10)));
    g_free(rid);

    lp_start_and_wait_first(loop, &lp_wait);

    g_assert_cmpuint(history_count(conv, "typed in chat pidgin"), ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 0);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 R: the long-poll echo can overtake the handling of the send
 * response itself.  The random_id recorded when the send was issued
 * must drop that echo even while the seen table does not know the
 * message id yet.
 */
static void
t3_inflight_echo_dropped_by_random_id(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    LpRequestCheck lp_wait;
    RequestCountCheck sends;
    guint byid_base;
    gchar *rid;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* A fresh message id no earlier test used, so the seen table cannot
     * know it when the echo arrives. */
    queue_send_push("{\"response\":65003}");

    /* The send response is delayed far beyond the long-poll echo. */
    send_delay_ms = 1500;
    purple_conv_im_send(im, "racy one");

    g_assert_cmpuint(history_count(conv, "racy one"), ==, 1);

    sends.want_at_least = count_send_requests() + 1;
    g_assert(wait_for(loop, check_send_requests, &sends, 15000));
    rid = last_send_request_param("random_id");
    g_assert_nonnull(rid);

    /* An early update makes the next long-poll request come fast. */
    queue_lp_push("{\"ts\":102,\"updates\":[[8,7,0]]}");
    queue_lp_push_owned(lp_message_body(65003, 2, 7, "racy one", SELF_ID,
                                  g_ascii_strtoll(rid, NULL, 10)));
    g_free(rid);

    lp_start_and_wait_first(loop, &lp_wait);
    lp_wait.seen_before = count_lp_requests();
    lp_wait.want_more = 1;
    g_assert(wait_for(loop, check_lp_requests, &lp_wait, 15000));

    /* The echo never becomes a second row... */
    g_assert_cmpuint(history_count(conv, "racy one"), ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 0);

    /* ...not even when the send response finally lands. */
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(history_count(conv, "racy one"), ==, 1);

    send_delay_ms = 0;
    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 E: the server may deliver the same event twice.  Only one row may
 * appear, and the second delivery must be dropped before a redundant
 * messages.getById fetch.
 */
static void
t3_repeated_event_single_display(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    HistoryCheck shown;
    LpRequestCheck lp_wait;
    guint byid_base;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    queue_byid_push_owned(byid_body(64200, 7, SELF_ID, TRUE, "repeat me"));
    queue_byid_push_owned(byid_body(64200, 7, SELF_ID, TRUE, "repeat me"));
    queue_lp_push_owned(lp_message_body(64200, 2, 7, "repeat me", SELF_ID,
                                  555000444));
    queue_lp_push_owned(lp_message_body(64200, 2, 7, "repeat me", SELF_ID,
                                  555000444));

    lp_start_and_wait_first(loop, &lp_wait);

    shown.conv = conv;
    shown.text = "repeat me";
    shown.want_at_least = 1;
    g_assert(wait_for(loop, check_history_count, &shown, 15000));

    lp_wait.seen_before = count_lp_requests();
    lp_wait.want_more = 1;
    g_assert(wait_for(loop, check_lp_requests, &lp_wait, 15000));

    g_assert_cmpuint(history_count(conv, "repeat me"), ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 1);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 F: an own web message arrives while the window is closed.  It
 * must not be lost to a premature seen record: opening the
 * conversation must show it from the history trigger.
 */
static void
t3_closed_window_message_not_lost(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    LpRequestCheck lp_wait;

    sending_connected();
    queues_clear();

    g_assert_null(purple_find_conversation_with_account(PURPLE_CONV_TYPE_IM,
                                                        "u7",
                                                        sending_conn->account));

    queue_byid_push_owned(byid_body(64210, 7, SELF_ID, TRUE, "later from web"));
    queue_lp_push_owned(lp_message_body(64210, 2, 7, "later from web", SELF_ID,
                                  555000555));

    lp_start_and_wait_first(loop, &lp_wait);

    /* No window was opened by the outbox event itself. */
    g_assert_null(purple_find_conversation_with_account(PURPLE_CONV_TYPE_IM,
                                                        "u7",
                                                        sending_conn->account));

    /* The same message is present in the server history. */
    queue_history_push_owned(history_body(64210, 7, SELF_ID, TRUE,
                                     "later from web"));
    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);

    {
        HistoryContainsCheck shown;

        shown.conv = conv;
        shown.needle = "later from web";
        shown.want_at_least = 1;
        g_assert(wait_for(loop, check_history_contains, &shown, 15000));
    }
    g_assert_cmpuint(history_count_contains(conv, "later from web"), ==, 1);
    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 G: the message is already in the conversation history when its
 * long-poll event arrives.  The event must not produce a duplicate
 * row.
 */
static void
t3_history_and_event_no_duplicate(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    LpRequestCheck lp_wait;
    guint byid_base;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    queue_history_push_owned(history_body(64220, 7, 7, FALSE, "already known"));
    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    {
        HistoryContainsCheck shown;

        shown.conv = conv;
        shown.needle = "already known";
        shown.want_at_least = 1;
        g_assert(wait_for(loop, check_history_contains, &shown, 15000));
        g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));
    }
    g_assert_cmpuint(history_count_contains(conv, "already known"), ==, 1);

    queue_byid_push_owned(byid_body(64220, 7, 7, FALSE, "already known"));
    queue_lp_push_owned(lp_message_body(64220, 1, 7, "already known", 7,
                                  555000666));

    lp_start_and_wait_first(loop, &lp_wait);

    g_assert_cmpuint(history_count_contains(conv, "already known"), ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 1);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 H: a successful send hands its dedup record over from
 * own_random_ids (keyed by the client's random_id) to the seen table
 * (keyed by the server id).  A later own-account event carrying the
 * same random value -- as if the web client drew the same number for
 * a new message to the same peer -- is NOT an own echo anymore: it
 * must be fetched and displayed like any message of another client,
 * and not swallowed by a stale record.
 */
static void
t3_own_random_freed_after_success(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    LpRequestCheck lp_wait;
    guint byid_base;
    gchar *rid;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    purple_conv_im_send(im, "random handoff probe");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(history_count_contains(conv, "random handoff probe"),
                    ==, 1);

    rid = last_send_request_param("random_id");
    g_assert_nonnull(rid);

    /* The web client of the same account drew the same random value
     * for a different message to the same peer. */
    queue_byid_push_owned(
        byid_body(64510, 7, SELF_ID, TRUE, "web drew the same random"));
    queue_lp_push_owned(
        lp_message_body(64510, 2, 7, "web drew the same random", SELF_ID,
                        g_ascii_strtoll(rid, NULL, 10)));
    g_free(rid);

    lp_start_and_wait_first(loop, &lp_wait);

    /* Not swallowed by a stale own_random_ids record: displayed once. */
    g_assert_cmpuint(history_count_contains(conv, "web drew the same random"),
                    ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 1);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 I: a transport failure of messages.send arms the plugin retry with
 * the SAME random_id.  The own_random_ids record must survive the whole
 * backoff window: an echo delivered while the retry is still pending is
 * an own echo and must not add a second row.  Once the retry succeeds the
 * seen table takes the dedup over, so a repeated echo stays suppressed
 * as well -- without any messages.getById requests at any point.
 *
 * The first attempt is aimed at an unreachable API host, exactly like
 * the transport-error test in test-http: libpurple reports the failure
 * without depending on any external network, and no request reaches
 * the capture list.  The in-flight random_id is then read back from the
 * connection registry (the only source that knows it before any
 * reachable request was made).
 */
static void
t3_retry_keeps_own_random_suppression(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    LpRequestCheck lp_wait;
    GList *in_flight;
    gint64 rid;
    guint byid_base;
    guint sends_base;
    gchar *api_base_saved;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");
    sends_base = count_requests_with_path("/method/messages.send");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* The queued response serves the retry that follows. */
    queue_send_push_owned(g_strdup_printf("{\"response\":%lld}",
                                           (long long)64620));

    /* Point the API at a closed port: the first attempt dies as a
     * transport error, the request never reaches the mock. */
    api_base_saved = sending_conn->api_base;
    sending_conn->api_base = g_strdup("http://127.0.0.1:1/api.php");

    purple_conv_im_send(im, "retry backoff probe");
    /* Let the fetch failure land in the send callback, arming the
     * retry backoff. */
    wait_for(loop, check_never, NULL, 700);

    g_assert_nonnull(sending_conn->pending_sends);
    /* The send launched (otherwise the launch-failure cleanup would
     * have dropped the record) and its random_id is registered. */
    in_flight = g_hash_table_get_keys(sending_conn->own_random_ids);
    g_assert_cmpuint(g_list_length(in_flight), ==, 1);
    rid = g_ascii_strtoll(in_flight->data, NULL, 10);
    {
        OpenVkOwnRandomRecord *record;

        record = g_hash_table_lookup(sending_conn->own_random_ids,
                                     in_flight->data);
        g_assert_nonnull(record);
        /* An ACTIVE send: the right peer and no deadline ever – the
         * record must survive the whole retry backoff untouched, so
         * no expiry may creep into the still-retrying path. */
        g_assert_cmpint(record->peer_id, ==, 7);
        g_assert_cmpint((gint64)record->expires, ==, 0);
    }
    g_list_free(in_flight);
    g_assert_cmpint(rid, >, 0);

    /* Back to the real API: the retry will use the restored base. */
    g_free(sending_conn->api_base);
    sending_conn->api_base = api_base_saved;

    /* The echo arrives while the retry is still backing off. */
    queue_lp_push_owned(
        lp_message_body(64620, 2, 7, "retry backoff probe", SELF_ID, rid));

    lp_start_and_wait_first(loop, &lp_wait);

    g_assert_cmpuint(history_count_contains(conv, "retry backoff probe"),
                    ==, 1);

    /* The retry goes out with the same random_id and succeeds. */
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(count_requests_with_path("/method/messages.send"),
                     ==, sends_base + 1);
    g_assert_cmpuint(history_count_contains(conv, "retry backoff probe"),
                    ==, 1);

    /* The record was released at the success: the dedup handoff to
     * the seen table (the server id) is complete. */
    in_flight = g_hash_table_get_keys(sending_conn->own_random_ids);
    g_assert_cmpuint(g_list_length(in_flight), ==, 0);
    g_list_free(in_flight);

    /* A repeated echo after the completion: suppressed by the seen
     * table now, still without any getById round trip. */
    queue_lp_push_owned(
        lp_message_body(64620, 2, 7, "retry backoff probe", SELF_ID, rid));
    lp_wait.seen_before = count_lp_requests();
    lp_wait.want_more = 1;
    g_assert(wait_for(loop, check_lp_requests, &lp_wait, 15000));

    g_assert_cmpuint(history_count_contains(conv, "retry backoff probe"),
                    ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 0);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 L (ambiguous terminal, IM): the transport answers with a non-JSON
 * body while the IM row is already displayed, so the outcome stays
 * ambiguous and the record must live on as a BOUNDED tombstone: a
 * deadline set into the future, and a late echo of that very send
 * suppressed inside the window without a second row and without any
 * messages.getById round trip.  The record must also survive the echo
 * it swallowed (nothing releases it before the deadline).
 */
static void
t3_im_ambiguous_tombstone_window(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    LpRequestCheck lp_wait;
    OpenVkOwnRandomRecord *record;
    gchar *rid_key;
    gint64 rid;
    guint byid_base;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* The transport answers, but the body is not JSON. */
    queue_send_push("not json at all");
    purple_conv_im_send(im, "ambiguous tombstone probe");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(history_count(conv, "ambiguous tombstone probe"), ==, 1);

    rid_key = last_send_request_param("random_id");
    g_assert_nonnull(rid_key);
    rid = g_ascii_strtoll(rid_key, NULL, 10);
    g_assert_cmpint(rid, >, 0);

    /* The record became a tombstone: right peer, a deadline in the
     * future, and never further out than the documented window (both
     * checks are relative to the same instant, so a second boundary
     * between the send and the answer cannot flip them). */
    record = g_hash_table_lookup(sending_conn->own_random_ids, rid_key);
    g_assert_nonnull(record);
    g_assert_cmpint(record->peer_id, ==, 7);
    g_assert_cmpint((gint64)record->expires, >, (gint64)time(NULL));
    g_assert_cmpint((gint64)record->expires - (gint64)time(NULL), <=,
                    (gint64)OPENVK_OWN_RANDOM_TOMBSTONE_TTL);

    /* One of the attempts actually reached the server: the late echo
     * arrives within the window and must stay suppressed. */
    queue_lp_push_owned(lp_message_body(
        64800, 2, 7, "ambiguous tombstone probe", SELF_ID, rid));

    lp_start_and_wait_first(loop, &lp_wait);
    lp_wait.seen_before = count_lp_requests();
    lp_wait.want_more = 1;
    g_assert(wait_for(loop, check_lp_requests, &lp_wait, 15000));
    queue_lp_push("{\"ts\":103,\"updates\":[]}");
    g_assert(wait_for(loop, check_lp_requests, &lp_wait, 15000));

    g_assert_cmpuint(history_count(conv, "ambiguous tombstone probe"), ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 0);

    /* Suppressed, but not released: the tombstone still stands. */
    record = g_hash_table_lookup(sending_conn->own_random_ids, rid_key);
    g_assert_nonnull(record);
    g_assert_cmpint(record->peer_id, ==, 7);
    g_assert_cmpint((gint64)record->expires, >, (gint64)time(NULL));

    g_free(rid_key);
    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 M (TTL expiry): the tombstone window closes and the random value is
 * free again.  Aging is deterministic: the deadline is plain per-record
 * data, so the test moves it into the past instead of waiting 48 real
 * hours.  An independent message the web client drew the same
 * random_id for must then be delivered like any other outbox message
 * (shown once, one getById fetch), and the record itself must be gone.
 */
static void
t3_tombstone_expiry_releases_random(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    LpRequestCheck lp_wait;
    OpenVkOwnRandomRecord *record;
    gchar *rid_key;
    gint64 rid;
    guint byid_base;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* Ambiguous terminal outcome, exactly as in T3 L. */
    queue_send_push("not json at all");
    purple_conv_im_send(im, "expiring tombstone probe");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));

    rid_key = last_send_request_param("random_id");
    g_assert_nonnull(rid_key);
    rid = g_ascii_strtoll(rid_key, NULL, 10);
    record = g_hash_table_lookup(sending_conn->own_random_ids, rid_key);
    g_assert_nonnull(record);
    g_assert_cmpint(record->peer_id, ==, 7);
    g_assert_cmpint((gint64)record->expires, >, (gint64)time(NULL));

    /* The managed clock: 48 hours pass in one assignment. */
    record->expires = time(NULL) - 1;

    /* The web client of the same account drew the same random value
     * for a new, unrelated message to the same peer.  A live
     * tombstone would swallow it; an expired one must not. */
    queue_byid_push_owned(byid_body(64810, 7, SELF_ID, TRUE,
                              "web drew the expired random"));
    queue_lp_push_owned(lp_message_body(
        64810, 2, 7, "web drew the expired random", SELF_ID, rid));

    lp_start_and_wait_first(loop, &lp_wait);

    g_assert_cmpuint(history_count(conv, "web drew the expired random"), ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 1);

    /* The lookup released the expired record for good. */
    record = g_hash_table_lookup(sending_conn->own_random_ids, rid_key);
    g_assert_null(record);

    g_free(rid_key);
    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 N (other peer): the tombstone keys are peer-specific.  The same
 * random value arriving for a DIFFERENT peer is not an own echo of the
 * suppressed send: it must be fetched, displayed once, and leave the
 * tombstone of the original peer standing.
 */
static void
t3_tombstone_never_guards_other_peer(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv7;
    PurpleConversation *conv8;
    PurpleConvIm *im7;
    LpRequestCheck lp_wait;
    OpenVkOwnRandomRecord *record;
    gchar *rid_key;
    gint64 rid;
    guint byid_base;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv7 = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                    sending_conn->account, "u7");
    g_assert_nonnull(conv7);
    im7 = purple_conversation_get_im_data(conv7);
    g_assert_nonnull(im7);
    conv8 = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                    sending_conn->account, "u8");
    g_assert_nonnull(conv8);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* Ambiguous terminal outcome for a send to peer 7. */
    queue_send_push("not json at all");
    purple_conv_im_send(im7, "other peer tombstone probe");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    rid_key = last_send_request_param("random_id");
    g_assert_nonnull(rid_key);
    rid = g_ascii_strtoll(rid_key, NULL, 10);
    record = g_hash_table_lookup(sending_conn->own_random_ids, rid_key);
    g_assert_nonnull(record);
    g_assert_cmpint(record->peer_id, ==, 7);

    /* The same random value, but peer 8: an unrelated own message. */
    queue_byid_push_owned(byid_body(64822, 8, SELF_ID, TRUE,
                              "same random other peer"));
    queue_lp_push_owned(lp_message_body(
        64822, 2, 8, "same random other peer", SELF_ID, rid));

    lp_start_and_wait_first(loop, &lp_wait);

    /* Delivered into the window of peer 8, exactly once. */
    g_assert_cmpuint(history_count(conv8, "same random other peer"), ==, 1);
    g_assert_cmpuint(history_count(conv7, "same random other peer"), ==, 0);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 1);

    /* The tombstone of peer 7 stands untouched. */
    record = g_hash_table_lookup(sending_conn->own_random_ids, rid_key);
    g_assert_nonnull(record);
    g_assert_cmpint(record->peer_id, ==, 7);

    g_free(rid_key);
    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv7);
    purple_conversation_destroy(conv8);
    g_main_loop_unref(loop);
}

/*
 * T3 O (verified refusal): the server answers with an API error, so the
 * message was never created and no echo can ever arrive.  The record
 * must be released immediately (no tombstone, no waiting), and an
 * independent message that draws the same random value afterwards
 * must arrive normally.
 */
static void
t3_refusal_releases_random_at_once(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    LpRequestCheck lp_wait;
    gchar *rid_key;
    gint64 rid;
    guint byid_base;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* A verified server refusal (error 15, not the retried code 29). */
    queue_send_push("{\"error\":{\"error_code\":15,"
                    "\"error_msg\":\"Access denied\"}}");
    purple_conv_im_send(im, "refused probe");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(history_count(conv, "refused probe"), ==, 1);

    rid_key = last_send_request_param("random_id");
    g_assert_nonnull(rid_key);
    rid = g_ascii_strtoll(rid_key, NULL, 10);

    /* Gone at once: the refusal resolved the send unambiguously. */
    g_assert_null(
        g_hash_table_lookup(sending_conn->own_random_ids, rid_key));

    /* An unrelated web message reusing the random value is free. */
    queue_byid_push_owned(byid_body(64830, 7, SELF_ID, TRUE,
                              "web drew the refused random"));
    queue_lp_push_owned(lp_message_body(
        64830, 2, 7, "web drew the refused random", SELF_ID, rid));

    lp_start_and_wait_first(loop, &lp_wait);

    g_assert_cmpuint(history_count(conv, "web drew the refused random"),
                     ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 1);

    g_free(rid_key);
    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 P (bounded table): every send of a long offline burst ends in an
 * ambiguous terminal outcome, so the burst must not grow
 * own_random_ids without bound – never above
 * OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT tombstones.  The sends go out in
 * small packs so the 8-thread mock server is never congested.
 */
static void
t3_tombstone_burst_stays_bounded(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;
    gint i;
    guint tombstones;

    sending_connected();
    queues_clear();

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    for (i = 0; i < OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT + 8; i++) {
        queue_send_push("not json at all");
        purple_conv_im_send(im, "bounded burst probe");
        if ((i + 1) % 4 == 0)
            g_assert(wait_for(loop, check_no_pending_sends,
                              sending_conn, 30000));
    }
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 30000));

    /* Every record of the burst is a tombstone now; the count is at
     * the ceiling (up to rare random collisions merging records). */
    tombstones = g_hash_table_size(sending_conn->own_random_ids);
    g_assert_cmpuint(tombstones, <=, OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT);
    g_assert_cmpuint(tombstones, >=, OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT - 8);

    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 J: a chat send whose answer is garbled is neither displayed nor
 * retried, and nothing was rendered locally -- so the random_id record
 * must NOT survive it.  A late echo of one of the attempts that did
 * reach the server has to show up through the normal event path; a
 * leftover record would swallow it and even hide it from history
 * (the seen record written on suppression).
 */
static void
t3_chat_garbled_answer_late_echo_shows(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvChat *chat;
    LpRequestCheck lp_wait;
    guint byid_base;
    gchar *rid;

    sending_connected();
    queues_clear();
    byid_base = count_requests_with_path("/method/messages.getById");

    queue_members_push(MEMBERS_IN_TEST);
    conv = join_chat_and_wait(loop, 5);
    g_assert_nonnull(conv);
    chat = purple_conversation_get_chat_data(conv);
    g_assert_nonnull(chat);

    /* The transport answers, but the body is not JSON: the send is
     * finally failed, nothing is displayed for the chat. */
    queue_send_push("not json at all");
    purple_conv_chat_send(chat, "chat garbled answer");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    g_assert_cmpuint(history_count_contains(conv, "chat garbled answer"),
                    ==, 0);

    rid = last_send_request_param("random_id");
    g_assert_nonnull(rid);

    /* The attempt actually reached the server once: the echo arrives. */
    queue_byid_push_owned(
        byid_body(64730, 2000000005LL, SELF_ID, TRUE,
                  "chat garbled answer"));
    queue_lp_push_owned(
        lp_message_body(64730, 18, 2000000005LL, "chat garbled answer",
                        SELF_ID, g_ascii_strtoll(rid, NULL, 10)));
    g_free(rid);

    lp_start_and_wait_first(loop, &lp_wait);

    g_assert_cmpuint(history_count_contains(conv, "chat garbled answer"),
                    ==, 1);
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base + 1);

    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/*
 * T3 K: closing the account while a send is backing off must free the
 * pending send and disarm its retry timer.  The server-side flood error
 * (code 29) is used to arm the retry deterministically -- one answer the
 * plugin recognizes as retryable.  A tombstone of an earlier ambiguous
 * send lives in own_random_ids at the same moment, so the shutdown must
 * free both kinds of records safely.  This test deliberately tears the
 * shared connection down, so it is registered LAST: with the teardown
 * gap, an armed g_timeout source holding the pending send survived the
 * free and fired inside the still-running main context, dereferencing
 * the freed connection (AddressSanitizer turns that into a failure).
 */
static void order_disconnect_pending(GMainLoop *loop,
                                      PurpleConversation **im,
                                      PurpleConversation **chat);

static void
t3_close_with_armed_retry_is_safe(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    PurpleConvIm *im;

    sending_connected();
    queues_clear();

    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    g_assert_nonnull(conv);
    im = purple_conversation_get_im_data(conv);
    g_assert_nonnull(im);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 15000));

    /* An ambiguous send first: its tombstone stays in the table while
     * the account closes. */
    queue_send_push("not json at all");
    purple_conv_im_send(im, "tombstone before close");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 15000));
    {
        gchar *rid_key = last_send_request_param("random_id");
        OpenVkOwnRandomRecord *record;

        g_assert_nonnull(rid_key);
        record = g_hash_table_lookup(sending_conn->own_random_ids,
                                     rid_key);
        g_free(rid_key);
        g_assert_nonnull(record);
        g_assert_cmpint((gint64)record->expires, >, (gint64)time(NULL));
    }

    /* One retryable flood-control answer arms the retry backoff. */
    queue_send_push("{\"error\":{\"error_code\":29,"
                    "\"error_msg\":\"Flood control\"}}");
    purple_conv_im_send(im, "close probe");
    wait_for(loop, check_never, NULL, 700);
    g_assert_nonnull(sending_conn->pending_sends);

    /* Shutdown must also release queued live messages and their HTTP state. */
    {
        PurpleConversation *loading_im;
        PurpleConversation *loading_chat;

        order_disconnect_pending(loop, &loading_im, &loading_chat);
        openvk_connection_free(sending_conn);
        sending_conn = NULL;
        g_assert_null(purple_conversation_get_data(loading_im,
                                                   "openvk-history-loading"));
        g_assert_null(purple_conversation_get_data(loading_chat,
                                                   "openvk-history-loading"));

        /* Keep running past both the HTTP replies and armed retry delay. */
        wait_for(loop, check_never, NULL, 6000);
        g_assert_cmpuint(history_count_contains(loading_im, "order-id="), ==, 0);
        g_assert_cmpuint(history_count_contains(loading_chat, "order-id="), ==, 0);
        purple_conversation_destroy(loading_im);
        purple_conversation_destroy(loading_chat);
        mock_http_set_responder(server, sending_responder, NULL);
    }

    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

/* --------------------------------------- initial history / live ordering */

typedef struct {
    gint64 id;
    gint64 cmid;
    time_t date;
    guint delay_ms;
    gboolean out;
} OrderMessage;

static const OrderMessage order_old[] = {
    {91009, 701, 1700001900, 0, FALSE},
    {91001, 702, 1700002000, 0, TRUE},
};
static const OrderMessage order_live[] = {
    {92009, 703, 1700002100, 700, FALSE},
    {92001, 705, 1700002200, 250, TRUE},
    {92007, 704, 1700002200, 0, FALSE},
};

typedef struct {
    gint64 peer_id;
    const OrderMessage *history;
    guint history_count;
    const OrderMessage *live;
    guint live_count;
    guint history_delay_ms;
    const gchar *history_error;
    gboolean transport_error;
    gboolean byid_error;
    gboolean echo_random_id;
    gint64 random_id;
} OrderMock;

static gchar *
order_object(const OrderMessage *message, gint64 peer_id)
{
    return g_strdup_printf(
        "{\"id\":%lld,\"conversation_message_id\":%lld,\"peer_id\":%lld,"
        "\"from_id\":%lld,\"out\":%d,\"date\":%lld,"
        "\"text\":\"order-id=%lld\"}",
        (long long)message->id, (long long)message->cmid,
        (long long)peer_id, (long long)(message->out ? SELF_ID : 7),
        message->out, (long long)message->date, (long long)message->id);
}

static gchar *
order_body(const OrderMessage *messages, guint count, gint64 peer_id)
{
    GString *body = g_string_new("{\"response\":{\"items\":[");
    guint i;

    /* getHistory normally returns newest first. */
    for (i = count; i > 0; i--) {
        gchar *object = order_object(&messages[i - 1], peer_id);

        if (i != count)
            g_string_append_c(body, ',');
        g_string_append(body, object);
        g_free(object);
    }
    g_string_append(body, "]}}");
    return g_string_free(body, FALSE);
}

static gint64
order_random_id(void)
{
    GList *keys = g_hash_table_get_keys(sending_conn->own_random_ids);
    gint64 id;

    g_assert_cmpuint(g_list_length(keys), ==, 1);
    id = g_ascii_strtoll(keys->data, NULL, 10);
    g_list_free(keys);
    return id;
}

static void
order_responder(const MockHttpRequest *request, MockHttpResponse *response,
                gpointer data)
{
    OrderMock *mock = data;
    guint delay;

    if (strstr(request->path, "/method/messages.getHistory") != NULL) {
        if (mock->transport_error) {
            response->action = MOCK_HTTP_ACTION_CLOSE;
            return;
        }
        const gchar *peer = g_hash_table_lookup(request->params, "peer_id");

        response->body = mock->history_error != NULL
                             ? g_strdup(mock->history_error)
                             : order_body(mock->history, mock->history_count,
                                          g_ascii_strtoll(peer, NULL, 10));
        if (mock->echo_random_id) {
            gchar *body = g_strdup_printf(
                "{\"response\":{\"items\":[{\"id\":92001,\"peer_id\":%s,"
                "\"from_id\":42,\"out\":1,\"date\":1700002200,"
                "\"text\":\"order-id=92001\",\"random_id\":%lld}]}}",
                peer, (long long)mock->random_id);

            g_free((gchar *)response->body);
            response->body = body;
        }
        delay = mock->history_delay_ms;
    } else if (strstr(request->path, "/method/messages.getById") != NULL) {
        const gchar *ids = g_hash_table_lookup(request->params, "message_ids");
        gint64 id = ids != NULL ? g_ascii_strtoll(ids, NULL, 10) : 0;
        guint i;

        for (i = 0; i < mock->live_count; i++) {
            if (mock->live[i].id == id)
                break;
        }
        g_assert_cmpuint(i, <, mock->live_count);
        response->body = mock->byid_error ? g_strdup("not JSON")
                                         : order_body(&mock->live[i], 1,
                                                      mock->peer_id);
        delay = mock->live[i].delay_ms;
    } else {
        sending_responder(request, response, NULL);
        return;
    }
    response->owns_body = TRUE;
    response->body_len = strlen(response->body);
    response->status = 200;
    response->action = delay != 0 ? MOCK_HTTP_ACTION_DELAY_RESPOND
                                 : MOCK_HTTP_ACTION_RESPOND;
    response->delay_ms = delay;
}

static void
order_setup(OrderMock *mock, gint64 peer_id)
{
    sending_connected();
    queues_clear();
    openvk_messages_reset_peer(sending_conn, peer_id);
    memset(mock, 0, sizeof(*mock));
    mock->peer_id = peer_id;
    mock->history = order_old;
    mock->history_count = G_N_ELEMENTS(order_old);
    mock->live = order_live;
    mock->live_count = G_N_ELEMENTS(order_live);
    mock->history_delay_ms = 500;
    mock_http_set_responder(server, order_responder, mock);
}

static PurpleConversation *
order_find(gint64 peer_id)
{
    if (peer_id >= 2000000000LL)
        return purple_find_chat(sending_gc, (gint)(peer_id - 2000000000LL));
    return purple_find_conversation_with_account(PURPLE_CONV_TYPE_IM, "u7",
                                                 sending_conn->account);
}

static gboolean
order_loading(gpointer data)
{
    OrderMock *mock = data;

    return order_find(mock->peer_id) != NULL &&
           sending_conn->history_requests != NULL;
}

static gboolean
order_loaded(gpointer data)
{
    OrderMock *mock = data;
    PurpleConversation *conv = order_find(mock->peer_id);

    return conv != NULL && purple_conversation_get_data(
                               conv, "openvk-history-loaded") != NULL;
}

static gboolean
order_idle(gpointer data)
{
    (void)data;
    return sending_conn->history_requests == NULL &&
           sending_conn->message_fetches == NULL;
}

static void
order_open(GMainLoop *loop, OrderMock *mock)
{
    if (mock->peer_id >= 2000000000LL)
        openvk_chat_join(sending_conn, sending_gc,
                         mock->peer_id - 2000000000LL);
    else
        purple_conversation_new(PURPLE_CONV_TYPE_IM, sending_conn->account,
                                 "u7");
    if (mock->transport_error)
        g_assert(wait_for(loop, order_idle, NULL, 5000));
    else
        g_assert(wait_for(loop, order_loading, mock, 5000));
}

static void
order_lp_push(OrderMock *mock, guint count)
{
    GString *body = g_string_new("{\"ts\":103,\"updates\":[");
    guint i;

    for (i = 0; i < count; i++) {
        const OrderMessage *message = &mock->live[i];

        if (i != 0)
            g_string_append_c(body, ',');
        g_string_append_printf(
            body, "[4,%lld,%d,%lld,%lld,\"\",\"order-id=%lld\","
                  "{\"from\":%lld,\"conversation_message_id\":%lld},0]",
            (long long)message->id, message->out ? 2 : 1,
            (long long)mock->peer_id, (long long)message->date,
            (long long)message->id,
            (long long)(message->out ? SELF_ID : 7),
            (long long)message->cmid);
    }
    g_string_append(body, "]}");
    queue_lp_push_owned(g_string_free(body, FALSE));
}

/* Inspect actual libpurple rows oldest first, including ID, time and count. */
static void
order_assert(PurpleConversation *conv, const OrderMessage *const *expected,
             guint count)
{
    GList *cursor;
    guint i = 0;

    g_assert_nonnull(conv);
    for (cursor = g_list_last(purple_conversation_get_message_history(conv));
         cursor != NULL; cursor = cursor->prev) {
        PurpleConvMessage *message = cursor->data;
        const gchar *id = strstr(message->what, "order-id=");

        if (id == NULL)
            continue;
        g_assert_cmpuint(i, <, count);
        g_assert_cmpint(g_ascii_strtoll(id + strlen("order-id="), NULL, 10),
                        ==, expected[i]->id);
        g_assert_cmpint(message->when, ==, expected[i]->date);
        g_assert(message->flags & (expected[i]->out ? PURPLE_MESSAGE_SEND
                                                   : PURPLE_MESSAGE_RECV));
        i++;
    }
    g_assert_cmpuint(i, ==, count);
}

static void
order_finish(GMainLoop *loop, PurpleConversation *conv)
{
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    openvk_http_request_cancel_all(sending_conn);
    openvk_longpoll_stop(sending_conn);
    purple_conversation_destroy(conv);
    mock_http_set_responder(server, sending_responder, NULL);
    g_main_loop_unref(loop);
}

/* A/B: the live delivery itself opens the window and starts history. */
static void
order_auto(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[2]};

    order_setup(&mock, peer_id);
    mock.live = &order_live[2];
    mock.live_count = 1;
    order_lp_push(&mock, 1);
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, order_loading, &mock, 5000));
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(peer_id));
}

/* C/H: manual open; live waits for history, later deliveries do not wait. */
static void
order_manual(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[2], &order_live[1]};

    order_setup(&mock, peer_id);
    mock.live = &order_live[2];
    mock.live_count = 1;
    order_open(loop, &mock);
    order_lp_push(&mock, 1);
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, 3);

    /* This synchronous entry point must display immediately after loading. */
    openvk_messages_receive_event(sending_conn, order_live[1].id, peer_id,
                                  SELF_ID, TRUE, order_live[1].date,
                                  "order-id=92001", NULL);
    order_assert(order_find(peer_id), expected, 4);
    order_finish(loop, order_find(peer_id));
}

/* A live row older than the newest history row must not be appended last. */
static void
review_history_live_interleaved(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    OrderMock mock;
    OrderMessage live = {93000, 703, 1700001950, 700, FALSE};
    const OrderMessage *expected[] = {&order_old[0], &live, &order_old[1]};
    LpRequestCheck lp_wait;

    order_setup(&mock, *(const gint64 *)data);
    mock.history_delay_ms = 150;
    mock.live = &live;
    mock.live_count = 1;
    order_open(loop, &mock);
    order_lp_push(&mock, 1);
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(mock.peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(mock.peer_id));
}

/* D: history overlaps LP, including a getById completing after history. */
static void
order_overlap(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    guint late;

    for (late = 0; late < 2; late++) {
        OrderMock mock;
        LpRequestCheck lp_wait;
        OrderMessage overlap[] = {order_old[0], order_old[1]};
        const OrderMessage *expected[] = {&order_old[0], &order_old[1]};

        order_setup(&mock, peer_id);
        overlap[0].delay_ms = late ? 800 : 0;
        overlap[1].delay_ms = late ? 600 : 0;
        mock.live = overlap;
        mock.live_count = G_N_ELEMENTS(overlap);
        order_open(loop, &mock);
        order_lp_push(&mock, 2);
        lp_start_and_wait_first(loop, &lp_wait);
        g_assert(wait_for(loop, order_idle, NULL, 5000));
        order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
        /* Replay must not turn the drained queue into another delivery. */
        openvk_messages_receive_event(sending_conn, overlap[0].id, peer_id,
                                      7, FALSE, overlap[0].date,
                                      "order-id=91009", NULL);
        order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
        openvk_http_request_cancel_all(sending_conn);
        openvk_longpoll_stop(sending_conn);
        purple_conversation_destroy(order_find(peer_id));
    }
    mock_http_set_responder(server, sending_responder, NULL);
    g_main_loop_unref(loop);
}

/* E: HTTP completion order is reversed, dates and equal-date cmids win. */
static void
order_reversed_fetches(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[0], &order_live[2],
                                      &order_live[1]};

    order_setup(&mock, peer_id);
    mock.history_delay_ms = 150;
    order_open(loop, &mock);
    order_lp_push(&mock, 3);
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(peer_id));
}

/* F: all history failure paths and empty history release the live queue. */
static void
order_history_failure(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    const gchar *errors[] = {
        "not JSON", "{\"error\":{\"error_code\":15}}", NULL, NULL,
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(errors); i++) {
        OrderMock mock;
        LpRequestCheck lp_wait;
        const OrderMessage *expected[] = {&order_live[2]};

        order_setup(&mock, peer_id);
        mock.history_error = errors[i];
        mock.transport_error = i == 2;
        mock.history_count = 0;
        mock.live = &order_live[2];
        mock.live_count = 1;
        order_open(loop, &mock);
        order_lp_push(&mock, 1);
        lp_start_and_wait_first(loop, &lp_wait);
        g_assert(wait_for(loop, order_idle, NULL, 5000));
        order_assert(order_find(peer_id), expected, 1);
        openvk_http_request_cancel_all(sending_conn);
        openvk_longpoll_stop(sending_conn);
        purple_conversation_destroy(order_find(peer_id));
    }
    mock_http_set_responder(server, sending_responder, NULL);
    g_main_loop_unref(loop);
}

/* G: a closed window is not marked seen; reopen owns a fresh load/queue. */
static void
order_close_reopen(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_live[2]};

    order_setup(&mock, peer_id);
    mock.history = &order_live[2];
    mock.history_count = 1;
    mock.live = &order_live[2];
    mock.live_count = 1;
    order_open(loop, &mock);
    order_lp_push(&mock, 1);
    lp_start_and_wait_first(loop, &lp_wait);
    wait_for(loop, check_never, NULL, 100);
    g_assert(!openvk_messages_message_seen(sending_conn, peer_id,
                                          order_live[2].id, 0));
    purple_conversation_destroy(order_find(peer_id));
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    g_assert_null(order_find(peer_id));
    g_assert(!openvk_messages_message_seen(sending_conn, peer_id,
                                          order_live[2].id, 0));
    order_open(loop, &mock);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, 1);
    order_finish(loop, order_find(peer_id));
}

/* G: an old history callback must not populate the new window of that peer. */
static void
order_reopen_before_reply(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    const OrderMessage *expected[] = {&order_live[2]};

    order_setup(&mock, peer_id);
    order_open(loop, &mock);
    openvk_messages_receive_event(sending_conn, order_live[2].id, peer_id,
                                  7, FALSE, order_live[2].date,
                                  "order-id=92007", NULL);
    purple_conversation_destroy(order_find(peer_id));
    mock.history = &order_live[2];
    mock.history_count = 1;
    order_open(loop, &mock);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, 1);
    order_finish(loop, order_find(peer_id));
}

/* G: getById after close is still a live message and may safely auto-reopen. */
static void
order_late_fetch_reopens(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[0]};

    order_setup(&mock, peer_id);
    mock.history_delay_ms = 150;
    order_open(loop, &mock);
    order_lp_push(&mock, 1);
    lp_start_and_wait_first(loop, &lp_wait);
    /* Close while the initial fetch still waits; no history may render yet. */
    g_assert_nonnull(sending_conn->message_fetches);
    g_assert_cmpuint(history_count_contains(order_find(peer_id), "order-id=91009"),
                     ==, 0);
    purple_conversation_destroy(order_find(peer_id));
    g_assert(!openvk_messages_message_seen(sending_conn, peer_id,
                                          order_live[0].id, 0));
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(peer_id));
}

static void
order_own_send_during_history(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    PurpleConversation *conv;

    order_setup(&mock, peer_id);
    mock.history = &order_live[1];
    mock.history_count = 1;
    order_open(loop, &mock);
    conv = order_find(peer_id);
    queue_send_push("{\"response\":92001}");
    if (peer_id >= 2000000000LL)
        purple_conv_chat_send(purple_conversation_get_chat_data(conv),
                               "order-id=92001");
    else
        purple_conv_im_send(purple_conversation_get_im_data(conv),
                             "order-id=92001");
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 5000));
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    g_assert_cmpuint(history_count_contains(conv, "order-id=92001"), ==, 1);
    g_assert(message_flags_of(conv, "order-id=92001") & PURPLE_MESSAGE_SEND);
    order_finish(loop, conv);
}

/* No second peer may share the first peer's initial queue, even at one title. */
static void
order_peers_are_independent(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    OrderMock mock;
    PurpleConversation *five;
    PurpleConversation *nine;
    const OrderMessage *expected5[] = {&order_old[0], &order_old[1],
                                       &order_live[0]};
    const OrderMessage *expected9[] = {&order_old[0], &order_old[1],
                                       &order_live[2]};

    order_setup(&mock, 2000000005LL);
    order_open(loop, &mock);
    five = order_find(mock.peer_id);
    nine = openvk_chat_auto_open(sending_conn, 9);
    g_assert_nonnull(nine);
    purple_conversation_set_title(five, "Test");
    purple_conversation_set_title(nine, "Test");
    openvk_messages_receive_event(sending_conn, order_live[2].id,
                                  2000000009LL, 7, FALSE, order_live[2].date,
                                  "order-id=92007", NULL);
    openvk_messages_receive_event(sending_conn, order_live[0].id,
                                  2000000005LL, 7, FALSE, order_live[0].date,
                                  "order-id=92009", NULL);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(five, expected5, G_N_ELEMENTS(expected5));
    order_assert(nine, expected9, G_N_ELEMENTS(expected9));
    purple_conversation_destroy(nine);
    order_finish(loop, five);
}

/* A failed launch must leave neither the loading marker nor a blocked queue. */
static void
order_launch_failure(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    OrderMock mock;
    gchar *token;
    PurpleConversation *conv;
    const OrderMessage *expected[] = {&order_live[2]};

    order_setup(&mock, 7);
    token = sending_conn->token;
    sending_conn->token = NULL;
    conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                   sending_conn->account, "u7");
    sending_conn->token = token;
    g_assert_null(sending_conn->history_requests);
    g_assert_null(purple_conversation_get_data(conv, "openvk-history-loading"));
    openvk_messages_receive_event(sending_conn, order_live[2].id, 7, 7,
                                  FALSE, order_live[2].date,
                                  "order-id=92007", NULL);
    order_assert(conv, expected, 1);
    order_finish(loop, conv);
}

static void
order_disconnect_pending(GMainLoop *loop, PurpleConversation **im,
                          PurpleConversation **chat)
{
    static OrderMock mock;

    memset(&mock, 0, sizeof(mock));
    mock.peer_id = 2000000015LL;
    mock.history = order_old;
    mock.history_count = G_N_ELEMENTS(order_old);
    mock.live = order_live;
    mock.live_count = G_N_ELEMENTS(order_live);
    mock.history_delay_ms = 1200;
    mock_http_set_responder(server, order_responder, &mock);
    *im = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                  sending_conn->account, "u8");
    *chat = openvk_chat_auto_open(sending_conn, 15);
    openvk_messages_receive_event(sending_conn, order_live[0].id, 8, 8,
                                  FALSE, order_live[0].date,
                                  "order-id=92009", NULL);
    openvk_messages_receive_event(sending_conn, order_live[0].id,
                                  mock.peer_id, 7, FALSE, order_live[0].date,
                                  "order-id=92009", NULL);
    openvk_messages_fetch_by_id(sending_conn, mock.peer_id, order_live[0].id,
                                7, FALSE, order_live[0].date,
                                "order-id=92009", NULL);
    openvk_messages_fetch_by_id(sending_conn, mock.peer_id, order_live[2].id,
                                7, FALSE, order_live[2].date,
                                "order-id=92007", NULL);
    wait_for(loop, check_never, NULL, 100);
    g_assert_nonnull(sending_conn->history_requests);
    g_assert_nonnull(sending_conn->message_fetches);
    g_assert(!openvk_messages_message_seen(sending_conn, 8,
                                          order_live[0].id, 0));
    g_assert(!openvk_messages_message_seen(sending_conn, mock.peer_id,
                                          order_live[0].id, 0));
}

/* API failure keeps the LP timestamp and real cmid instead of HTTP order. */
static void
order_fetch_fallback(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[0], &order_live[2],
                                      &order_live[1]};

    order_setup(&mock, peer_id);
    mock.byid_error = TRUE;
    mock.history_delay_ms = 150;
    order_open(loop, &mock);
    order_lp_push(&mock, 3);
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(peer_id));
}

static void
order_id_namespaces(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    const OrderMessage messages[] = {
        {700, 800, 1700002000, 0, FALSE},
        {800, 801, 1700002100, 0, FALSE},
    };
    const OrderMessage *expected[] = {&messages[0], &messages[1]};
    cJSON *object;

    order_setup(&mock, peer_id);
    mock.history = &messages[0];
    mock.history_count = 1;
    order_open(loop, &mock);
    object = cJSON_Parse("{\"id\":800,\"conversation_message_id\":801,"
                                      "\"from_id\":7,\"date\":1700002100,"
                                      "\"text\":\"order-id=800\"}");
    openvk_messages_receive_json(sending_conn, peer_id, object);
    cJSON_Delete(object);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, 2);
    openvk_messages_receive_event(sending_conn, 800, peer_id, 7, FALSE,
                                  messages[1].date, "order-id=800", NULL);
    order_assert(order_find(peer_id), expected, 2);
    order_finish(loop, order_find(peer_id));
}

/* History can include an own send before its response gives us the ID. */
static void
order_history_before_send_reply(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    guint reopened;

    for (reopened = 0; reopened < 2; reopened++) {
        OrderMock mock;
        PurpleConversation *conv;

        order_setup(&mock, peer_id);
        mock.echo_random_id = TRUE;
        if (peer_id >= 2000000000LL)
            conv = openvk_chat_auto_open(sending_conn, peer_id - 2000000000LL);
        else
            conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                             sending_conn->account, "u7");
        send_delay_ms = 900;
        queue_send_push("{\"response\":92001}");
        if (peer_id >= 2000000000LL)
            purple_conv_chat_send(purple_conversation_get_chat_data(conv),
                                   "order-id=92001");
        else
            purple_conv_im_send(purple_conversation_get_im_data(conv),
                                 "order-id=92001");
        mock.random_id = order_random_id();
        if (reopened) {
            purple_conversation_destroy(conv);
            order_open(loop, &mock);
            conv = order_find(peer_id);
        }
        g_assert(wait_for(loop, order_idle, NULL, 5000));
        g_assert_cmpuint(history_count_contains(conv, "order-id=92001"), ==, 1);
        g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 5000));
        g_assert_cmpuint(history_count_contains(conv, "order-id=92001"), ==, 1);
        openvk_http_request_cancel_all(sending_conn);
        purple_conversation_destroy(conv);
    }
    mock_http_set_responder(server, sending_responder, NULL);
    g_main_loop_unref(loop);
}

static gboolean
order_start_later_fetch(gpointer data)
{
    OrderMock *mock = data;
    const OrderMessage *message = &mock->live[1];

    g_assert_nonnull(sending_conn->message_fetches);
    g_assert_null(purple_conversation_get_data(order_find(mock->peer_id),
                                               "openvk-history-loaded"));
    openvk_messages_fetch_by_id(sending_conn, mock->peer_id, message->id,
                                SELF_ID, TRUE, message->date,
                                "order-id=92001", NULL);
    return FALSE;
}

/* The initial fetch batch is finite, even if more LP requests keep arriving. */
static void
order_later_fetch_does_not_block(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    OrderMessage messages[] = {order_live[0], order_live[1]};
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &messages[0], &messages[1]};

    order_setup(&mock, peer_id);
    messages[1].delay_ms = 1500;
    mock.live = messages;
    mock.live_count = G_N_ELEMENTS(messages);
    mock.history_delay_ms = 150;
    order_open(loop, &mock);
    order_lp_push(&mock, 1);
    lp_start_and_wait_first(loop, &lp_wait);
    /* Schedule after the 150 ms history answer but before the 700 ms fetch.
     * Rendering history itself now correctly waits for the initial batch. */
    g_timeout_add(300, order_start_later_fetch, &mock);
    g_assert(wait_for(loop, order_loaded, &mock, 5000));
    g_assert_nonnull(sending_conn->message_fetches);
    order_assert(order_find(peer_id), expected, 3);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, 4);
    order_finish(loop, order_find(peer_id));
}

static void
order_repeated_while_loading(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[0]};
    guint i;

    order_setup(&mock, peer_id);
    order_open(loop, &mock);
    for (i = 0; i < 3; i++)
        openvk_messages_receive_event(sending_conn, order_live[0].id,
                                      peer_id, 7, FALSE, order_live[0].date,
                                      "order-id=92009", NULL);
    g_assert(!openvk_messages_message_seen(sending_conn, peer_id,
                                          order_live[0].id, 0));
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(peer_id));
}

/* Reversed fetches must be ordered even before an automatic window exists. */
static void
order_auto_reversed(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[0], &order_live[2],
                                      &order_live[1]};

    order_setup(&mock, peer_id);
    order_lp_push(&mock, 3);
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, order_loading, &mock, 5000));
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(peer_id));
}

static void
order_loaded_reversed(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    OrderMock mock;
    LpRequestCheck lp_wait;
    const OrderMessage *expected[] = {&order_old[0], &order_old[1],
                                      &order_live[0], &order_live[2],
                                      &order_live[1]};

    order_setup(&mock, peer_id);
    order_open(loop, &mock);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_lp_push(&mock, 3);
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    order_assert(order_find(peer_id), expected, G_N_ELEMENTS(expected));
    order_finish(loop, order_find(peer_id));
}

static void
order_own_chat_echo_before_send_reply(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    OrderMock mock;
    LpRequestCheck lp_wait;
    guint byid_base;
    gint64 random_id;

    order_setup(&mock, 2000000005LL);
    order_open(loop, &mock);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    byid_base = count_requests_with_path("/method/messages.getById");
    send_delay_ms = 700;
    queue_send_push("{\"response\":92001}");
    purple_conv_chat_send(purple_conversation_get_chat_data(order_find(mock.peer_id)),
                           "order-id=92001");
    random_id = order_random_id();
    queue_lp_push_owned(lp_message_body(92001, 18, mock.peer_id,
                                        "order-id=92001", SELF_ID, random_id));
    lp_start_and_wait_first(loop, &lp_wait);
    wait_for(loop, check_never, NULL, 100);
    g_assert_nonnull(sending_conn->pending_sends);
    g_assert_cmpuint(history_count_contains(order_find(mock.peer_id),
                                            "order-id=92001"), ==, 0);
    g_assert(!openvk_messages_message_seen(sending_conn, mock.peer_id, 92001, 0));
    g_assert_cmpuint(count_requests_with_path("/method/messages.getById"),
                     ==, byid_base);
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 5000));
    g_assert_cmpuint(history_count_contains(order_find(mock.peer_id),
                                            "order-id=92001"), ==, 1);
    g_assert(openvk_messages_message_seen(sending_conn, mock.peer_id, 92001, 0));
    order_finish(loop, order_find(mock.peer_id));
}

static void
review_early_chat_echo_bad_reply(void)
{
    const gchar *answers[] = {"not JSON", "[]", "{\"response\":{}}"};
    guint i;

    for (i = 0; i < G_N_ELEMENTS(answers); i++) {
        GMainLoop *loop = g_main_loop_new(NULL, FALSE);
        OrderMock mock;
        PurpleConversation *conv;
        LpRequestCheck lp_wait;
        gint64 random_id;
        guint sends;

        order_setup(&mock, 2000000005LL);
        order_open(loop, &mock);
        g_assert(wait_for(loop, order_idle, NULL, 5000));
        conv = order_find(mock.peer_id);
        send_delay_ms = 700;
        queue_send_push(answers[i]);
        sends = count_send_requests();
        purple_conv_chat_send(PURPLE_CONV_CHAT(conv), "confirmed early");
        random_id = order_random_id();
        queue_lp_push_owned(lp_message_body(92500, 18, mock.peer_id,
                                            "confirmed early", SELF_ID,
                                            random_id));
        lp_start_and_wait_first(loop, &lp_wait);
        g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 5000));
        g_assert_cmpuint(history_count_contains(conv, "confirmed early"), ==, 1);
        g_assert_cmpuint(ui_count(conv, "confirmed early"), ==, 1);
        g_assert(openvk_messages_message_seen(sending_conn, mock.peer_id, 92500, 0));
        g_assert(!openvk_messages_own_send_random(sending_conn, mock.peer_id, random_id));
        g_assert_cmpuint(count_send_requests(), ==, sends + 1);

        queue_lp_push_owned(lp_message_body(92500, 18, mock.peer_id,
                                            "confirmed early", SELF_ID,
                                            random_id));
        lp_wait.seen_before = count_lp_requests();
        lp_wait.want_more = 2;
        g_assert(wait_for(loop, check_lp_requests, &lp_wait, 5000));
        g_assert_cmpuint(history_count_contains(conv, "confirmed early"), ==, 1);
        g_assert_cmpuint(ui_count(conv, "confirmed early"), ==, 1);
        order_finish(loop, conv);
    }
}

static void
review_early_chat_echo_with_history(void)
{
    guint history_first;

    for (history_first = 0; history_first < 2; history_first++) {
        GMainLoop *loop = g_main_loop_new(NULL, FALSE);
        OrderMock mock;
        PurpleConversation *conv;
        LpRequestCheck lp_wait;

        order_setup(&mock, 2000000005LL);
        mock.history_delay_ms = history_first ? 150 : 900;
        order_open(loop, &mock);
        conv = order_find(mock.peer_id);
        /* A confirmed chat echo must survive a garbage messages.send
         * answer even while the initial history cycle is still running or
         * completes right after the send. */
        send_delay_ms = 700;
        queue_send_push("not JSON");
        purple_conv_chat_send(PURPLE_CONV_CHAT(conv), "confirmed with history");
        queue_lp_push_owned(lp_message_body(92001, 18, mock.peer_id,
                                            "confirmed with history", SELF_ID,
                                            order_random_id()));
        lp_start_and_wait_first(loop, &lp_wait);
        g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 5000));
        g_assert(wait_for(loop, order_idle, NULL, 5000));
        g_assert_cmpuint(history_count_contains(conv, "order-id=91009"), ==, 1);
        g_assert_cmpuint(ui_count(conv, "confirmed with history"), ==, 1);
        g_assert_cmpuint(history_count_contains(conv, "confirmed with history"), ==, 1);
        order_finish(loop, conv);
    }
}

static gboolean
review_send_backing_off(gpointer data)
{
    OpenVkConnection *conn = data;

    return conn->pending_sends != NULL && conn->requests == NULL;
}

static void
review_early_chat_echo_during_backoff(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    OrderMock mock;
    PurpleConversation *conv;
    LpRequestCheck lp_wait;
    gchar *token;
    gchar *saved_base;
    gint64 random_id;
    guint sends;

    order_setup(&mock, 2000000005LL);
    order_open(loop, &mock);
    g_assert(wait_for(loop, order_idle, NULL, 5000));
    conv = order_find(mock.peer_id);
    saved_base = sending_conn->api_base;
    sending_conn->api_base = g_strdup("http://127.0.0.1:1/api.php");
    sends = count_send_requests();
    purple_conv_chat_send(PURPLE_CONV_CHAT(conv), "confirmed during backoff");
    random_id = order_random_id();
    g_assert(wait_for(loop, review_send_backing_off, sending_conn, 5000));
    g_free(sending_conn->api_base);
    sending_conn->api_base = saved_base;
    queue_lp_push_owned(lp_message_body(92501, 18, mock.peer_id,
                                        "confirmed during backoff", SELF_ID,
                                        random_id));
    lp_start_and_wait_first(loop, &lp_wait);
    lp_wait.seen_before = count_lp_requests();
    lp_wait.want_more = 1;
    g_assert(wait_for(loop, check_lp_requests, &lp_wait, 5000));
    /* The confirmed echo must survive even if another attempt cannot launch. */
    token = sending_conn->token;
    sending_conn->token = NULL;
    g_assert(wait_for(loop, check_no_pending_sends, sending_conn, 5000));
    sending_conn->token = token;
    g_assert_cmpuint(ui_count(conv, "confirmed during backoff"), ==, 1);
    g_assert(openvk_messages_message_seen(sending_conn, mock.peer_id, 92501, 0));
    g_assert_cmpuint(count_send_requests(), ==, sends);
    order_finish(loop, conv);
}

static gboolean
review_chat_read_only(gpointer data)
{
    PurpleConversation *conv = purple_find_chat(sending_gc, GPOINTER_TO_INT(data));

    return conv != NULL && purple_conv_chat_has_left(PURPLE_CONV_CHAT(conv)) &&
           sending_conn->chat_refresh_requests == NULL;
}

static void
review_closed_chat_kick_917(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    LpRequestCheck lp_wait;
    guint refreshes;
    guint sends;

    sending_connected();
    queues_clear();
    conv = join_chat_and_wait(loop, 17);
    purple_conversation_destroy(conv);
    g_assert_null(purple_find_chat(sending_gc, 17));
    refreshes = count_requests_with_path("/method/messages.getConversationMembers");
    queue_members_push("{\"error\":{\"error_code\":917,\"error_msg\":\"Not a member\"}}");
    queue_lp_push_owned(lp_action_body(17, "chat_kick_user"));
    lp_start_and_wait_first(loop, &lp_wait);
    g_assert(wait_for(loop, review_chat_read_only, GINT_TO_POINTER(17), 5000));
    openvk_longpoll_stop(sending_conn);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    g_assert_cmpuint(count_requests_with_path("/method/messages.getConversationMembers"),
                     ==, refreshes + 1);
    conv = purple_find_chat(sending_gc, 17);
    g_assert_null(purple_conv_chat_get_users(PURPLE_CONV_CHAT(conv)));
    sends = count_send_requests();
    g_assert_cmpint(sending_prpl_info.chat_send(sending_gc, 17, "blocked",
                                               PURPLE_MESSAGE_SEND), ==, -1);
    g_assert_cmpuint(count_send_requests(), ==, sends);
    purple_conversation_destroy(conv);

    /* An access-denied refresh itself must also restore read-only state. */
    queue_members_push("{\"error\":{\"error_code\":917}}");
    openvk_chat_refresh(sending_conn, 17);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    g_assert(review_chat_read_only(GINT_TO_POINTER(17)));
    g_assert_cmpint(sending_prpl_info.chat_send(sending_gc, 17, "still blocked",
                                               PURPLE_MESSAGE_SEND), ==, -1);
    g_assert_cmpuint(count_send_requests(), ==, sends);
    purple_conversation_destroy(purple_find_chat(sending_gc, 17));
    g_main_loop_unref(loop);
}

static void
review_chat_name_callback_lookup(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    const gint ids[] = {25, 29};
    guint i;
    PurpleConversation *convs[2];

    sending_connected();
    queues_clear();
    for (i = 0; i < G_N_ELEMENTS(ids); i++) {
        GHashTable *components = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                       NULL, g_free);
        gchar *name;

        convs[i] = join_chat_and_wait(loop, ids[i]);
        g_hash_table_insert(components, "chat_id", g_strdup_printf("%d", ids[i]));
        g_hash_table_insert(components, "title", g_strdup("Test"));
        name = sending_prpl_info.get_chat_name(components);
        g_assert(purple_find_conversation_with_account(PURPLE_CONV_TYPE_CHAT,
                    name, sending_conn->account) == convs[i]);
        g_assert_cmpstr(purple_conversation_get_title(convs[i]), ==, "Test");
        g_free(name);
        g_hash_table_destroy(components);
    }
    g_assert(convs[0] != convs[1]);
    purple_conversation_destroy(convs[0]);
    purple_conversation_destroy(convs[1]);
    g_main_loop_unref(loop);
}

static void
review_chat_literal_display(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    PurpleConversation *conv;
    gchar *sent;

    sending_connected();
    queues_clear();
    conv = join_chat_and_wait(loop, 35);
    queue_send_push("{\"response\":93500}");
    g_assert_cmpint(sending_prpl_info.chat_send(sending_gc, 35,
        "&lt;b&gt;literal&lt;/b&gt; &amp;lt;", PURPLE_MESSAGE_SEND), ==, 1);
    g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    sent = last_send_message_param();
    g_assert_cmpstr(sent, ==, "<b>literal</b> &lt;");
    g_assert_cmpuint(ui_count(conv, "<b>literal</b> &lt;"), ==, 1);
    g_assert_cmpuint(ui_count(conv, "literal <"), ==, 0);
    g_free(sent);
    purple_conversation_destroy(conv);
    g_main_loop_unref(loop);
}

static void
review_history_sender_display(gconstpointer data)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gint64 peer_id = *(const gint64 *)data;
    PurpleConversation *conv;
    const gchar *name = "Bob <i>literal</i> &lt;";
    cJSON *root = cJSON_CreateObject();
    cJSON *response = cJSON_AddObjectToObject(root, "response");
    cJSON *items = cJSON_AddArrayToObject(response, "items");
    cJSON *profiles = cJSON_AddArrayToObject(response, "profiles");
    cJSON *profile = cJSON_CreateObject();
    gchar *body;
    gint i;

    sending_connected();
    queues_clear();
    purple_account_set_alias(sending_conn->account, name);
    cJSON_AddNumberToObject(profile, "id", 7);
    cJSON_AddStringToObject(profile, "first_name", name);
    cJSON_AddStringToObject(profile, "last_name", "");
    cJSON_AddItemToArray(profiles, profile);
    /* Chats display the self profile, IM displays the local account alias. */
    profile = cJSON_Duplicate(profile, TRUE);
    cJSON_ReplaceItemInObjectCaseSensitive(profile, "id", cJSON_CreateNumber(42));
    cJSON_ReplaceItemInObjectCaseSensitive(profile, "first_name",
        cJSON_CreateString("Alice <i>literal</i> &lt;"));
    cJSON_AddItemToArray(profiles, profile);
    for (i = 0; i < 2; i++) {
        cJSON *item = cJSON_CreateObject();

        cJSON_AddNumberToObject(item, "id", 94000 + i);
        cJSON_AddNumberToObject(item, "peer_id", (double)peer_id);
        cJSON_AddNumberToObject(item, "from_id", i == 0 ? 42 : 7);
        cJSON_AddNumberToObject(item, "out", i == 0);
        cJSON_AddNumberToObject(item, "date", 1700002100 + i);
        cJSON_AddStringToObject(item, "text", i == 0 ? "self body" : "remote body");
        cJSON_AddItemToArray(items, item);
    }
    body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    queue_history_push_owned(body);
    if (peer_id >= 2000000000LL)
        conv = join_chat_and_wait(loop, (gint)(peer_id - 2000000000LL));
    else {
        conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                        sending_conn->account, "u7");
        g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
    }
    g_assert_cmpuint(ui_count(conv, peer_id >= 2000000000LL
        ? "Alice <i>literal</i> &lt;: self body"
        : "Bob <i>literal</i> &lt;: self body"), ==, 1);
    g_assert_cmpuint(ui_count(conv, "Bob <i>literal</i> &lt;: remote body"), ==, 1);
    g_assert_cmpstr(purple_account_get_alias(sending_conn->account), ==, name);
    g_assert_cmpstr(openvk_peer_get_alias(openvk_peer_lookup(sending_conn, "u7")),
                    ==, name);
    purple_conversation_destroy(conv);
    purple_account_set_alias(sending_conn->account, "Tester");
    g_main_loop_unref(loop);
}

static void
form_send_cb(OpenVkConnection *conn, const gchar *body, gsize len,
             const gchar *error, gpointer data)
{
    gboolean *done = data;

    (void)conn;
    g_assert_null(error);
    g_assert_cmpuint(len, >, 0);
    g_assert_nonnull(strstr(body, "64001"));
    *done = TRUE;
}

static void
form_responder(const MockHttpRequest *request, MockHttpResponse *response,
               gpointer data)
{
    g_assert_cmpint(request->method, ==, MOCK_HTTP_POST);
    g_assert_cmpstr(request->path, ==, "/api.php/method/messages.send");
    g_assert_cmpstr(request->query, ==, "");
    g_assert_cmpuint(g_hash_table_size(request->params), ==, 4);
    g_assert_cmpstr(g_hash_table_lookup(request->params, "v"), ==, "5.131");
    g_assert_cmpstr(g_hash_table_lookup(request->params, "peer_id"), ==, "2000000005");
    g_assert_cmpstr(g_hash_table_lookup(request->params, "random_id"), ==, "2147483646");
    g_assert_cmpstr(g_hash_table_lookup(request->params, "message"), ==, data);
    sending_responder(request, response, NULL);
}

static void
review_post_form_roundtrip(void)
{
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gchar *long_text = g_strnfill(600, 'a');
    const gchar *texts[] = {"short", long_text, "Привет, мир — UTF-8 😀",
                            "& + % = spaces &lt; &amp; <b>literal</b>"};
    guint i;

    sending_connected();
    queues_clear();
    for (i = 0; i < G_N_ELEMENTS(texts); i++) {
        GError *error = NULL;
        gboolean done = FALSE;

        mock_http_set_responder(server, form_responder, (gpointer)texts[i]);
        g_assert(openvk_api_messages_send(sending_conn, 2000000005LL,
                                          texts[i], 2147483646LL,
                                          form_send_cb, &done, &error));
        g_assert_null(error);
        g_assert(wait_for(loop, check_conn_idle, sending_conn, 5000));
        g_assert(done);
    }
    mock_http_set_responder(server, sending_responder, NULL);
    g_free(long_text);
    g_main_loop_unref(loop);
}

/* ------------------------------------------------------------------- main */

int
main(int argc, char **argv)
{
    gint result;

    g_test_init(&argc, &argv, NULL);

    g_log_set_always_fatal(G_LOG_FATAL_MASK);

    purple_util_set_user_dir("/dev/null");
    purple_eventloop_set_ui_ops(&test_eventloop);
    purple_core_init("openvk-sending-test");
    purple_set_blist(purple_blist_new());
    purple_conversations_set_ui_ops(&test_ui);
    purple_debug_set_enabled(TRUE);

    server = mock_http_start();
    mock_http_set_responder(server, sending_responder, NULL);
    api_base = mock_http_url(server, "/api.php");
    lp_base = mock_http_url(server, "/lp");

    g_test_add_func("/review/post-form-roundtrip", review_post_form_roundtrip);
    g_test_add_func("/review/closed-chat-kick-917", review_closed_chat_kick_917);
    g_test_add_func("/review/chat-name-callback-lookup", review_chat_name_callback_lookup);
    g_test_add_func("/review/chat-literal-display", review_chat_literal_display);
    g_test_add_func("/review/early-chat-echo-bad-reply", review_early_chat_echo_bad_reply);
    g_test_add_func("/review/early-chat-echo-during-backoff", review_early_chat_echo_during_backoff);
    g_test_add_func("/review/early-chat-echo-with-history", review_early_chat_echo_with_history);
    g_test_add_func("/p2/internal-name", p2_internal_name);
    g_test_add_func("/p2/same-title-two-windows", p2_same_title_two_windows);
    g_test_add_func("/p2/read-only-not-inherited",
                    p2_read_only_not_inherited);
    g_test_add_func("/p3/matrix-im", p3_matrix_im);
    g_test_add_func("/p3/matrix-chat", p3_matrix_chat);
    g_test_add_func("/p3/degenerate-input", p3_degenerate_input);
    g_test_add_func("/t2/membership-kick-cycle", t2_membership_kick_cycle);
    {
        static const gint64 peers[] = {7, 2000000005LL};
        guint i;

        for (i = 0; i < G_N_ELEMENTS(peers); i++) {
            const gchar *kind = i == 0 ? "im" : "chat";
            gchar *path;

#define ORDER_TEST(name, function) \
            path = g_strdup_printf("/history-order/%s/" name, kind); \
            g_test_add_data_func(path, &peers[i], function); \
            g_free(path)
            ORDER_TEST("auto", order_auto);
            ORDER_TEST("manual-and-immediate", order_manual);
            ORDER_TEST("overlap", order_overlap);
            ORDER_TEST("interleaved-live-history", review_history_live_interleaved);
            ORDER_TEST("sender-literal-display", review_history_sender_display);
            ORDER_TEST("reversed-fetches", order_reversed_fetches);
            ORDER_TEST("failure-and-empty", order_history_failure);
            ORDER_TEST("close-reopen", order_close_reopen);
            ORDER_TEST("reopen-before-reply", order_reopen_before_reply);
            ORDER_TEST("late-fetch-reopens", order_late_fetch_reopens);
            ORDER_TEST("own-send-during-history", order_own_send_during_history);
            ORDER_TEST("history-before-send-reply", order_history_before_send_reply);
            ORDER_TEST("fetch-fallback", order_fetch_fallback);
            ORDER_TEST("id-namespaces", order_id_namespaces);
            ORDER_TEST("finite-initial-batch", order_later_fetch_does_not_block);
            ORDER_TEST("repeated-while-loading", order_repeated_while_loading);
            ORDER_TEST("auto-reversed", order_auto_reversed);
            ORDER_TEST("loaded-reversed", order_loaded_reversed);
#undef ORDER_TEST
        }
    }
    g_test_add_func("/history-order/peers-independent", order_peers_are_independent);
    g_test_add_func("/history-order/launch-failure", order_launch_failure);
    g_test_add_func("/history-order/own-chat-echo-before-send-reply",
                    order_own_chat_echo_before_send_reply);
    g_test_add_func("/t3/web-own-im-open-window", t3_web_own_im_open_window);
    g_test_add_func("/t3/web-own-chat-open-window",
                    t3_web_own_chat_open_window);
    g_test_add_func("/t3/incoming-still-arrive", t3_incoming_still_arrive);
    g_test_add_func("/t3/plugin-send-no-echo-dup-im",
                    t3_plugin_send_no_echo_dup_im);
    g_test_add_func("/t3/plugin-send-no-echo-dup-chat",
                    t3_plugin_send_no_echo_dup_chat);
    g_test_add_func("/t3/inflight-echo-dropped-by-random-id",
                    t3_inflight_echo_dropped_by_random_id);
    g_test_add_func("/t3/repeated-event-single-display",
                    t3_repeated_event_single_display);
    g_test_add_func("/t3/closed-window-message-not-lost",
                    t3_closed_window_message_not_lost);
    g_test_add_func("/t3/history-and-event-no-duplicate",
                    t3_history_and_event_no_duplicate);
    g_test_add_func("/t3/own-random-freed-after-success",
                    t3_own_random_freed_after_success);
    g_test_add_func("/t3/retry-keeps-own-random-suppression",
                    t3_retry_keeps_own_random_suppression);
    g_test_add_func("/t3/im-ambiguous-tombstone-window",
                    t3_im_ambiguous_tombstone_window);
    g_test_add_func("/t3/tombstone-expiry-releases-random",
                    t3_tombstone_expiry_releases_random);
    g_test_add_func("/t3/tombstone-never-guards-other-peer",
                    t3_tombstone_never_guards_other_peer);
    g_test_add_func("/t3/refusal-releases-random-at-once",
                    t3_refusal_releases_random_at_once);
    g_test_add_func("/t3/tombstone-burst-stays-bounded",
                    t3_tombstone_burst_stays_bounded);
    g_test_add_func("/t3/chat-garbled-answer-late-echo-shows",
                    t3_chat_garbled_answer_late_echo_shows);
    g_test_add_func("/t3/close-with-armed-retry-is-safe",
                    t3_close_with_armed_retry_is_safe);

    result = g_test_run();

    sending_shutdown();
    queues_clear();
    mock_http_stop(server);
    g_free(api_base);
    g_free(lp_base);
    return result;
}
