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

#include "conversations.h"

#include "api.h"
#include "diag.h"

#include "http.h"
#include "json.h"
#include "longpoll.h"
#include "messages.h"
#include "peers.h"

#include <libpurple/blist.h>
#include <libpurple/conversation.h>
#include <libpurple/debug.h>
#include <libpurple/notify.h>
#include <libpurple/server.h>

#include <string.h>

#define OPENVK_BUDDY_GROUP "OpenVK"
#define OPENVK_CONVERSATIONS_PAGE_SIZE 200
#define OPENVK_CONVERSATIONS_MAX_PAGES 50

struct _OpenVkConversationsLoad {
	OpenVkConnection *conn;
	gint offset;
	gint pages;
};

static gchar *
openvk_chat_sanitize_title(const gchar *raw)
{
	gchar *title;
	gchar *read;
	gchar *write;
	gchar *end;

	if (raw != NULL) {
		title = g_strdup(raw);
		g_strstrip(title);

		if (*title != '\0' && g_utf8_validate(title, -1, NULL)) {
			read = title;
			write = title;
			while (*read != '\0') {
				if ((guchar)*read < 0x20 || *read == 0x7f) {
					read++;
					continue;
				}
				*write++ = *read++;
			}
			*write = '\0';
			g_strstrip(title);
			if (g_utf8_strlen(title, -1) > 80) {
				end = g_utf8_offset_to_pointer(title, 80);
				*end = '\0';
			}

			for (read = title; *read != '\0'; read = g_utf8_next_char(read)) {
				gunichar ch = g_utf8_get_char(read);

				if (g_unichar_isprint(ch) && !g_unichar_isspace(ch))
					break;
			}
			if (*read != '\0' &&
			    !(g_str_has_prefix(title, "#chat") &&
			      openvk_chat_id_from_string(title) > 0))
				return title;
		}

		g_free(title);
	}

	return NULL;
}

static gchar *openvk_chat_window_title(OpenVkConnection *conn, gint64 chat_id,
                                       const gchar *raw_title);

static PurpleGroup *
openvk_chat_group(void)
{
	PurpleGroup *group;

	group = purple_find_group(OPENVK_BUDDY_GROUP);
	if (group != NULL)
		return group;

	group = purple_group_new(OPENVK_BUDDY_GROUP);
	purple_blist_add_group(group, NULL);
	return group;
}

static PurpleChat *
openvk_chat_find(PurpleAccount *account, gint64 chat_id)
{
	PurpleBlistNode *node;

	for (node = purple_blist_get_root(); node != NULL;
	     node = purple_blist_node_next(node, TRUE)) {
		PurpleChat *chat;
		GHashTable *components;
		const gchar *value;

		if (!PURPLE_BLIST_NODE_IS_CHAT(node))
			continue;

		chat = (PurpleChat *)node;
		if (purple_chat_get_account(chat) != account)
			continue;

		components = purple_chat_get_components(chat);
		value = g_hash_table_lookup(components, "chat_id");
		if (openvk_chat_id_from_string(value) == chat_id)
			return chat;
	}

	return NULL;
}

PurpleChat *
openvk_find_blist_chat(PurpleAccount *account, const gchar *name)
{
	gint64 chat_id;

	if (account == NULL || name == NULL || !g_str_has_prefix(name, "#chat"))
		return NULL;

	chat_id = openvk_chat_id_from_string(name);
	return chat_id > 0 ? openvk_chat_find(account, chat_id) : NULL;
}

static void
openvk_chat_add(OpenVkConnection *conn, gint64 chat_id, const gchar *raw_title)
{
	PurpleChat *chat;
	PurpleGroup *group;
	GHashTable *components;
	gchar *id_string;
	gchar *title;

	if (conn == NULL || chat_id <= 0)
		return;

	id_string = openvk_chat_id_to_string(chat_id);
	title = openvk_chat_window_title(conn, chat_id, raw_title);

	g_hash_table_replace(conn->chats, g_strdup(id_string), g_strdup(title));

	chat = openvk_chat_find(conn->account, chat_id);
	if (chat != NULL) {
		purple_blist_alias_chat(chat, title);
		components = purple_chat_get_components(chat);
		g_hash_table_replace(components, g_strdup("title"),
		                     g_strdup(title));
		g_free(id_string);
		g_free(title);
		return;
	}

	components = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(components, g_strdup("chat_id"), g_strdup(id_string));
	g_hash_table_insert(components, g_strdup("title"), g_strdup(title));

	chat = purple_chat_new(conn->account, title, components);
	group = openvk_chat_group();
	purple_blist_add_chat(chat, group, NULL);

	purple_debug_info(OPENVK_DEBUG_CATEGORY,
	                  "chat: added chat #%" G_GINT64_FORMAT "\n", chat_id);

	g_free(id_string);
	g_free(title);
}

gchar *
openvk_chat_id_to_string(gint64 chat_id)
{
	return g_strdup_printf("%" G_GINT64_FORMAT, chat_id);
}

void
openvk_chat_set_id_topic(PurpleConvChat *chat, const gchar *who)
{
	gchar topic[32];

	g_snprintf(topic, sizeof(topic), "ID: %d", purple_conv_chat_get_id(chat));
	purple_conv_chat_set_topic(chat, who, topic);
}

gchar *
openvk_chat_internal_name(gint64 chat_id)
{
	if (chat_id <= 0)
		return g_strdup("#chat");
	return g_strdup_printf("#chat%" G_GINT64_FORMAT, chat_id);
}

const gchar *
openvk_chat_title(OpenVkConnection *conn, gint64 chat_id)
{
	gchar *key;
	const gchar *title;

	if (conn == NULL || conn->chats == NULL || chat_id <= 0)
		return NULL;

	key = openvk_chat_id_to_string(chat_id);
	title = g_hash_table_lookup(conn->chats, key);
	g_free(key);
	return title;
}

GHashTable *
openvk_chats_get(OpenVkConnection *conn)
{
	return (conn != NULL) ? conn->chats : NULL;
}

