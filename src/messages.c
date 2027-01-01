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

#include "messages.h"

#include "api.h"
#include "diag.h"

#include "conversations.h"
#include "peers.h"

#include <libpurple/account.h>
#include <libpurple/blist.h>
#include <libpurple/conversation.h>
#include <libpurple/debug.h>
#include <libpurple/notify.h>
#include <libpurple/privacy.h>
#include <libpurple/server.h>
#include <libpurple/status.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    gint64 id;
    gint64 cmid;
    gint64 random_id;
    gint64 peer_id;
    gint64 from_id;
    gboolean out;
    gboolean history;
    time_t date;
    gchar *text;
    cJSON *attachments;
} OpenVkMessageItem;

typedef struct {
    OpenVkConnection *conn;
    gint64 peer_id;
    gint64 random_id;
    gchar *message;
    gint retries;
    guint retry_id;
    gboolean is_chat;
    gint64 chat_id;
    gboolean displayed;
    gint64 echo_id;
    gint64 echo_cmid;
    time_t echo_date;
} OpenVkPendingSend;

static void
openvk_pending_send_free(OpenVkPendingSend *pending)
{
    if (pending == NULL)
        return;
    if (pending->retry_id != 0) {
        g_source_remove(pending->retry_id);
        pending->retry_id = 0;
    }
    g_free(pending->message);
    g_free(pending);
}

void
openvk_messages_confirm_echo(OpenVkConnection *conn, gint64 peer_id,
                              gint64 random_id, gint64 id, gint64 cmid,
                              time_t date)
{
    GList *cursor;

    if (conn == NULL || id <= 0)
        return;
    for (cursor = conn->pending_sends; cursor != NULL; cursor = cursor->next) {
        OpenVkPendingSend *pending = cursor->data;

        if (pending->is_chat && pending->peer_id == peer_id &&
            pending->random_id == random_id) {
            pending->echo_id = id;
            pending->echo_cmid = cmid;
            pending->echo_date = date;
            return;
        }
    }
}

static void openvk_message_item_free(OpenVkMessageItem *item);

typedef struct {
    gint64 peer_id;
    gboolean is_chat;
    GList *pending;
    gboolean history_done;
    gboolean closed;
} OpenVkHistoryRequest;

static void
openvk_history_request_free(OpenVkHistoryRequest *request)
{
    if (request == NULL)
        return;
    g_list_free_full(request->pending,
                     (GDestroyNotify)openvk_message_item_free);
    g_free(request);
}

typedef struct {
    gint64 peer_id;
    gint64 message_id;
    gint64 from_id;
    gboolean out;
    time_t date;
    gchar *text;
    cJSON *attachments;
    OpenVkMessageItem *message;
    gboolean completed;
    gboolean history_wait;
} OpenVkFetchContext;

/*
 * One classified report for a failed history load (DX-08):
 *  - a single system row in the conversation (never more than one);
 *  - a single warning log line with the peer id and the class detail;
 *  - no row for a graceful cancel (the conversation is already closed or
 *    the account is shutting down) -- then only a verbose trace remains.
 */
static void
openvk_history_fail(OpenVkConnection *conn, OpenVkHistoryRequest *request,
                    PurpleConversation *conv, OpenVkErrorClass klass, gint code,
                    const gchar *raw)
{
	gchar *detail = openvk_error_detail(conn, klass, code, raw);

	if (conv == NULL) {
		openvk_debug_verbose(conn,
		                     "history: load for peer %" G_GINT64_FORMAT
		                     " cancelled %s\n",
		                     request->peer_id, detail);
	} else {
		gchar *text =
		    g_strdup_printf("Could not load the OpenVK history %s. "
		                     "Close and reopen the conversation to try "
		                     "again.",
		                     detail);

		purple_conversation_write(conv, NULL, text, PURPLE_MESSAGE_ERROR,
		                          time(NULL));
		purple_debug_warning(
		    OPENVK_DEBUG_CATEGORY,
		    "history: load for peer %" G_GINT64_FORMAT " failed %s\n",
		    request->peer_id, detail);
		g_free(text);
	}

	g_free(detail);
}

static void openvk_messages_history_write(OpenVkConnection *conn,
                                          OpenVkHistoryRequest *request,
                                          GList *messages);
static gint openvk_message_item_compare(gconstpointer a, gconstpointer b);
static gboolean openvk_messages_retry_send(gpointer user_data);
static void openvk_fetch_context_free(OpenVkFetchContext *context);
static void openvk_messages_history_cb(OpenVkConnection *conn, const gchar *body,
                                      gsize len, const gchar *error,
                                      gpointer user_data);
static void openvk_messages_get_by_id_cb(OpenVkConnection *conn,
                                        const gchar *body, gsize len,
                                        const gchar *error,
                                        gpointer user_data);

gchar *
openvk_messages_seen_key(gint64 peer_id, gint64 id)
{
    return g_strdup_printf("%" G_GINT64_FORMAT ":%" G_GINT64_FORMAT, peer_id,
                           id);
}

static gchar *
openvk_messages_cmid_key(gint64 peer_id, gint64 cmid)
{
    return g_strdup_printf("%" G_GINT64_FORMAT ":c%" G_GINT64_FORMAT,
                           peer_id, cmid);
}

void
openvk_messages_seen_add(OpenVkConnection *conn, gint64 peer_id, gint64 id,
                         gint64 cmid)
{
    gchar *key;

    if (conn == NULL || conn->seen_messages == NULL)
        return;
    if (id > 0) {
        key = openvk_messages_seen_key(peer_id, id);
        g_hash_table_insert(conn->seen_messages, key, NULL);
    }
    if (cmid > 0) {
        key = openvk_messages_cmid_key(peer_id, cmid);
        g_hash_table_insert(conn->seen_messages, key, NULL);
    }
}

static gboolean
openvk_messages_seen(OpenVkConnection *conn, gint64 peer_id, gint64 id,
                     gint64 cmid)
{
    gchar *key;
    gboolean result = FALSE;

    if (conn == NULL || conn->seen_messages == NULL)
        return FALSE;
    if (id > 0) {
        key = openvk_messages_seen_key(peer_id, id);
        result = g_hash_table_contains(conn->seen_messages, key);
        g_free(key);
        if (result)
            return TRUE;
    }
    if (cmid > 0) {
        key = openvk_messages_cmid_key(peer_id, cmid);
        result = g_hash_table_contains(conn->seen_messages, key);
        g_free(key);
    }
    return result;
}

/*
 * The check is public: longpoll.c must be able to tell the echo of an
 * already displayed message from the first delivery of a message the
 * account sent through another client.
 */
gboolean
openvk_messages_message_seen(OpenVkConnection *conn, gint64 peer_id,
                              gint64 id, gint64 cmid)
{
    return openvk_messages_seen(conn, peer_id, id, cmid);
}

static void
openvk_messages_own_send_maintain(OpenVkConnection *conn, guint ceiling);

/*
 * Every own long-poll echo carries the random_id the sending client chose.
 * Register the random_id of every send as soon as the request is issued,
 * before the response arrives: a long-poll echo of that send may reach the
 * plugin while messages.send is still in flight.
 *
 * The peer is stored too, so a colliding random value of another peer is
 * never mistaken for an own echo.
 */
static void
openvk_messages_own_send_add(OpenVkConnection *conn, gint64 peer_id,
                             gint64 random_id)
{
    gchar *key;
    OpenVkOwnRandomRecord *record;

    if (conn == NULL || conn->own_random_ids == NULL || random_id <= 0)
        return;

    /* Every outgoing message is also a chance to bury the tombstones
     * whose suppression window is over, so the table cannot grow
     * without bound for as long as the account keeps sending. */
    openvk_messages_own_send_maintain(conn, 0);

    key = g_strdup_printf("%" G_GINT64_FORMAT, random_id);
    record = g_hash_table_lookup(conn->own_random_ids, key);
    if (record != NULL) {
        /* The random value was drawn again: the fresh send takes the
         * record over and makes it active again, whatever the old
         * entry was suppressing. */
        record->peer_id = peer_id;
        record->expires = 0;
        g_free(key);
        return;
    }
    record = g_new0(OpenVkOwnRandomRecord, 1);
    record->peer_id = peer_id;
    record->expires = 0;
    g_hash_table_insert(conn->own_random_ids, key, record);
}

