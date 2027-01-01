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

#include "prpl.h"
#include "openvk.h"

#include "api.h"
#include "diag.h"

#include "conversations.h"
#include "json.h"
#include "messages.h"
#include "peers.h"

#include <libpurple/accountopt.h>
#include <libpurple/debug.h>
#include <libpurple/notify.h>
#include <libpurple/roomlist.h>
#include <libpurple/status.h>
#include <libpurple/version.h>

#include <string.h>

static void openvk_chat_leave_cb(OpenVkConnection *conn, const gchar *body,
                                 gsize len, const gchar *error,
                                 gpointer user_data);
static void openvk_blist_leave_chat_cb(PurpleBlistNode *node, gpointer data);
static void openvk_chat_invite_cb(OpenVkConnection *conn, const gchar *body,
                                  gsize len, const gchar *error,
                                  gpointer user_data);
static void openvk_chat_topic_cb(OpenVkConnection *conn, const gchar *body,
                                 gsize len, const gchar *error,
                                 gpointer user_data);

static const char *
openvk_list_icon(PurpleAccount *account, PurpleBuddy *buddy)
{
	(void)account;
	(void)buddy;
	return "openvk";
}

static GList *
openvk_status_types(PurpleAccount *account)
{
	GList *types = NULL;
	PurpleStatusType *type;

	(void)account;

	type = purple_status_type_new(PURPLE_STATUS_AVAILABLE, NULL, NULL, TRUE);
	types = g_list_append(types, type);

	type = purple_status_type_new(PURPLE_STATUS_OFFLINE, NULL, NULL, TRUE);
	types = g_list_append(types, type);

	return types;
}

static void
openvk_tooltip_text(PurpleBuddy *buddy, PurpleNotifyUserInfo *user_info,
                    gboolean full)
{
	(void)buddy;
	(void)user_info;
	(void)full;
}

static GList *
openvk_chat_info(PurpleConnection *gc)
{
	GList *info = NULL;
	struct proto_chat_entry *entry;

	(void)gc;

	entry = g_new0(struct proto_chat_entry, 1);
	entry->label = "Chat ID or #chat<id>";
	entry->identifier = "chat_id";
	entry->required = TRUE;
	info = g_list_append(info, entry);

	return info;
}

static GHashTable *
openvk_chat_info_defaults(PurpleConnection *gc, const char *chat_name)
{
	GHashTable *defaults;
	gint64 chat_id;

	(void)gc;

	defaults = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);

	if (chat_name != NULL && *chat_name != '\0') {
		chat_id = openvk_chat_id_from_string(chat_name);
		if (chat_id > 0) {
			gchar *id_string = g_strdup_printf("%" G_GINT64_FORMAT,
			                                   chat_id);
			g_hash_table_insert(defaults, "chat_id", id_string);
		}
	}

	return defaults;
}

static void
openvk_join_chat(PurpleConnection *gc, GHashTable *components)
{
	OpenVkConnection *conn;
	const char *chat_id_str;
	gint64 chat_id;

	if (gc == NULL)
		return;
	conn = gc->proto_data;
	if (conn == NULL || conn->closing)
		return;

	chat_id_str = g_hash_table_lookup(components, "chat_id");
	if (chat_id_str == NULL || *chat_id_str == '\0') {
		purple_notify_error(gc, "OpenVK", "Could not join the OpenVK chat.",
		                    "The chat ID is missing.");
		return;
	}

	chat_id = openvk_chat_id_from_string(chat_id_str);
	if (chat_id <= 0) {
		purple_notify_error(gc, "OpenVK", "Could not join the OpenVK chat.",
		                    "The chat ID is invalid.");
		return;
	}

	openvk_chat_join(conn, gc, chat_id);
}

static char *
openvk_get_chat_name(GHashTable *components)
{
	const char *chat_id = g_hash_table_lookup(components, "chat_id");

	return openvk_chat_internal_name(openvk_chat_id_from_string(chat_id));
}

/*
 * Pidgin destroys a chat conversation by calling chat_leave() when the chat
 * window is closed.  That must never leave the chat on the server: closing a
 * window only hides it locally.  Reopening the chat later restores the same
 * membership, member list, and history.
 */
