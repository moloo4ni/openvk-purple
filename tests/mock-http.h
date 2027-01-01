/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * A tiny in-process HTTP mock server used by the automated tests.  It is
 * the "local controlled HTTP mock server" required by the test plan: no
 * external hosts, no fixed ports (the kernel picks a free one), and every
 * response is decided by a per-test responder callback.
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

#ifndef OPENVK_MOCK_HTTP_H
#define OPENVK_MOCK_HTTP_H

#include <glib.h>

typedef enum {
    MOCK_HTTP_ACTION_RESPOND = 0,   /* send status/body and close */
    MOCK_HTTP_ACTION_DELAY_RESPOND, /* sleep delay_ms, then respond */
    MOCK_HTTP_ACTION_HOLD,          /* keep the connection open silently */
    MOCK_HTTP_ACTION_CLOSE,         /* close without any response */
} MockHttpAction;

typedef enum {
    MOCK_HTTP_GET = 0,
    MOCK_HTTP_POST,
    MOCK_HTTP_UNKNOWN,
} MockHttpMethod;

/* Populated by the server for every request; field values are owned by
 * the request and stay valid for the duration of the responder call. */
typedef struct {
    MockHttpMethod method;
    gchar *path;    /* URL path without the query string, e.g. "/method/x" */
    gchar *query;   /* raw query string after '?', or "" */
    GHashTable *params; /* parsed POST form merged with the query: str->str */
} MockHttpRequest;

/* Filled in by the responder callback.  body is read synchronously while
 * the responder is running and must stay valid until it returns. */
typedef struct {
    MockHttpAction action;
    guint status;    /* HTTP status used by _RESPOND actions */
    const gchar *body;
    gsize body_len;
    guint delay_ms;  /* used by MOCK_HTTP_ACTION_DELAY_RESPOND */
    gboolean owns_body; /* g_free() body after it was written out; lets
                          * responders hand over freshly allocated bodies */
} MockHttpResponse;

typedef void (*MockHttpResponder)(const MockHttpRequest *request,
                                  MockHttpResponse *response,
                                  gpointer user_data);

typedef struct _MockHttpServer MockHttpServer;

/* Bind a listening socket on 127.0.0.1 with an OS-chosen port. */
MockHttpServer *mock_http_start(void);

/* Stop the listener and free the server.  Active worker connections are
 * simply dropped; tests should finish them beforehand. */
void mock_http_stop(MockHttpServer *server);

guint16 mock_http_port(MockHttpServer *server);

/* "http://127.0.0.1:<port><path>"; free with g_free(). */
gchar *mock_http_url(MockHttpServer *server, const gchar *path);

void mock_http_set_responder(MockHttpServer *server, MockHttpResponder responder,
                              gpointer user_data);

/* Captured requests, oldest first; index may be 0..count-1. */
guint mock_http_request_count(MockHttpServer *server);
gchar *mock_http_get_request_path(MockHttpServer *server, guint index);
gchar *mock_http_get_request_query(MockHttpServer *server, guint index);
gchar *mock_http_get_request_body(MockHttpServer *server, guint index);
MockHttpMethod mock_http_get_request_method(MockHttpServer *server, guint index);

/* Decoded value of the named query parameter (URL-decoded) for the
 * request at index, or NULL when the parameter is absent.  For POST
 * requests the form body is searched as well.  Free with g_free(). */
gchar *mock_http_get_request_param(MockHttpServer *server, guint index,
                                     const gchar *name);

void mock_http_clear_captures(MockHttpServer *server);

#endif /* OPENVK_MOCK_HTTP_H */
