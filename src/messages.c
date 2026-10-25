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
#include "conversations.h"
#include "peers.h"

#include <libpurple/account.h>
#include <libpurple/blist.h>
#include <libpurple/conversation.h>
#include <libpurple/debug.h>
#include <libpurple/notify.h>
#include <libpurple/server.h>
#include <libpurple/status.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    gint64 id;
    gint64 cmid;
    gint64 peer_id;
    gint64 from_id;
    gboolean out;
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
} OpenVkPendingSend;

typedef struct {
    gchar *peer_name;
    gint64 peer_id;
} OpenVkHistoryRequest;

typedef struct {
    gint64 peer_id;
    gint64 message_id;
    gint64 from_id;
    gboolean out;
    time_t date;
    gchar *text;
    cJSON *attachments;
} OpenVkFetchContext;

static void openvk_message_item_free(OpenVkMessageItem *item);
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

static gchar *
openvk_messages_seen_key(gint64 peer_id, gint64 id)
{
    return g_strdup_printf("%" G_GINT64_FORMAT ":%" G_GINT64_FORMAT, peer_id,
                           id);
}

static void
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
    if (cmid > 0 && cmid != id) {
        key = openvk_messages_seen_key(peer_id, cmid);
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
        key = openvk_messages_seen_key(peer_id, cmid);
        result = g_hash_table_contains(conn->seen_messages, key);
        g_free(key);
    }
    return result;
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

    if (ma->id != mb->id)
        return (ma->id < mb->id) ? -1 : 1;
    if (ma->date != mb->date)
        return (ma->date < mb->date) ? -1 : 1;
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
        const gchar *username = purple_account_get_username(conn->account);
        return g_strdup(username != NULL ? username : "me");
    }

    if (from_id < 0)
        return openvk_peer_group_name(-from_id);
    return openvk_peer_user_name(from_id);
}

static void
openvk_messages_show(OpenVkConnection *conn, gint64 peer_id,
                     OpenVkMessageItem *message)
{
    gchar *peer_name;
    gchar *formatted;
    PurpleMessageFlags flags;

    if (conn == NULL || conn->closing || message == NULL)
        return;

    if (peer_id >= 2000000000)
        return;

    if (peer_id < 0)
        peer_name = openvk_peer_group_name(-peer_id);
    else
        peer_name = openvk_peer_user_name(peer_id);
    if (peer_name == NULL)
        return;

    formatted = openvk_format_message(message->text, message->attachments);
    flags = message->out ? PURPLE_MESSAGE_SEND : PURPLE_MESSAGE_RECV;

    if (!message->out)
        serv_got_im(conn->gc, peer_name, formatted, flags, message->date);

    openvk_messages_mark_read(conn, peer_id);

    g_free(peer_name);
    g_free(formatted);
}

static void
openvk_messages_send_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                        const gchar *error, gpointer user_data)
{
    OpenVkPendingSend *pending = user_data;
    cJSON *root;
    cJSON *response;
    gint code = 0;
    gchar *message = NULL;
    gboolean needs_validation = FALSE;
    gint64 sent_id = 0;

    if (conn == NULL || pending == NULL)
        return;
    if (conn->closing) {
        g_free(pending->message);
        g_free(pending);
        return;
    }

    if (error != NULL) {
        purple_debug_info(OPENVK_DEBUG_CATEGORY,
                          "message send failed: %s", error);
        if (pending->retries < 6) {
            guint delay = 1 << pending->retries;
            if (delay > 60)
                delay = 60;
            pending->retries++;
            g_timeout_add_seconds(delay, openvk_messages_retry_send, pending);
            return;
        }
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            error);
        g_free(pending->message);
        g_free(pending);
        return;
    }

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            "Invalid server response.");
        g_free(pending->message);
        g_free(pending);
        return;
    }

    if (openvk_json_check_error(root, &code, &message, &needs_validation)) {
        if (code == 29 && pending->retries < 6) {
            guint delay = 1 << pending->retries;
            if (delay > 60)
                delay = 60;
            pending->retries++;
            g_timeout_add_seconds(delay, openvk_messages_retry_send, pending);
            cJSON_Delete(root);
            g_free(message);
            return;
        }
        {
            gchar *text = g_strdup_printf("OpenVK did not send the message "
                                          "(error %d).", code);
            purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                                text);
            g_free(text);
        }
        cJSON_Delete(root);
        g_free(message);
        g_free(pending->message);
        g_free(pending);
        return;
    }

    response = openvk_json_get_response(root);
    if (cJSON_IsNumber(response))
        sent_id = (gint64)response->valuedouble;
    else if (cJSON_IsObject(response))
        sent_id = openvk_json_get_int64(response, "message_id", 0);

    if (sent_id > 0)
        openvk_messages_seen_add(conn, pending->peer_id, sent_id, sent_id);
    openvk_messages_update_last(conn, pending->peer_id, sent_id);

    cJSON_Delete(root);
    g_free(message);
    g_free(pending->message);
    g_free(pending);
}