static gboolean
openvk_message_mentions_disabled_im(const gchar *message)
{
	gchar *lower;
	gboolean disabled;

	if (message == NULL)
		return FALSE;

	lower = g_ascii_strdown(message, -1);
	disabled = (strstr(lower, "im service") != NULL ||
	            strstr(lower, "service is disabled") != NULL ||
	            strstr(lower, "disabled on this") != NULL);
	g_free(lower);
	return disabled;
}

static void
openvk_conversations_fail(OpenVkConnection *conn, PurpleConnectionError reason,
                          const gchar *message)
{
	if (conn == NULL || conn->closing)
		return;

	if (conn->conversations != NULL) {
		g_free(conn->conversations);
		conn->conversations = NULL;
	}
	conn->conversations_loading = FALSE;

	openvk_connection_error(conn, reason, message);
}

static void
openvk_conversations_report_api_error(OpenVkConnection *conn, gint code,
                                      const gchar *message)
{
	if (code == 5) {
		openvk_conversations_fail(
		    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
		    "OpenVK rejected the access token. Please sign in again.");
		return;
	}

	if (openvk_message_mentions_disabled_im(message)) {
		openvk_conversations_fail(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "The OpenVK IM service is disabled on this instance.");
		return;
	}

	if (code == 15) {
		openvk_conversations_fail(conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		                          "OpenVK denied access to conversations.");
		return;
	}

	{
		gchar *text = g_strdup_printf(
		    "OpenVK could not load conversations (error %d).", code);
		openvk_conversations_fail(conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		                          text);
		g_free(text);
	}
}

static void openvk_conversations_request_page(OpenVkConnection *conn);

/*
 * Uniform failure report for chat operations (DX-10): one popup plus one
 * warning log line, naming the operation, the chat, the class marker and
 * the numeric OpenVK code when there is one.
 */
void
openvk_chat_op_fail(OpenVkConnection *conn, const gchar *primary,
                    const gchar *action, gint64 chat_id,
                    OpenVkErrorClass klass, gint api_code, const gchar *raw)
{
	gchar *detail;
	gchar *text;

	if (conn == NULL || conn->gc == NULL || conn->closing)
		return;

	detail = openvk_error_detail(conn, klass, api_code, raw);
	text = g_strdup_printf("Could not %s chat #%" G_GINT64_FORMAT " %s",
	                       action, chat_id, detail);
	g_free(detail);

	/* One popup and one log line per failure: never reported twice. */
	purple_notify_error(conn->gc, "OpenVK", primary, text);
	purple_debug_warning(OPENVK_DEBUG_CATEGORY, "chat: %s\n", text);
	g_free(text);
}

static void
openvk_conversations_complete(OpenVkConnection *conn)
{
	if (conn == NULL || conn->closing)
		return;

	if (conn->conversations != NULL) {
		g_free(conn->conversations);
		conn->conversations = NULL;
	}
	conn->conversations_loading = FALSE;

	purple_debug_info(OPENVK_DEBUG_CATEGORY, "conversations loaded\n");

	openvk_longpoll_start(conn);

	if (!conn->closing) {
		conn->auth_state = OPENVK_AUTH_STATE_CONNECTED;
		purple_connection_set_state(conn->gc, PURPLE_CONNECTED);
	}
}

void
openvk_conversations_cache_extended(OpenVkConnection *conn, cJSON *response)
{
	cJSON *profiles;
	cJSON *profile;
	cJSON *groups;
	cJSON *group;

	profiles = cJSON_GetObjectItemCaseSensitive(response, "profiles");
	if (cJSON_IsArray(profiles)) {
		cJSON_ArrayForEach(profile, profiles) {
			gint64 id;

			if (!cJSON_IsObject(profile))
				continue;

			id = openvk_json_get_int64(profile, "id", 0);
			if (id < 0)
				openvk_peer_cache_group(conn, profile);
			else if (id > 0)
				openvk_peer_cache_user(conn, profile);
		}
	}

	groups = cJSON_GetObjectItemCaseSensitive(response, "groups");
	if (cJSON_IsArray(groups)) {
		cJSON_ArrayForEach(group, groups) {
			if (cJSON_IsObject(group))
				openvk_peer_cache_group(conn, group);
		}
	}
}

static void
openvk_conversations_add_item(OpenVkConnection *conn, cJSON *item)
{
	cJSON *conversation;
	cJSON *peer_object;
	cJSON *settings;
	const gchar *peer_type;
	const gchar *title;
	gint64 peer_id;
	gint64 online;
	OpenVkPeer *peer;

	if (!cJSON_IsObject(item))
		return;

	conversation = cJSON_GetObjectItemCaseSensitive(item, "conversation");
	if (!cJSON_IsObject(conversation))
		return;

	peer_object = cJSON_GetObjectItemCaseSensitive(conversation, "peer");
	if (!cJSON_IsObject(peer_object))
		return;

	peer_id = openvk_json_get_int64(peer_object, "id", 0);
	peer_type = openvk_json_get_string(peer_object, "type");

	if (peer_id >= 2000000000 ||
	    (peer_id > 0 && peer_type != NULL &&
	     g_ascii_strcasecmp(peer_type, "chat") == 0)) {
		gint64 chat_id = (peer_id >= 2000000000)
		                     ? peer_id - 2000000000
		                     : peer_id;

		if (chat_id <= 0)
			return;

		settings = cJSON_GetObjectItemCaseSensitive(conversation,
		                                            "chat_settings");
		title = cJSON_IsObject(settings)
		            ? openvk_json_get_string(settings, "title")
		            : NULL;
		openvk_chat_add(conn, chat_id, title);
		if (cJSON_IsObject(settings))
			openvk_peer_cache_chat_photo(conn, chat_id, settings, TRUE);
		return;
	}

	if (peer_id < 0) {
		peer = openvk_peer_ensure_group(conn, -peer_id);
		if (peer == NULL)
			return;

		online = openvk_json_get_int64(peer_object, "online", -1);
		openvk_peer_show_buddy(conn, peer);
		if (online >= 0)
			openvk_peer_set_online(conn, peer, online != 0);
		return;
	}

	if (peer_id > 0) {
		peer = openvk_peer_ensure_user(conn, peer_id);
		if (peer == NULL)
			return;

		online = openvk_json_get_int64(peer_object, "online", -1);
		openvk_peer_show_buddy(conn, peer);
		if (online >= 0)
			openvk_peer_set_online(conn, peer, online != 0);
	}
}

