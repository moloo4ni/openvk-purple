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

#ifndef OPENVK_LONGPOLL_H
#define OPENVK_LONGPOLL_H

#include "json.h"
#include "openvk.h"

void openvk_longpoll_start(OpenVkConnection *conn);
void openvk_longpoll_stop(OpenVkConnection *conn);

typedef struct {
	gint64 message_id;
	gint64 flags;
	gint64 peer_id;
	gint64 timestamp;
	gint64 from_id;
	gint64 random_id;
	gboolean out;
	const gchar *text;
	const cJSON *attachments;
} OpenVkLongpollMessage;

/*
 * A client (web, another device, or this plugin itself) gets every message
 * of the own account back through long poll with the outbox flag set.  The
 * random_id field echoes the client-supplied random_id of messages.send,
 * which is how the plugin recognizes the echoes of its own sends.
 */

/*
 * Service action carried by an event-4 message of a group chat.  The values
 * mirror the OpenVK IM service, which reports actions like kicks, invites,
 * and title edits through the "source_act" attachment of an ordinary message
 * event.  The strings are borrowed from the parsed event and stay valid only
 * while that event is alive.
 */
typedef struct {
	const gchar *source_act;
	gint64 mid; /* "source_mid": user the action applies to. */
	gint64 from; /* "from": the acting user. */
} OpenVkLongpollChatAction;

gboolean openvk_longpoll_parse_chat_action(const OpenVkLongpollMessage *message,
                                           OpenVkLongpollChatAction *action);

gboolean openvk_longpoll_action_changes_members(const gchar *source_act);

gboolean openvk_longpoll_action_changes_metadata(const gchar *source_act);

gboolean openvk_longpoll_parse_message(const cJSON *event,
                                       OpenVkLongpollMessage *message);

gboolean openvk_longpoll_event_chat_id(const cJSON *event,
                                       gint64 *chat_id);

#endif /* OPENVK_LONGPOLL_H */
