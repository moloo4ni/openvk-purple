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
#include "diag.h"

#include "http.h"
#include "json.h"
#include "conversations.h"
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
	guint attempts;   /* failed cycles since the last healthy response */
	gboolean request_active;
	gboolean warned;  /* one user warning per unavailability episode */
};

static void openvk_longpoll_request_server(OpenVkLongpoll *lp);
static void openvk_longpoll_request(OpenVkLongpoll *lp);
static void openvk_longpoll_recovered(OpenVkLongpoll *lp);

static void
openvk_longpoll_warn(OpenVkLongpoll *lp)
{
	if (lp == NULL || lp->conn == NULL || lp->conn->closing || lp->warned)
		return;

	lp->warned = TRUE;
	purple_debug_warning(OPENVK_DEBUG_CATEGORY,
	                     "long-poll unavailable: live updates are delayed "
	                     "until the connection recovers\n");
	purple_notify_warning(
	    lp->conn->gc, "OpenVK",
	    "Live updates are unavailable",
	    "Pidgin will keep the account connected, but incoming messages and "
	    "presence changes may be delayed until the long-poll connection "
	    "recovers.");
}

/*
 * Recovery (DX-09): exactly one user notice and one state line when the
 * long poll works again after being down (warned had fired).  Called
 * wherever a healthy server exchange proves the connection: the server
 * handshake answer and a poll response that carries a usable ts.
 */
