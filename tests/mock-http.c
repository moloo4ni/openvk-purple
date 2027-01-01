/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * See mock-http.h for the interface description.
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

#include "mock-http.h"

/* GStaticMutex is the only mutex primitive this mock can use while the
 * build pins GLIB_VERSION_MIN_REQUIRED/GLIB_VERSION_MAX_ALLOWED at 2.28
 * (g_mutex_init() on a heap-allocated GMutex only appeared in 2.32).
 * It is deprecated with GLib 2.32+, which the define silences for this
 * test-only file; the code behind it still works on every GLib. */
#define GLIB_DISABLE_DEPRECATION_WARNINGS

#include <gio/gio.h>
#include <string.h>

#define MOCK_HEADER_LIMIT (64 * 1024)
#define MOCK_BODY_LIMIT (10 * 1024 * 1024)

typedef struct {
    MockHttpMethod method;
    gchar *path;
    gchar *query;
    gchar *body;
} MockCapture;

struct _MockHttpServer {
    GSocketService *service;
    guint16 port;

    GStaticMutex lock; /* protects captures and the responder */

    MockHttpResponder responder;
    gpointer responder_data;

    GArray *captures; /* of MockCapture */
};

static void
mock_capture_clear(MockCapture *capture)
{
    g_free(capture->path);
    g_free(capture->query);
    g_free(capture->body);
    memset(capture, 0, sizeof(*capture));
}

/* Read from the socket until the end of the HTTP headers shows up. */
static GString *
mock_read_headers(GInputStream *stream)
{
    GString *buffer = g_string_new(NULL);
    guchar chunk[4096];

    while (buffer->len < MOCK_HEADER_LIMIT) {
        gssize got = g_input_stream_read(stream, chunk, sizeof(chunk), NULL, NULL);

        if (got <= 0)
            break;
        g_string_append_len(buffer, (const gchar *)chunk, (gsize)got);
        if (strstr(buffer->str, "\r\n\r\n") != NULL ||
            strstr(buffer->str, "\n\n") != NULL)
            return buffer;
    }

    g_string_free(buffer, TRUE);
    return NULL;
}

static gchar *
mock_url_decode_range(const gchar *text, gsize len)
{
    GString *out = g_string_sized_new(len + 1);
    gsize i;

    for (i = 0; i < len; i++) {
        if (text[i] == '%' && i + 2 < len &&
            g_ascii_isxdigit((guchar)text[i + 1]) &&
            g_ascii_isxdigit((guchar)text[i + 2])) {
            gint hi = g_ascii_xdigit_value(text[i + 1]);
            gint lo = g_ascii_xdigit_value(text[i + 2]);

            g_string_append_c(out, (gchar)(hi * 16 + lo));
            i += 2;
        } else if (text[i] == '+') {
            g_string_append_c(out, ' ');
        } else {
            g_string_append_c(out, text[i]);
        }
    }
    return g_string_free(out, FALSE);
}

static void
mock_parse_params(GHashTable *params, const gchar *form, gsize len)
{
    gsize start = 0;
    gsize i;

    for (i = 0; i <= len; i++) {
        if (i == len || form[i] == '&') {
            const gchar *pair = form + start;
            gsize pair_len = i - start;
            const gchar *eq = memchr(pair, '=', pair_len);
            gchar *key;
            gchar *value;

            if (pair_len > 0) {
                if (eq != NULL) {
                    key = mock_url_decode_range(pair, (gsize)(eq - pair));
                    value = mock_url_decode_range(
                        eq + 1, pair_len - (gsize)(eq - pair) - 1);
                } else {
                    key = mock_url_decode_range(pair, pair_len);
                    value = g_strdup("");
                }
                g_hash_table_replace(params, key, value);
            }
            start = i + 1;
        }
    }
}

/* Copy the request into the capture list (server takes ownership after). */
static void
mock_capture_request(MockHttpServer *server, const MockCapture *capture)
{
    static const gchar empty[] = "";
    MockCapture stored;

    stored.method = capture->method;
    stored.path = g_strdup(capture->path != NULL ? capture->path : empty);
    stored.query = g_strdup(capture->query != NULL ? capture->query : empty);
    stored.body = g_strdup(capture->body != NULL ? capture->body : empty);

    g_static_mutex_lock(&server->lock);
    g_array_append_vals(server->captures, &stored, 1);
    g_static_mutex_unlock(&server->lock);
}