static void
openvk_chat_leave(PurpleConnection *gc, int id)
{
	OpenVkConnection *conn = (gc != NULL) ? gc->proto_data : NULL;

	/*
	 * The window was closed locally.  This must never leave the chat on
	 * the server; openvk_chat_window_closed documents that contract and
	 * is covered by the "window close does not leave" regression test.
	 */
	openvk_chat_window_closed(conn, id);
}

static void
openvk_chat_leave_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                     const gchar *error, gpointer user_data)
{
	gint chat_id = GPOINTER_TO_INT(user_data);
	PurpleConversation *conv;
	cJSON *root;
	gint code = 0;
	gchar *api_message = NULL;
	gboolean needs_validation = FALSE;

	if (conn != NULL && conn->chat_leave_requests != NULL)
		conn->chat_leave_requests =
		    g_list_remove(conn->chat_leave_requests,
		                  GINT_TO_POINTER(chat_id));

	if (conn == NULL || conn->closing)
		return;

	if (error != NULL) {
		openvk_chat_op_fail(conn, "Could not leave the OpenVK chat.",
		                    "leave", chat_id,
		                    OPENVK_ERROR_CLASS_TRANSPORT, 0, error);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		openvk_chat_op_fail(conn, "Could not leave the OpenVK chat.",
		                    "leave", chat_id, OPENVK_ERROR_CLASS_INVALID, 0,
		                    NULL);
		return;
	}

	if (openvk_json_check_error(root, &code, &api_message,
	                            &needs_validation)) {
		/* The code is kept together with the server text (DX-10). */
		openvk_chat_op_fail(conn, "Could not leave the OpenVK chat.",
		                    "leave", chat_id, OPENVK_ERROR_CLASS_API, code,
		                    api_message);
		g_free(api_message);
		cJSON_Delete(root);
		return;
	}

	cJSON_Delete(root);

	conv = purple_find_chat(conn->gc, chat_id);
	serv_got_chat_left(conn->gc, chat_id);
	if (conv != NULL)
		purple_conversation_destroy(conv);

	purple_notify_info(conn->gc, "OpenVK", "Left the OpenVK chat.",
	                   "The chat was left on OpenVK and its window was closed.");
}

static void
openvk_chat_leave_remote(OpenVkConnection *conn, gint chat_id)
{
	GError *error = NULL;

	if (conn == NULL || conn->closing || chat_id <= 0 ||
	    conn->user_id <= 0 || conn->gc == NULL)
		return;

	if (g_list_find(conn->chat_leave_requests,
	                GINT_TO_POINTER(chat_id)) != NULL)
		return;

	conn->chat_leave_requests =
	    g_list_append(conn->chat_leave_requests,
	                  GINT_TO_POINTER(chat_id));

	if (!openvk_api_chat_remove_user(conn, chat_id, conn->user_id,
	                                 openvk_chat_leave_cb,
	                                 GINT_TO_POINTER(chat_id), &error)) {
		conn->chat_leave_requests =
		    g_list_remove(conn->chat_leave_requests,
		                  GINT_TO_POINTER(chat_id));
		openvk_chat_op_fail(conn, "Could not leave the OpenVK chat.",
		                    "leave", chat_id, OPENVK_ERROR_CLASS_REQUEST, 0,
		                    error != NULL ? error->message : NULL);
		g_clear_error(&error);
	}
}

static void
openvk_blist_leave_chat_cb(PurpleBlistNode *node, gpointer data)
{
	PurpleChat *chat;
	PurpleAccount *account;
	PurpleConnection *gc;
	OpenVkConnection *conn;
	gint chat_id = GPOINTER_TO_INT(data);

	if (node == NULL || !PURPLE_BLIST_NODE_IS_CHAT(node) || chat_id <= 0)
		return;

	chat = (PurpleChat *)node;
	account = purple_chat_get_account(chat);
	if (account == NULL)
		return;
	gc = purple_account_get_connection(account);
	if (gc == NULL)
		return;
	conn = gc->proto_data;
	if (conn == NULL || conn->closing)
		return;

	openvk_chat_leave_remote(conn, chat_id);
}

