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

#ifndef OPENVK_MESSAGES_H
#define OPENVK_MESSAGES_H

#include "format.h"
#include "openvk.h"

#include <libpurple/conversation.h>

void openvk_messages_init(OpenVkConnection *conn);
void openvk_messages_free(OpenVkConnection *conn);

void openvk_messages_conversation_created(PurpleConversation *conv,
                                         gpointer user_data);

int openvk_messages_send_im(OpenVkConnection *conn, const gchar *who,
                            const gchar *message);

void openvk_messages_receive_json(OpenVkConnection *conn, gint64 fallback_peer,
                                  cJSON *message);

void openvk_messages_receive_event(OpenVkConnection *conn, gint64 message_id,
                                   gint64 peer_id, gint64 from_id,
                                   gboolean out, time_t date,
                                   const gchar *text, cJSON *attachments);

void openvk_messages_load_history(OpenVkConnection *conn,
                                  PurpleConversation *conv);

void openvk_messages_mark_read(OpenVkConnection *conn, gint64 peer_id);

void openvk_messages_reset_peer(OpenVkConnection *conn, gint64 peer_id);

void openvk_messages_fetch_by_id(OpenVkConnection *conn, gint64 peer_id,
                                 gint64 message_id, gint64 from_id,
                                 gboolean out, time_t date,
                                 const gchar *text, cJSON *attachments);

gint64 openvk_messages_peer_from_name(const gchar *name);

#endif /* OPENVK_MESSAGES_H */