static void
mock_respond(GOutputStream *output, guint status, const gchar *body,
             gsize body_len)
{
    GString *text = g_string_new(NULL);

    g_string_append_printf(
        text,
        "HTTP/1.0 %u X\r\nContent-Type: application/json\r\n"
        "Content-Length: %" G_GSIZE_FORMAT "\r\n"
        "Connection: close\r\n\r\n",
        status, body_len);
    if (body_len > 0)
        g_string_append_len(text, body, body_len);

    /* The client may have gone away already; handle write errors as EPIPE. */
    g_output_stream_write(output, text->str, text->len, NULL, NULL);
    g_string_free(text, TRUE);
}

static gboolean
mock_http_run(GThreadedSocketService *service, GSocketConnection *connection,
              GObject *source_object, gpointer user_data)
{
    MockHttpServer *server = user_data;
    GInputStream *input;
    GOutputStream *output;
    MockHttpResponse response;
    MockCapture capture;
    GHashTable *params = NULL;
    GString *raw = NULL;
    MockHttpRequest request;
    const gchar *cursor;
    const gchar *body_start;
    const gchar *line_start;
    const gchar *scan;
    gsize content_length = 0;
    GString *body = NULL;
    (void)service;
    (void)source_object;

    input = g_io_stream_get_input_stream(G_IO_STREAM(connection));
    output = g_io_stream_get_output_stream(G_IO_STREAM(connection));

    memset(&capture, 0, sizeof(capture));

    raw = mock_read_headers(input);
    if (raw == NULL)
        goto out;

    /* Parse the request line: "METHOD target HTTP/x.y". */
    {
        const gchar *space = strchr(raw->str, ' ');
        const gchar *space2;
        const gchar *line_end = strstr(raw->str, "\r\n");
        gchar *method_text;
        gchar *target = NULL;

        if (line_end == NULL)
            line_end = strstr(raw->str, "\n");
        if (space == NULL || line_end == NULL || space > line_end)
            goto out;

        method_text = g_strndup(raw->str, (gsize)(space - raw->str));
        space2 = strchr(space + 1, ' ');
        if (space2 != NULL) {
            target = g_strndup(space + 1, (gsize)(space2 - space - 1));
        } else {
            target = g_strndup(space + 1, (gsize)(line_end - space - 1));
        }

        if (g_ascii_strcasecmp(method_text, "GET") == 0)
            capture.method = MOCK_HTTP_GET;
        else if (g_ascii_strcasecmp(method_text, "POST") == 0)
            capture.method = MOCK_HTTP_POST;
        else
            capture.method = MOCK_HTTP_UNKNOWN;

        {
            const gchar *query_mark = strchr(target, '?');

            if (query_mark != NULL) {
                capture.path = g_strndup(target,
                                         (gsize)(query_mark - target));
                capture.query = g_strdup(query_mark + 1);
            } else {
                capture.path = g_strdup(target);
                capture.query = g_strdup("");
            }
        }

        g_free(method_text);
        g_free(target);
    }

    /* Split headers from the body (which may have arrived in the first
     * read chunk) and pick up Content-Length. */
    cursor = strstr(raw->str, "\r\n\r\n");
    if (cursor != NULL)
        body_start = cursor + 4;
    else {
        cursor = strstr(raw->str, "\n\n");
        if (cursor == NULL)
            goto out;
        body_start = cursor + 2;
    }

    line_start = raw->str;
    for (scan = raw->str; scan < body_start; scan++) {
        if (scan[0] == '\n') {
            if (strncasecmp(line_start, "Content-Length:", 15) == 0)
                content_length = (gsize)g_ascii_strtoll(line_start + 15,
                                                        NULL, 10);
            line_start = scan + 1;
        }
    }

    if (content_length > MOCK_BODY_LIMIT)
        goto out;

    body = g_string_new("");
    if ((gsize)(body_start - raw->str) < raw->len)
        g_string_append_len(body, body_start,
                            raw->len - (gsize)(body_start - raw->str));
    while (body->len < content_length) {
        guchar chunk[4096];
        gsize want = content_length - body->len;
        gssize got;

        if (want > sizeof(chunk))
            want = sizeof(chunk);
        got = g_input_stream_read(input, chunk, want, NULL, NULL);
        if (got <= 0)
            break;
        g_string_append_len(body, (const gchar *)chunk, (gsize)got);
    }
    capture.body = g_string_free(body, FALSE);
    body = NULL;

    /* Expose the parsed parameters to the responder. */
    params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (capture.query != NULL)
        mock_parse_params(params, capture.query, strlen(capture.query));
    if (capture.method == MOCK_HTTP_POST && capture.body != NULL)
        mock_parse_params(params, capture.body, strlen(capture.body));

    request.method = capture.method;
    request.path = capture.path;
    request.query = capture.query;
    request.params = params;

    mock_capture_request(server, &capture);

    memset(&response, 0, sizeof(response));
    response.action = MOCK_HTTP_ACTION_RESPOND;
    response.status = 200;
    response.body = "";
    response.body_len = 0;

    g_static_mutex_lock(&server->lock);
    if (server->responder != NULL)
        server->responder(&request, &response, server->responder_data);
    g_static_mutex_unlock(&server->lock);

    if (response.action == MOCK_HTTP_ACTION_CLOSE)
        goto out;

    if (response.action == MOCK_HTTP_ACTION_HOLD) {
        /* Keep the connection open under the client goes first. */
        g_usleep(15 * G_USEC_PER_SEC);
        goto out;
    }

    if (response.action == MOCK_HTTP_ACTION_DELAY_RESPOND)
        g_usleep((gulong)response.delay_ms * 1000);

    if (response.body == NULL) {
        response.body = "";
        response.body_len = 0;
    }
    mock_respond(output, response.status, response.body, response.body_len);

out:
    if (response.owns_body && response.body != NULL)
        g_free((gchar *)response.body);
    if (body != NULL)
        g_string_free(body, TRUE);
    if (params != NULL)
        g_hash_table_destroy(params);
    mock_capture_clear(&capture);
    if (raw != NULL)
        g_string_free(raw, TRUE);
    return TRUE; /* keep the service running */
}