static gboolean
openvk_messages_retry_send(gpointer user_data)
{
    OpenVkPendingSend *pending = user_data;
    OpenVkConnection *conn;
    GError *error = NULL;

    if (pending == NULL)
        return FALSE;
    conn = pending->conn;
    if (conn == NULL || conn->closing) {
        g_free(pending->message);
        g_free(pending);
        return FALSE;
    }

    if (!openvk_api_messages_send(conn, pending->peer_id, pending->message,
                                  pending->random_id, openvk_messages_send_cb,
                                  pending, &error)) {
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        g_free(pending->message);
        g_free(pending);
    }
    return FALSE;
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
    pending->message = g_strdup(message);
    pending->random_id = g_random_int_range(1, 2147483647);

    if (!openvk_api_messages_send(conn, peer_id, message, pending->random_id,
                                  openvk_messages_send_cb, pending, &error)) {
        purple_notify_error(conn->gc, "OpenVK", "OpenVK message was not sent",
                            error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        g_free(pending->message);
        g_free(pending);
        return -1;
    }

    return 1;
}

void
openvk_messages_receive_json(OpenVkConnection *conn, gint64 fallback_peer,
                             cJSON *message)
{
    OpenVkMessageItem *item;

    if (conn == NULL || conn->closing || message == NULL)
        return;

    item = openvk_message_item_parse(message, fallback_peer);
    if (item == NULL)
        return;

    if (openvk_messages_seen(conn, item->peer_id, item->id, item->cmid)) {
        openvk_messages_update_last(conn, item->peer_id, item->id);
        openvk_message_item_free(item);
        return;
    }

    openvk_messages_seen_add(conn, item->peer_id, item->id, item->cmid);
    openvk_messages_update_last(conn, item->peer_id, item->id);

    if (!item->out)
        openvk_messages_show(conn, item->peer_id, item);

    openvk_message_item_free(item);
}

void
openvk_messages_receive_event(OpenVkConnection *conn, gint64 message_id,
                              gint64 peer_id, gint64 from_id, gboolean out,
                              time_t date, const gchar *text,
                              cJSON *attachments)
{
    cJSON *wrapper;
    OpenVkMessageItem *item;

    if (conn == NULL || conn->closing || peer_id == 0 ||
        peer_id >= 2000000000)
        return;

    if (message_id > 0 &&
        openvk_messages_seen(conn, peer_id, message_id, 0))
        return;

    wrapper = cJSON_CreateObject();
    if (message_id > 0) {
        cJSON_AddNumberToObject(wrapper, "id", (double)message_id);
        cJSON_AddNumberToObject(wrapper, "conversation_message_id",
                                (double)message_id);
    }
    cJSON_AddNumberToObject(wrapper, "peer_id", (double)peer_id);
    if (from_id != 0)
        cJSON_AddNumberToObject(wrapper, "from_id", (double)from_id);
    cJSON_AddBoolToObject(wrapper, "out", out);
    cJSON_AddNumberToObject(wrapper, "date", (double)date);
    if (text != NULL)
        cJSON_AddStringToObject(wrapper, "text", text);
    if (attachments != NULL)
        cJSON_AddItemToObject(wrapper, "attachments",
                              cJSON_Duplicate(attachments, 1));

    item = openvk_message_item_parse(wrapper, peer_id);
    cJSON_Delete(wrapper);
    if (item == NULL)
        return;

    item->out = out;
    if (from_id != 0)
        item->from_id = from_id;

    if (openvk_messages_seen(conn, item->peer_id, item->id, item->cmid)) {
        openvk_message_item_free(item);
        return;
    }

    openvk_messages_seen_add(conn, item->peer_id, item->id, item->cmid);
    openvk_messages_update_last(conn, item->peer_id, item->id);

    if (!item->out)
        openvk_messages_show(conn, item->peer_id, item);

    openvk_message_item_free(item);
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

    if (context != NULL && conn != NULL && conn->message_fetches != NULL)
        conn->message_fetches = g_list_remove(conn->message_fetches, context);

    if (conn == NULL || conn->closing) {
        openvk_fetch_context_free(context);
        return;
    }

    if (error != NULL) {
        if (context != NULL)
            openvk_messages_receive_event(conn, context->message_id,
                                          context->peer_id, context->from_id,
                                          context->out, context->date,
                                          context->text, context->attachments);
        openvk_fetch_context_free(context);
        return;
    }

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        if (context != NULL)
            openvk_messages_receive_event(conn, context->message_id,
                                          context->peer_id, context->from_id,
                                          context->out, context->date,
                                          context->text, context->attachments);
        openvk_fetch_context_free(context);
        return;
    }

    response = openvk_json_get_response(root);
    items = cJSON_IsObject(response)
                ? cJSON_GetObjectItemCaseSensitive(response, "items")
                : NULL;
    item = cJSON_IsArray(items) && cJSON_GetArraySize(items) > 0
               ? cJSON_GetArrayItem(items, 0)
               : NULL;

    if (cJSON_IsObject(item)) {
        openvk_messages_receive_json(conn, context != NULL ? context->peer_id : 0,
                                     item);
    } else if (context != NULL) {
        openvk_messages_receive_event(conn, context->message_id,
                                      context->peer_id, context->from_id,
                                      context->out, context->date,
                                      context->text, context->attachments);
    }

    cJSON_Delete(root);
    openvk_fetch_context_free(context);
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
        openvk_messages_receive_event(conn, message_id, peer_id, from_id, out,
                                      date, text, attachments);
        openvk_fetch_context_free(context);
        conn->message_fetches = g_list_remove(conn->message_fetches, context);
        g_clear_error(&error);
    }
}