static GList *
openvk_blist_node_menu(PurpleBlistNode *node)
{
	PurpleChat *chat;
	PurpleAccount *account;
	PurpleConnection *gc;
	OpenVkConnection *conn;
	GHashTable *components;
	const gchar *id_string;
	gint64 chat_id;
	PurpleMenuAction *action;

	if (node == NULL || !PURPLE_BLIST_NODE_IS_CHAT(node))
		return NULL;

	chat = (PurpleChat *)node;
	account = purple_chat_get_account(chat);
	if (account == NULL)
		return NULL;
	gc = purple_account_get_connection(account);
	if (gc == NULL)
		return NULL;
	conn = gc->proto_data;
	if (conn == NULL || conn->closing)
		return NULL;

	components = purple_chat_get_components(chat);
	id_string = g_hash_table_lookup(components, "chat_id");
	chat_id = openvk_chat_id_from_string(id_string);
	if (chat_id <= 0 || chat_id > G_MAXINT)
		return NULL;

	action = purple_menu_action_new(
	    "Leave OpenVK chat", PURPLE_CALLBACK(openvk_blist_leave_chat_cb),
	    GINT_TO_POINTER((gint)chat_id), NULL);

	return g_list_append(NULL, action);
}

static int
openvk_chat_send(PurpleConnection *gc, int id, const char *message,
                 PurpleMessageFlags flags)
{
	OpenVkConnection *conn;
	PurpleConversation *conv;
	PurpleConvChat *chat;

	(void)flags;

	if (gc == NULL || id <= 0 || message == NULL || *message == '\0')
		return -1;

	conn = gc->proto_data;
	if (conn == NULL || conn->closing)
		return -1;

	/*
	 * Pidgin already disables the entry for a left chat, but other UIs may
	 * still call the protocol.  Sending must never silently re-join: use the
	 * API-derived left state and keep history read-only.
	 */
	conv = purple_find_chat(gc, id);
	chat = (conv != NULL) ? purple_conversation_get_chat_data(conv) : NULL;
	if (chat != NULL && purple_conv_chat_has_left(chat)) {
		purple_notify_error(gc, "OpenVK", "OpenVK message was not sent",
		                    "You have left this OpenVK chat; its history is "
		                    "read-only.");
		return -1;
	}

	return openvk_messages_send_chat(conn, id, message);
}

static int
openvk_send_im(PurpleConnection *gc, const char *who, const char *message,
               PurpleMessageFlags flags)
{
	OpenVkConnection *conn;

	(void)flags;

	if (gc == NULL)
		return -1;
	conn = gc->proto_data;
	if (conn == NULL || conn->closing)
		return -1;

	return openvk_messages_send_im(conn, who, message);
}

static unsigned int
openvk_send_typing(PurpleConnection *gc, const char *name,
                   PurpleTypingState state)
{
	(void)gc;
	(void)name;
	(void)state;
	return 0;
}

static void
openvk_convo_closed(PurpleConnection *gc, const char *who)
{
	PurpleAccount *account;
	PurpleConversation *conv;
	GHashTable *inserted;

	if (gc == NULL || who == NULL)
		return;
	account = purple_connection_get_account(gc);
	if (account == NULL)
		return;

	/*
	 * Pidgin calls convo_closed() only for IM conversations.  The chat
	 * equivalent is handled by the deleting-conversation signal; do not
	 * touch the global seen-message state here, or reopening a dialog would
	 * suppress its history.
	 */
	conv = purple_find_conversation_with_account(PURPLE_CONV_TYPE_IM, who,
	                                            account);
	if (conv == NULL)
		return;

	inserted = purple_conversation_get_data(conv, "openvk-history-inserted");
	if (inserted != NULL) {
		g_hash_table_destroy(inserted);
		purple_conversation_set_data(conv, "openvk-history-inserted", NULL);
	}
}

