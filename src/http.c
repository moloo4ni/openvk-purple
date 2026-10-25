/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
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

#include "http.h"

#include <libpurple/debug.h>
#include <libpurple/util.h>

#include <string.h>

#define OPENVK_USER_AGENT "openvk-purple/" OPENVK_VERSION
#define OPENVK_HTTP_MAX_URL 2048

struct _OpenVkHttpRequest {
	OpenVkConnection *conn;
	GList *link;
	PurpleUtilFetchUrlData *fetch;
	guint timeout_id;
	OpenVkHttpCallback callback;
	gpointer user_data;
	gboolean launching;
	gboolean pending_complete;
	gboolean completed;
	gchar *pending_body;
	gsize pending_len;
	gchar *pending_error;
};

GQuark
openvk_http_error_quark(void)
{
	return g_quark_from_static_string("openvk-http-error");
}

static void
openvk_http_request_unlink(OpenVkHttpRequest *request)
{
	if (request == NULL || request->conn == NULL || request->link == NULL)
		return;

	request->conn->requests =
	    g_list_delete_link(request->conn->requests, request->link);
	request->link = NULL;
}

static void
openvk_http_request_free(OpenVkHttpRequest *request)
{
	if (request == NULL)
		return;

	if (request->timeout_id != 0) {
		g_source_remove(request->timeout_id);
		request->timeout_id = 0;
	}

	g_free(request->pending_body);
	g_free(request->pending_error);
	g_free(request);
}

static void
openvk_http_request_deliver(OpenVkHttpRequest *request, const gchar *body,
                            gsize body_len, const gchar *error)
{
	OpenVkHttpCallback callback;
	gpointer user_data;
	OpenVkConnection *conn;

	g_return_if_fail(request != NULL);
	g_return_if_fail(!request->completed);

	request->completed = TRUE;
	callback = request->callback;
	user_data = request->user_data;
	conn = request->conn;
	request->callback = NULL;

	if (request->timeout_id != 0) {
		g_source_remove(request->timeout_id);
		request->timeout_id = 0;
	}

	/*
	 * Remove the request from the connection before invoking the callback.
	 * The callback may close the connection, which cancels every remaining
	 * request; the current request must not be on that list.
	 */
	openvk_http_request_unlink(request);

	callback(conn, body, body_len, error, user_data);
	openvk_http_request_free(request);
}

static gboolean
openvk_http_timeout_cb(gpointer user_data)
{
	OpenVkHttpRequest *request = user_data;

	request->timeout_id = 0;

	if (request->completed)
		return FALSE;

	if (request->fetch != NULL) {
		purple_util_fetch_url_cancel(request->fetch);
		request->fetch = NULL;
	}

	openvk_http_request_deliver(request, NULL, 0, "request timed out");
	return FALSE;
}

static void
openvk_http_fetch_cb(PurpleUtilFetchUrlData *url_data, gpointer user_data,
                     const gchar *url_text, gsize len,
                     const gchar *error_message)
{
	OpenVkHttpRequest *request = user_data;

	(void)url_data;

	if (request->completed)
		return;

	/* libpurple frees url_data immediately after this callback returns. */
	request->fetch = NULL;

	if (request->launching) {
		/*
		 * Some libpurple failure paths call the callback before
		 * purple_util_fetch_url_request() returns.  Keep the result
		 * alive until openvk_http_request() has finished launching.
		 */
		request->pending_complete = TRUE;

		if (url_text != NULL) {
			request->pending_body = g_malloc(len + 1);
			if (len > 0)
				memcpy(request->pending_body, url_text, len);
			request->pending_body[len] = '\0';
			request->pending_len = len;
		}

		request->pending_error = g_strdup(error_message);
		return;
	}

	openvk_http_request_deliver(request, url_text, len, error_message);
}