static void
openvk_fetch_context_free(OpenVkFetchContext *context)
{
    if (context == NULL)
        return;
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
    PurpleConversation *conv;
    cJSON *root;
    cJSON *response;
    cJSON *items;
    cJSON *item;
    GList *messages = NULL;
    GList *cursor;
    OpenVkMessageItem *parsed;
    PurpleConvIm *im;
    const gchar *username;

    if (request == NULL)
        return;

    if (conn == NULL || conn->closing) {
        g_free(request->peer_name);
        g_free(request);
        return;
    }

    conv = purple_find_conversation_with_account(PURPLE_CONV_TYPE_IM,
                                                request->peer_name,
                                                conn->account);
    if (conv == NULL) {
        g_free(request->peer_name);
        g_free(request);
        return;
    }

    if (error != NULL) {
        purple_debug_info(OPENVK_DEBUG_CATEGORY,
                          "history request failed: %s", error);
        g_free(request->peer_name);
        g_free(request);
        return;
    }

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        g_free(request->peer_name);
        g_free(request);
        return;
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
            if (parsed != NULL)
                messages = g_list_insert_sorted(messages, parsed,
                                                openvk_message_item_compare);
        }
    }

    cJSON_Delete(root);

    im = purple_conversation_get_im_data(conv);
    username = purple_account_get_username(conn->account);

    {
        GHashTable *inserted = purple_conversation_get_data(
            conv, "openvk-history-inserted");
        if (inserted == NULL) {
            inserted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            NULL);
            purple_conversation_set_data(conv, "openvk-history-inserted",
                                        inserted);
        }

        for (cursor = messages; cursor != NULL; cursor = cursor->next) {
            OpenVkMessageItem *message = cursor->data;
            gchar *formatted;
            gchar *who;
            PurpleMessageFlags flags;
            gchar *key = openvk_messages_seen_key(message->peer_id,
                                                  message->id);

            if (g_hash_table_contains(inserted, key) ||
                openvk_messages_seen(conn, message->peer_id, message->id,
                                     message->cmid)) {
                g_free(key);
                openvk_messages_update_last(conn, message->peer_id,
                                           message->id);
                continue;
            }

            g_hash_table_insert(inserted, key, NULL);
            openvk_messages_seen_add(conn, message->peer_id, message->id,
                                    message->cmid);
            openvk_messages_update_last(conn, message->peer_id, message->id);

        formatted = openvk_format_message(message->text, message->attachments);
        if (message->out) {
            const gchar *account_alias = purple_account_get_alias(conn->account);
            const gchar *display_name = purple_connection_get_display_name(conn->gc);

            if (account_alias != NULL && *account_alias != '\0')
                who = g_strdup(account_alias);
            else if (display_name != NULL && *display_name != '\0')
                who = g_strdup(display_name);
            else
                who = g_strdup(username != NULL ? username : "me");
            flags = PURPLE_MESSAGE_SEND;
        } else {
            gint64 sender_id = message->from_id;
            gchar *canonical;
            OpenVkPeer *peer;
            const gchar *alias;

            if (sender_id == 0)
                sender_id = message->peer_id;

            canonical = openvk_messages_sender_name(conn, sender_id,
                                                   conn->user_id);
            peer = openvk_peer_lookup(conn, canonical);
            alias = (peer != NULL) ? openvk_peer_get_alias(peer) : NULL;

            if (alias != NULL && *alias != '\0')
                who = g_strdup(alias);
            else
                who = canonical;
            if (who != canonical)
                g_free(canonical);
            flags = PURPLE_MESSAGE_RECV;
        }

        /* Pidgin renders PURPLE_MESSAGE_NO_LOG history lines in gray and
           omits the sender name.  Prefix the sender so the conversation
           history remains readable while still avoiding duplicate logs. */
        {
            gchar *with_sender = g_strdup_printf("<b>%s:</b> %s", who,
                                                formatted);
            g_free(formatted);
            formatted = with_sender;
        }

        if (im != NULL)
            purple_conv_im_write(im, who, formatted,
                                 flags | PURPLE_MESSAGE_NO_LOG,
                                 message->date);

        g_free(who);
        g_free(formatted);
    }
    }

    g_list_free_full(messages, (GDestroyNotify)openvk_message_item_free);
    g_free(request->peer_name);
    g_free(request);
}