gboolean
openvk_messages_own_send_random(OpenVkConnection *conn, gint64 peer_id,
                                 gint64 random_id)
{
    gchar *key;
    OpenVkOwnRandomRecord *record;

    if (conn == NULL || conn->own_random_ids == NULL || random_id <= 0)
        return FALSE;

    key = g_strdup_printf("%" G_GINT64_FORMAT, random_id);
    record = g_hash_table_lookup(conn->own_random_ids, key);
    if (record == NULL || record->peer_id != peer_id) {
        g_free(key);
        return FALSE;
    }
    if (record->expires != 0) {
        if ((time_t)time(NULL) >= record->expires) {
            /* The bounded suppression window of an ambiguous send
             * closed: the record has nothing left to protect, and the
             * message behind this event is not an own echo anymore.
             * It dies right here so the random value cannot swallow a
             * later unrelated message of the web client. */
            g_hash_table_remove(conn->own_random_ids, key);
            g_free(key);
            return FALSE;
        }
    }
    /* An active send (in flight or retrying) or a tombstone inside
     * its window: the echo behind this event stays suppressed. */
    g_free(key);
    return TRUE;
}

/*
 * Drop the random_id record once it is no longer needed to recognize the
 * own echo.  Called only when the send is FINALLY resolved: never between
 * two attempts of the same send, so a retried request that is still in
 * flight keeps its record (the retry reuses the very same random_id).
 */
static void
openvk_messages_own_send_remove(OpenVkConnection *conn, gint64 peer_id,
                                 gint64 random_id)
{
    gchar *key;
    OpenVkOwnRandomRecord *record;

    if (conn == NULL || conn->own_random_ids == NULL || random_id <= 0)
        return;

    key = g_strdup_printf("%" G_GINT64_FORMAT, random_id);
    record = g_hash_table_lookup(conn->own_random_ids, key);
    if (record != NULL && record->peer_id == peer_id)
        g_hash_table_remove(conn->own_random_ids, key);
    g_free(key);
}

/*
 * Turn the record of a send into a tombstone: the outcome stayed
 * ambiguous (a transport error after every retry, a garbled answer, a
 * retry that could not even be launched, or a valid answer that named
 * no message id), so the server may or may not have accepted the
 * message.  Keep suppressing a possible late echo of it, but only for
 * a bounded LOCAL window (see OPENVK_OWN_RANDOM_TOMBSTONE_TTL in
 * messages.h): its length mirrors the 48-hour TTL of the openvk-im
 * long-poll key as a heuristic, but that TTL covers the key as a
 * whole and is refreshed by every new event, so it does not bound
 * how late an individual echo may still arrive.  Both the IM and the
 * chat rows of such a send are already displayed locally, which is
 * exactly what the tombstone protects from doubling.
 */
static void
openvk_messages_own_send_tombstone(OpenVkConnection *conn, gint64 peer_id,
                                   gint64 random_id)
{
    gchar *key;
    OpenVkOwnRandomRecord *record;

    if (conn == NULL || conn->own_random_ids == NULL || random_id <= 0)
        return;

    key = g_strdup_printf("%" G_GINT64_FORMAT, random_id);
    record = g_hash_table_lookup(conn->own_random_ids, key);
    g_free(key);
    if (record == NULL || record->peer_id != peer_id)
        return;

    /* Only an active record converts; a tombstone never extends its own
     * deadline (a random collision between two own sends must not
     * widen the suppression window).  The cap is enforced while the
     * record is still active and therefore untouchable, so only older
     * tombstones can be buried, never this one. */
    if (record->expires == 0) {
        openvk_messages_own_send_maintain(
            conn, OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT - 1);
        record->expires = time(NULL) + OPENVK_OWN_RANDOM_TOMBSTONE_TTL;
    }
}

typedef struct {
    time_t expires;
    gchar *key;
} OpenVkTombstoneCandidate;

static gint
openvk_messages_tombstone_compare(gconstpointer a, gconstpointer b)
{
    const OpenVkTombstoneCandidate *candidate_a = a;
    const OpenVkTombstoneCandidate *candidate_b = b;

    if (candidate_a->expires < candidate_b->expires)
        return -1;
    if (candidate_a->expires > candidate_b->expires)
        return 1;
    return g_strcmp0(candidate_a->key, candidate_b->key);
}

static void
openvk_messages_tombstone_candidate_free(OpenVkTombstoneCandidate *candidate)
{
    if (candidate == NULL)
        return;
    g_free(candidate->key);
    g_free(candidate);
}

/*
 * Housekeeping of own_random_ids.  In one pass it buries every tombstone
 * whose window is over and counts the live ones; a non-zero ceiling
 * additionally drops the earliest-deadline tombstones above it.  Records
 * of active sends (expires == 0) are never touched: they are owned by
 * their pending send and its retry backoff.
 *
 * The ceiling is enforced BEFORE a record becomes a tombstone (see
 * openvk_messages_own_send_tombstone), while it is still an active and
 * untouchable record, so the cap can only bury older tombstones and the
 * freshest one never dies by its own conversion.  With a ceiling of zero
 * the pass only sweeps expired records.
 *
 * Lazy by design: no timer of the plugin's own, so account shutdown
 * simply destroys the table and nothing can fire on a freed
 * connection (which keeps the pending_sends teardown contract).
 */
static void
openvk_messages_own_send_maintain(OpenVkConnection *conn, guint ceiling)
{
    GHashTableIter iter;
    OpenVkOwnRandomRecord *record;
    gpointer key;
    gpointer value;
    GList *candidates = NULL;
    guint tombstones = 0;
    time_t now = time(NULL);

    if (conn == NULL || conn->own_random_ids == NULL)
        return;

    g_hash_table_iter_init(&iter, conn->own_random_ids);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        record = value;
        if (record == NULL || record->expires == 0)
            continue;
        if (record->expires <= now) {
            g_hash_table_iter_remove(&iter);
            continue;
        }
        tombstones++;
        if (ceiling != 0) {
            OpenVkTombstoneCandidate *candidate;

            candidate = g_new(OpenVkTombstoneCandidate, 1);
            candidate->expires = record->expires;
            candidate->key = g_strdup((const gchar *)key);
            candidates = g_list_insert_sorted(
                candidates, candidate, openvk_messages_tombstone_compare);
        }
    }

    if (ceiling == 0 || tombstones <= ceiling) {
        g_list_free_full(candidates,
                         (GDestroyNotify)openvk_messages_tombstone_candidate_free);
        return;
    }

    while (tombstones > ceiling && candidates != NULL) {
        OpenVkTombstoneCandidate *candidate = candidates->data;

        candidates = g_list_delete_link(candidates, candidates);
        g_hash_table_remove(conn->own_random_ids, candidate->key);
        openvk_messages_tombstone_candidate_free(candidate);
        tombstones--;
    }
    g_list_free_full(candidates,
                     (GDestroyNotify)openvk_messages_tombstone_candidate_free);
}

static void
openvk_messages_update_last(OpenVkConnection *conn, gint64 peer_id, gint64 id)
{
    gchar *key;
    gint64 *value;

    if (conn == NULL || conn->last_message_by_peer == NULL || id <= 0)
        return;

    key = g_strdup_printf("%" G_GINT64_FORMAT, peer_id);
    value = g_new(gint64, 1);
    *value = id;
    g_hash_table_replace(conn->last_message_by_peer, key, value);
}

static gint64
openvk_messages_last(OpenVkConnection *conn, gint64 peer_id)
{
    gchar *key;
    gint64 *value;

    if (conn == NULL || conn->last_message_by_peer == NULL)
        return 0;
    key = g_strdup_printf("%" G_GINT64_FORMAT, peer_id);
    value = g_hash_table_lookup(conn->last_message_by_peer, key);
    g_free(key);
    return (value != NULL) ? *value : 0;
}

static OpenVkMessageItem *
openvk_message_item_parse(cJSON *item, gint64 fallback_peer)
{
    OpenVkMessageItem *message;
    const gchar *text;
    cJSON *attachments;

    if (!cJSON_IsObject(item))
        return NULL;

    message = g_new0(OpenVkMessageItem, 1);
    message->id = openvk_json_get_int64(item, "id",
                                       openvk_json_get_int64(item, "mid", 0));
    message->cmid = openvk_json_get_int64(
        item, "conversation_message_id",
        openvk_json_get_int64(item, "cmid", 0));
    message->random_id = openvk_json_get_int64(item, "random_id", 0);
    message->peer_id = openvk_json_get_int64(item, "peer_id", fallback_peer);
    message->from_id = openvk_json_get_int64(
        item, "from_id",
        openvk_json_get_int64(item, "user_id",
                              openvk_json_get_int64(item, "uid", 0)));
    message->out = (openvk_json_get_int64(item, "out", 0) != 0);
    message->date = (time_t)openvk_json_get_int64(item, "date", 0);

    text = openvk_json_get_string(item, "text");
    if (text == NULL)
        text = openvk_json_get_string(item, "body");
    message->text = g_strdup(text != NULL ? text : "");

    attachments = cJSON_GetObjectItemCaseSensitive(item, "attachments");
    if (cJSON_IsArray(attachments))
        message->attachments = cJSON_Duplicate(attachments, 1);
    else
        message->attachments = NULL;

    if (message->id <= 0 && message->cmid <= 0 && message->text[0] == '\0' &&
        message->attachments == NULL) {
        openvk_message_item_free(message);
        return NULL;
    }
    if (message->peer_id == 0)
        message->peer_id = fallback_peer;

    return message;
}