static void
openvk_conversations_request_cb(OpenVkConnection *conn, const gchar *body,
                                gsize len, const gchar *error,
                                gpointer user_data)
{
	OpenVkConversationsLoad *load;
	cJSON *root;
	cJSON *response;
	cJSON *items;
	cJSON *item;
	gchar *message = NULL;
	gint code = 0;
	gboolean needs_validation = FALSE;
	gint item_count;
	gint64 total_count;
	gint64 next_offset;

	(void)user_data;

	if (conn == NULL || conn->closing)
		return;

	load = conn->conversations;
	if (load == NULL)
		return;

	if (error != NULL) {
		purple_debug_warning(OPENVK_DEBUG_CATEGORY,
		                  "conversations: request failed (network error): "
		                  "%s\n",
		                  error);
		openvk_conversations_fail(
		    conn, PURPLE_CONNECTION_ERROR_NETWORK_ERROR,
		    "OpenVK did not respond while loading conversations.");
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		openvk_conversations_fail(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "OpenVK returned an invalid conversation response.");
		return;
	}

	if (openvk_json_check_error(root, &code, &message, &needs_validation)) {
		openvk_conversations_report_api_error(conn, code, message);
		g_free(message);
		cJSON_Delete(root);
		return;
	}

	response = openvk_json_get_response(root);
	if (!cJSON_IsObject(response)) {
		cJSON_Delete(root);
		openvk_conversations_fail(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "OpenVK returned an invalid conversation response.");
		return;
	}

	openvk_conversations_cache_extended(conn, response);

	items = cJSON_GetObjectItemCaseSensitive(response, "items");
	if (!cJSON_IsArray(items)) {
		cJSON_Delete(root);
		openvk_conversations_fail(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "OpenVK returned an invalid conversation list.");
		return;
	}

	item_count = cJSON_GetArraySize(items);
	cJSON_ArrayForEach(item, items)
	    openvk_conversations_add_item(conn, item);

	total_count = openvk_json_get_int64(response, "count", 0);
	next_offset = (gint64)load->offset + item_count;
	load->pages++;

	openvk_debug_verbose(conn,
	                     "conversations: page %d: %d items, %"
	                         G_GINT64_FORMAT " total\n",
	                     load->pages, item_count, total_count);

	cJSON_Delete(root);

	if (item_count <= 0 ||
	    (total_count > 0 && next_offset >= total_count) ||
	    (total_count <= 0 &&
	     item_count < OPENVK_CONVERSATIONS_PAGE_SIZE) ||
	    load->pages >= OPENVK_CONVERSATIONS_MAX_PAGES) {
		openvk_conversations_complete(conn);
		return;
	}

	load->offset = (gint)next_offset;
	openvk_conversations_request_page(conn);
}

static void
openvk_conversations_request_page(OpenVkConnection *conn)
{
	OpenVkConversationsLoad *load;
	GString *query;
	gchar offset[32];
	gchar count[32];
	GError *error = NULL;

	if (conn == NULL || conn->closing)
		return;

	load = conn->conversations;
	if (load == NULL)
		return;

	g_snprintf(offset, sizeof(offset), "%d", load->offset);
	g_snprintf(count, sizeof(count), "%d",
	           OPENVK_CONVERSATIONS_PAGE_SIZE);

	query = g_string_new(NULL);
	openvk_api_append_pair(query, "offset", offset);
	openvk_api_append_pair(query, "count", count);
	openvk_api_append_pair(query, "filter", "all");
	openvk_api_append_pair(query, "extended", "1");
	openvk_api_append_pair(
	    query, "fields", "photo_100,photo_200,online,last_seen,screen_name");

	if (!openvk_api_method_request(conn, "messages.getConversations",
	                               query->str,
	                               openvk_conversations_request_cb, NULL,
	                               &error)) {
		gchar *text = g_strdup_printf(
		    "Could not start loading OpenVK conversations: %s",
		    error != NULL ? error->message : "unknown error");
		openvk_conversations_fail(conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		                          text);
		g_free(text);
		g_clear_error(&error);
	}

	g_string_free(query, TRUE);
}

gboolean
openvk_conversations_start(OpenVkConnection *conn)
{
	OpenVkConversationsLoad *load;
	GError *error = NULL;

	if (conn == NULL || conn->closing)
		return FALSE;

	if (conn->conversations_loading)
		return TRUE;

	load = g_new0(OpenVkConversationsLoad, 1);
	load->conn = conn;
	load->offset = 0;
	load->pages = 0;

	conn->conversations = load;
	conn->conversations_loading = TRUE;

	/*
	 * Fail early if the API request can never be built.  The callback path
	 * handles errors after the request has been started.
	 */
	if (conn->token == NULL || *conn->token == '\0') {
		g_set_error(&error, OPENVK_API_ERROR, 0,
		            "The OpenVK access token is empty.");
	} else if (conn->api_base == NULL || *conn->api_base == '\0') {
		g_set_error(&error, OPENVK_API_ERROR, 0,
		            "The OpenVK API base is empty.");
	}

	if (error != NULL) {
		gchar *text = g_strdup_printf(
		    "Could not start loading OpenVK conversations: %s",
		    error->message);
		openvk_conversations_fail(conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		                          text);
		g_free(text);
		g_error_free(error);
		return FALSE;
	}

	openvk_conversations_request_page(conn);
	return !conn->closing;
}

void
openvk_conversations_init(OpenVkConnection *conn)
{
	if (conn == NULL)
		return;

	conn->chats = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                    g_free);
	conn->conversations = NULL;
	conn->conversations_loading = FALSE;
}