static const char *
openvk_normalize(const PurpleAccount *account, const char *who)
{
	static gchar *normalized = NULL;
	gchar *lower = NULL;

	(void)account;

	g_free(normalized);
	normalized = NULL;

	if (who == NULL || *who == '\0')
		return NULL;

	normalized = g_strdup(who);
	g_strstrip(normalized);
	/* g_ascii_strdown() returns a fresh copy; the return value must not
	 * be dropped, unlike the deprecated in-place g_strdown(). */
	lower = g_ascii_strdown(normalized, -1);
	g_free(normalized);
	normalized = lower;

	if (*normalized == '\0') {
		g_free(normalized);
		normalized = NULL;
	}

	return normalized;
}

static char *
openvk_get_cb_alias(PurpleConnection *gc, int id, const char *who)
{
	OpenVkConnection *conn;
	OpenVkPeer *peer;

	(void)id;

	if (who == NULL || *who == '\0')
		return g_strdup("");

	conn = (gc != NULL) ? gc->proto_data : NULL;
	peer = openvk_peer_lookup(conn, who);
	if (peer != NULL)
		return g_strdup(openvk_peer_get_alias(peer));

	return g_strdup(who);
}

static void
openvk_chat_invite(PurpleConnection *gc, int id, const char *message,
                   const char *who)
{
	OpenVkConnection *conn;
	gint64 user_id = 0;
	gboolean is_group = FALSE;
	GError *error = NULL;

	(void)message;

	if (gc == NULL || id <= 0 || who == NULL || *who == '\0')
		return;
	conn = gc->proto_data;
	if (conn == NULL || conn->closing)
		return;

	if (!openvk_peer_name_parse(who, &user_id, &is_group) || is_group ||
	    user_id <= 0) {
		purple_notify_error(gc, "OpenVK", "Could not invite the user.",
		                    "The user name must be u<id>.");
		return;
	}

	if (!openvk_api_chat_add_user(conn, id, user_id,
	                              openvk_chat_invite_cb,
	                              GINT_TO_POINTER(id), &error)) {
		openvk_chat_op_fail(conn, "Could not invite the user.",
		                    "invite the user into", id,
		                    OPENVK_ERROR_CLASS_REQUEST, 0,
		                    error != NULL ? error->message : NULL);
		g_clear_error(&error);
	}
}

static void
openvk_chat_invite_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                      const gchar *error, gpointer user_data)
{
	cJSON *root;
	gint code = 0;
	gchar *api_message = NULL;
	gboolean needs_validation = FALSE;
	/* Integer-only callback data (Bugfix 2.1): the OpenVK chat id. */
	gint chat_id = GPOINTER_TO_INT(user_data);

	if (conn == NULL || conn->closing)
		return;

	if (error != NULL) {
		openvk_chat_op_fail(conn, "Could not invite the user.",
		                    "invite the user into", chat_id,
		                    OPENVK_ERROR_CLASS_TRANSPORT, 0, error);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		openvk_chat_op_fail(conn, "Could not invite the user.",
		                    "invite the user into", chat_id,
		                    OPENVK_ERROR_CLASS_INVALID, 0, NULL);
		return;
	}

	if (openvk_json_check_error(root, &code, &api_message,
	                            &needs_validation)) {
		/* The code is kept together with the server text (DX-10). */
		openvk_chat_op_fail(conn, "Could not invite the user.",
		                    "invite the user into", chat_id,
		                    OPENVK_ERROR_CLASS_API, code, api_message);
		g_free(api_message);
		cJSON_Delete(root);
		return;
	}

	cJSON_Delete(root);

	purple_notify_info(conn->gc, "OpenVK", "User invited.",
	                   "The invitation was sent to OpenVK.");
}

typedef struct {
	gint chat_id;
	gchar *title;
} OpenVkChatTopicRequest;

static void
openvk_chat_topic_request_free(OpenVkChatTopicRequest *request)
{
    if (request == NULL)
        return;
    g_free(request->title);
    g_free(request);
}