static void
openvk_message_item_free(OpenVkMessageItem *item)
{
    if (item == NULL)
        return;
    g_free(item->text);
    if (item->attachments != NULL)
        cJSON_Delete(item->attachments);
    g_free(item);
}

static gint
openvk_message_item_compare(gconstpointer a, gconstpointer b)
{
    const OpenVkMessageItem *ma = a;
    const OpenVkMessageItem *mb = b;

    /* API date is CreatedAt.Unix(); cmid is the per-conversation local_id. */
    if (ma->date != mb->date)
        return (ma->date < mb->date) ? -1 : 1;
    if (ma->cmid != mb->cmid)
        return (ma->cmid < mb->cmid) ? -1 : 1;
    if (ma->id != mb->id)
        return (ma->id < mb->id) ? -1 : 1;
    return 0;
}

gint64
openvk_messages_peer_from_name(const gchar *name)
{
    gint64 id = 0;
    gboolean is_group = FALSE;

    if (!openvk_peer_name_parse(name, &id, &is_group))
        return 0;
    if (is_group)
        return -id;
    return id;
}

static gchar *
openvk_messages_sender_name(OpenVkConnection *conn, gint64 from_id,
                            gint64 self_id)
{
    if (from_id == self_id || from_id == 0) {
        const gchar *username =
            (conn != NULL && conn->account != NULL)
                ? purple_account_get_username(conn->account)
                : NULL;
        return g_strdup(username != NULL ? username : "me");
    }

    if (from_id < 0)
        return openvk_peer_group_name(-from_id);
    return openvk_peer_user_name(from_id);
}

/*
 * Chat participants are always identified by their canonical u<id> name.
 * Aliases are only for display, and using them as the message sender would
 * break Pidgin's own-message detection and deduplication.
 */
static gchar *
openvk_messages_chat_sender(OpenVkConnection *conn, gint64 from_id)
{
    gchar *name;

    if (from_id <= 0 && conn != NULL)
        from_id = conn->user_id;
    if (from_id <= 0)
        return g_strdup("OpenVK");

    name = openvk_peer_user_name(from_id);
    return (name != NULL) ? name : g_strdup("OpenVK");
}

static PurpleConversation *
openvk_messages_find_conversation(OpenVkConnection *conn, gint64 peer_id)
{
    gchar *name;
    PurpleConversation *conv;

    if (conn == NULL || conn->gc == NULL || conn->account == NULL)
        return NULL;

    if (peer_id >= 2000000000LL)
        return purple_find_chat(conn->gc, (int)(peer_id - 2000000000LL));

    if (peer_id < 0)
        name = openvk_peer_group_name(-peer_id);
    else
        name = openvk_peer_user_name(peer_id);
    if (name == NULL)
        return NULL;

    conv = purple_find_conversation_with_account(PURPLE_CONV_TYPE_IM, name,
                                                  conn->account);
    g_free(name);
    return conv;
}

static OpenVkHistoryRequest *
openvk_messages_history_request(OpenVkConnection *conn, gint64 peer_id)
{
    GList *cursor;

    for (cursor = conn->history_requests; cursor != NULL; cursor = cursor->next) {
        OpenVkHistoryRequest *request = cursor->data;

        if (request->peer_id == peer_id && !request->closed)
            return request;
    }
    return NULL;
}

static PurpleConversation *
openvk_messages_history_conversation(OpenVkConnection *conn,
                                     OpenVkHistoryRequest *request)
{
    PurpleConversation *conv;

    if (request->closed)
        return NULL;
    conv = openvk_messages_find_conversation(conn, request->peer_id);
    return conv != NULL && purple_conversation_get_data(
                               conv, "openvk-history-loading") == request
               ? conv : NULL;
}

static GHashTable *
openvk_messages_inserted_table(PurpleConversation *conv, gboolean create)
{
    GHashTable *inserted;

    if (conv == NULL)
        return NULL;

    inserted = purple_conversation_get_data(conv, "openvk-history-inserted");
    if (inserted == NULL && create) {
        inserted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        purple_conversation_set_data(conv, "openvk-history-inserted",
                                    inserted);
    }

    return inserted;
}

static gboolean
openvk_messages_was_inserted(PurpleConversation *conv, gint64 peer_id,
                             gint64 id, gint64 cmid)
{
    GHashTable *inserted = openvk_messages_inserted_table(conv, FALSE);
    gchar *key;
    gboolean found;

    if (inserted == NULL)
        return FALSE;
    key = openvk_messages_seen_key(peer_id, id);
    found = id > 0 && g_hash_table_contains(inserted, key);
    g_free(key);
    if (!found && cmid > 0) {
        key = openvk_messages_cmid_key(peer_id, cmid);
        found = g_hash_table_contains(inserted, key);
        g_free(key);
    }
    return found;
}

static gboolean
openvk_messages_local_echo(PurpleConversation *conv, gint64 peer_id,
                           gint64 random_id)
{
    GHashTable *inserted = openvk_messages_inserted_table(conv, FALSE);
    gchar *key = openvk_messages_seen_key(peer_id, -random_id);
    gboolean found = inserted != NULL && g_hash_table_contains(inserted, key);

    g_free(key);
    return found;
}

static void
openvk_messages_mark_inserted(PurpleConversation *conv, gint64 peer_id,
                              gint64 id, gint64 cmid)
{
    GHashTable *inserted;

    if (conv == NULL)
        return;

    inserted = openvk_messages_inserted_table(conv, TRUE);
    if (inserted == NULL)
        return;

    if (id > 0)
        g_hash_table_insert(inserted, openvk_messages_seen_key(peer_id, id),
                            GINT_TO_POINTER(1));
    if (cmid > 0)
        g_hash_table_insert(inserted, openvk_messages_cmid_key(peer_id, cmid),
                            GINT_TO_POINTER(1));
}

static void
openvk_messages_mark_peer_inserted(OpenVkConnection *conn, gint64 peer_id,
                                   gint64 id, gint64 cmid)
{
    openvk_messages_mark_inserted(
        openvk_messages_find_conversation(conn, peer_id), peer_id, id, cmid);
}

static gboolean
openvk_messages_show(OpenVkConnection *conn, gint64 peer_id,
                     OpenVkMessageItem *message)
{
    gchar *peer_name;
    gchar *formatted;
    gboolean displayed = FALSE;
    PurpleConversation *conv;
    GList *before;

    if (conn == NULL || conn->closing || message == NULL)
        return FALSE;

    if (peer_id >= 2000000000)
        return FALSE;

    formatted = openvk_format_message(message->text, message->attachments);

    conv = openvk_messages_find_conversation(conn, peer_id);
    before = conv != NULL ? purple_conversation_get_message_history(conv) : NULL;
    if (message->out) {
        /*
         * A message the account itself sent through another client.
         * Own outgoing text is rendered as sent by the local user, the
         * same presentation the messages typed in Pidgin receive.  No
         * window is opened for it: an unopened conversation shows the
         * message from its history load.
         */
        if (conv != NULL) {
            PurpleConvIm *im = purple_conversation_get_im_data(conv);

            if (im != NULL)
                purple_conv_im_write(im, NULL, formatted,
                                     PURPLE_MESSAGE_SEND, message->date);
            conv = openvk_messages_find_conversation(conn, peer_id);
            displayed = conv != NULL &&
                        purple_conversation_get_message_history(conv) != before;
            if (displayed)
                openvk_messages_mark_inserted(conv, peer_id, message->id,
                                              message->cmid);
        }

        g_free(formatted);
        return displayed;
    }

    if (peer_id < 0)
        peer_name = openvk_peer_group_name(-peer_id);
    else
        peer_name = openvk_peer_user_name(peer_id);
    if (peer_name == NULL) {
        g_free(formatted);
        return FALSE;
    }

    serv_got_im(conn->gc, peer_name, formatted, PURPLE_MESSAGE_RECV,
                message->date);
    conv = openvk_messages_find_conversation(conn, peer_id);
    displayed = conv != NULL &&
                purple_conversation_get_message_history(conv) != before;
    if (displayed) {
        openvk_messages_mark_inserted(conv, peer_id, message->id, message->cmid);
        openvk_messages_mark_read(conn, peer_id);
    }

    g_free(peer_name);
    g_free(formatted);
    return displayed;
}

