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
#include "openvk.h"

void openvk_conversations_init(OpenVkConnection *conn);
void openvk_conversations_free(OpenVkConnection *conn);
gboolean openvk_conversations_start(OpenVkConnection *conn);

GHashTable *openvk_chats_get(OpenVkConnection *conn);
const gchar *openvk_chat_title(OpenVkConnection *conn, gint64 chat_id);
gchar *openvk_chat_id_to_string(gint64 chat_id);

void openvk_conversations_cache_extended(OpenVkConnection *conn,
                                         cJSON *response);

#endif /* OPENVK_CONVERSATIONS_H */