void
openvk_chat_topic_requests_free(OpenVkConnection *conn)
{
    if (conn == NULL || conn->chat_topic_requests == NULL)
        return;

    g_list_free_full(conn->chat_topic_requests,
                     (GDestroyNotify)openvk_chat_topic_request_free);
    conn->chat_topic_requests = NULL;
}

static void
openvk_set_chat_topic(PurpleConnection *gc, int id, const char *topic)
{
	OpenVkConnection *conn;
	GError *error = NULL;

	if (gc == NULL || id <= 0 || topic == NULL || *topic == '\0')
		return;
	conn = gc->proto_data;
	if (conn == NULL || conn->closing)
		return;

	{
		OpenVkChatTopicRequest *request = g_new0(OpenVkChatTopicRequest, 1);

		request->chat_id = id;
		request->title = g_strdup(topic);
		conn->chat_topic_requests = g_list_append(conn->chat_topic_requests,
		                                          request);
		if (!openvk_api_chat_edit_title(conn, id, topic, openvk_chat_topic_cb,
		                                request, &error)) {
			conn->chat_topic_requests = g_list_remove(conn->chat_topic_requests,
			                                          request);
			g_free(request->title);
			g_free(request);
			openvk_chat_op_fail(conn,
			                    "Could not change the OpenVK chat title.",
			                    "change the title of", id,
			                    OPENVK_ERROR_CLASS_REQUEST, 0,
			                    error != NULL ? error->message : NULL);
			g_clear_error(&error);
			return;
		}
	}
}

static void
openvk_chat_topic_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                     const gchar *error, gpointer user_data)
{
	OpenVkChatTopicRequest *request = user_data;
	gint chat_id = (request != NULL) ? request->chat_id : 0;

	if (request != NULL && conn != NULL && conn->chat_topic_requests != NULL)
		conn->chat_topic_requests = g_list_remove(conn->chat_topic_requests,
		                                          request);
	const gchar *title = (request != NULL) ? request->title : NULL;
	PurpleConnection *gc;
	PurpleConversation *conv;
	PurpleConvChat *chat;
	gchar *self_name;
	gchar *id_string;
	cJSON *root;
	gint code = 0;
	gchar *api_message = NULL;
	gboolean needs_validation = FALSE;

	if (conn == NULL || conn->closing) {
		if (request != NULL) {
			g_free(request->title);
			g_free(request);
		}
		return;
	}
	gc = conn->gc;
	if (gc == NULL) {
		if (request != NULL) {
			g_free(request->title);
			g_free(request);
		}
		return;
	}

	if (error != NULL) {
		openvk_chat_op_fail(conn, "Could not change the OpenVK chat title.",
		                    "change the title of", chat_id,
		                    OPENVK_ERROR_CLASS_TRANSPORT, 0, error);
		if (request != NULL) {
			g_free(request->title);
			g_free(request);
		}
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		openvk_chat_op_fail(conn, "Could not change the OpenVK chat title.",
		                    "change the title of", chat_id,
		                    OPENVK_ERROR_CLASS_INVALID, 0, NULL);
		if (request != NULL) {
			g_free(request->title);
			g_free(request);
		}
		return;
	}

	if (openvk_json_check_error(root, &code, &api_message,
	                            &needs_validation)) {
		/* The code is kept together with the server text (DX-10). */
		openvk_chat_op_fail(conn, "Could not change the OpenVK chat title.",
		                    "change the title of", chat_id,
		                    OPENVK_ERROR_CLASS_API, code, api_message);
		g_free(api_message);
		cJSON_Delete(root);
		if (request != NULL) {
			g_free(request->title);
			g_free(request);
		}
		return;
	}

	cJSON_Delete(root);

	if (title != NULL) {
		PurpleChat *saved;
		gchar *name = openvk_chat_internal_name(chat_id);

		saved = openvk_find_blist_chat(conn->account, name);
		g_free(name);
		if (saved != NULL) {
			purple_blist_alias_chat(saved, title);
			g_hash_table_replace(purple_chat_get_components(saved),
			                     g_strdup("title"), g_strdup(title));
		}
		id_string = openvk_chat_id_to_string(chat_id);
		g_hash_table_replace(conn->chats, g_strdup(id_string),
		                     g_strdup(title));
		g_free(id_string);
	}

	conv = purple_find_chat(gc, chat_id);
	if (conv != NULL) {
		if (title != NULL)
			purple_conversation_set_title(conv, title);
		chat = purple_conversation_get_chat_data(conv);
		self_name = openvk_peer_user_name(conn->user_id);
		if (chat != NULL)
			openvk_chat_set_id_topic(chat, self_name != NULL ? self_name : "me");
		g_free(self_name);
	}

	purple_notify_info(gc, "OpenVK", "Chat title changed.",
	                   "The new title was accepted by OpenVK.");

	if (request != NULL) {
		g_free(request->title);
		g_free(request);
	}
}