static gboolean
openvk_messages_show_chat(OpenVkConnection *conn, gint64 chat_id,
                          gint64 peer_id, gint64 from_id, time_t date,
                          const gchar *text, cJSON *attachments,
                          gint64 message_id, gint64 cmid)
{
    PurpleConversation *conv;
    PurpleConvChat *chat;
    OpenVkPeer *peer;
    const gchar *alias;
    gchar *who;
    gchar *formatted;
    GList *before;
    gboolean displayed;

    if (conn == NULL || conn->closing || chat_id <= 0 || from_id <= 0)
        return FALSE;

    conv = purple_find_chat(conn->gc, (int)chat_id);
    if (conv == NULL) {
        /*
         * The chat window is closed.  Closing never leaves the chat on
         * OpenVK, so the message is still meant for this account: reopen
         * the conversation (with history and members) instead of silently
         * dropping the event.
         */
        conv = openvk_chat_auto_open(conn, chat_id);
        if (conv == NULL)
            return FALSE;
    }

    chat = purple_conversation_get_chat_data(conv);
    if (chat == NULL)
        return FALSE;

    who = openvk_messages_chat_sender(conn, from_id);

    if (!purple_conv_chat_has_left(chat) &&
        !purple_conv_chat_find_user(chat, who)) {
        openvk_peer_ensure_user(conn, from_id);
        peer = openvk_peer_lookup(conn, who);
        alias = (peer != NULL) ? openvk_peer_get_alias(peer) : who;
        purple_conv_chat_add_user(
            chat, who, (alias != NULL && *alias != '\0') ? alias : who,
            PURPLE_CBFLAGS_NONE, FALSE);
    }

    formatted = openvk_format_message(text, attachments);
    if (formatted == NULL || *formatted == '\0') {
        /* Nothing to render (a degraded server event); keep the
         * conversation window clean instead of writing an empty row. */
        g_free(formatted);
        g_free(who);
        return FALSE;
    }
    before = purple_conversation_get_message_history(conv);
    serv_got_chat_in(conn->gc, (int)chat_id, who, PURPLE_MESSAGE_RECV,
                     formatted, date);
    conv = openvk_messages_find_conversation(conn, peer_id);
    displayed = conv != NULL &&
                purple_conversation_get_message_history(conv) != before;
    if (displayed)
        openvk_messages_mark_inserted(conv, peer_id, message_id, cmid);

    g_free(formatted);
    g_free(who);
    return displayed;
}

static void
openvk_messages_send_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                        const gchar *error, gpointer user_data)
{
    OpenVkPendingSend *pending = user_data;
    cJSON *root = NULL;
    cJSON *response;
    gint code = 0;
    gchar *message = NULL;
    gboolean needs_validation = FALSE;
    gint64 sent_id = 0;

    if (pending == NULL)
        return;
    if (conn == NULL) {
        openvk_pending_send_free(pending);
        return;
    }

    if (conn->closing) {
        if (conn->pending_sends != NULL)
            conn->pending_sends = g_list_remove(conn->pending_sends, pending);
        openvk_pending_send_free(pending);
        return;
    }

    /* The LP echo confirms acceptance even when the HTTP answer is unusable. */
    if (pending->echo_id > 0) {
        sent_id = pending->echo_id;
        goto sent;
    }

    if (error != NULL) {
        gchar *detail =
            openvk_error_detail(conn, OPENVK_ERROR_CLASS_TRANSPORT, 0, error);

        if (pending->retries < 6) {
            guint delay = 1 << pending->retries;
            if (delay > 60)
                delay = 60;
            pending->retries++;
            /* Diagnostic detail only (DX-09): which send, which attempt,
             * which cause, when the retry runs.  No message text, no
             * random_id, no POST body in the log. */
            openvk_debug_verbose(conn,
                                 "send: messages.send attempt %d of 7 for "
                                 "peer %" G_GINT64_FORMAT
                                 " failed %s; retry in %us\n",
                                 pending->retries, pending->peer_id, detail,
                                 delay);
            pending->retry_id =
                g_timeout_add_seconds(delay, openvk_messages_retry_send,
                                      pending);
            g_free(detail);
            return;
        }
        /* The final transport failure is the one important line: the
         * user sees a single popup, not one per delay. */
        {
            gchar *text =
                g_strdup_printf("Could not send the message %s", detail);

            purple_debug_warning(OPENVK_DEBUG_CATEGORY, "send: %s\n", text);
            purple_notify_error(conn->gc, "OpenVK",
                                "OpenVK message was not sent", text);
            g_free(text);
        }
        g_free(detail);
        /* Transport errors never say the message was refused: one of
         * the failed attempts may still have reached the server.  An
         * IM row was displayed locally already, so keep the record as
         * a bounded tombstone to suppress a possible late echo.  Chats
         * displayed nothing yet, so drop the record and let a late
         * echo show up through the normal path. */
        if (pending->is_chat)
            openvk_messages_own_send_remove(conn, pending->peer_id,
                                            pending->random_id);
        else
            openvk_messages_own_send_tombstone(conn, pending->peer_id,
                                               pending->random_id);
        if (conn->pending_sends != NULL)
            conn->pending_sends = g_list_remove(conn->pending_sends, pending);
        openvk_pending_send_free(pending);
        return;
    }

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        gchar *detail =
            openvk_error_detail(conn, OPENVK_ERROR_CLASS_INVALID, 0, NULL);
        gchar *text =
            g_strdup_printf("Could not send the message %s", detail);

        cJSON_Delete(root);
        purple_debug_warning(OPENVK_DEBUG_CATEGORY, "send: %s\n", text);
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            text);
        g_free(text);
        g_free(detail);
        /* A garbled answer says nothing about delivery either; the
         * same IM/chat asymmetry as the transport-error fallback
         * above applies. */
        if (pending->is_chat)
            openvk_messages_own_send_remove(conn, pending->peer_id,
                                            pending->random_id);
        else
            openvk_messages_own_send_tombstone(conn, pending->peer_id,
                                               pending->random_id);
        if (conn->pending_sends != NULL)
            conn->pending_sends = g_list_remove(conn->pending_sends, pending);
        openvk_pending_send_free(pending);
        return;
    }

    if (openvk_json_check_error(root, &code, &message, &needs_validation)) {
        gchar *detail =
            openvk_error_detail(conn, OPENVK_ERROR_CLASS_API, code, message);

        if (code == 29 && pending->retries < 6) {
            guint delay = 1 << pending->retries;
            if (delay > 60)
                delay = 60;
            pending->retries++;
            openvk_debug_verbose(conn,
                                 "send: messages.send attempt %d of 7 for "
                                 "peer %" G_GINT64_FORMAT " failed %s; retry "
                                 "in %us\n",
                                 pending->retries, pending->peer_id, detail,
                                 delay);
            pending->retry_id =
                g_timeout_add_seconds(delay, openvk_messages_retry_send,
                                      pending);
            cJSON_Delete(root);
            g_free(message);
            g_free(detail);
            return;
        }
        {
            gchar *text =
                g_strdup_printf("Could not send the message %s", detail);

            purple_debug_warning(OPENVK_DEBUG_CATEGORY, "send: %s\n", text);
            purple_notify_error(conn->gc, "OpenVK",
                                "OpenVK message was not sent", text);
            g_free(text);
        }
        cJSON_Delete(root);
        g_free(message);
        g_free(detail);
        /* The server refused the request itself: the message was not
         * created, no echo can ever arrive. */
        openvk_messages_own_send_remove(conn, pending->peer_id,
                                        pending->random_id);
        if (conn->pending_sends != NULL)
            conn->pending_sends = g_list_remove(conn->pending_sends, pending);
        openvk_pending_send_free(pending);
        return;
    }

    response = openvk_json_get_response(root);
    if (cJSON_IsNumber(response))
        sent_id = (gint64)response->valuedouble;
    else if (cJSON_IsObject(response))
        sent_id = openvk_json_get_int64(response, "message_id", 0);

