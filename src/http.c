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

#include "diag.h"

#include "json.h"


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
	gboolean image_response;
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

	if (request->image_response && error == NULL) {
		const gchar *headers_end = body != NULL
		    ? g_strstr_len(body, body_len, "\r\n\r\n") : NULL;
		const gchar *status = body != NULL ? memchr(body, ' ', body_len) : NULL;

		if (headers_end == NULL || status == NULL || status >= headers_end ||
		    status - body < 8 || strncmp(body, "HTTP/1.", 7) != 0 ||
		    headers_end - status < 4 || status[1] != '2' ||
		    !g_ascii_isdigit(status[2]) || !g_ascii_isdigit(status[3]) ||
		    (status[4] != ' ' && status[4] != '\r')) {
			error = "image HTTP response rejected";
			body = NULL;
			body_len = 0;
		} else {
			body_len -= headers_end + 4 - body;
			body = headers_end + 4;
		}
	}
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
                          const gchar *accept, gboolean http11, gchar **out_request,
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
	g_string_append_printf(request, "%s /%s HTTP/1.%d\r\n",
	                       post ? "POST" : "GET",
	                       (path != NULL && *path != '\0') ? path : "", http11 ? 1 : 0);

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

static gboolean
openvk_http_request_full(OpenVkConnection *conn, const gchar *method,
                         const gchar *url, const gchar *form_body,
                         const gchar *bearer_token, const gchar *accept,
                         guint timeout_seconds, OpenVkHttpCallback callback,
                         gpointer user_data, gboolean image_response, GError **error)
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

	/* HTTP/1.0 avoids chunked image bodies when the fetcher retains headers. */
	if (!openvk_http_build_request(method, url, form_body, bearer_token,
	                               accept, !image_response, &request_text, error))
		return FALSE;

	log_url = g_strdup(url);
	if (log_url != NULL) {
		gchar *query = strchr(log_url, '?');
		if (query != NULL)
			*query = '\0';
		/*
		 * Verbose-only per-request trace (DX-06).  The query string is
		 * cut away before logging: the long-poll URL carries its secret
		 * key there, and no other URL may leak a form or token either.
		 */
		openvk_debug_verbose(conn, "http: %s %s\n",
		                     g_ascii_strcasecmp(method, "POST") == 0
		                         ? "POST"
		                         : "GET",
		                     log_url);
		g_free(log_url);
	}

	request = g_new0(OpenVkHttpRequest, 1);
	request->conn = conn;
	request->callback = callback;
	request->user_data = user_data;
	request->launching = TRUE;
	request->image_response = image_response;
	conn->requests = g_list_prepend(conn->requests, request);
	request->link = conn->requests;

	/*
	 * libpurple's URL fetcher refuses to read more than 512 KiB by
	 * default (DEFAULT_MAX_HTTP_DOWNLOAD), which silently breaks large
	 * API pages such as messages.getConversations for a big account.
	 * Pass the plugin-wide payload limit explicitly instead; it matches
	 * openvk_json_parse() so a transportable response is always a
	 * parseable one.  request_text is always non-NULL (a full request is
	 * built for GET as well), so libpurple's internal strlen() never
	 * sees NULL; an absent POST body is encoded with a zero
	 * Content-Length in openvk_http_build_request().
	 *
	 * purple_util_fetch_url_request_len_with_account() exists since
	 * libpurple 2.6.0, so the supported 2.14.x line keeps working;
	 * the newer purple_util_fetch_url_request_data_len_with_account()
	 * (explicit request length) only appeared later in the 2.14.x
	 * series and is not used to keep the minimum version unchanged.
	 * The account makes libpurple honor the account's proxy settings.
	 */
	fetch = purple_util_fetch_url_request_len_with_account(
	    conn->account, url, TRUE, OPENVK_USER_AGENT, !image_response, request_text,
	    image_response, (gssize)OPENVK_JSON_MAX_SIZE, openvk_http_fetch_cb,
	    request);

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
openvk_http_request(OpenVkConnection *conn, const gchar *method,
                    const gchar *url, const gchar *form_body,
                    const gchar *bearer_token, const gchar *accept,
                    guint timeout_seconds, OpenVkHttpCallback callback,
                    gpointer user_data, GError **error)
{
	return openvk_http_request_full(conn, method, url, form_body, bearer_token,
	                                accept, timeout_seconds, callback, user_data,
	                                FALSE, error);
}

gboolean
openvk_http_get_image(OpenVkConnection *conn, const gchar *url,
                      guint timeout_seconds, OpenVkHttpCallback callback,
                      gpointer user_data, GError **error)
{
	return openvk_http_request_full(conn, "GET", url, NULL, NULL, "image/*",
	                                timeout_seconds, callback, user_data, TRUE, error);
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

	/* Verbose-only (DX-06): a graceful cancel neither runs the callback
	 * nor logs an error, so this is the only trace of the shutdown or
	 * window-close path that saw the request go. */
	openvk_debug_verbose(request != NULL ? request->conn : NULL,
	                     "http: request cancelled\n");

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