void
openvk_messages_load_history(OpenVkConnection *conn, PurpleConversation *conv)
{
    OpenVkHistoryRequest *request;
    gchar *peer_name;
    gint64 peer_id;
    gint count;
    GError *error = NULL;

    if (conn == NULL || conv == NULL || conn->closing)
        return;
    if (purple_conversation_get_account(conv) != conn->account)
        return;
    if (purple_conversation_get_type(conv) != PURPLE_CONV_TYPE_IM)
        return;
    if (purple_conversation_get_data(conv, "openvk-history-loaded") != NULL)
        return;

    peer_name = g_strdup(purple_conversation_get_name(conv));
    peer_id = openvk_messages_peer_from_name(peer_name);
    if (peer_id == 0) {
        g_free(peer_name);
        return;
    }

    purple_conversation_set_data(conv, "openvk-history-loaded",
                                GINT_TO_POINTER(1));

    count = purple_account_get_int(conn->account, "history_count", 50);
    if (count < 1)
        count = 50;
    if (count > 200)
        count = 200;

    request = g_new0(OpenVkHistoryRequest, 1);
    request->peer_name = peer_name;
    request->peer_id = peer_id;

    if (!openvk_api_messages_get_history(conn, peer_id, count, 0, 0, TRUE,
                                         "photo_100,photo_200,online,"
                                         "screen_name",
                                         openvk_messages_history_cb, request,
                                         &error)) {
        purple_debug_info(OPENVK_DEBUG_CATEGORY,
                          "could not start history request: %s",
                          error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        g_free(request->peer_name);
        g_free(request);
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
    conn->last_message_by_peer =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    conn->read_throttle =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    conn->send_queue = g_queue_new();
    conn->message_fetches = NULL;
}

void
openvk_messages_free(OpenVkConnection *conn)
{
    if (conn == NULL)
        return;

    if (conn->seen_messages != NULL) {
        g_hash_table_destroy(conn->seen_messages);
        conn->seen_messages = NULL;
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
}

void
openvk_messages_conversation_created(PurpleConversation *conv, gpointer user_data)
{
    PurpleAccount *account;
    PurpleConnection *gc;
    OpenVkConnection *conn;

    (void)user_data;

    if (conv == NULL)
        return;

    account = purple_conversation_get_account(conv);
    if (account == NULL)
        return;
    gc = purple_account_get_connection(account);
    if (gc == NULL)
        return;
    conn = gc->proto_data;
    if (conn == NULL || conn->closing)
        return;
    if (purple_conversation_get_account(conv) != conn->account)
        return;

    openvk_messages_load_history(conn, conv);
}