static gboolean
openvk_http_build_request(const gchar *method, const gchar *url,
                          const gchar *form_body, const gchar *bearer_token,
                          const gchar *accept, gchar **out_request,
                          GError **error)
{
	gchar *host = NULL;
	gchar *path = NULL;
	GString *request;
	gboolean https;
	gboolean post;
	const gchar *accept_value;
	gint port = 0;
	gsize body_len;

	g_return_val_if_fail(url != NULL, FALSE);
	g_return_val_if_fail(out_request != NULL, FALSE);

	*out_request = NULL;

	if (method == NULL ||
	    (g_ascii_strcasecmp(method, "GET") != 0 &&
	     g_ascii_strcasecmp(method, "POST") != 0)) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "Unsupported HTTP method.");
		return FALSE;
	}

	post = (g_ascii_strcasecmp(method, "POST") == 0);

	if (strlen(url) > OPENVK_HTTP_MAX_URL) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "API URL is too long.");
		return FALSE;
	}

	if (strpbrk(url, "\r\n") != NULL) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "API URL contains invalid characters.");
		return FALSE;
	}

	https = (g_ascii_strncasecmp(url, "https://", 8) == 0);
	if (!https && g_ascii_strncasecmp(url, "http://", 7) != 0) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "API URL must start with http:// or https://.");
		return FALSE;
	}

	if (bearer_token != NULL && strpbrk(bearer_token, "\r\n") != NULL) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "Access token contains invalid characters.");
		return FALSE;
	}

	accept_value = (accept != NULL && *accept != '\0') ? accept : "*/*";
	if (strpbrk(accept_value, "\r\n") != NULL ||
	    strlen(accept_value) > 128) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "The HTTP Accept header is invalid.");
		return FALSE;
	}

	if (!purple_url_parse(url, &host, &port, &path, NULL, NULL) ||
	    host == NULL || *host == '\0' || port <= 0 || port > 65535) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "Could not parse the API URL.");
		g_free(host);
		g_free(path);
		return FALSE;
	}

	body_len = (post && form_body != NULL) ? strlen(form_body) : 0;

	request = g_string_new(NULL);
	g_string_append_printf(request, "%s /%s HTTP/1.1\r\n",
	                       post ? "POST" : "GET",
	                       (path != NULL && *path != '\0') ? path : "");

	if ((https && port == 443) || (!https && port == 80))
		g_string_append_printf(request, "Host: %s\r\n", host);
	else
		g_string_append_printf(request, "Host: %s:%d\r\n", host, port);

	g_string_append_printf(request, "User-Agent: %s\r\n", OPENVK_USER_AGENT);
	g_string_append_printf(request, "Accept: %s\r\n", accept_value);
	g_string_append(request, "Accept-Encoding: identity\r\n");

	if (bearer_token != NULL && *bearer_token != '\0')
		g_string_append_printf(request, "Authorization: Bearer %s\r\n",
		                       bearer_token);

	if (post) {
		g_string_append(
		    request, "Content-Type: application/x-www-form-urlencoded\r\n");
		g_string_append_printf(request,
		                       "Content-Length: %" G_GSIZE_FORMAT "\r\n",
		                       body_len);
	}

	g_string_append(request, "Connection: close\r\n\r\n");

	if (body_len > 0)
		g_string_append_len(request, form_body, body_len);

	*out_request = g_string_free(request, FALSE);

	g_free(host);
	g_free(path);
	return TRUE;
}