void
openvk_conversations_free(OpenVkConnection *conn)
{
	if (conn == NULL)
		return;

	if (conn->conversations != NULL) {
		g_free(conn->conversations);
		conn->conversations = NULL;
	}
	conn->conversations_loading = FALSE;

	if (conn->chats != NULL) {
		g_hash_table_destroy(conn->chats);
		conn->chats = NULL;
	}
}

gboolean
openvk_chat_is_admin(cJSON *settings, gint64 user_id)
{
    cJSON *admin_ids;

    if (settings == NULL || user_id <= 0)
        return FALSE;

    admin_ids = cJSON_GetObjectItemCaseSensitive(settings, "admin_ids");
    if (cJSON_IsArray(admin_ids)) {
        cJSON *item;

        cJSON_ArrayForEach(item, admin_ids) {
            if (cJSON_IsNumber(item) &&
                (gint64)item->valuedouble == user_id)
                return TRUE;
        }
    }

    if (openvk_json_get_int64(settings, "admin_id", 0) == user_id)
        return TRUE;
    if (openvk_json_get_int64(settings, "owner_id", 0) == user_id)
        return TRUE;

    return FALSE;
}

static void openvk_chat_sync_members(OpenVkConnection *conn, PurpleConvChat *chat,
                                     cJSON *response, cJSON *settings);

static void
openvk_chat_append_member_id(GArray *ids, gint64 member_id)
{
    guint i;

    if (ids == NULL || member_id <= 0)
        return;

    for (i = 0; i < ids->len; i++) {
        if (g_array_index(ids, gint64, i) == member_id)
            return;
    }

    g_array_append_val(ids, member_id);
}

static void
openvk_chat_collect_ids(GArray *ids, cJSON *array)
{
    cJSON *item;

    if (!cJSON_IsArray(array))
        return;

    cJSON_ArrayForEach(item, array) {
        gint64 member_id = openvk_chat_member_id(item);

        openvk_chat_append_member_id(ids, member_id);
    }
}

GArray *
openvk_chat_member_ids(cJSON *response, cJSON *settings, gboolean *found)
{
    GArray *ids;
    cJSON *items = NULL;
    cJSON *members = NULL;

    if (found != NULL)
        *found = FALSE;

    ids = g_array_new(FALSE, FALSE, sizeof(gint64));

    if (cJSON_IsObject(response))
        items = cJSON_GetObjectItemCaseSensitive(response, "items");

    /*
     * OpenVK returns the authoritative member objects (with is_admin and
     * is_owner) in response.items.  chat_settings.members is a numeric list
     * that may be absent, so use it only as a fallback.  An empty items array
     * is still meaningful when there is no settings list at all.
     */
    if (cJSON_IsArray(items) && cJSON_GetArraySize(items) > 0) {
        openvk_chat_collect_ids(ids, items);
        if (found != NULL)
            *found = TRUE;
        return ids;
    }

    if (cJSON_IsObject(settings)) {
        members = cJSON_GetObjectItemCaseSensitive(settings, "members");
        if (!cJSON_IsArray(members))
            members = cJSON_GetObjectItemCaseSensitive(settings, "users");
    }

    if (cJSON_IsArray(members)) {
        openvk_chat_collect_ids(ids, members);
        if (found != NULL)
            *found = TRUE;
        return ids;
    }

    if (cJSON_IsArray(items) && found != NULL)
        *found = TRUE;

    return ids;
}

/*
 * Decide whether the account is still a member of a chat.
 *
 * OpenVK reports this explicitly in chat_settings: "state" is "in", "left" or
 * "kicked", and the "left"/"kicked" flags plus can_write reasons 915/916 carry
 * the same information.  A meaningful members list can also prove that the
 * account was removed.  Unknown responses are treated as membership, which
 * preserves the previous behaviour for servers that omit these fields.
 */
gboolean
openvk_chat_is_member(cJSON *response, cJSON *settings, gint64 user_id)
{
    cJSON *can_write;
    cJSON *members;
    cJSON *item;
    const gchar *state;

    if (!cJSON_IsObject(settings) && cJSON_IsObject(response))
        settings = cJSON_GetObjectItemCaseSensitive(response, "chat_settings");

    if (!cJSON_IsObject(settings))
        return TRUE;

    if (openvk_json_get_int64(settings, "left", 0) != 0 ||
        openvk_json_get_int64(settings, "kicked", 0) != 0)
        return FALSE;

    state = openvk_json_get_string(settings, "state");
    if (state != NULL) {
        if (g_ascii_strcasecmp(state, "left") == 0 ||
            g_ascii_strcasecmp(state, "kicked") == 0)
            return FALSE;
        if (g_ascii_strcasecmp(state, "in") == 0)
            return TRUE;
    }

    can_write = cJSON_GetObjectItemCaseSensitive(settings, "can_write");
    if (cJSON_IsObject(can_write) &&
        openvk_json_get_int64(can_write, "allowed", 1) == 0) {
        gint64 reason = openvk_json_get_int64(can_write, "reason", 0);

        if (reason == 915 || reason == 916)
            return FALSE;
    }

    members = cJSON_GetObjectItemCaseSensitive(settings, "members");
    if (!cJSON_IsArray(members))
        members = cJSON_GetObjectItemCaseSensitive(settings, "users");
    if (cJSON_IsArray(members) && cJSON_GetArraySize(members) > 0 &&
        user_id > 0) {
        cJSON_ArrayForEach(item, members) {
            if (openvk_chat_member_id(item) == user_id)
                return TRUE;
        }
        return FALSE;
    }

    return TRUE;
}

gboolean
openvk_chat_member_is_admin(cJSON *response, cJSON *settings, gint64 user_id)
{
    cJSON *items;
    cJSON *item;

    if (user_id <= 0)
        return FALSE;

    if (cJSON_IsObject(response)) {
        items = cJSON_GetObjectItemCaseSensitive(response, "items");
        if (cJSON_IsArray(items)) {
            cJSON_ArrayForEach(item, items) {
                if (!cJSON_IsObject(item))
                    continue;
                if (openvk_chat_member_id(item) != user_id)
                    continue;
                if (openvk_json_get_int64(item, "is_admin", 0) != 0 ||
                    openvk_json_get_int64(item, "is_owner", 0) != 0)
                    return TRUE;
            }
        }
    }

    return openvk_chat_is_admin(settings, user_id);
}

