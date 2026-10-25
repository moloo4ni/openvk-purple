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
#include "http.h"
#include "json.h"
#include "longpoll.h"
#include "peers.h"

#include <libpurple/blist.h>
#include <libpurple/debug.h>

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
openvk_chat_sanitize_title(const gchar *raw, gint64 chat_id)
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

			if (*title != '\0') {
				if (g_utf8_strlen(title, -1) > 80) {
					end = g_utf8_offset_to_pointer(title, 80);
					*end = '\0';
				}
				return title;
			}
		}

		g_free(title);
	}

	return g_strdup_printf("#chat%" G_GINT64_FORMAT, chat_id);
}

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
openvk_chat_find(PurpleAccount *account, const gchar *chat_id)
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
		if (value != NULL && strcmp(value, chat_id) == 0)
			return chat;
	}

	return NULL;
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
	title = openvk_chat_sanitize_title(raw_title, chat_id);

	g_hash_table_replace(conn->chats, g_strdup(id_string), g_strdup(title));

	chat = openvk_chat_find(conn->account, id_string);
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

	purple_debug_info(OPENVK_DEBUG_CATEGORY, "added chat #%" G_GINT64_FORMAT,
	                  chat_id);

	g_free(id_string);
	g_free(title);
}

gchar *
openvk_chat_id_to_string(gint64 chat_id)
{
	return g_strdup_printf("%" G_GINT64_FORMAT, chat_id);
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

	purple_debug_info(OPENVK_DEBUG_CATEGORY, "conversations loaded");

	openvk_longpoll_start(conn);

	if (!conn->closing) {
		conn->auth_state = OPENVK_AUTH_STATE_CONNECTED;
		purple_connection_set_state(conn->gc, PURPLE_CONNECTED);
	}
}

static void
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
		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "conversation request failed: %s", error);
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

	purple_debug_info(OPENVK_DEBUG_CATEGORY,
	                  "conversation page %d: %d items, %" G_GINT64_FORMAT
	                  " total",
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
