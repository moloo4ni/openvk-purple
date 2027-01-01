/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * HTTP transport tests (T1) plus the large-response regression (P1).
 *
 * The test drives the REAL plugin HTTP path (src/http.c,
 * openvk_http_request) through the REAL libpurple 2.14.14 URL fetcher and
 * the REAL GLib main loop, against a local in-process mock server
 * (mock-http.c).  It pins down:
 *
 *  - a plain 200 response reaches the callback untouched;
 *  - a correct JSON response larger than libpurple's 512 KiB default
 *    limit still arrives completely and parses with openvk_json_parse()
 *    (the pre-fix code used purple_util_fetch_url_request(), which stops
 *    reading after 512 KiB);
 *  - an HTTP error response body is delivered so the API layer can
 *    report "invalid response";
 *  - a delayed response still completes;
 *  - a request longer than its timeout fails with "request timed out";
 *  - cancelling a request before the response never invokes the callback;
 *  - destroying the connection while a request is in flight cancels it
 *    without calling back (no use-after-free);
 *  - a failure that completes synchronously during the launch call
 *    (libpurple refuses https:// URLs when no SSL plugin is registered)
 *    is still delivered exactly once, before openvk_http_request returns;
 *  - POST bodies are transmitted completely, including explicit length
 *    handling for an absent body;
 *  - the callback fires exactly once and the request is removed from
 *    conn->requests in every scenario.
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

#include <libpurple/blist.h>
#include <libpurple/connection.h>
#include <libpurple/core.h>
#include <libpurple/debug.h>
#include <libpurple/eventloop.h>
#include <libpurple/prefs.h>
#include <libpurple/util.h>

#include "http.h"
#include "json.h"

#include "mock-http.h"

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

/* ------------------------------------------------------------------ server */

static MockHttpServer *server;
#define BIG_RESPONSE_SIZE (600 * 1024)
static gchar *big_response;

static void
test_responder(const MockHttpRequest *request, MockHttpResponse *response,
               gpointer user_data)
{
    (void)user_data;

    if (strcmp(request->path, "/big") == 0) {
        response->action = MOCK_HTTP_ACTION_RESPOND;
        response->status = 200;
        response->body = big_response;
        response->body_len = strlen(big_response);
        return;
    }
    if (strcmp(request->path, "/error") == 0) {
        response->action = MOCK_HTTP_ACTION_RESPOND;
        response->status = 404;
        response->body = "proxy says no";
        response->body_len = strlen(response->body);
        return;
    }
    if (strcmp(request->path, "/slow") == 0) {
        response->action = MOCK_HTTP_ACTION_DELAY_RESPOND;
        response->delay_ms = 300;
        response->status = 200;
        response->body = "{\"response\":2}";
        response->body_len = strlen(response->body);
        return;
    }
    if (strcmp(request->path, "/hold") == 0) {
        response->action = MOCK_HTTP_ACTION_HOLD;
        return;
    }
    if (strcmp(request->path, "/close") == 0) {
        response->action = MOCK_HTTP_ACTION_CLOSE;
        return;
    }
    if (strcmp(request->path, "/post") == 0) {
        response->action = MOCK_HTTP_ACTION_RESPOND;
        response->status = 200;
        response->body = "{\"response\":1}";
        response->body_len = strlen(response->body);
        return;
    }

    response->action = MOCK_HTTP_ACTION_RESPOND;
    response->status = 200;
    response->body = "{\"response\":{\"ok\":1}}";
    response->body_len = strlen(response->body);
}

/* ----------------------------------------------------------------- helpers */

typedef struct {
    GMainLoop *loop;
    gchar *body;  /* copy of the callback body, owned */
    gsize body_len;
    gchar *error; /* copy of the callback error, owned */
    gint calls;
} TestResult;

static gboolean
guard_quit_cb(gpointer data)
{
    GMainLoop *loop = data;
    g_main_loop_quit(loop);
    return FALSE;
}

/*
 * Run the loop until the callback quits it, but never longer than
 * timeout_ms.  If the callback arrives first, the leftover guard timer
 * is removed so it cannot fire during a later run.
 */
static gboolean
run_until_callback(GMainLoop *loop, TestResult *result, guint timeout_ms)
{
    guint guard = g_timeout_add(timeout_ms, guard_quit_cb, loop);

    g_main_loop_run(loop);
    if (result->calls == 0)
        g_source_remove(guard);
    return result->calls > 0;
}

static void
test_callback(OpenVkConnection *conn, const char *body, gsize body_len,
              const char *error, gpointer user_data)
{
    TestResult *result = user_data;

    (void)conn;

    g_assert_cmpint(result->calls, ==, 0); /* exactly once */
    result->calls++;
    result->body_len = body_len;
    if (body != NULL && body_len > 0)
        result->body = g_strndup(body, body_len);
    else
        result->body = NULL;
    result->error = g_strdup(error != NULL ? error : "");

    g_main_loop_quit(result->loop);
}

/* Timer glue so scheduled actions can run inside a main loop run. */

static gboolean
timed_quit_cb(gpointer data)
{
    GMainLoop *loop = data;
    g_main_loop_quit(loop);
    return FALSE;
}

/* ------------------------------------------------------------------- tests */

static void
http_success(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/ok");
    GError *error = NULL;
    cJSON *root;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 10000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert_cmpstr(result.error, ==, "");
    g_assert(result.body != NULL);
    g_assert_cmpuint(result.body_len, >, 0);

    root = openvk_json_parse(result.body, result.body_len);
    g_assert_nonnull(root);
    g_assert(cJSON_IsObject(root));
    cJSON_Delete(root);

    /* The request was removed from the connection. */
    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

/*
 * P1: the response is a valid JSON document well over libpurple's default
 * 512 KiB URL-fetch limit.  Before the max_len fix the transport itself
 * gave up reading the body, so the callback never saw the complete JSON.
 */
static void
http_large_response(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/big");
    GError *error = NULL;
    cJSON *root;
    cJSON *response;
    const gchar *padding;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert_cmpuint(strlen(big_response), >, 512 * 1024);

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 20000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert_cmpstr(result.error, ==, "");
    g_assert(result.body != NULL);

    /* The whole body reached the callback. */
    g_assert_cmpuint(result.body_len, >, 512 * 1024);
    g_assert_cmpuint(result.body_len, ==, strlen(big_response));
    g_assert(memcmp(result.body, big_response, result.body_len) == 0);

    /* And the complete JSON parses. */
    root = openvk_json_parse(result.body, result.body_len);
    g_assert_nonnull(root);
    g_assert(cJSON_IsObject(root));
    response = openvk_json_get_response(root);
    padding = openvk_json_get_string(response, "padding");
    g_assert_nonnull((gconstpointer)padding);
    g_assert_cmpuint(strlen(padding), >, 512 * 1024);
    cJSON_Delete(root);

    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

/*
 * An HTTP-level error response: libpurple hands the body over as data
 * (the transport succeeded), so the callback must see the body with no
 * transport error; the JSON layer then rejects it as an invalid response.
 */
static void
http_error_response(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/error");
    GError *error = NULL;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 10000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert_cmpstr(result.error, ==, "");
    g_assert(result.body != NULL);
    g_assert_cmpstr(result.body, ==, "proxy says no");

    g_assert(openvk_json_parse(result.body, result.body_len) == NULL);

    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

static void
http_delayed_response(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/slow");
    GError *error = NULL;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 10000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert_cmpstr(result.error, ==, "");
    g_assert(result.body != NULL);
    g_assert_cmpstr(result.body, ==, "{\"response\":2}");

    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

/* The server never answers; the plugin's own timeout must fire. */
static void
http_timeout(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/hold");
    GError *error = NULL;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 1, test_callback,
                                 &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 10000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert_cmpstr(result.error, ==, "request timed out");
    g_assert(result.body == NULL);
    g_assert_cmpuint(result.body_len, ==, 0);

    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

static gboolean
cancel_all_now(gpointer data)
{
    openvk_http_request_cancel_all((OpenVkConnection *)data);
    return FALSE;
}

/* Cancel before the response: the callback must never run. */
static void
http_cancel(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/hold");
    GError *error = NULL;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);
    g_assert(conn.requests != NULL);

    /* Let the connection settle, then cancel everything. */
    g_timeout_add(200, cancel_all_now, &conn);
    g_timeout_add(600, timed_quit_cb, result.loop);
    g_main_loop_run(result.loop);

    /* A short extra loop to prove no callback arrives late. */
    g_timeout_add(300, timed_quit_cb, result.loop);
    g_main_loop_run(result.loop);

    g_assert_cmpint(result.calls, ==, 0);
    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

/*
 * The server closes the socket without answering.  libpurple 2.14.14
 * treats the clean EOF with no bytes received as a successful (but empty)
 * response and hands over an empty body, which the plugin then reports to
 * the API layer as an invalid response.  The test pins down that NONE of
 * the paths below happens: no half-delivered body, no crash, no hang, no
 * second callback, and the request still leaves conn->requests.
 */
static void
http_server_closed_connection(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/close");
    GError *error = NULL;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 10000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert_cmpstr(result.error, ==, "");

    /* Empty body: nothing was received before the server vanished. */
    g_assert(result.body == NULL);
    g_assert_cmpuint(result.body_len, ==, 0);

    /* The API layer will reject the empty body as an invalid response. */
    g_assert(openvk_json_parse("", 0) == NULL);

    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

static gboolean
destroy_connection_now(gpointer data)
{
    openvk_connection_free((OpenVkConnection *)data);
    return FALSE;
}

/*
 * Destroying the connection (account disconnect) while the request is
 * still in flight must cancel it: no callback, no leftover request, no
 * use-after-free.  The connection is freed for real.
 */
static void
http_close_connection_during_request(void)
{
    OpenVkConnection *conn = g_new0(OpenVkConnection, 1);
    TestResult result;
    gchar *url = mock_http_url(server, "/hold");
    GError *error = NULL;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_request(conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);
    g_assert(conn->requests != NULL);

    /* Give the fetcher a moment to connect, then close the connection. */
    g_timeout_add(200, destroy_connection_now, conn);
    g_timeout_add(700, timed_quit_cb, result.loop);
    g_main_loop_run(result.loop);

    g_timeout_add(300, timed_quit_cb, result.loop);
    g_main_loop_run(result.loop);

    g_assert_cmpint(result.calls, ==, 0);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

/*
 * libpurple refuses https:// URLs as long as no SSL plugin is registered,
 * and it does that synchronously through the launch gap.  This test pins
 * down the launching/pending_complete machinery: the request is delivered
 * exactly once, before openvk_http_request returns.
 */
static void
http_synchronous_failure(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    GError *error = NULL;
    gchar *url;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert_cmpuint(mock_http_port(server), >, 0);
    url = g_strdup_printf("https://127.0.0.1:%u/never",
                          (guint)mock_http_port(server));

    g_assert(openvk_http_request(&conn, "GET", url, NULL, NULL,
                                 "application/json", 30, test_callback,
                                 &result, &error));
    g_assert_no_error(error);
    g_free(url);

    /* The error callback already ran synchronously. */
    g_assert_cmpint(result.calls, ==, 1);
    g_assert(result.error != NULL);
    g_assert_cmpuint(strlen(result.error), >, 0);
    g_assert(result.body == NULL);
    g_assert(conn.requests == NULL);

    /* And it never runs a second time. */
    g_timeout_add(300, timed_quit_cb, result.loop);
    g_main_loop_run(result.loop);
    g_assert_cmpint(result.calls, ==, 1);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
}

/* POST: the form body must arrive completely (explicit length handling). */
static void
http_post_body(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    gchar *url = mock_http_url(server, "/post");
    GError *error = NULL;
    gchar *path;
    gchar *captured;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    mock_http_clear_captures(server);

    g_assert(openvk_http_post(&conn, url, "v=5.131&message=hello%20world",
                              NULL, 30, test_callback, &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 10000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert_cmpstr(result.error, ==, "");
    g_assert(result.body != NULL);
    g_assert_cmpstr(result.body, ==, "{\"response\":1}");

    g_assert_cmpint(mock_http_request_count(server), ==, 1);
    g_assert_cmpint(mock_http_get_request_method(server, 0), ==,
                    MOCK_HTTP_POST);
    path = mock_http_get_request_path(server, 0);
    g_assert_cmpstr(path, ==, "/post");
    captured = mock_http_get_request_body(server, 0);
    g_assert_cmpstr(captured, ==, "v=5.131&message=hello%20world");
    g_free(path);
    g_free(captured);
    mock_http_clear_captures(server);

    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
    g_free(url);
}

/*
 * A request without a POST body (the GET path passes form_body = NULL)
 * must exercise the zero-length body handling without any strlen(NULL).
 * Loopback port 1 has no listener, so libpurple reports a transport
 * error quickly without depending on any external network.
 */
static void
http_null_body(void)
{
    OpenVkConnection conn = {0};
    TestResult result;
    GError *error = NULL;

    memset(&result, 0, sizeof(result));
    result.loop = g_main_loop_new(NULL, FALSE);

    g_assert(openvk_http_get(&conn, "http://127.0.0.1:1/unreachable",
                             "application/json", 30, test_callback,
                             &result, &error));
    g_assert_no_error(error);

    g_assert(run_until_callback(result.loop, &result, 10000));
    g_assert_cmpint(result.calls, ==, 1);
    g_assert(result.error != NULL);
    g_assert_cmpuint(strlen(result.error), >, 0);

    g_assert(conn.requests == NULL);

    g_free(result.body);
    g_free(result.error);
    g_main_loop_unref(result.loop);
}

/* --------------------------------------------------------------------- main */

int
main(int argc, char **argv)
{
    GString *payload;

    g_test_init(&argc, &argv, NULL);

    g_log_set_always_fatal(G_LOG_FATAL_MASK);

    payload = g_string_new("{\"response\":{\"count\":1,\"padding\":\"");
    {
        static const gchar *const alphabet = "abcdefghijklmnopqrstuvwxyz";
        guint i;

        for (i = 0; i < BIG_RESPONSE_SIZE; i++)
            g_string_append_c(payload, alphabet[i % 26]);
    }
    g_string_append(payload, "\",\"items\":[]}}");
    big_response = g_string_free(payload, FALSE);

    purple_util_set_user_dir("/dev/null");
    purple_eventloop_set_ui_ops(&test_eventloop);
    purple_core_init("openvk-http-test");
    purple_set_blist(purple_blist_new());
    purple_debug_set_enabled(TRUE);

    /* Keep loopback traffic away from any configured proxy. */
    purple_prefs_set_string("/purple/proxy/type", "none");

    server = mock_http_start();
    mock_http_set_responder(server, test_responder, NULL);
    g_assert_cmpuint(mock_http_port(server), >, 0);

    g_test_add_func("/http/success", http_success);
    g_test_add_func("/http/large-response", http_large_response);
    g_test_add_func("/http/error-response", http_error_response);
    g_test_add_func("/http/delayed-response", http_delayed_response);
    g_test_add_func("/http/timeout", http_timeout);
    g_test_add_func("/http/cancel", http_cancel);
    g_test_add_func("/http/server-closed-connection",
                    http_server_closed_connection);
    g_test_add_func("/http/close-connection-during-request",
                    http_close_connection_during_request);
    g_test_add_func("/http/synchronous-failure", http_synchronous_failure);
    g_test_add_func("/http/post-body", http_post_body);
    g_test_add_func("/http/null-body", http_null_body);

    {
        gint result = g_test_run();

        mock_http_stop(server);
        g_free(big_response);
        return result;
    }
}