static void
openvk_chat_set_self(OpenVkConnection *conn, PurpleConvChat *chat)
{
    gchar *self_name;
    OpenVkPeer *peer;
    const gchar *alias;

    if (conn == NULL || chat == NULL || conn->user_id <= 0)
        return;

    self_name = openvk_peer_user_name(conn->user_id);
    if (self_name == NULL)
        return;

    purple_conv_chat_set_nick(chat, self_name);

    if (!purple_conv_chat_find_user(chat, self_name)) {
        openvk_peer_ensure_user(conn, conn->user_id);
        peer = openvk_peer_lookup(conn, self_name);
        alias = (peer != NULL) ? openvk_peer_get_alias(peer) : self_name;
        if (alias == NULL || *alias == '\0')
            alias = self_name;
        purple_conv_chat_add_user(chat, self_name, alias, PURPLE_CBFLAGS_NONE,
                                  FALSE);
    }

    g_free(self_name);
}

static void
openvk_chat_join_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                    const gchar *error, gpointer user_data)
{
    gint chat_id = GPOINTER_TO_INT(user_data);
    PurpleConnection *gc;
    PurpleConversation *conv;
    PurpleConvChat *chat;
    cJSON *root;
    cJSON *response;
    cJSON *settings;
    const gchar *title_raw;
    gchar *conv_name;
    gchar *title;
    gchar *self_name;
    gint code = 0;
    gchar *api_message = NULL;
    gboolean needs_validation = FALSE;

    if (conn == NULL || conn->closing)
        return;

    gc = conn->gc;
    if (gc == NULL)
        return;

    if (error != NULL) {
        openvk_chat_op_fail(conn, "Could not join the OpenVK chat.", "join",
                            chat_id, OPENVK_ERROR_CLASS_TRANSPORT, 0, error);
        return;
    }

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        openvk_chat_op_fail(conn, "Could not join the OpenVK chat.", "join",
                            chat_id, OPENVK_ERROR_CLASS_INVALID, 0, NULL);
        return;
    }

    if (openvk_json_check_error(root, &code, &api_message,
                                &needs_validation)) {
        if (openvk_chat_access_denied_code(code, api_message)) {
            /*
             * The account is not an active member (left or kicked),
             * so OpenVK refuses the member listing.  Past members keep
             * read access to the history, so fall back to a read-only
             * window instead of reporting a join failure.
             */
            openvk_chat_open_read_only(conn, chat_id);
        } else {
            /*
             * The numeric code is kept together with the server text
             * (DX-10): the old message showed one or the other.
             */
            openvk_chat_op_fail(conn, "Could not join the OpenVK chat.",
                                "join", chat_id, OPENVK_ERROR_CLASS_API, code,
                                api_message);
        }
        g_free(api_message);
        cJSON_Delete(root);
        return;
    }

    response = openvk_json_get_response(root);
    if (!cJSON_IsObject(response)) {
        cJSON_Delete(root);
        openvk_chat_op_fail(conn, "Could not join the OpenVK chat.", "join",
                            chat_id, OPENVK_ERROR_CLASS_INVALID, 0, NULL);
        return;
    }

    openvk_conversations_cache_extended(conn, response);

    settings = cJSON_GetObjectItemCaseSensitive(response, "chat_settings");
    title_raw = cJSON_IsObject(settings)
                    ? openvk_json_get_string(settings, "title")
                    : NULL;
    title = openvk_chat_window_title(conn, chat_id, title_raw);
    openvk_chat_add(conn, chat_id, title);
    openvk_peer_cache_chat_photo(conn, chat_id, settings, FALSE);

    self_name = openvk_peer_user_name(conn->user_id);

    conv = purple_find_chat(gc, chat_id);
    if (conv != NULL) {
        chat = purple_conversation_get_chat_data(conv);
        if (chat != NULL) {
            purple_conversation_set_title(conv, title);
            openvk_chat_set_id_topic(chat, self_name != NULL ? self_name : "me");
            openvk_chat_sync_members(conn, chat, response, settings);
            openvk_messages_load_history(conn, conv);
        }

        g_free(self_name);
        g_free(title);
        cJSON_Delete(root);
        return;
    }

    /*
     * libpurple finds conversations by name, so the window identity
     * must come from the OpenVK chat ID: two different chats with the
     * same human title must never share a conversation.  The title is
     * separate from the ID subtitle stored in the chat topic below.
     */
    conv_name = openvk_chat_internal_name(chat_id);
    conv = serv_got_joined_chat(gc, chat_id, conv_name);
    g_free(conv_name);
    if (conv == NULL) {
        purple_notify_error(gc, "OpenVK", "Could not join the OpenVK chat.",
                            "Pidgin did not create the chat conversation.");
        g_free(self_name);
        g_free(title);
        cJSON_Delete(root);
        return;
    }

    purple_conversation_set_title(conv, title);

    chat = purple_conversation_get_chat_data(conv);
    if (chat != NULL) {
        openvk_chat_set_id_topic(chat, self_name != NULL ? self_name : "me");
        openvk_chat_sync_members(conn, chat, response, settings);
    }

    purple_debug_info(OPENVK_DEBUG_CATEGORY,
                      "chat: joined chat #%" G_GINT64_FORMAT "\n",
                      (gint64)chat_id);

    openvk_messages_load_history(conn, conv);

    g_free(self_name);
    g_free(title);
    cJSON_Delete(root);
}