static PurpleRoomlist *
openvk_roomlist_get_list(PurpleConnection *gc)
{
	OpenVkConnection *conn;
	PurpleRoomlist *list;
	GList *fields = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (gc == NULL)
		return NULL;

	conn = gc->proto_data;
	list = purple_roomlist_new(purple_connection_get_account(gc));
	if (list == NULL)
		return NULL;

	fields = g_list_append(
	    fields, purple_roomlist_field_new(PURPLE_ROOMLIST_FIELD_STRING,
	                                      "Chat ID", "chat_id", TRUE));
	fields = g_list_append(
	    fields, purple_roomlist_field_new(PURPLE_ROOMLIST_FIELD_STRING,
	                                      "Title", "title", FALSE));
	purple_roomlist_set_fields(list, fields);

	if (conn == NULL || conn->chats == NULL) {
		purple_roomlist_set_in_progress(list, FALSE);
		return list;
	}

	g_hash_table_iter_init(&iter, conn->chats);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		const gchar *chat_id = key;
		const gchar *title = value;
		gchar *name;
		PurpleRoomlistRoom *room;

		if (chat_id == NULL || *chat_id == '\0')
			continue;

		name = g_strdup_printf("#chat%s", chat_id);
		room = purple_roomlist_room_new(PURPLE_ROOMLIST_ROOMTYPE_ROOM, name,
		                                NULL);
		purple_roomlist_room_add_field(list, room, chat_id);
		purple_roomlist_room_add_field(list, room,
		                               (title != NULL) ? title : name);
		purple_roomlist_room_add(list, room);
		g_free(name);
	}

	purple_roomlist_set_in_progress(list, FALSE);
	return list;
}

static void
openvk_roomlist_cancel(PurpleRoomlist *list)
{
	if (list != NULL)
		purple_roomlist_set_in_progress(list, FALSE);
}

static void
openvk_roomlist_expand_category(PurpleRoomlist *list,
                                PurpleRoomlistRoom *category)
{
	(void)list;
	(void)category;
}

static char *
openvk_roomlist_room_serialize(PurpleRoomlistRoom *room)
{
	const gchar *name;

	name = purple_roomlist_room_get_name(room);
	return g_strdup(name != NULL ? name : "");
}