sent:
    if (sent_id > 0) {
        if (!pending->is_chat && openvk_messages_local_echo(
                openvk_messages_find_conversation(conn, pending->peer_id),
                pending->peer_id, pending->random_id)) {
            openvk_messages_mark_peer_inserted(conn, pending->peer_id,
                                               sent_id, 0);
            openvk_messages_seen_add(conn, pending->peer_id, sent_id, 0);
        }
        /* Displayed rows recognize the echo by the server-assigned id,
         * so the random_id record is no longer needed;
         * releasing it also prevents a stale record from swallowing
         * an unrelated message with the same random value. */
        openvk_messages_own_send_remove(conn, pending->peer_id,
                                        pending->random_id);
    } else {
        /* A valid answer that names no message id: the message was very
         * likely created, but seen_messages cannot learn the id and
         * IM and chat rows are already displayed.  Keep the random_id
         * suppression, though only as a bounded tombstone. */
        openvk_messages_own_send_tombstone(conn, pending->peer_id,
                                           pending->random_id);
    }
    openvk_messages_update_last(conn, pending->peer_id, sent_id);

    if (pending->retries > 0)
        openvk_debug_verbose(conn,
                             "send: messages.send for peer %"
                                 G_GINT64_FORMAT
                                 " succeeded on attempt %d\n",
                             pending->peer_id, pending->retries + 1);

    if (pending->is_chat && !pending->displayed) {
        PurpleConversation *conv = purple_find_chat(conn->gc,
                                                   (int)pending->chat_id);
        if (conv != NULL &&
            !openvk_messages_was_inserted(conv, pending->peer_id, sent_id,
                                           pending->echo_cmid)) {
            PurpleConvChat *chat = purple_conversation_get_chat_data(conv);
            gchar *self_name = openvk_messages_chat_sender(conn,
                                                           conn->user_id);

            if (chat != NULL) {
                GList *before = purple_conversation_get_message_history(conv);
                gchar *escaped = g_markup_escape_text(pending->message, -1);

                purple_conv_chat_write(chat, self_name, escaped,
                                      PURPLE_MESSAGE_SEND,
                                      pending->echo_date != 0
                                          ? pending->echo_date : time(NULL));
                g_free(escaped);
                conv = openvk_messages_find_conversation(conn, pending->peer_id);
                if (conv != NULL &&
                    purple_conversation_get_message_history(conv) != before) {
                    openvk_messages_mark_inserted(conv, pending->peer_id,
                                                  sent_id, pending->echo_cmid);
                    openvk_messages_seen_add(conn, pending->peer_id,
                                              sent_id, pending->echo_cmid);
                }
            }
            g_free(self_name);
        }
        pending->displayed = TRUE;
    }

    cJSON_Delete(root);
    g_free(message);
    if (conn->pending_sends != NULL)
        conn->pending_sends = g_list_remove(conn->pending_sends, pending);
    openvk_pending_send_free(pending);
}

static gboolean
openvk_messages_retry_send(gpointer user_data)
{
    OpenVkPendingSend *pending = user_data;
    OpenVkConnection *conn;
    GError *error = NULL;

    if (pending == NULL)
        return FALSE;

    pending->retry_id = 0;
    conn = pending->conn;
    if (conn == NULL || conn->closing) {
        if (conn != NULL && conn->pending_sends != NULL)
            conn->pending_sends = g_list_remove(conn->pending_sends, pending);
        openvk_pending_send_free(pending);
        return FALSE;
    }

    if (pending->echo_id > 0) {
        openvk_messages_send_cb(conn, NULL, 0, NULL, pending);
        return FALSE;
    }

    if (!openvk_api_messages_send(conn, pending->peer_id, pending->message,
                                  pending->random_id, openvk_messages_send_cb,
                                  pending, &error)) {
        gchar *detail =
            openvk_error_detail(conn, OPENVK_ERROR_CLASS_REQUEST, 0,
                                error != NULL ? error->message : NULL);
        gchar *text =
            g_strdup_printf("Could not send the message %s", detail);

        purple_debug_warning(OPENVK_DEBUG_CATEGORY, "send: %s\n", text);
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            text);
        g_free(text);
        g_free(detail);
        g_clear_error(&error);
        /* A retry that cannot even be launched: earlier attempts may
         * still have reached the server, so the IM record becomes a
         * bounded tombstone (its row is already displayed) and the
         * chat record is dropped (nothing was displayed). */
        if (pending->is_chat)
            openvk_messages_own_send_remove(conn, pending->peer_id,
                                            pending->random_id);
        else
            openvk_messages_own_send_tombstone(conn, pending->peer_id,
                                               pending->random_id);
        if (pending->conn != NULL && pending->conn->pending_sends != NULL)
            pending->conn->pending_sends = g_list_remove(pending->conn->pending_sends, pending);
        openvk_pending_send_free(pending);
    }
    return FALSE;
}

/*
 * Pidgin hands the prpl the entry markup even for protocols without
 * PURPLE_CONNECTION_HTML.  OpenVK expects plain text, so strip the tags
 * exactly once, on the way into messages.send.  The converted text is
 * what is retried, displayed locally, and reported to the callback.
 */
static gchar *
openvk_messages_send_prepare(const gchar *message)
{
    return openvk_format_outgoing_plain(message);
}

int
openvk_messages_send_chat(OpenVkConnection *conn, gint id, const gchar *message)
{
    OpenVkPendingSend *pending;
    gint64 peer_id;
    GError *error = NULL;

    if (conn == NULL || conn->closing || message == NULL || id <= 0)
        return -1;

    peer_id = 2000000000LL + id;

    pending = g_new0(OpenVkPendingSend, 1);
    pending->conn = conn;
    pending->peer_id = peer_id;
    pending->message = openvk_messages_send_prepare(message);
    pending->random_id = g_random_int_range(1, 2147483647);
    pending->is_chat = TRUE;
    pending->chat_id = id;
    pending->displayed = FALSE;
    conn->pending_sends = g_list_append(conn->pending_sends, pending);

    /*
     * Recognize the own long-poll echo of this send, which may arrive
     * while messages.send is still in flight.
     */
    openvk_messages_own_send_add(conn, peer_id, pending->random_id);

    if (!openvk_api_messages_send(conn, peer_id, pending->message,
                                  pending->random_id,
                                  openvk_messages_send_cb, pending, &error)) {
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        /* The request never left the wire: no echo can arrive. */
        openvk_messages_own_send_remove(conn, peer_id, pending->random_id);
        conn->pending_sends = g_list_remove(conn->pending_sends, pending);
        openvk_pending_send_free(pending);
        return -1;
    }

    return 1;
}

int
openvk_messages_send_im(OpenVkConnection *conn, const gchar *who,
                        const gchar *message)
{
    OpenVkPendingSend *pending;
    gint64 peer_id;
    GError *error = NULL;

    if (conn == NULL || conn->closing || who == NULL || message == NULL)
        return -1;

    peer_id = openvk_messages_peer_from_name(who);
    if (peer_id == 0)
        return -1;

    pending = g_new0(OpenVkPendingSend, 1);
    pending->conn = conn;
    pending->peer_id = peer_id;
    pending->message = openvk_messages_send_prepare(message);
    pending->random_id = g_random_int_range(1, 2147483647);
    conn->pending_sends = g_list_append(conn->pending_sends, pending);
    {
        PurpleConversation *conv = openvk_messages_find_conversation(conn, peer_id);

        /* Negative keys identify local IM echoes, not server message IDs. */
        if (conv != NULL)
            g_hash_table_insert(openvk_messages_inserted_table(conv, TRUE),
                openvk_messages_seen_key(peer_id, -pending->random_id),
                GINT_TO_POINTER(1));
    }

    /*
     * Recognize the own long-poll echo of this send, which may arrive
     * while messages.send is still in flight.
     */
    openvk_messages_own_send_add(conn, peer_id, pending->random_id);

    if (!openvk_api_messages_send(conn, peer_id, pending->message,
                                  pending->random_id,
                                  openvk_messages_send_cb, pending, &error)) {
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        /* The request never left the wire: no echo can arrive. */
        openvk_messages_own_send_remove(conn, peer_id, pending->random_id);
        conn->pending_sends = g_list_remove(conn->pending_sends, pending);
        openvk_pending_send_free(pending);
        return -1;
    }

    return 1;
}

/* Takes ownership; only an actual write earns a seen record. */
static void
openvk_messages_receive_item(OpenVkConnection *conn, OpenVkMessageItem *item)
{
    OpenVkHistoryRequest *request;
    PurpleConversation *conv;
    gboolean displayed;

    if (item == NULL)
        return;
    if (item->peer_id == 0 ||
        openvk_messages_seen(conn, item->peer_id, item->id, item->cmid)) {
        openvk_message_item_free(item);
        return;
    }

    conv = openvk_messages_find_conversation(conn, item->peer_id);
    if (conv == NULL) {
        if (item->peer_id >= 2000000000LL) {
            conv = openvk_chat_auto_open(conn, item->peer_id - 2000000000LL);
        } else if (!item->out) {
            gchar *name = item->peer_id < 0
                              ? openvk_peer_group_name(-item->peer_id)
                              : openvk_peer_user_name(item->peer_id);

            if (name != NULL && purple_privacy_check(conn->account, name))
                conv = purple_conversation_new(PURPLE_CONV_TYPE_IM,
                                                conn->account, name);
            g_free(name);
        }
    }
    if (conv == NULL) {
        openvk_message_item_free(item);
        return;
    }

    request = openvk_messages_history_request(conn, item->peer_id);
    if (request != NULL) {
        GList *cursor;

        for (cursor = request->pending; cursor != NULL; cursor = cursor->next) {
            OpenVkMessageItem *queued = cursor->data;

            if ((item->id > 0 && item->id == queued->id) ||
                (item->cmid > 0 && item->cmid == queued->cmid)) {
                openvk_message_item_free(item);
                return;
            }
        }
        request->pending = g_list_append(request->pending, item);
        return;
    }

    if (item->peer_id >= 2000000000LL) {
        gint64 from_id = item->from_id;

        if (item->out && from_id <= 0)
            from_id = conn->user_id;
        displayed = openvk_messages_show_chat(
            conn, item->peer_id - 2000000000LL, item->peer_id, from_id,
            item->date, item->text, item->attachments, item->id, item->cmid);
    } else {
        displayed = openvk_messages_show(conn, item->peer_id, item);
    }
    if (displayed) {
        openvk_messages_seen_add(conn, item->peer_id, item->id, item->cmid);
        openvk_messages_update_last(conn, item->peer_id, item->id);
    }
    openvk_message_item_free(item);
}