MockHttpServer *
mock_http_start(void)
{
    MockHttpServer *server;
    GInetAddress *address;
    GSocketAddress *socket_address;
    GSocket *socket;
    GError *error = NULL;

    server = g_new0(MockHttpServer, 1);
    g_static_mutex_init(&server->lock);
    server->captures = g_array_new(FALSE, FALSE, sizeof(MockCapture));
    server->service = g_threaded_socket_service_new(8);

    socket = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
                          G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error(error);

    address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    socket_address = g_inet_socket_address_new(address, 0);
    g_assert(g_socket_bind(socket, socket_address, TRUE, &error));
    g_assert_no_error(error);
    g_assert(g_socket_listen(socket, &error));
    g_assert_no_error(error);
    g_assert(g_socket_listener_add_socket(G_SOCKET_LISTENER(server->service),
                                           socket, NULL, &error));
    g_assert_no_error(error);

    {
        GSocketAddress *bound = g_socket_get_local_address(socket, &error);

        g_assert_no_error(error);
        g_assert_nonnull(bound);
        server->port =
            g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
        g_object_unref(bound);
    }

    g_signal_connect(server->service, "run", G_CALLBACK(mock_http_run),
                     server);
    g_socket_service_start(G_SOCKET_SERVICE(server->service));

    g_object_unref(socket_address);
    g_object_unref(address);
    g_object_unref(socket);
    return server;
}

void
mock_http_stop(MockHttpServer *server)
{
    if (server == NULL)
        return;

    g_socket_service_stop(G_SOCKET_SERVICE(server->service));
    g_object_unref(server->service);

    while (server->captures->len > 0) {
        MockCapture *capture =
            &g_array_index(server->captures, MockCapture,
                           server->captures->len - 1);

        mock_capture_clear(capture);
        g_array_remove_index(server->captures, server->captures->len - 1);
    }
    g_array_free(server->captures, TRUE);
    g_static_mutex_free(&server->lock);
    g_free(server);
}

guint16
mock_http_port(MockHttpServer *server)
{
    return server->port;
}

gchar *
mock_http_url(MockHttpServer *server, const gchar *path)
{
    return g_strdup_printf("http://127.0.0.1:%u%s", (guint)server->port,
                           path != NULL ? path : "/");
}