void
openvk_chat_join(OpenVkConnection *conn, PurpleConnection *gc, gint64 chat_id)
{
    GError *error = NULL;

    if (conn == NULL || gc == NULL || conn->closing)
        return;
    if (chat_id <= 0)
        return;

    {
        PurpleConversation *existing = purple_find_chat(gc, (int)chat_id);

        if (existing != NULL) {
            PurpleConvChat *chat =
                purple_conversation_get_chat_data(existing);

            if (chat != NULL && purple_conv_chat_has_left(chat)) {
                purple_notify_info(gc, "OpenVK", "This chat is already open.",
                                   "OpenVK reports that you are not a member; "
                                   "its history is read-only.");
            } else {
                purple_notify_info(gc, "OpenVK", "Already in this chat.",
                                   "The chat conversation is already open.");
            }
            return;
        }
    }

    if (!openvk_api_chat_get_conversation_members(
            conn, 2000000000LL + chat_id, TRUE, openvk_chat_join_cb,
            GINT_TO_POINTER((gint)chat_id), &error)) {
        openvk_chat_op_fail(conn, "Could not join the OpenVK chat.", "join",
                            chat_id, OPENVK_ERROR_CLASS_REQUEST, 0,
                            error != NULL ? error->message : NULL);
        g_clear_error(&error);
    }
}

typedef struct {
    OpenVkConnection *conn;
    gint chat_id;
    guint generation;
} OpenVkChatRefreshRequest;

static void
openvk_chat_refresh_request_free(OpenVkChatRefreshRequest *request)
{
    g_free(request);
}

void
openvk_chat_refresh_requests_free(OpenVkConnection *conn)
{
    if (conn == NULL || conn->chat_refresh_requests == NULL)
        return;

    g_list_free_full(conn->chat_refresh_requests,
                     (GDestroyNotify)openvk_chat_refresh_request_free);
    conn->chat_refresh_requests = NULL;
}


static void
openvk_chat_update_membership(PurpleConvChat *chat, gboolean member)
{
    if (chat == NULL)
        return;

    if (!member) {
        if (!chat->left)
            purple_conv_chat_left(chat);
    } else if (chat->left) {
        chat->left = FALSE;
        purple_conversation_update(chat->conv, PURPLE_CONV_UPDATE_CHATLEFT);
    }
}

static void
openvk_chat_sync_members(OpenVkConnection *conn, PurpleConvChat *chat,
                         cJSON *response, cJSON *settings)
{
    GArray *ids;
    GHashTable *new_members;
    GList *users;
    GList *cursor;
    GList *stale = NULL;
    gboolean found = FALSE;
    gboolean member;
    guint i;

    if (chat == NULL)
        return;

    member = openvk_chat_is_member(response, settings,
                                   conn != NULL ? conn->user_id : 0);
    ids = openvk_chat_member_ids(response, settings, &found);

    if (!member) {
        /*
         * OpenVK keeps the conversation and its history readable after the
         * account leaves or is kicked, but hides the participant list.  Keep
         * the window open (and therefore usable for history), without listing
         * the account or anyone else as an active member.
         */
        g_array_free(ids, TRUE);
        purple_conv_chat_clear_users(chat);
        openvk_chat_update_membership(chat, FALSE);
        return;
    }

    if (!found) {
        /* No member data at all: keep the current list. */
        g_array_free(ids, TRUE);
        openvk_chat_update_membership(chat, TRUE);
        return;
    }

    new_members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    for (i = 0; i < ids->len; i++) {
        gint64 member_id = g_array_index(ids, gint64, i);
        gchar *name;
        OpenVkPeer *peer;
        const gchar *alias;
        PurpleConvChatBuddyFlags flags = PURPLE_CBFLAGS_NONE;

        name = openvk_peer_user_name(member_id);
        if (name == NULL)
            continue;

        if (g_hash_table_contains(new_members, name)) {
            g_free(name);
            continue;
        }
        g_hash_table_insert(new_members, name, GINT_TO_POINTER(1));

        openvk_peer_ensure_user(conn, member_id);
        peer = openvk_peer_lookup(conn, name);
        alias = (peer != NULL) ? openvk_peer_get_alias(peer) : name;
        if (alias == NULL || *alias == '\0')
            alias = name;

        if (openvk_chat_member_is_admin(response, settings, member_id))
            flags = PURPLE_CBFLAGS_OP;

        if (purple_conv_chat_find_user(chat, name))
            purple_conv_chat_user_set_flags(chat, name, flags);
        else
            purple_conv_chat_add_user(chat, name, alias, flags, FALSE);
    }

    /*
     * Some member responses omit the account itself.  Keep the self entry
     * only when the API reported that the account is a member.
     */
    openvk_chat_set_self(conn, chat);
    if (conn != NULL && conn->user_id > 0) {
        gchar *self_name = openvk_peer_user_name(conn->user_id);

        if (self_name != NULL) {
            if (!g_hash_table_contains(new_members, self_name))
                g_hash_table_insert(new_members, self_name,
                                    GINT_TO_POINTER(1));
            else
                g_free(self_name);
        }
    }

    /*
     * purple_conv_chat_get_users() returns the live in_room list.  Collect
     * names first: removing a user modifies that list and would otherwise
     * leave the loop with a dangling pointer.
     */
    users = purple_conv_chat_get_users(chat);
    for (cursor = users; cursor != NULL; cursor = cursor->next) {
        PurpleConvChatBuddy *buddy = cursor->data;

        if (buddy == NULL || buddy->name == NULL)
            continue;
        if (!g_hash_table_contains(new_members, buddy->name))
            stale = g_list_append(stale, g_strdup(buddy->name));
    }

    for (cursor = stale; cursor != NULL; cursor = cursor->next)
        purple_conv_chat_remove_user(chat, cursor->data, NULL);

    g_list_free_full(stale, g_free);
    g_hash_table_destroy(new_members);
    g_array_free(ids, TRUE);
    openvk_chat_update_membership(chat, TRUE);
}