static void
openvk_messages_history_drain(OpenVkConnection *conn,
                              OpenVkHistoryRequest *request)
{
    PurpleConversation *conv;
    GList *cursor;
    GList *pending;

    if (request == NULL || !request->history_done)
        return;
    conv = openvk_messages_history_conversation(conn, request);
    if (conv != NULL) {
        /* An older getById may finish last; HTTP completion is not chronology. */
        for (cursor = conn->message_fetches; cursor != NULL; cursor = cursor->next) {
            OpenVkFetchContext *fetch = cursor->data;

            if (fetch->peer_id == request->peer_id && fetch->history_wait)
                return;
        }
    }

    conn->history_requests = g_list_remove(conn->history_requests, request);
    pending = request->pending;
    request->pending = NULL;
    openvk_messages_history_write(conn, request, pending);

    conv = openvk_messages_history_conversation(conn, request);
    if (conv != NULL) {
        purple_conversation_set_data(conv, "openvk-history-loading", NULL);
        purple_conversation_set_data(conv, "openvk-history-loaded",
                                      GINT_TO_POINTER(1));
    }
    openvk_history_request_free(request);
}

void
openvk_messages_receive_json(OpenVkConnection *conn, gint64 fallback_peer,
                             cJSON *message)
{
    if (conn == NULL || conn->closing || message == NULL)
        return;
    openvk_messages_receive_item(conn,
                                 openvk_message_item_parse(message, fallback_peer));
}

void
openvk_messages_receive_event(OpenVkConnection *conn, gint64 message_id,
                              gint64 peer_id, gint64 from_id, gboolean out,
                              time_t date, const gchar *text,
                              cJSON *attachments)
{
    OpenVkMessageItem *item;

    if (conn == NULL || conn->closing || peer_id == 0)
        return;
    item = g_new0(OpenVkMessageItem, 1);
    item->id = message_id;
    item->cmid = openvk_json_get_int64(
        attachments, "conversation_message_id",
        openvk_json_get_int64(attachments, "cmid", 0));
    item->peer_id = peer_id;
    item->from_id = from_id;
    item->out = out;
    item->date = date;
    item->text = g_strdup(text != NULL ? text : "");
    if (attachments != NULL)
        item->attachments = cJSON_Duplicate(attachments, 1);
    openvk_messages_receive_item(conn, item);
}

static void
openvk_messages_fetch_drain(OpenVkConnection *conn, gint64 peer_id)
{
    OpenVkFetchContext *next;
    GList *cursor;

    do {
        OpenVkMessageItem first = {0};

        next = NULL;
        for (cursor = conn->message_fetches; cursor != NULL; cursor = cursor->next) {
            OpenVkFetchContext *fetch = cursor->data;
            OpenVkMessageItem order = {0};

            if (fetch->peer_id != peer_id)
                continue;
            order.id = fetch->message_id;
            order.cmid = openvk_json_get_int64(fetch->attachments,
                "conversation_message_id",
                openvk_json_get_int64(fetch->attachments, "cmid", 0));
            order.date = fetch->date;
            if (fetch->message != NULL)
                order = *fetch->message;
            if (next == NULL || openvk_message_item_compare(&order, &first) < 0) {
                next = fetch;
                first = order;
            }
        }
        if (next == NULL || !next->completed)
            break;
        conn->message_fetches = g_list_remove(conn->message_fetches, next);
        if (next->message != NULL) {
            OpenVkMessageItem *message = next->message;

            next->message = NULL;
            openvk_messages_receive_item(conn, message);
        } else {
            openvk_messages_receive_event(conn, next->message_id, peer_id,
                                          next->from_id, next->out, next->date,
                                          next->text, next->attachments);
        }
        openvk_fetch_context_free(next);
    } while (TRUE);

    openvk_messages_history_drain(
        conn, openvk_messages_history_request(conn, peer_id));
}

static void
openvk_messages_get_by_id_cb(OpenVkConnection *conn, const gchar *body,
                             gsize len, const gchar *error,
                             gpointer user_data)
{
    OpenVkFetchContext *context = user_data;
    cJSON *root;
    cJSON *response;
    cJSON *items;
    cJSON *item;
    OpenVkMessageItem *parsed = NULL;

    if (conn == NULL || conn->closing) {
        if (conn != NULL)
            conn->message_fetches = g_list_remove(conn->message_fetches, context);
        openvk_fetch_context_free(context);
        return;
    }

    if (error != NULL)
        goto fallback;

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        goto fallback;
    }

    response = openvk_json_get_response(root);
    items = cJSON_IsObject(response)
                ? cJSON_GetObjectItemCaseSensitive(response, "items")
                : NULL;
    item = cJSON_IsArray(items) && cJSON_GetArraySize(items) > 0
               ? cJSON_GetArrayItem(items, 0)
               : NULL;

    parsed = openvk_message_item_parse(item, context->peer_id);
    cJSON_Delete(root);
    if (parsed != NULL && parsed->peer_id != context->peer_id) {
        openvk_message_item_free(parsed);
        parsed = NULL;
    }

fallback:
    if (parsed != NULL && parsed->date == 0)
        parsed->date = context->date;
    context->message = parsed;
    context->completed = TRUE;
    openvk_messages_fetch_drain(conn, context->peer_id);
}

void
openvk_messages_fetch_by_id(OpenVkConnection *conn, gint64 peer_id,
                            gint64 message_id, gint64 from_id, gboolean out,
                            time_t date, const gchar *text,
                            cJSON *attachments)
{
    OpenVkFetchContext *context;
    gchar ids[64];
    GError *error = NULL;

    if (conn == NULL || conn->closing || message_id <= 0)
        return;

    context = g_new0(OpenVkFetchContext, 1);
    context->peer_id = peer_id;
    context->message_id = message_id;
    context->from_id = from_id;
    context->out = out;
    context->date = date;
    context->text = g_strdup(text != NULL ? text : "");
    context->attachments = (attachments != NULL)
                              ? cJSON_Duplicate(attachments, 1)
                              : NULL;
    conn->message_fetches = g_list_append(conn->message_fetches, context);

    g_snprintf(ids, sizeof(ids), "%" G_GINT64_FORMAT, message_id);
    if (!openvk_api_messages_get_by_id(conn, ids, TRUE,
                                       "photo_100,photo_200,online,screen_name",
                                       openvk_messages_get_by_id_cb, context,
                                       &error)) {
        context->completed = TRUE;
        openvk_messages_fetch_drain(conn, peer_id);
        g_clear_error(&error);
    }
}

static void
openvk_fetch_context_free(OpenVkFetchContext *context)
{
    if (context == NULL)
        return;
    openvk_message_item_free(context->message);
    g_free(context->text);
    if (context->attachments != NULL)
        cJSON_Delete(context->attachments);
    g_free(context);
}

static void
openvk_messages_history_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                           const gchar *error, gpointer user_data)
{
    OpenVkHistoryRequest *request = user_data;
    PurpleConversation *conv = NULL;
    cJSON *root;
    cJSON *response;
    cJSON *items;
    cJSON *item;
    GList *messages = NULL;
    GList *cursor;
    OpenVkMessageItem *parsed;
    gint code = 0;
    gchar *api_message = NULL;
    gboolean needs_validation = FALSE;

    if (request == NULL)
        return;

    if (conn == NULL || conn->closing) {
        if (conn != NULL) {
            conv = openvk_messages_history_conversation(conn, request);
            if (conv != NULL)
                purple_conversation_set_data(conv, "openvk-history-loading", NULL);
            conn->history_requests = g_list_remove(conn->history_requests, request);
        }
        openvk_history_request_free(request);
        return;
    }

    conv = openvk_messages_history_conversation(conn, request);
    if (error != NULL) {
        /* Transport class: one system row, one warning (DX-08). */
        openvk_history_fail(conn, request, conv,
                            OPENVK_ERROR_CLASS_TRANSPORT, 0, error);
        goto done;
    }
    if (conv == NULL)
        goto done; /* graceful cancel: closed window or account teardown */

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        openvk_history_fail(conn, request, conv,
                            OPENVK_ERROR_CLASS_INVALID, 0, NULL);
        goto done;
    }

    if (openvk_json_check_error(root, &code, &api_message,
                                &needs_validation)) {
        openvk_history_fail(conn, request, conv, OPENVK_ERROR_CLASS_API,
                            code, api_message);
        g_free(api_message);
        cJSON_Delete(root);
        goto done;
    }

    response = openvk_json_get_response(root);
    if (cJSON_IsObject(response))
        openvk_conversations_cache_extended(conn, response);

    items = cJSON_IsObject(response)
                ? cJSON_GetObjectItemCaseSensitive(response, "items")
                : NULL;
    if (cJSON_IsArray(items)) {
        cJSON_ArrayForEach(item, items) {
            parsed = openvk_message_item_parse(item, request->peer_id);
            if (parsed != NULL) {
                if (parsed->peer_id == request->peer_id) {
                    parsed->history = TRUE;
                    messages = g_list_append(messages, parsed);
                } else {
                    openvk_message_item_free(parsed);
                }
            }
        }
    }

    cJSON_Delete(root);
    request->pending = g_list_concat(messages, request->pending);