PurplePluginProtocolInfo openvk_prpl_info = {
	.options = OPT_PROTO_CHAT_TOPIC | OPT_PROTO_UNIQUE_CHATNAME,
	.user_splits = NULL,
	.protocol_options = NULL,
	.icon_spec = {
		.format = "png",
		.min_width = 0,
		.min_height = 0,
		.max_width = 128,
		.max_height = 128,
		.max_filesize = 100 * 1024,
		.scale_rules = PURPLE_ICON_SCALE_DISPLAY,
	},
	.list_icon = openvk_list_icon,
	.list_emblem = NULL,
	.status_text = NULL,
	.tooltip_text = openvk_tooltip_text,
	.status_types = openvk_status_types,
	.blist_node_menu = openvk_blist_node_menu,
	.chat_info = openvk_chat_info,
	.chat_info_defaults = openvk_chat_info_defaults,
	.login = openvk_login,
	.close = openvk_close,
	.send_im = openvk_send_im,
	.set_info = NULL,
	.send_typing = openvk_send_typing,
	.get_info = NULL,
	.set_status = NULL,
	.set_idle = NULL,
	.change_passwd = NULL,
	.add_buddy = NULL,
	.add_buddies = NULL,
	.remove_buddy = NULL,
	.remove_buddies = NULL,
	.add_permit = NULL,
	.add_deny = NULL,
	.rem_permit = NULL,
	.rem_deny = NULL,
	.set_permit_deny = NULL,
	.join_chat = openvk_join_chat,
	.reject_chat = NULL,
	.get_chat_name = openvk_get_chat_name,
	.chat_invite = openvk_chat_invite,
	.chat_leave = openvk_chat_leave,
	.chat_whisper = NULL,
	.chat_send = openvk_chat_send,
	.keepalive = NULL,
	.register_user = NULL,
	.get_cb_info = NULL,
	.get_cb_away = NULL,
	.alias_buddy = NULL,
	.group_buddy = NULL,
	.rename_group = NULL,
	.buddy_free = NULL,
	.convo_closed = openvk_convo_closed,
	.normalize = openvk_normalize,
	.set_buddy_icon = NULL,
	.remove_group = NULL,
	.get_cb_real_name = NULL,
	.set_chat_topic = openvk_set_chat_topic,
	.find_blist_chat = openvk_find_blist_chat,
	.roomlist_get_list = openvk_roomlist_get_list,
	.roomlist_cancel = openvk_roomlist_cancel,
	.roomlist_expand_category = openvk_roomlist_expand_category,
	.can_receive_file = NULL,
	.send_file = NULL,
	.new_xfer = NULL,
	.offline_message = NULL,
	.whiteboard_prpl_ops = NULL,
	.send_raw = NULL,
	.roomlist_room_serialize = openvk_roomlist_room_serialize,
	.unregister_user = NULL,
	.send_attention = NULL,
	.get_attention_types = NULL,
	.struct_size = sizeof(PurplePluginProtocolInfo),
	.get_account_text_table = NULL,
	.initiate_media = NULL,
	.get_media_caps = NULL,
	.get_moods = NULL,
	.set_public_alias = NULL,
	.get_public_alias = NULL,
	.add_buddy_with_invite = NULL,
	.add_buddies_with_invite = NULL,
	.get_cb_alias = openvk_get_cb_alias,
	.chat_can_receive_file = NULL,
	.chat_send_file = NULL,
};

void
openvk_prpl_init(void)
{
	static gboolean initialized = FALSE;
	PurpleAccountOption *option;

	if (initialized)
		return;
	initialized = TRUE;

	option = purple_account_option_string_new(
	    "API base URL", "server", OPENVK_DEFAULT_API_BASE);
	openvk_prpl_info.protocol_options =
	    g_list_append(openvk_prpl_info.protocol_options, option);

	option = purple_account_option_list_new("Authentication", "auth_mode", NULL);
	purple_account_option_add_list_item(option, "Password", "password");
	purple_account_option_add_list_item(option, "Access token", "token");
	openvk_prpl_info.protocol_options =
	    g_list_append(openvk_prpl_info.protocol_options, option);

	option = purple_account_option_string_new(
	    "Client name", "client_name", OPENVK_DEFAULT_CLIENT_NAME);
	openvk_prpl_info.protocol_options =
	    g_list_append(openvk_prpl_info.protocol_options, option);

	option = purple_account_option_string_new(
	    "API version", "api_version", OPENVK_DEFAULT_API_VERSION);
	openvk_prpl_info.protocol_options =
	    g_list_append(openvk_prpl_info.protocol_options, option);

	option = purple_account_option_int_new("History messages", "history_count", 50);
	openvk_prpl_info.protocol_options =
	    g_list_append(openvk_prpl_info.protocol_options, option);

	option = purple_account_option_bool_new(
	    "Download avatars", "download_avatars", TRUE);
	openvk_prpl_info.protocol_options =
	    g_list_append(openvk_prpl_info.protocol_options, option);

	option = purple_account_option_bool_new(
	    "Debug logging", "debug_log", FALSE);
	openvk_prpl_info.protocol_options =
	    g_list_append(openvk_prpl_info.protocol_options, option);
}