static void
openvk_chat_refresh_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                       const gchar *error, gpointer user_data)
{
    OpenVkChatRefreshRequest *request = user_data;
    PurpleConnection *gc;

    if (request != NULL && conn != NULL && conn->chat_refresh_requests != NULL)
        conn->chat_refresh_requests = g_list_remove(conn->chat_refresh_requests,
                                                    request);
    PurpleConversation *conv;
    PurpleConvChat *chat;
    cJSON *root;
    cJSON *response;
    cJSON *settings;
    const gchar *title_raw;
    gchar *title;
    gchar *id_string;
    gchar *self_name;
    gboolean known = FALSE;
    gint code = 0;
    gchar *api_message = NULL;
    gboolean needs_validation = FALSE;
    guint *generation;
    gint key_value;

    if (request == NULL)
        return;

    if (conn == NULL || conn->closing) {
        g_free(request);
        return;
    }

    gc = conn->gc;
    if (gc == NULL) {
        g_free(request);
        return;
    }

    key_value = request->chat_id;
    generation = g_hash_table_lookup(conn->chat_refresh_generations, &key_value);
    if (generation == NULL || *generation != request->generation) {
        g_free(request);
        return;
    }

    if (error != NULL) {
        openvk_chat_op_fail(conn, "Could not refresh the OpenVK chat "
                          "members.",
                          "refresh", request->chat_id,
                          OPENVK_ERROR_CLASS_TRANSPORT, 0, error);
        g_free(request);
        return;
    }

    root = openvk_json_parse(body, len);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        openvk_chat_op_fail(conn, "Could not refresh the OpenVK chat "
                          "members.",
                          "refresh", request->chat_id,
                          OPENVK_ERROR_CLASS_INVALID, 0, NULL);
        g_free(request);
        return;
    }

    if (openvk_json_check_error(root, &code, &api_message,
                                &needs_validation)) {
        /*
         * Access denied keeps the previous-stage behavior: the window
         * turns read-only instead of reporting a failure.
         */
        if (openvk_chat_access_denied_code(code, api_message))
            openvk_chat_open_read_only(conn, request->chat_id);
        else
            openvk_chat_op_fail(conn, "Could not refresh the OpenVK chat "
                              "members.",
                              "refresh", request->chat_id,
                              OPENVK_ERROR_CLASS_API, code, api_message);
        g_free(api_message);
        cJSON_Delete(root);
        g_free(request);
        return;
    }

    response = openvk_json_get_response(root);
    if (!cJSON_IsObject(response)) {
        cJSON_Delete(root);
        openvk_chat_op_fail(conn, "Could not refresh the OpenVK chat "
                          "members.",
                          "refresh", request->chat_id,
                          OPENVK_ERROR_CLASS_INVALID, 0, NULL);
        g_free(request);
        return;
    }

    openvk_conversations_cache_extended(conn, response);

    settings = cJSON_GetObjectItemCaseSensitive(response, "chat_settings");
    title_raw = cJSON_IsObject(settings)
                    ? openvk_json_get_string(settings, "title")
                    : NULL;
    title = openvk_chat_window_title(conn, request->chat_id, title_raw);

    id_string = openvk_chat_id_to_string(request->chat_id);
    known = g_hash_table_lookup(conn->chats, id_string) != NULL ||
            openvk_chat_find(conn->account, request->chat_id) != NULL;
    g_hash_table_replace(conn->chats, g_strdup(id_string), g_strdup(title));
    g_free(id_string);

    if (known)
        openvk_chat_add(conn, request->chat_id, title);
    openvk_peer_cache_chat_photo(conn, request->chat_id, settings, FALSE);

    self_name = openvk_peer_user_name(conn->user_id);

    conv = purple_find_chat(gc, request->chat_id);
    if (conv != NULL) {
        chat = purple_conversation_get_chat_data(conv);
        if (chat != NULL) {
            purple_conversation_set_title(conv, title);
            openvk_chat_set_id_topic(chat, self_name != NULL ? self_name : "me");
            openvk_chat_sync_members(conn, chat, response, settings);
        }
    }

    openvk_debug_verbose(conn,
                         "chat: refreshed chat #%" G_GINT64_FORMAT "\n",
                         (gint64)request->chat_id);

    g_free(self_name);
    g_free(title);
    cJSON_Delete(root);
    g_free(request);
}

void
openvk_chat_refresh(OpenVkConnection *conn, gint chat_id)
{
    GError *error = NULL;
    gint *key;
    guint *generation;
    OpenVkChatRefreshRequest *request;

    if (conn == NULL || conn->closing || chat_id <= 0)
        return;

    if (conn->chat_refresh_generations == NULL)
        conn->chat_refresh_generations =
            g_hash_table_new_full(g_int_hash, g_int_equal, g_free, g_free);

    key = g_new(gint, 1);
    *key = chat_id;
    generation = g_hash_table_lookup(conn->chat_refresh_generations, key);
    if (generation == NULL) {
        generation = g_new0(guint, 1);
        g_hash_table_insert(conn->chat_refresh_generations, key, generation);
    } else {
        g_free(key);
    }

    (*generation)++;

    request = g_new0(OpenVkChatRefreshRequest, 1);
    request->conn = conn;
    request->chat_id = chat_id;
    request->generation = *generation;
    conn->chat_refresh_requests = g_list_append(conn->chat_refresh_requests,
                                                request);

    if (!openvk_api_chat_get_conversation_members(
            conn, 2000000000LL + chat_id, TRUE, openvk_chat_refresh_cb,
            request, &error)) {
        openvk_chat_op_fail(conn, "Could not refresh the OpenVK chat "
                          "members.",
                          "refresh", chat_id,
                          OPENVK_ERROR_CLASS_REQUEST, 0,
                          error != NULL ? error->message : NULL);
        g_clear_error(&error);
        conn->chat_refresh_requests = g_list_remove(conn->chat_refresh_requests,
                                                    request);
        g_free(request);
    }
}


gint64
openvk_chat_id_from_string(const gchar *value)
{
    const gchar *digits;
    gint64 result = 0;

    if (value == NULL || *value == '\0')
        return 0;

    if (g_str_has_prefix(value, "#chat"))
        digits = value + 5;
    else
        digits = value;

    if (*digits == '\0')
        return 0;

    while (*digits != '\0') {
        if (*digits < '0' || *digits > '9')
            return 0;
        if (result > (G_MAXINT / 10) ||
            (result == (G_MAXINT / 10) &&
             (*digits - '0') > (G_MAXINT % 10)))
            return 0;
        result = result * 10 + (*digits - '0');
        digits++;
    }

    return result;
}

gint64
openvk_chat_peer_id(gint64 chat_id)
{
    if (chat_id <= 0 || chat_id > G_MAXINT)
        return 0;
    return 2000000000LL + chat_id;
}

