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

#include "longpoll.h"

#include "api.h"
#include "http.h"
#include "json.h"
#include "messages.h"
#include "peers.h"

#include <libpurple/debug.h>
#include <libpurple/notify.h>

#include <string.h>

#define OPENVK_LONGPOLL_TIMEOUT_SECONDS 40
#define OPENVK_LONGPOLL_MODE 490
#define OPENVK_LONGPOLL_VERSION 3
#define OPENVK_LONGPOLL_MAX_BACKOFF 60

struct _OpenVkLongpoll {
	OpenVkConnection *conn;
	gchar *server;
	gchar *key;
	gint64 ts;
	gint64 pts;
	guint retry_id;
	guint backoff;
	gboolean request_active;
	gboolean warned;
};

static void openvk_longpoll_request_server(OpenVkLongpoll *lp);
static void openvk_longpoll_request(OpenVkLongpoll *lp);

static void
openvk_longpoll_warn(OpenVkLongpoll *lp)
{
	if (lp == NULL || lp->conn == NULL || lp->conn->closing || lp->warned)
		return;

	lp->warned = TRUE;
	purple_notify_warning(
	    lp->conn->gc, "OpenVK",
	    "Live updates are unavailable",
	    "Pidgin will keep the account connected, but incoming messages and "
	    "presence changes may be delayed until the long-poll connection "
	    "recovers.");
}

static gboolean
openvk_longpoll_retry_cb(gpointer user_data)
{
	OpenVkLongpoll *lp = user_data;

	lp->retry_id = 0;

	if (lp->conn == NULL || lp->conn->closing)
		return FALSE;

	if (lp->server == NULL || lp->key == NULL)
		openvk_longpoll_request_server(lp);
	else
		openvk_longpoll_request(lp);

	return FALSE;
}

static void
openvk_longpoll_schedule_retry(OpenVkLongpoll *lp)
{
	guint delay;

	if (lp == NULL || lp->conn == NULL || lp->conn->closing ||
	    lp->retry_id != 0)
		return;

	delay = lp->backoff;
	if (delay == 0)
		delay = 1;
	if (lp->backoff < OPENVK_LONGPOLL_MAX_BACKOFF)
		lp->backoff *= 2;
	if (lp->backoff > OPENVK_LONGPOLL_MAX_BACKOFF)
		lp->backoff = OPENVK_LONGPOLL_MAX_BACKOFF;

	lp->retry_id = g_timeout_add_seconds(delay, openvk_longpoll_retry_cb, lp);
}

static void
openvk_longpoll_schedule_next(OpenVkLongpoll *lp, guint delay_ms)
{
	if (lp == NULL || lp->conn == NULL || lp->conn->closing ||
	    lp->retry_id != 0)
		return;

	if (delay_ms == 0)
		delay_ms = 50;

	lp->backoff = 1;
	lp->retry_id = g_timeout_add(delay_ms, openvk_longpoll_retry_cb, lp);
}

static gchar *
openvk_longpoll_url(OpenVkLongpoll *lp)
{
	const gchar *scheme;
	gchar ts[32];
	gchar pts[32];
	gchar *server;
	GString *url;
	gboolean has_query;

	if (lp == NULL || lp->conn == NULL || lp->server == NULL ||
	    lp->key == NULL)
		return NULL;

	if (g_ascii_strncasecmp(lp->server, "https://", 8) == 0 ||
	    g_ascii_strncasecmp(lp->server, "http://", 7) == 0) {
		server = g_strdup(lp->server);
	} else if (lp->server[0] == '/' && lp->server[1] == '/') {
		scheme = (lp->conn->api_base != NULL &&
		          g_ascii_strncasecmp(lp->conn->api_base, "http://", 7) == 0)
		             ? "http:"
		             : "https:";
		server = g_strdup_printf("%s%s", scheme, lp->server);
	} else {
		scheme = (lp->conn->api_base != NULL &&
		          g_ascii_strncasecmp(lp->conn->api_base, "http://", 7) == 0)
		             ? "http"
		             : "https";
		server = g_strdup_printf("%s://%s", scheme, lp->server);
	}

	g_snprintf(ts, sizeof(ts), "%" G_GINT64_FORMAT, lp->ts);
	g_snprintf(pts, sizeof(pts), "%" G_GINT64_FORMAT, lp->pts);

	url = g_string_new(server);
	g_free(server);

	has_query = (strchr(url->str, '?') != NULL);
	g_string_append(url, has_query ? "&key=" : "?key=");
	openvk_api_append_encoded(url, lp->key);
	g_string_append_printf(url, "&ts=%s", ts);
	if (lp->pts > 0)
		g_string_append_printf(url, "&pts=%s", pts);
	g_string_append_printf(url, "&mode=%d&version=%d", OPENVK_LONGPOLL_MODE,
	                       OPENVK_LONGPOLL_VERSION);

	return g_string_free(url, FALSE);
}