void
mock_http_set_responder(MockHttpServer *server, MockHttpResponder responder,
                         gpointer user_data)
{
    g_static_mutex_lock(&server->lock);
    server->responder = responder;
    server->responder_data = user_data;
    g_static_mutex_unlock(&server->lock);
}

guint
mock_http_request_count(MockHttpServer *server)
{
    guint count;

    g_static_mutex_lock(&server->lock);
    count = server->captures->len;
    g_static_mutex_unlock(&server->lock);
    return count;
}

static void
mock_capture_snapshot(MockHttpServer *server, guint index, MockCapture *out)
{
    g_static_mutex_lock(&server->lock);
    if (index < server->captures->len) {
        MockCapture *capture =
            &g_array_index(server->captures, MockCapture, index);

        out->method = capture->method;
        out->path = g_strdup(capture->path != NULL ? capture->path : "");
        out->query = g_strdup(capture->query != NULL ? capture->query : "");
        out->body = g_strdup(capture->body != NULL ? capture->body : "");
    } else {
        memset(out, 0, sizeof(*out));
    }
    g_static_mutex_unlock(&server->lock);
}

gchar *
mock_http_get_request_path(MockHttpServer *server, guint index)
{
    MockCapture capture;

    mock_capture_snapshot(server, index, &capture);
    g_free(capture.query);
    g_free(capture.body);
    return capture.path;
}

gchar *
mock_http_get_request_query(MockHttpServer *server, guint index)
{
    MockCapture capture;

    mock_capture_snapshot(server, index, &capture);
    g_free(capture.path);
    g_free(capture.body);
    return capture.query;
}

gchar *
mock_http_get_request_body(MockHttpServer *server, guint index)
{
    MockCapture capture;

    mock_capture_snapshot(server, index, &capture);
    g_free(capture.path);
    g_free(capture.query);
    return capture.body;
}

MockHttpMethod
mock_http_get_request_method(MockHttpServer *server, guint index)
{
    MockCapture capture;
    MockHttpMethod method;

    mock_capture_snapshot(server, index, &capture);
    method = capture.method;
    g_free(capture.path);
    g_free(capture.query);
    g_free(capture.body);
    return method;
}

/* Decoded value of the named parameter: query string first, then the POST
 * form body.  The + escape is honored.  */
gchar *
mock_http_get_request_param(MockHttpServer *server, guint index,
                            const gchar *name)
{
    MockCapture capture;
    gchar *value = NULL;

    mock_capture_snapshot(server, index, &capture);
    if (name != NULL) {
        const gchar *sources[2];
        guint i;

        sources[0] = capture.query;
        sources[1] = (capture.method == MOCK_HTTP_POST) ? capture.body : NULL;

        for (i = 0; i < 2 && value == NULL; i++) {
            const gchar *form = sources[i];
            gsize len;

            if (form == NULL)
                continue;
            len = strlen(form);
            for (;;) {
                const gchar *eq = strchr(form, '=');
                const gchar *amp = strchr(form, '&');
                gsize field_len = (amp != NULL) ? (gsize)(amp - form) : len;
                gsize j;
                gchar *key;

                if (eq != NULL && (amp == NULL || eq < amp))
                    field_len = (gsize)(eq - form);
                if (field_len == 0)
                    goto next_field;

                key = mock_url_decode_range(form, field_len);
                if (strcmp(key, name) == 0) {
                    g_free(key);
                    if (eq != NULL && (amp == NULL || eq < amp)) {
                        const gchar *val = eq + 1;
                        gsize val_len = (amp != NULL)
                                            ? (gsize)(amp - val)
                                            : (gsize)(form + len - val);

                        value = mock_url_decode_range(val, val_len);
                    } else {
                        value = g_strdup("");
                    }
                    break;
                }
                g_free(key);

            next_field:
                j = (amp != NULL) ? (gsize)(amp - form) : len;
                if (j >= len || amp == NULL)
                    break;
                form = amp + 1;
                len -= j + 1;
            }
        }
    }
    g_free(capture.path);
    g_free(capture.query);
    g_free(capture.body);
    return value;
}

void
mock_http_clear_captures(MockHttpServer *server)
{
    guint i;

    g_static_mutex_lock(&server->lock);
    for (i = 0; i < server->captures->len; i++)
        mock_capture_clear(&g_array_index(server->captures, MockCapture, i));
    g_array_set_size(server->captures, 0);
    g_static_mutex_unlock(&server->lock);
}