done:
    /* Freeze the initial batch: later LP traffic must not keep it loading. */
    if (openvk_messages_history_conversation(conn, request) != NULL) {
        for (cursor = conn->message_fetches; cursor != NULL; cursor = cursor->next) {
            OpenVkFetchContext *fetch = cursor->data;

            if (fetch->peer_id == request->peer_id)
                fetch->history_wait = TRUE;
        }
    }
    request->history_done = TRUE;
    openvk_messages_history_drain(conn, request);
}

static void
openvk_messages_history_write(OpenVkConnection *conn,
                              OpenVkHistoryRequest *request, GList *messages)
{
    PurpleConversation *conv = openvk_messages_history_conversation(conn, request);
    PurpleConvIm *im = NULL;
    GList *cursor;

    if (conv != NULL && !request->is_chat)
        im = purple_conversation_get_im_data(conv);

    /*
     * Deduplicate against this conversation, not against the global
     * seen_messages table.  A reopened chat is a new conversation object, so
     * its (empty) table lets the history request repopulate it.
     */
    messages = g_list_sort(messages, openvk_message_item_compare);
    for (cursor = messages; cursor != NULL; cursor = cursor->next) {
        OpenVkMessageItem *message = cursor->data;
        gchar *formatted;
        gchar *who = NULL;
        gchar *display_alias = NULL;
        PurpleMessageFlags flags;
        gboolean displayed = FALSE;
        GList *before;

        conv = openvk_messages_history_conversation(conn, request);
        if (conv == NULL)
            break;
        if (!message->history) {
            openvk_messages_receive_item(conn, message);
            cursor->data = NULL;
            continue;
        }
        if (openvk_messages_was_inserted(conv, message->peer_id, message->id,
                                         message->cmid))
            continue;

        /* An in-flight IM send has a local echo only in its original window. */
        if (!request->is_chat && message->out &&
            openvk_messages_own_send_random(conn, message->peer_id,
                                             message->random_id) &&
            openvk_messages_local_echo(conv, message->peer_id,
                                       message->random_id)) {
            openvk_messages_mark_inserted(conv, message->peer_id, message->id,
                                          message->cmid);
            openvk_messages_seen_add(conn, message->peer_id, message->id,
                                    message->cmid);
            continue;
        }
        before = purple_conversation_get_message_history(conv);
        formatted = openvk_format_message(message->text, message->attachments);

        if (request->is_chat) {
            PurpleConvChat *chat = purple_conversation_get_chat_data(conv);
            gint64 sender_id = message->out ? conn->user_id : message->from_id;
            OpenVkPeer *peer;
            const gchar *alias;

            if (sender_id <= 0)
                sender_id = conn->user_id;

            who = openvk_messages_chat_sender(conn, sender_id);
            flags = message->out ? PURPLE_MESSAGE_SEND : PURPLE_MESSAGE_RECV;

            if (chat != NULL && sender_id > 0 &&
                !purple_conv_chat_has_left(chat) &&
                !purple_conv_chat_find_user(chat, who)) {
                openvk_peer_ensure_user(conn, sender_id);
                peer = openvk_peer_lookup(conn, who);
                alias = (peer != NULL) ? openvk_peer_get_alias(peer) : who;
                purple_conv_chat_add_user(
                    chat, who,
                    (alias != NULL && *alias != '\0') ? alias : who,
                    PURPLE_CBFLAGS_NONE, FALSE);
            }

            peer = openvk_peer_lookup(conn, who);
            alias = (peer != NULL) ? openvk_peer_get_alias(peer) : NULL;
            if (alias != NULL && *alias != '\0')
                display_alias = g_strdup(alias);
            else
                display_alias = g_strdup(who);

            if (chat != NULL) {
                gchar *escaped_alias = g_markup_escape_text(display_alias, -1);
                gchar *with_sender = g_strdup_printf(
                    "<b>%s:</b> %s", escaped_alias, formatted);
                g_free(escaped_alias);
                g_free(formatted);
                formatted = with_sender;
                purple_conv_chat_write(chat, who, formatted,
                                       flags | PURPLE_MESSAGE_NO_LOG,
                                       message->date);
                displayed = TRUE;
            }
        } else {
            const gchar *username =
                purple_account_get_username(conn->account);
            gint64 sender_id = message->from_id;

            if (message->out) {
                const gchar *account_alias =
                    purple_account_get_alias(conn->account);
                const gchar *display_name =
                    purple_connection_get_display_name(conn->gc);

                who = openvk_messages_sender_name(conn, conn->user_id,
                                                  conn->user_id);
                if (account_alias != NULL && *account_alias != '\0')
                    display_alias = g_strdup(account_alias);
                else if (display_name != NULL && *display_name != '\0')
                    display_alias = g_strdup(display_name);
                else
                    display_alias = g_strdup(username != NULL ? username
                                                              : "me");
                flags = PURPLE_MESSAGE_SEND;
            } else {
                OpenVkPeer *peer;
                const gchar *alias;

                if (sender_id == 0)
                    sender_id = message->peer_id;

                who = openvk_messages_sender_name(conn, sender_id,
                                                  conn->user_id);
                peer = openvk_peer_lookup(conn, who);
                alias = (peer != NULL) ? openvk_peer_get_alias(peer) : NULL;
                display_alias = g_strdup(
                    (alias != NULL && *alias != '\0') ? alias : who);
                flags = PURPLE_MESSAGE_RECV;
            }

            if (im != NULL && display_alias != NULL) {
                gchar *escaped_alias = g_markup_escape_text(display_alias, -1);
                gchar *with_sender = g_strdup_printf(
                    "<b>%s:</b> %s", escaped_alias, formatted);
                g_free(escaped_alias);
                g_free(formatted);
                formatted = with_sender;
                purple_conv_im_write(im, who, formatted,
                                     flags | PURPLE_MESSAGE_NO_LOG,
                                     message->date);
                displayed = TRUE;
            }
        }

        conv = openvk_messages_history_conversation(conn, request);
        if (displayed && conv != NULL &&
            purple_conversation_get_message_history(conv) != before) {
            openvk_messages_mark_inserted(conv, message->peer_id, message->id,
                                          message->cmid);
            openvk_messages_seen_add(conn, message->peer_id, message->id,
                                    message->cmid);
            openvk_messages_update_last(conn, message->peer_id, message->id);
        }
        g_free(display_alias);
        g_free(who);
        g_free(formatted);
    }

    g_list_free_full(messages, (GDestroyNotify)openvk_message_item_free);
}

void
openvk_messages_load_history(OpenVkConnection *conn, PurpleConversation *conv)
{
    OpenVkHistoryRequest *request;
    gint64 peer_id;
    gint count;
    GError *error = NULL;

    if (conn == NULL || conv == NULL || conn->closing)
        return;
    if (purple_conversation_get_account(conv) != conn->account)
        return;
    if (purple_conversation_get_type(conv) != PURPLE_CONV_TYPE_IM &&
        purple_conversation_get_type(conv) != PURPLE_CONV_TYPE_CHAT)
        return;
    if (purple_conversation_get_data(conv, "openvk-history-loaded") != NULL ||
        purple_conversation_get_data(conv, "openvk-history-loading") != NULL)
        return;

    if (purple_conversation_get_type(conv) == PURPLE_CONV_TYPE_IM) {
        peer_id = openvk_messages_peer_from_name(
            purple_conversation_get_name(conv));
        if (peer_id == 0)
            return;
    } else {
        PurpleConvChat *chat = purple_conversation_get_chat_data(conv);
        gint chat_id;

        if (chat == NULL)
            return;
        chat_id = purple_conv_chat_get_id(chat);
        if (chat_id <= 0)
            return;

        peer_id = 2000000000LL + chat_id;
    }

    count = purple_account_get_int(conn->account, "history_count", 50);
    if (count < 1)
        count = 50;
    if (count > 200)
        count = 200;

    request = g_new0(OpenVkHistoryRequest, 1);
    request->peer_id = peer_id;
    request->is_chat = (purple_conversation_get_type(conv) ==
                        PURPLE_CONV_TYPE_CHAT);
    conn->history_requests = g_list_append(conn->history_requests, request);
    purple_conversation_set_data(conv, "openvk-history-loading", request);

    if (!openvk_api_messages_get_history(conn, peer_id, count, 0, 0, TRUE,
                                         "photo_100,photo_200,online,"
                                         "screen_name",
                                         openvk_messages_history_cb, request,
                                         &error)) {
        /* The request never left: report it exactly like a failing
         * answer (DX-08), then let the drain clean the state. */
        openvk_history_fail(conn, request, conv, OPENVK_ERROR_CLASS_REQUEST,
                            0, error != NULL ? error->message : NULL);
        g_clear_error(&error);
        request->history_done = TRUE;
        openvk_messages_history_drain(conn, request);
    }
}

