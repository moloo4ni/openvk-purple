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

#ifndef OPENVK_CONVERSATIONS_H
#define OPENVK_CONVERSATIONS_H

#include "json.h"
#include "diag.h"
#include "openvk.h"

#include <libpurple/conversation.h>

void openvk_conversations_init(OpenVkConnection *conn);
void openvk_conversations_free(OpenVkConnection *conn);
gboolean openvk_conversations_start(OpenVkConnection *conn);

/*
 * Uniform failure report for a chat operation (DX-10): exactly one
 * purple_notify_error popup plus exactly one warning log line, naming
 * the operation (action phrase), the chat, the error class marker and
 * the numeric OpenVK code when there is one.  action completes the
 * sentence "Could not <action> chat #<id> ..." (for example "join",
 * "leave", "refresh", "change the title of", "invite the user
 * into").  Server-supplied detail is sanitized by
 * openvk_error_detail().
 */
void openvk_chat_op_fail(OpenVkConnection *conn, const gchar *primary,
                         const gchar *action, gint64 chat_id,
                         OpenVkErrorClass klass, gint api_code,
                         const gchar *raw);

GHashTable *openvk_chats_get(OpenVkConnection *conn);
const gchar *openvk_chat_title(OpenVkConnection *conn, gint64 chat_id);
gchar *openvk_chat_id_to_string(gint64 chat_id);

/*
 * The unique, stable internal conversation name of an OpenVK chat:
 * "#chat<id>".  libpurple keys local conversations by name, so two
 * different chats with the same human-readable title must never share
 * one conversation.  The user-visible title is set separately on the
 * conversation (purple_conversation_set_title) and the PurpleChat alias.
 */
gchar *openvk_chat_internal_name(gint64 chat_id);

/* Pidgin 2 uses the topic as its subtitle; OpenVK chats have no room topic. */
void openvk_chat_set_id_topic(PurpleConvChat *chat, const gchar *who);

/* Borrowed buddy-list node for the account's internal #chat<id> name. */
PurpleChat *openvk_find_blist_chat(PurpleAccount *account, const gchar *name);

void openvk_conversations_cache_extended(OpenVkConnection *conn,
                                         cJSON *response);

void openvk_chat_join(OpenVkConnection *conn,
                      PurpleConnection *gc, gint64 chat_id);

void openvk_chat_refresh(OpenVkConnection *conn, gint chat_id);

/*
 * Called from the protocol's chat_leave callback: the chat window was
 * closed locally.  This must never trigger any server request, because
 * OpenVK membership is independent of the local window state.  The explicit
 * leave action ("Leave OpenVK chat" in the buddy-list menu) is the only path
 * that calls messages.removeChatUser.
 */
void openvk_chat_window_closed(OpenVkConnection *conn, gint64 chat_id);

/*
 * Open the chat conversation for an incoming message when the window is
 * closed, with its cached title, history, and member refresh.  Returns the
 * existing conversation when it is already open.  Closing a window no
 * longer leaves the chat, so undelivered messages must reopen it instead of
 * being dropped.
 */
PurpleConversation *openvk_chat_auto_open(OpenVkConnection *conn,
                                          gint64 chat_id);

/*
 * Mark an open chat conversation as left/kicked without destroying it: the
 * server keeps the history readable, so the window stays usable read-only.
 */
void openvk_chat_mark_self_left(OpenVkConnection *conn, gint64 chat_id);

gboolean openvk_chat_access_denied_code(gint code, const gchar *message);

/*
 * Open a chat the account is not a member of (left or kicked) in a read-only
 * window backed by messages.getHistory, which the server still allows for
 * past members.  Used when messages.getConversationMembers denies the join
 * with an access error.
 */
void openvk_chat_open_read_only(OpenVkConnection *conn, gint64 chat_id);

void openvk_chat_refresh_requests_free(OpenVkConnection *conn);

gint64 openvk_chat_id_from_string(const gchar *value);
gint64 openvk_chat_peer_id(gint64 chat_id);
gint64 openvk_chat_id_from_peer_id(gint64 peer_id);
gint64 openvk_chat_member_id(const cJSON *item);
gboolean openvk_chat_is_admin(cJSON *settings, gint64 user_id);

GArray *openvk_chat_member_ids(cJSON *response, cJSON *settings,
                               gboolean *found);
gboolean openvk_chat_is_member(cJSON *response, cJSON *settings,
                               gint64 user_id);
gboolean openvk_chat_member_is_admin(cJSON *response, cJSON *settings,
                                     gint64 user_id);

#endif /* OPENVK_CONVERSATIONS_H */