static void
openvk_longpoll_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                   const gchar *error, gpointer user_data)
{
	OpenVkLongpoll *lp = user_data;
	cJSON *root;
	cJSON *updates;
	cJSON *event;
	gint64 failed;
	gint64 ts;
	gboolean have_ts;
	gint update_count = 0;

	if (lp == NULL || conn == NULL || conn->closing ||
	    conn->longpoll != lp)
		return;

	lp->request_active = FALSE;

	if (error != NULL) {
		if (strcmp(error, "request timed out") == 0) {
			purple_debug_info(OPENVK_DEBUG_CATEGORY,
			                  "long-poll timeout, reconnecting");
			openvk_longpoll_schedule_next(lp, 50);
			return;
		}

		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll request failed: %s", error);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll returned invalid JSON");
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	failed = openvk_json_get_int64(root, "failed", 0);
	if (failed != 0) {
		ts = openvk_json_get_int64(root, "ts", 0);
		if (failed == 1 && ts > 0) {
			lp->ts = ts;
			cJSON_Delete(root);
			openvk_longpoll_schedule_next(lp, 50);
			return;
		}

		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll failed with code %" G_GINT64_FORMAT,
		                  failed);
		cJSON_Delete(root);
		g_free(lp->server);
		g_free(lp->key);
		lp->server = NULL;
		lp->key = NULL;
		lp->backoff = 1;
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	have_ts = FALSE;
	ts = openvk_json_get_int64(root, "ts", 0);
	if (ts > 0) {
		lp->ts = ts;
		have_ts = TRUE;
	}

	updates = cJSON_GetObjectItemCaseSensitive(root, "updates");
	if (cJSON_IsArray(updates)) {
		update_count = cJSON_GetArraySize(updates);
		cJSON_ArrayForEach(event, updates) {
			cJSON *code_item;
			cJSON *user_item;
			gint64 code;
			gint64 user_id;

			if (!cJSON_IsArray(event))
				continue;

			code_item = cJSON_GetArrayItem(event, 0);
			user_item = cJSON_GetArrayItem(event, 1);
			if (!cJSON_IsNumber(code_item) ||
			    !cJSON_IsNumber(user_item))
				continue;

			code = (gint64)code_item->valuedouble;
			user_id = (gint64)user_item->valuedouble;
			if (user_id < 0)
				user_id = -user_id;

			if (user_id <= 0)
				continue;

			if (code == 4) {
				cJSON *attachments = cJSON_GetArrayItem(event, 7);
				gint64 message_id = (gint64)cJSON_GetArrayItem(event, 1)->valuedouble;
				gint64 flags = 0;
				gint64 peer = 0;
				gint64 timestamp = 0;
				const gchar *text = NULL;
				gint64 from_id = 0;
				gboolean out = FALSE;

				if (cJSON_IsNumber(cJSON_GetArrayItem(event, 2)))
					flags = (gint64)cJSON_GetArrayItem(event, 2)->valuedouble;
				if (cJSON_IsNumber(cJSON_GetArrayItem(event, 3)))
					peer = (gint64)cJSON_GetArrayItem(event, 3)->valuedouble;
				if (cJSON_IsNumber(cJSON_GetArrayItem(event, 4)))
					timestamp = (gint64)cJSON_GetArrayItem(event, 4)->valuedouble;

				if (cJSON_GetArraySize(event) >= 7 &&
				    cJSON_IsString(cJSON_GetArrayItem(event, 6)))
					text = cJSON_GetArrayItem(event, 6)->valuestring;
				else if (cJSON_GetArraySize(event) >= 6 &&
				         cJSON_IsString(cJSON_GetArrayItem(event, 5)))
					text = cJSON_GetArrayItem(event, 5)->valuestring;

				out = ((flags & 2) != 0);
				if (attachments != NULL && cJSON_IsObject(attachments)) {
					from_id = openvk_json_get_int64(attachments, "from", 0);
					/* conversation_message_id may be used as cmid; keep in
					   message_id for now. */
				}
				if (from_id == 0) {
					if (out)
						from_id = conn->user_id;
					else if (peer > 0)
						from_id = peer;
					else if (peer < 0)
						from_id = peer;
				}

				if (peer != 0 && peer < 2000000000) {
					if (message_id > 0) {
						openvk_messages_fetch_by_id(
						    conn, peer, message_id, from_id, out,
						    (time_t)timestamp, text, attachments);
					} else if (text != NULL && *text != '\0') {
						openvk_messages_receive_event(
						    conn, 0, peer, from_id, out,
						    (time_t)timestamp, text, attachments);
					}
				}
			} else if (code == 8) {
				openvk_peer_update_online_user(conn, user_id, TRUE);
			} else if (code == 9) {
				openvk_peer_update_online_user(conn, user_id, FALSE);
			}
		}
	}

	cJSON_Delete(root);

	if (!have_ts) {
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll response has no ts");
	}

	lp->backoff = 1;
	openvk_longpoll_schedule_next(lp, update_count > 0 ? 50 : 1000);
}