static void
openvk_messages_mark_read_cb(OpenVkConnection *conn, const gchar *body,
                             gsize len, const gchar *error, gpointer user_data)
{
    (void)conn;
    (void)body;
    (void)len;
    (void)error;
    (void)user_data;
}

void
openvk_messages_mark_read(OpenVkConnection *conn, gint64 peer_id)
{
    gchar *key;
    guint64 now;
    guint64 *last;
    GError *error = NULL;

    if (conn == NULL || conn->closing || peer_id == 0 ||
        peer_id >= 2000000000)
        return;

    now = (guint64)time(NULL);
    key = g_strdup_printf("%" G_GINT64_FORMAT, peer_id);
    last = g_hash_table_lookup(conn->read_throttle, key);
    if (last != NULL && now - *last < 2) {
        g_free(key);
        return;
    }
    if (last == NULL) {
        last = g_new(guint64, 1);
        g_hash_table_insert(conn->read_throttle, g_strdup(key), last);
    }
    *last = now;
    g_free(key);

    openvk_api_messages_mark_as_read(conn, peer_id,
                                     openvk_messages_last(conn, peer_id), TRUE,
                                     openvk_messages_mark_read_cb, NULL,
                                     &error);
    if (error != NULL) {
        g_clear_error(&error);
    }
}

void
openvk_messages_reset_peer(OpenVkConnection *conn, gint64 peer_id)
{
    gchar *prefix;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    GList *to_remove = NULL;
    GList *cursor;

    if (conn == NULL || conn->seen_messages == NULL || peer_id == 0)
        return;

    prefix = g_strdup_printf("%" G_GINT64_FORMAT ":", peer_id);
    g_hash_table_iter_init(&iter, conn->seen_messages);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (g_str_has_prefix((const gchar *)key, prefix))
            to_remove = g_list_append(to_remove, key);
    }

    for (cursor = to_remove; cursor != NULL; cursor = cursor->next)
        g_hash_table_remove(conn->seen_messages, cursor->data);

    g_list_free(to_remove);
    g_free(prefix);
}

void
openvk_messages_init(OpenVkConnection *conn)
{
    if (conn == NULL)
        return;

    conn->seen_messages = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                NULL);
    conn->own_random_ids =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    conn->last_message_by_peer =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    conn->read_throttle =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    conn->send_queue = g_queue_new();
    conn->message_fetches = NULL;
    conn->history_requests = NULL;
    conn->pending_sends = NULL;
}

/*
 * Release the plugin-owned data this connection attached to the
 * account's conversations.  libpurple destroys conv->data values with
 * no destructor and keeps conversations alive after the account logs
 * out (the UI owns the windows), so a "deleting-conversation" signal
 * may never fire again: this connection's handler is deregistered
 * first (see openvk_connection_free).  Without this pass every window
 * the UI keeps open across a logout would permanently leak its
 * history-inserted table once it is closed later.
 */
static void
openvk_messages_release_conversation_data(OpenVkConnection *conn)
{
    GList *conversations = purple_get_conversations();
    GList *cursor;

    for (cursor = conversations; cursor != NULL; cursor = cursor->next) {
        PurpleConversation *conv = cursor->data;
        GHashTable *inserted;

        if (conv == NULL ||
            purple_conversation_get_account(conv) != conn->account)
            continue;

        inserted = purple_conversation_get_data(conv,
                                                "openvk-history-inserted");
        if (inserted != NULL) {
            g_hash_table_destroy(inserted);
            purple_conversation_set_data(conv, "openvk-history-inserted",
                                         NULL);
        }
    }
}

void
openvk_messages_free(OpenVkConnection *conn)
{
    if (conn == NULL)
        return;

    openvk_messages_release_conversation_data(conn);

    if (conn->seen_messages != NULL) {
        g_hash_table_destroy(conn->seen_messages);
        conn->seen_messages = NULL;
    }
    if (conn->own_random_ids != NULL) {
        g_hash_table_destroy(conn->own_random_ids);
        conn->own_random_ids = NULL;
    }
    if (conn->last_message_by_peer != NULL) {
        g_hash_table_destroy(conn->last_message_by_peer);
        conn->last_message_by_peer = NULL;
    }
    if (conn->read_throttle != NULL) {
        g_hash_table_destroy(conn->read_throttle);
        conn->read_throttle = NULL;
    }
    if (conn->send_queue != NULL) {
        g_queue_free(conn->send_queue);
        conn->send_queue = NULL;
    }
    if (conn->message_fetches != NULL) {
        g_list_free_full(conn->message_fetches,
                         (GDestroyNotify)openvk_fetch_context_free);
        conn->message_fetches = NULL;
    }
    if (conn->history_requests != NULL) {
        GList *cursor;

        for (cursor = conn->history_requests; cursor != NULL; cursor = cursor->next) {
            PurpleConversation *conv =
                openvk_messages_history_conversation(conn, cursor->data);

            if (conv != NULL)
                purple_conversation_set_data(conv, "openvk-history-loading", NULL);
        }
        g_list_free_full(conn->history_requests,
                         (GDestroyNotify)openvk_history_request_free);
        conn->history_requests = NULL;
    }
    /*
     * The pending sends go last, after the HTTP layer of the connection
     * has been torn down (openvk_connection_free cancels every request
     * first): a canceled request never delivers its
     * callback, so nothing can resurrect these pendings afterwards.
     * openvk_pending_send_free() disarms the retry timer of each; a
     * send that is backing off otherwise survives the teardown and its
     * armed g_timeout later dereferences the freed connection.
     */
    if (conn->pending_sends != NULL) {
        g_list_free_full(conn->pending_sends,
                         (GDestroyNotify)openvk_pending_send_free);
        conn->pending_sends = NULL;
    }
}

void
openvk_messages_conversation_deleted(PurpleConversation *conv,
                                     gpointer user_data)
{
    GHashTable *inserted;
    OpenVkHistoryRequest *request;
    OpenVkConnection *conn = user_data;

    if (conv == NULL || (conn != NULL &&
        purple_conversation_get_account(conv) != conn->account))
        return;

    /* libpurple skips serv_got_chat_left() when a closed chat was already left. */
    if (conn != NULL && purple_conversation_get_account(conv) == conn->account &&
        purple_conversation_get_type(conv) == PURPLE_CONV_TYPE_CHAT)
        conn->gc->buddy_chats = g_slist_remove(conn->gc->buddy_chats, conv);

    request = purple_conversation_get_data(conv, "openvk-history-loading");
    if (request != NULL) {
        request->closed = TRUE;
        g_list_free_full(request->pending,
                         (GDestroyNotify)openvk_message_item_free);
        request->pending = NULL;
        purple_conversation_set_data(conv, "openvk-history-loading", NULL);
        if (request->history_done && conn != NULL &&
            g_list_find(conn->history_requests, request) != NULL) {
            conn->history_requests = g_list_remove(conn->history_requests, request);
            openvk_history_request_free(request);
        }
    }

    /*
     * libpurple frees conv->data values with NULL as the value destructor, so
     * this table must be released here.  The signal runs before conv->data is
     * destroyed.
     */
    inserted = purple_conversation_get_data(conv, "openvk-history-inserted");
    if (inserted != NULL) {
        g_hash_table_destroy(inserted);
        purple_conversation_set_data(conv, "openvk-history-inserted", NULL);
    }
}

void
openvk_messages_conversation_created(PurpleConversation *conv, gpointer user_data)
{
    OpenVkConnection *conn = user_data;

    /* Registered per connection and disconnected before conn is freed. */
    if (conv == NULL || conn == NULL ||
        purple_conversation_get_account(conv) != conn->account)
        return;
    if (conn->closing)
        return;

    openvk_messages_load_history(conn, conv);
}