static void
openvk_longpoll_recovered(OpenVkLongpoll *lp)
{
	if (lp == NULL || lp->conn == NULL || lp->conn->closing || !lp->warned)
		return;

	lp->warned = FALSE;
	lp->attempts = 0;
	purple_debug_info(OPENVK_DEBUG_CATEGORY,
	                  "long-poll recovered: live updates restored\n");
	purple_notify_info(
	    lp->conn->gc, "OpenVK", "Live updates restored",
	    "Incoming messages and presence changes are delivered without "
	    "delay again.");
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

	lp->attempts++;
	openvk_debug_verbose(lp->conn,
	                     "long-poll: retry attempt %u scheduled in %us\n",
	                     lp->attempts, delay);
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
			/* The idle timeout is a normal end of a long poll round. */
			openvk_debug_verbose(conn,
			                     "long-poll: poll request timed out, "
			                     "reconnecting\n");
			openvk_longpoll_schedule_next(lp, 50);
			return;
		}

		openvk_debug_verbose(conn,
		                     "long-poll: poll request failed (network error): "
		                     "%s\n",
		                     error);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		openvk_debug_verbose(conn,
		                     "long-poll: poll returned invalid server "
		                     "response\n");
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
			/* A usable ts proves the server answered: the connection
			 * is healthy even though the history marker moved. */
			openvk_longpoll_recovered(lp);
			openvk_longpoll_schedule_next(lp, 50);
			return;
		}

		openvk_debug_verbose(conn,
		                     "long-poll: server failed with code %"
		                         G_GINT64_FORMAT "; requesting a new "
		                         "long-poll server\n",
		                     failed);
		cJSON_Delete(root);
		g_free(lp->server);
		g_free(lp->key);
		lp->server = NULL;
		lp->key = NULL;
		lp->backoff = 1;
		openvk_longpoll_warn(lp);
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
			gint64 code;

			if (!cJSON_IsArray(event))
				continue;

			code_item = cJSON_GetArrayItem(event, 0);
			if (!cJSON_IsNumber(code_item))
				continue;
			code = (gint64)code_item->valuedouble;

			if (code == 4) {
				OpenVkLongpollMessage message;

				if (!openvk_longpoll_parse_message(event, &message))
					continue;
				if (message.peer_id == 0)
					continue;

				/*
				 * A group-chat event 4 may be a service action
				 * (kick, invite, title change).  The OpenVK IM
				 * service reports member and title changes only
				 * this way: a kick or invite does not produce
				 * events 51/52, and the editChat event 52 arrives
				 * with zeroed ids.  Refresh the chat from these
				 * messages, and a self-kick also marks the window
				 * read-only.
				 */
				if (message.peer_id >= 2000000000LL) {
					OpenVkLongpollChatAction action;

					if (openvk_longpoll_parse_chat_action(&message,
					                                     &action)) {
						gint64 chat_id = message.peer_id -
						                 2000000000LL;

						if (g_strcmp0(action.source_act, "chat_photo_remove") == 0)
							openvk_peer_cache_chat_photo(conn, chat_id, NULL, TRUE);

						if (openvk_longpoll_action_changes_members(
						        action.source_act) ||
						    openvk_longpoll_action_changes_metadata(
						        action.source_act))
							openvk_chat_refresh(conn,
							                    (gint)chat_id);

						if (g_strcmp0(action.source_act,
						               "chat_kick_user") == 0 &&
						    action.mid > 0 &&
						    action.mid == conn->user_id)
							openvk_chat_mark_self_left(conn,
							                    chat_id);
					}
				}

				/*
				 * Every client of the own account receives its own sent
				 * messages back through long poll, with the outbox flag
				 * set.  The outbox flag alone must NOT be the reason to
				 * drop an event: a message typed in the web interface was
				 * never displayed by Pidgin.  Two records identify the
				 * echoes of messages this plugin sent itself:
				 *   - seen_messages holds the server-assigned message id
				 *     of every completed send (written when the local
				 *     echo was displayed);
				 *   - own_send_random_ids holds the random_id of every
				 *     request in flight and completed by this plugin,
				 *     which also covers the race of the event arriving
				 *     before the send response does.
				 * Anything else with the outbox flag is a message this
				 * Pidgin instance has not shown yet, so it is routed
				 * through the same path as incoming messages.
				 */
				/* Verbose-only event trace.  No message text and
				 * no random_id in the log (DX-09 privacy). */
				openvk_debug_verbose(
				    conn,
				    "long-poll: message id=%" G_GINT64_FORMAT
				        " peer=%" G_GINT64_FORMAT " flags=%"
				        G_GINT64_FORMAT " out=%d from=%"
				        G_GINT64_FORMAT "\n",
				    message.message_id, message.peer_id, message.flags,
				    message.out ? 1 : 0, message.from_id);

				if (message.out &&
				    ((message.random_id != 0 &&
				      openvk_messages_own_send_random(conn, message.peer_id,
				                                     message.random_id)) ||
				     (message.message_id > 0 &&
				      openvk_messages_message_seen(conn, message.peer_id,
				                                 message.message_id, 0)))) {
					openvk_messages_confirm_echo(
					    conn, message.peer_id, message.random_id,
					    message.message_id,
					    openvk_json_get_int64((cJSON *)message.attachments,
					        "conversation_message_id",
					        openvk_json_get_int64((cJSON *)message.attachments,
					                              "cmid", 0)),
					    (time_t)message.timestamp);
					/* Only a displayed row may add the ID to seen. */
					openvk_debug_verbose(conn,
				                    "long-poll: own echo "
				                    "dropped\n");
				} else if (message.message_id > 0) {
					/*
					 * Incoming messages and own messages sent from
					 * another client.  Fetch the full object so the
					 * display and the deduplication records use the
					 * authoritative text, sender, and out flag.
					 */
					openvk_messages_fetch_by_id(
					    conn, message.peer_id, message.message_id,
					    message.from_id, message.out,
					    (time_t)message.timestamp, message.text,
					    (cJSON *)message.attachments);
				} else if (message.text != NULL &&
				           *message.text != '\0') {
					openvk_messages_receive_event(
					    conn, 0, message.peer_id, message.from_id,
					    message.out, (time_t)message.timestamp,
					    message.text,
					    (cJSON *)message.attachments);
				}
			} else if (code == 8 || code == 9) {
				cJSON *user_item = cJSON_GetArrayItem(event, 1);
				gint64 user_id;

				if (!cJSON_IsNumber(user_item))
					continue;
				user_id = (gint64)user_item->valuedouble;
				if (user_id < 0)
					user_id = -user_id;
				if (user_id <= 0)
					continue;
				openvk_peer_update_online_user(conn, user_id,
				                               code == 8);
			} else if (code == 51 || code == 52) {
				gint64 chat_id = 0;

				if (openvk_longpoll_event_chat_id(event, &chat_id))
					openvk_chat_refresh(conn, (gint)chat_id);
			}
		}
	}

	cJSON_Delete(root);

	if (!have_ts)
		openvk_debug_verbose(conn,
		                     "long-poll: response has no ts\n");

	lp->backoff = 1;
	openvk_longpoll_recovered(lp);
	openvk_debug_verbose(conn,
	                     "long-poll: response processed (%d events)\n",
	                     update_count);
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
		openvk_debug_verbose(lp->conn,
		                     "long-poll: could not build the poll URL\n");
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	lp->request_active = TRUE;
	if (!openvk_http_get(lp->conn, url, "application/json",
	                     OPENVK_LONGPOLL_TIMEOUT_SECONDS,
	                     openvk_longpoll_cb, lp, &error)) {
		lp->request_active = FALSE;
		openvk_debug_verbose(lp->conn,
		                     "long-poll: could not start the poll request "
		                     "(request error): %s\n",
		                     error != NULL ? error->message
		                                   : "unknown error");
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
		openvk_debug_verbose(conn,
		                     "long-poll: server request failed (network "
		                     "error): %s\n",
		                     error);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		openvk_debug_verbose(conn,
		                     "long-poll: server response is invalid server "
		                     "response\n");
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	if (openvk_json_check_error(root, &code, &message, &needs_validation)) {
		openvk_debug_verbose(conn,
		                     "long-poll: server request failed (OpenVK "
		                     "error %d)\n",
		                     code);
		g_free(message);
		cJSON_Delete(root);
		openvk_longpoll_warn(lp);
		openvk_longpoll_schedule_retry(lp);
		return;
	}

	response = openvk_json_get_response(root);
	if (!cJSON_IsObject(response)) {
		cJSON_Delete(root);
		openvk_debug_verbose(conn,
		                     "long-poll: server response is missing "
		                     "data\n");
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
		openvk_debug_verbose(conn,
		                     "long-poll: server response is incomplete\n");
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

	cJSON_Delete(root);

	/* A fresh server answer is the reconnect point of the long poll;
	 * the poll itself proves live updates right after it. */
	openvk_debug_verbose(
	    lp->conn,
	    "long-poll: server ready (ts %" G_GINT64_FORMAT ", pts %"
	        G_GINT64_FORMAT ")\n",
	    lp->ts, lp->pts);
	openvk_longpoll_recovered(lp);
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
		openvk_debug_verbose(lp->conn,
		                     "long-poll: could not start the server "
		                     "request (request error): %s\n",
		                     error != NULL ? error->message
		                                   : "unknown error");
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
	purple_debug_info(OPENVK_DEBUG_CATEGORY, "long-poll started\n");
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

	/* State change, not a failure: always visible (DX-06 contract). */
	purple_debug_info(OPENVK_DEBUG_CATEGORY, "long-poll stopped\n");

	/*
	 * The caller must cancel the connection's HTTP requests before this
	 * function.  A cancelled request never invokes its callback, so the
	 * long-poll state can be freed safely.
	 */
	g_free(lp->server);
	g_free(lp->key);
	g_free(lp);
}


/*
 * Parse a version 3 "new message" event (code 4).
 *
 * The layout is:
 *   [4, msg_id, flags, peer_id, ts, "", text, attachments, random_id, ...]
 *
 * OpenVK's own implementation stores the text at index 6; older responses put
 * it at index 5, so fall back to that.  Attachments are an object that carries
 * the real sender in its "from" field, which matters for group chats where
 * peer_id is the chat (2000000000 + chat_id), not the author.
 */
gboolean
openvk_longpoll_parse_message(const cJSON *event, OpenVkLongpollMessage *message)
{
    const cJSON *item;
    gint size;

    if (message == NULL)
        return FALSE;

    memset(message, 0, sizeof(*message));

    if (!cJSON_IsArray((cJSON *)event))
        return FALSE;

    size = cJSON_GetArraySize((cJSON *)event);
    if (size < 4)
        return FALSE;

    item = cJSON_GetArrayItem((cJSON *)event, 0);
    if (!cJSON_IsNumber((cJSON *)item) || (gint64)item->valuedouble != 4)
        return FALSE;

    item = cJSON_GetArrayItem((cJSON *)event, 1);
    if (cJSON_IsNumber((cJSON *)item))
        message->message_id = (gint64)item->valuedouble;

    item = cJSON_GetArrayItem((cJSON *)event, 2);
    if (cJSON_IsNumber((cJSON *)item))
        message->flags = (gint64)item->valuedouble;

    item = cJSON_GetArrayItem((cJSON *)event, 3);
    if (cJSON_IsNumber((cJSON *)item))
        message->peer_id = (gint64)item->valuedouble;

    item = cJSON_GetArrayItem((cJSON *)event, 4);
    if (cJSON_IsNumber((cJSON *)item))
        message->timestamp = (gint64)item->valuedouble;

    if (size > 6 && cJSON_IsString(cJSON_GetArrayItem((cJSON *)event, 6)))
        message->text = cJSON_GetArrayItem((cJSON *)event, 6)->valuestring;
    else if (size > 5 && cJSON_IsString(cJSON_GetArrayItem((cJSON *)event, 5)))
        message->text = cJSON_GetArrayItem((cJSON *)event, 5)->valuestring;

    if (size > 7)
        message->attachments = cJSON_GetArrayItem((cJSON *)event, 7);

    /*
     * With the mode the plugin requests (return random_id), the event
     * carries the random_id of messages.send right after the attachments.
     * An event without it leaves the counter at zero.
     */
    item = cJSON_GetArrayItem((cJSON *)event, 8);
    if (cJSON_IsNumber((cJSON *)item))
        message->random_id = (gint64)item->valuedouble;

    message->out = ((message->flags & 2) != 0);

    if (message->attachments != NULL &&
        cJSON_IsObject((cJSON *)message->attachments))
        message->from_id =
            openvk_json_get_int64((cJSON *)message->attachments, "from", 0);

    if (message->from_id == 0 && !message->out && message->peer_id > 0 &&
        message->peer_id < 2000000000LL)
        message->from_id = message->peer_id;

    return TRUE;
}

gboolean
openvk_longpoll_event_chat_id(const cJSON *event, gint64 *chat_id)
{
    const cJSON *code_item;
    const cJSON *peer_item;
    gint64 code;
    gint64 peer_id = 0;
    gint64 raw_chat_id;

    if (chat_id != NULL)
        *chat_id = 0;
    if (!cJSON_IsArray((cJSON *)event) || cJSON_GetArraySize((cJSON *)event) < 2)
        return FALSE;

    code_item = cJSON_GetArrayItem((cJSON *)event, 0);
    if (!cJSON_IsNumber((cJSON *)code_item))
        return FALSE;
    code = (gint64)code_item->valuedouble;

    if (code == 4) {
        if (cJSON_GetArraySize((cJSON *)event) < 4)
            return FALSE;
        peer_item = cJSON_GetArrayItem((cJSON *)event, 3);
        if (!cJSON_IsNumber((cJSON *)peer_item))
            return FALSE;
        peer_id = (gint64)peer_item->valuedouble;
    } else if (code == 51) {
        peer_item = cJSON_GetArrayItem((cJSON *)event, 1);
        if (!cJSON_IsNumber((cJSON *)peer_item))
            return FALSE;
        raw_chat_id = (gint64)peer_item->valuedouble;
        if (raw_chat_id <= 0)
            return FALSE;
        peer_id = (raw_chat_id >= 2000000000LL) ? raw_chat_id
                                                  : (2000000000LL + raw_chat_id);
    } else if (code == 52) {
        if (cJSON_GetArraySize((cJSON *)event) < 3)
            return FALSE;
        peer_item = cJSON_GetArrayItem((cJSON *)event, 2);
        if (!cJSON_IsNumber((cJSON *)peer_item))
            return FALSE;
        peer_id = (gint64)peer_item->valuedouble;
    } else {
        return FALSE;
    }

    if (peer_id < 2000000000LL)
        return FALSE;
    if (chat_id != NULL)
        *chat_id = peer_id - 2000000000LL;
    return (peer_id - 2000000000LL) > 0;
}

static gint64
openvk_longpoll_source_mid(const cJSON *attachments)
{
    const cJSON *item;

    if (!cJSON_IsObject((cJSON *)attachments))
        return 0;

    item = cJSON_GetObjectItemCaseSensitive((cJSON *)attachments,
                                             "source_mid");
    if (cJSON_IsNumber((cJSON *)item))
        return (gint64)((cJSON *)item)->valuedouble;
    if (cJSON_IsString((cJSON *)item) && item->valuestring != NULL) {
        gchar *end = NULL;
        gint64 value = g_ascii_strtoll(item->valuestring, &end, 10);

        if (end != item->valuestring)
            return value;
    }
    return 0;
}

/*
 * Extract the service action of a group-chat event-4 message.
 *
 * OpenVK IM encodes membership and title changes as ordinary message events
 * whose attachments carry "source_act" (the action name), "source_mid"
 * (the affected user id, sometimes as a string), and "from" (the actor).
 */
gboolean
openvk_longpoll_parse_chat_action(const OpenVkLongpollMessage *message,
                                  OpenVkLongpollChatAction *action)
{
    const cJSON *item;

    if (message == NULL || action == NULL)
        return FALSE;

    memset(action, 0, sizeof(*action));

    if (message->peer_id < 2000000000LL ||
        !cJSON_IsObject((cJSON *)message->attachments))
        return FALSE;

    item = cJSON_GetObjectItemCaseSensitive((cJSON *)message->attachments,
                                            "source_act");
    if (!cJSON_IsString((cJSON *)item) || item->valuestring == NULL ||
        *item->valuestring == '\0')
        return FALSE;

    action->source_act = item->valuestring;
    action->mid = openvk_longpoll_source_mid(message->attachments);
    action->from = openvk_json_get_int64((cJSON *)message->attachments,
                                         "from", 0);
    return TRUE;
}

static gboolean
openvk_longpoll_action_in(const gchar *source_act, const gchar *const *list)
{
    guint i;

    if (source_act == NULL)
        return FALSE;

    for (i = 0; list[i] != NULL; i++) {
        if (g_strcmp0(source_act, list[i]) == 0)
            return TRUE;
    }
    return FALSE;
}

gboolean
openvk_longpoll_action_changes_members(const gchar *source_act)
{
    static const gchar *const actions[] = {
        "chat_invite_user",
        "chat_invite_user_by_link",
        "chat_kick_user",
        "chat_moderator_add",
        "chat_moderator_remove",
        NULL,
    };

    return openvk_longpoll_action_in(source_act, actions);
}

gboolean
openvk_longpoll_action_changes_metadata(const gchar *source_act)
{
    static const gchar *const actions[] = {
        "chat_create",
        "chat_title_update",
        "chat_photo_update",
        "chat_photo_remove",
        "chat_pin_message",
        "chat_unpin_message",
        NULL,
    };

    return openvk_longpoll_action_in(source_act, actions);
}