gint64
openvk_chat_id_from_peer_id(gint64 peer_id)
{
    if (peer_id < 2000000000LL)
        return 0;
    return peer_id - 2000000000LL;
}

gint64
openvk_chat_member_id(const cJSON *item)
{
    if (item == NULL)
        return 0;
    if (cJSON_IsNumber((cJSON *)item))
        return (gint64)((cJSON *)item)->valuedouble;
    if (cJSON_IsObject((cJSON *)item))
        return openvk_json_get_int64((cJSON *)item, "member_id",
                                    openvk_json_get_int64((cJSON *)item, "id", 0));
    return 0;
}

static gchar *
openvk_chat_window_title(OpenVkConnection *conn, gint64 chat_id, const gchar *raw_title)
{
    gchar *title = openvk_chat_sanitize_title(raw_title);
    gchar *fallback;
    PurpleChat *chat;

    if (title != NULL)
        return title;

    fallback = g_strdup_printf("Беседа %" G_GINT64_FORMAT, chat_id);
    title = openvk_chat_sanitize_title(openvk_chat_title(conn, chat_id));
    /* A cached fallback must not hide a saved human-readable alias. */
    if (title == NULL || strcmp(title, fallback) == 0) {
        g_free(title);
        chat = conn != NULL ? openvk_chat_find(conn->account, chat_id) : NULL;
        title = openvk_chat_sanitize_title(chat != NULL ? chat->alias : NULL);
    }
    if (title != NULL) {
        g_free(fallback);
        return title;
    }
    return fallback;
}

void
openvk_chat_window_closed(OpenVkConnection *conn, gint64 chat_id)
{
    if (conn == NULL || conn->closing || chat_id <= 0)
        return;

    purple_debug_info(OPENVK_DEBUG_CATEGORY,
                      "chat window closed (chat #%" G_GINT64_FORMAT
                      "); membership is kept on OpenVK\n",
                      chat_id);
}

PurpleConversation *
openvk_chat_auto_open(OpenVkConnection *conn, gint64 chat_id)
{
    PurpleConversation *conv;
    PurpleConvChat *chat;
    gchar *title;
    gchar *conv_name;

    if (conn == NULL || conn->gc == NULL || conn->closing || chat_id <= 0 ||
        chat_id > G_MAXINT)
        return NULL;

    conv = purple_find_chat(conn->gc, (int)chat_id);
    if (conv != NULL)
        return conv;

    /* Distinct conversations for distinct chats, even for equal titles. */
    title = openvk_chat_window_title(conn, chat_id, NULL);
    openvk_chat_add(conn, chat_id, title);
    conv_name = openvk_chat_internal_name(chat_id);
    conv = serv_got_joined_chat(conn->gc, (int)chat_id, conv_name);
    g_free(conv_name);
    if (conv == NULL) {
        g_free(title);
        return NULL;
    }

    purple_conversation_set_title(conv, title);

    chat = purple_conversation_get_chat_data(conv);
    if (chat != NULL) {
        openvk_chat_set_self(conn, chat);
        openvk_chat_set_id_topic(chat, NULL);
    }

    g_free(title);

    openvk_messages_load_history(conn, conv);
    openvk_chat_refresh(conn, (gint)chat_id);
    return conv;
}

void
openvk_chat_mark_self_left(OpenVkConnection *conn, gint64 chat_id)
{
    PurpleConversation *conv;
    PurpleConvChat *chat;

    if (conn == NULL || conn->gc == NULL || conn->closing || chat_id <= 0 ||
        chat_id > G_MAXINT)
        return;

    conv = purple_find_chat(conn->gc, (int)chat_id);
    if (conv == NULL) {
        openvk_chat_open_read_only(conn, chat_id);
        return;
    }

    chat = purple_conversation_get_chat_data(conv);
    if (chat == NULL)
        return;

    if (!purple_conv_chat_has_left(chat)) {
        purple_conv_chat_clear_users(chat);
        purple_conv_chat_left(chat);
    }
}

gboolean
openvk_chat_access_denied_code(gint code, const gchar *message)
{
    if (code == 917)
        return TRUE;

    /* "Access denied" may also be reported for chats the account left. */
    return code == 15 && !openvk_message_mentions_disabled_im(message);
}

void
openvk_chat_open_read_only(OpenVkConnection *conn, gint64 chat_id)
{
    PurpleConnection *gc;
    PurpleConversation *conv;
    PurpleConvChat *chat;
    gchar *title;
    gchar *conv_name;
    gchar *self_name;

    if (conn == NULL || conn->closing || chat_id <= 0 || chat_id > G_MAXINT)
        return;

    gc = conn->gc;
    if (gc == NULL)
        return;

    conv = purple_find_chat(gc, (int)chat_id);
    if (conv != NULL) {
        openvk_chat_mark_self_left(conn, chat_id);
        return;
    }

    title = openvk_chat_window_title(conn, chat_id, NULL);
    openvk_chat_add(conn, chat_id, title);
    conv_name = openvk_chat_internal_name(chat_id);
    conv = serv_got_joined_chat(gc, (int)chat_id, conv_name);
    g_free(conv_name);
    if (conv == NULL) {
        purple_notify_error(gc, "OpenVK", "Could not join the OpenVK chat.",
                            "The chat window could not be created.");
        g_free(title);
        return;
    }

    purple_conversation_set_title(conv, title);

    self_name = openvk_peer_user_name(conn->user_id);
    chat = purple_conversation_get_chat_data(conv);
    if (chat != NULL) {
        purple_conv_chat_set_nick(chat, self_name != NULL ? self_name
                                                        : "me");
        openvk_chat_set_id_topic(chat, NULL);
        purple_conv_chat_write(chat, "",
                               "You are not a member of this chat; its "
                               "history is read-only.",
                               PURPLE_MESSAGE_SYSTEM, time(NULL));
        purple_conv_chat_left(chat);
    }

    g_free(self_name);
    g_free(title);

    openvk_messages_load_history(conn, conv);
}