static void
openvk_longpoll_request(OpenVkLongpoll *lp)
{
	gchar *url;
	GError *error = NULL;

	if (lp == NULL || lp->conn == NULL || lp->conn->closing ||
	    lp->request_active || lp->retry_id != 0)
		return;

	url = openvk_longpoll_url(lp);
	if (url == NULL) {
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "could not build long-poll URL");
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	lp->request_active = TRUE;
	if (!openvk_http_get(lp->conn, url, "application/json",
	                     OPENVK_LONGPOLL_TIMEOUT_SECONDS,
	                     openvk_longpoll_cb, lp, &error)) {
		lp->request_active = FALSE;
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "could not start long-poll request: %s",
		                  error != NULL ? error->message : "unknown error");
		g_clear_error(&error);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
	}

	g_free(url);
}

static void
openvk_longpoll_server_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                          const gchar *error, gpointer user_data)
{
	OpenVkLongpoll *lp = user_data;
	cJSON *root;
	cJSON *response;
	const gchar *server;
	const gchar *key;
	gint64 ts;
	gchar *message = NULL;
	gint code = 0;
	gboolean needs_validation = FALSE;

	if (lp == NULL || conn == NULL || conn->closing ||
	    conn->longpoll != lp)
		return;

	lp->request_active = FALSE;

	if (error != NULL) {
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll server request failed: %s", error);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll server response is invalid");
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	if (openvk_json_check_error(root, &code, &message, &needs_validation)) {
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll server error (code %d)", code);
		g_free(message);
		cJSON_Delete(root);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	response = openvk_json_get_response(root);
	if (!cJSON_IsObject(response)) {
		cJSON_Delete(root);
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll server response is missing data");
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	server = openvk_json_get_string(response, "server");
	key = openvk_json_get_string(response, "key");
	ts = openvk_json_get_int64(response, "ts", 0);
	if (server == NULL || *server == '\0' || key == NULL || *key == '\0' ||
	    ts <= 0) {
		cJSON_Delete(root);
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "long-poll server response is incomplete");
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	g_free(lp->server);
	g_free(lp->key);
	lp->server = g_strdup(server);
	lp->key = g_strdup(key);
	lp->ts = ts;
	lp->pts = openvk_json_get_int64(response, "pts", 0);
	lp->backoff = 1;
	lp->warned = FALSE;

	cJSON_Delete(root);

	purple_debug_info(
	    OPENVK_DEBUG_CATEGORY,
	    "long-poll server ready (ts %" G_GINT64_FORMAT ", pts %" G_GINT64_FORMAT
	    ")",
	    lp->ts, lp->pts);
	openvk_longpoll_request(lp);
}

static void
openvk_longpoll_request_server(OpenVkLongpoll *lp)
{
	GString *query;
	GError *error = NULL;

	if (lp == NULL || lp->conn == NULL || lp->conn->closing ||
	    lp->request_active || lp->retry_id != 0)
		return;

	query = g_string_new(NULL);
	openvk_api_append_pair(query, "need_pts", "1");
	openvk_api_append_pair(query, "lp_version", "3");
	openvk_api_append_pair(query, "use_ssl", "1");

	lp->request_active = TRUE;
	if (!openvk_api_method_request(lp->conn, "messages.getLongPollServer",
	                               query->str,
	                               openvk_longpoll_server_cb, lp, &error)) {
		lp->request_active = FALSE;
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "could not start long-poll server request: %s",
		                  error != NULL ? error->message : "unknown error");
		g_clear_error(&error);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
	}

	g_string_free(query, TRUE);
}

void
openvk_longpoll_start(OpenVkConnection *conn)
{
	OpenVkLongpoll *lp;

	if (conn == NULL || conn->closing || conn->longpoll != NULL)
		return;

	lp = g_new0(OpenVkLongpoll, 1);
	lp->conn = conn;
	lp->backoff = 1;

	conn->longpoll = lp;
	openvk_longpoll_request_server(lp);
}

void
openvk_longpoll_stop(OpenVkConnection *conn)
{
	OpenVkLongpoll *lp;

	if (conn == NULL || conn->longpoll == NULL)
		return;

	lp = conn->longpoll;
	conn->longpoll = NULL;

	if (lp->retry_id != 0) {
		g_source_remove(lp->retry_id);
		lp->retry_id = 0;
	}

	/*
	 * The caller must cancel the connection's HTTP requests before this
	 * function.  A cancelled request never invokes its callback, so the
	 * long-poll state can be freed safely.
	 */
	g_free(lp->server);
	g_free(lp->key);
	g_free(lp);
}