gboolean
openvk_http_request(OpenVkConnection *conn, const gchar *method,
                    const gchar *url, const gchar *form_body,
                    const gchar *bearer_token, const gchar *accept,
                    guint timeout_seconds, OpenVkHttpCallback callback,
                    gpointer user_data, GError **error)
{
	OpenVkHttpRequest *request;
	PurpleUtilFetchUrlData *fetch;
	gchar *request_text = NULL;
	gchar *log_url;

	g_return_val_if_fail(conn != NULL, FALSE);
	g_return_val_if_fail(url != NULL, FALSE);
	g_return_val_if_fail(callback != NULL, FALSE);

	if (conn->closing) {
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "The connection is already closing.");
		return FALSE;
	}

	if (!openvk_http_build_request(method, url, form_body, bearer_token,
	                               accept, &request_text, error))
		return FALSE;

	log_url = g_strdup(url);
	if (log_url != NULL) {
		gchar *query = strchr(log_url, '?');
		if (query != NULL)
			*query = '\0';
		purple_debug_info(OPENVK_DEBUG_CATEGORY, "http: %s %s",
		                  g_ascii_strcasecmp(method, "POST") == 0 ? "POST"
		                                                         : "GET",
		                  log_url);
		g_free(log_url);
	}

	request = g_new0(OpenVkHttpRequest, 1);
	request->conn = conn;
	request->callback = callback;
	request->user_data = user_data;
	request->launching = TRUE;
	conn->requests = g_list_prepend(conn->requests, request);
	request->link = conn->requests;

	fetch = purple_util_fetch_url_request(
	    url, TRUE, OPENVK_USER_AGENT, TRUE, request_text, FALSE,
	    openvk_http_fetch_cb, request);

	g_free(request_text);
	request->launching = FALSE;

	if (request->pending_complete) {
		gchar *pending_body = request->pending_body;
		gchar *pending_error = request->pending_error;
		gsize pending_len = request->pending_len;

		request->pending_body = NULL;
		request->pending_error = NULL;

		openvk_http_request_deliver(request, pending_body, pending_len,
		                            pending_error);
		g_free(pending_body);
		g_free(pending_error);
		return TRUE;
	}

	if (fetch == NULL) {
		openvk_http_request_unlink(request);
		openvk_http_request_free(request);
		g_set_error(error, OPENVK_HTTP_ERROR, 0,
		            "Could not start the HTTP request.");
		return FALSE;
	}

	request->fetch = fetch;
	if (timeout_seconds == 0)
		timeout_seconds = OPENVK_HTTP_TIMEOUT_SECONDS;
	request->timeout_id = g_timeout_add_seconds(timeout_seconds,
	                                            openvk_http_timeout_cb,
	                                            request);

	if (request->timeout_id == 0) {
		purple_util_fetch_url_cancel(request->fetch);
		request->fetch = NULL;
		openvk_http_request_deliver(request, NULL, 0,
		                            "could not start request timeout");
	}

	return TRUE;
}

gboolean
openvk_http_post(OpenVkConnection *conn, const gchar *url,
                 const gchar *form_body, const gchar *bearer_token,
                 guint timeout_seconds, OpenVkHttpCallback callback,
                 gpointer user_data, GError **error)
{
	return openvk_http_request(conn, "POST", url, form_body, bearer_token,
	                           "application/json", timeout_seconds, callback,
	                           user_data, error);
}

gboolean
openvk_http_get(OpenVkConnection *conn, const gchar *url, const gchar *accept,
                guint timeout_seconds, OpenVkHttpCallback callback,
                gpointer user_data, GError **error)
{
	return openvk_http_request(conn, "GET", url, NULL, NULL, accept,
	                           timeout_seconds, callback, user_data, error);
}

void
openvk_http_request_cancel(OpenVkHttpRequest *request)
{
	if (request == NULL || request->completed)
		return;

	request->completed = TRUE;
	openvk_http_request_unlink(request);

	if (request->timeout_id != 0) {
		g_source_remove(request->timeout_id);
		request->timeout_id = 0;
	}

	if (request->fetch != NULL) {
		purple_util_fetch_url_cancel(request->fetch);
		request->fetch = NULL;
	}

	openvk_http_request_free(request);
}

void
openvk_http_request_cancel_all(OpenVkConnection *conn)
{
	if (conn == NULL)
		return;

	while (conn->requests != NULL)
		openvk_http_request_cancel(conn->requests->data);
}
